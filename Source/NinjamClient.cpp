#include "NinjamClient.h"

#include <chalkwalk/ninjam/IntervalClock.h>
#include <chalkwalk/ninjam/NinjamProtocol.h>
#include <chalkwalk/ninjam/VorbisCodec.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <thread>

#if JUCE_WINDOWS
 #include <winsock2.h>
 #include <ws2tcpip.h>
 #include <windows.h>
#else
 #include <sys/socket.h>
 #include <sys/types.h>
 #include <sys/time.h>
 #include <netdb.h>
 #include <netinet/in.h>
 #include <arpa/inet.h>
 #include <unistd.h>
 #include <errno.h>
 #include <fcntl.h>
#endif

namespace
{

using namespace chalkwalk::ninjam::protocol;
using chalkwalk::ninjam::ByteBuffer;

namespace protocol = chalkwalk::ninjam::protocol;

constexpr int kWriteChunk = 8000;               // stay well under the cap
constexpr int kRecvTimeoutMs = 100;
constexpr int kConnectTimeoutMs = 8000;
constexpr juce::int64 kKeepaliveIntervalMs = 20000;
constexpr int kMaxChannels = 32;
// Server frames (user lists, interval writes) can be large; the vendored
// codec allows up to 10 MiB. Stay bounded but well above real traffic.
constexpr std::uint32_t kMaxFramePayload = 1024 * 1024;

juce::String socketErrorText (int err)
{
#if JUCE_WINDOWS
    return juce::String ("socket error ") + juce::String (err);
#else
    return juce::String (std::strerror (err));
#endif
}

// Diagnostics: every session event is appended to a log file so connect /
// auth / disconnect failures are visible without a debugger.
void logNinjamEvent (const juce::String& text)
{
    static const juce::File logFile = []
    {
        return juce::File::getSpecialLocation (juce::File::tempDirectory)
                   .getChildFile ("jamjar-ninjam.log");
    }();
    logFile.appendText (juce::Time::getCurrentTime().toString (true, true, true)
                        + " " + text + "\n");
}

#if JUCE_WINDOWS
using SocketType = SOCKET;

void ensureNetwork()
{
    static std::once_flag flag;
    std::call_once (flag, [] {
        WSADATA wsaData {};
        WSAStartup (MAKEWORD (2, 2), &wsaData);
    });
}

SocketType openTcpSocket()
{
    return ::socket (AF_INET, SOCK_STREAM, IPPROTO_TCP);
}

void closeSocketFd (SocketType s)
{
    if (s != INVALID_SOCKET)
        ::closesocket (s);
}

int socketErrorCode()
{
    return WSAGetLastError();
}

bool isWouldBlock (int err)
{
    return err == WSAEWOULDBLOCK;
}

int waitSocket (SocketType s, bool forWrite, int timeoutMs)
{
    fd_set set;
    FD_ZERO (&set);
    FD_SET (s, &set);
    timeval tv { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    return ::select (0, forWrite ? nullptr : &set, forWrite ? &set : nullptr,
                     nullptr, &tv);
}

#else
using SocketType = int;
// POSIX stand-ins for the Winsock names used by the shared code below.
constexpr SocketType INVALID_SOCKET = -1;
constexpr int WSAEWOULDBLOCK = EWOULDBLOCK;

void ensureNetwork() {}

SocketType openTcpSocket()
{
    return ::socket (AF_INET, SOCK_STREAM, IPPROTO_TCP);
}

void closeSocketFd (SocketType s)
{
    if (s >= 0)
        ::close (s);
}

int socketErrorCode()
{
    return errno;
}

bool isWouldBlock (int err)
{
    return err == EAGAIN || err == EWOULDBLOCK;
}

int waitSocket (SocketType s, bool forWrite, int timeoutMs)
{
    fd_set set;
    FD_ZERO (&set);
    FD_SET (s, &set);
    timeval tv { timeoutMs / 1000, (timeoutMs % 1000) * 1000 };
    return ::select (s + 1, forWrite ? nullptr : &set, forWrite ? &set : nullptr,
                     nullptr, &tv);
}
#endif

// Blocking-connect with timeout on a non-blocking socket.
bool connectWithTimeout (SocketType s, const sockaddr* addr, int addrLen,
                         int timeoutMs)
{
#if JUCE_WINDOWS
    u_long nonBlocking = 1;
    ::ioctlsocket (s, FIONBIO, &nonBlocking);
#else
    const int flags = ::fcntl (s, F_GETFL, 0);
    ::fcntl (s, F_SETFL, flags | O_NONBLOCK);
#endif

    int rc = ::connect (s, addr, addrLen);
    if (rc == 0)
        return true;
    if (socketErrorCode() != EINPROGRESS && socketErrorCode() != WSAEWOULDBLOCK
        && socketErrorCode() != EWOULDBLOCK)
        return false;

    if (waitSocket (s, true, timeoutMs) <= 0)
        return false;

#if JUCE_WINDOWS
    int err = 0;
    int len = sizeof (err);
    if (getsockopt (s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*> (&err), &len) != 0)
        return false;
    return err == 0;
#else
    int err = 0;
    socklen_t len = sizeof (err);
    if (getsockopt (s, SOL_SOCKET, SO_ERROR, &err, &len) != 0)
        return false;
    return err == 0;
#endif
}

void setNonBlocking (SocketType s)
{
#if JUCE_WINDOWS
    u_long nonBlocking = 1;
    ::ioctlsocket (s, FIONBIO, &nonBlocking);
#else
    const int flags = ::fcntl (s, F_GETFL, 0);
    ::fcntl (s, F_SETFL, flags | O_NONBLOCK);
#endif
}

// Returns bytes sent, 0 on timeout, -1 on error.
int sendAll (SocketType s, const char* data, int n)
{
    int total = 0;
    while (total < n)
    {
        const int rc = ::send (s, data + total, n - total, 0);
        if (rc > 0) { total += rc; continue; }
        if (rc < 0 && isWouldBlock (socketErrorCode()))
        {
            if (waitSocket (s, true, kRecvTimeoutMs) <= 0)
                return total > 0 ? total : 0;
            continue;
        }
        return -1;
    }
    return total;
}

// Returns bytes received, 0 on timeout, -1 on error/close.
int recvSome (SocketType s, char* buf, int capacity)
{
    const int rc = ::recv (s, buf, capacity, 0);
    if (rc > 0)
        return rc;
    if (rc == 0)
        return -1;
    if (isWouldBlock (socketErrorCode()))
        return 0;
    return -1;
}

juce::String toJuce (const std::string& s)
{
    return juce::String::fromUTF8 (s.c_str(), static_cast<int> (s.size()));
}

std::string guidKey (const std::uint8_t guid[16])
{
    return guidToHex (guid);
}

} // namespace

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------

class NinjamClient::NetThread final : public juce::Thread
{
public:
    explicit NetThread (NinjamClient* o) : juce::Thread ("NinjamNet"), owner (o) {}
    void run() override
    {
        try { owner->netThreadEntry(); }
        catch (const std::exception& e)
        { logNinjamEvent (juce::String ("net thread exception: ") + e.what()); }
        catch (...)
        { logNinjamEvent ("net thread exception (unknown)"); }
    }
    NinjamClient* owner;
};

class NinjamClient::EncodeThread final : public juce::Thread
{
public:
    explicit EncodeThread (NinjamClient* o) : juce::Thread ("NinjamEncode"), owner (o) {}
    void run() override
    {
        try { owner->encodeThreadEntry(); }
        catch (const std::exception& e)
        { logNinjamEvent (juce::String ("encode thread exception: ") + e.what()); }
        catch (...)
        { logNinjamEvent ("encode thread exception (unknown)"); }
    }
    NinjamClient* owner;
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

NinjamClient::NinjamClient()
{
    ensureNetwork();
    // Surface silent std::terminate deaths (exception escaping a thread,
    // noexcept violation) in the session log.
    static std::once_flag termFlag;
    std::call_once (termFlag, [] {
        std::set_terminate ([] {
            logNinjamEvent ("std::terminate invoked");
            std::abort();
        });
    });
    clock = std::make_unique<chalkwalk::ninjam::IntervalClock>();
    clock->prepare (48000.0);

    // Everything the audio thread touches is allocated here, once.
    captureRing = std::make_unique<SpscSlots<CaptureChunk, 128>>();
    playoutCommands = std::make_unique<SpscSlots<PlayoutCommand, 1024>>();
    retiredBuffers = std::make_unique<SpscSlots<StreamBuffer*, 1024>>();
    blockEvents.reserve (512);
    blockSegments.reserve (64);
}

NinjamClient::~NinjamClient()
{
    leaveRoom();
}

void NinjamClient::joinRoom (JoinSettings s)
{
    leaveRoom();

    settings = std::move (s);
    settings.serverHost = settings.serverHost.trim();
    settings.username = settings.username.trim();
    settings.channelName = settings.channelName.trim();
    if (settings.serverHost.isEmpty())
        settings.serverHost = "ninbot.com";
    if (settings.serverPort <= 0 || settings.serverPort > 65535)
        settings.serverPort = 2049;
    if (settings.sampleRate <= 0)
        settings.sampleRate = 48000;
    if (settings.channels <= 0 || settings.channels > 2)
        settings.channels = 2;
    if (settings.bitrateKbps <= 0)
        settings.bitrateKbps = 128;
    if (settings.channelName.isEmpty())
        settings.channelName = "JamJar";

    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail = "Connecting to " + settings.serverHost
                       + ":" + juce::String (settings.serverPort) + "...";
    }

    quit.store (false);
    active.store (true);
    loginGranted.store (false);
    capturing = false;
    openCaptureChunk = nullptr;
    blockBoundaryCount = 0;
    blockBeatCount = 0;
    clickRemaining = 0;
    pendingTempoBpm.store (-1);
    pendingTempoBpi.store (-1);
    pendingPrepareRate.store (settings.sampleRate);
    clockResetRequested.store (false);
    initialTempoApplied.store (false);

    netThread = std::make_unique<NetThread> (this);
    encodeThread = std::make_unique<EncodeThread> (this);
    netThread->startThread();
    encodeThread->startThread();
}

void NinjamClient::leaveRoom()
{
    quit.store (true);
    active.store (false);
    loginGranted.store (false);
    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail = "Left the NINJAM session.";
    }
    // The audio callback checks `active` after announcing itself, so once
    // the count drains to zero no callback is touching the rings or slots.
    while (audioCallbacksInFlight.load() > 0)
        std::this_thread::yield();

    if (tcpSocket >= 0)
    {
        const SocketType s = static_cast<SocketType> (tcpSocket);
        tcpSocket = -1;
#if JUCE_WINDOWS
        ::shutdown (s, SD_BOTH);
#else
        ::shutdown (s, SHUT_RDWR);
#endif
        closeSocketFd (s);
    }

    if (netThread)
    {
        netThread->signalThreadShouldExit();
        netThread->waitForThreadToExit (2000);
        netThread.reset();
    }
    if (encodeThread)
    {
        encodeThread->stopThread (2000);
        encodeThread.reset();
    }

    {
        std::lock_guard<std::mutex> lock (outMutex);
        outFrames.clear();
    }
    // Neither the audio thread nor the worker threads run now: reset the
    // lock-free handoffs and release every interval buffer.
    captureRing->reset();
    playoutCommands->reset();
    retiredBuffers->reset();
    openCaptureChunk = nullptr;
    capturing = false;
    for (auto& slot : playoutSlots)
    {
        slot.current = slot.next[0] = slot.next[1] = nullptr;
        slot.pos = 0;
        slot.live = false;
        slot.meterPeak.store (0.0f);
        slot.meterMs.store (0);
        slot.gain.store (1.0f);
        slot.pan.store (0.0f);
    }
    streamSlots.clear();
    slotInUse.fill (false);
    {
        std::lock_guard<std::mutex> lock (slotsMutex);
        for (auto& name : slotUserNames)
            name.clear();
    }

    rxIntervals.clear();
    users.clear();
    pendingTempoBpm.store (-1);
    pendingTempoBpi.store (-1);
    pendingPrepareRate.store (0);
    intervalSamplesAtomic.store (0);
    clockBpm.store (0);
    rxIntervals.clear();

    {
        std::lock_guard<std::mutex> lock (peersMutex);
        peersSnapshot.clear();
    }
    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail.clear();
    }
    completedIntervals.store (0);
    liveBuffers.clear();
    {
        std::lock_guard<std::mutex> lock (peersMutex);
        peersSnapshot.clear();
    }
    {
        std::lock_guard<std::mutex> lock (userGainsMutex);
        userGains.clear();
    }
    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail.clear();
    }
}

juce::String NinjamClient::getStatusDetail() const
{
    std::lock_guard<std::mutex> lock (statusMutex);
    return statusDetail;
}

void NinjamClient::disconnect (const juce::String& reason)
{
    logNinjamEvent ("disconnect: " + reason);
    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail = reason;
    }
    active.store (false);
    loginGranted.store (false);
    if (onConnectionStateChanged)
        onConnectionStateChanged();
}

// ---------------------------------------------------------------------------
// Network thread: connect, login, frame loop
// ---------------------------------------------------------------------------

void NinjamClient::netThreadEntry()
{
    ensureNetwork();

    // Resolve + connect.
    addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const juce::String portStr = juce::String (settings.serverPort);
    const std::string host = settings.serverHost.toStdString();
    const std::string port = portStr.toStdString();

    if (::getaddrinfo (host.c_str(), port.c_str(), &hints, &res) != 0 || res == nullptr)
    {
        disconnect ("Could not resolve " + settings.serverHost);
        return;
    }

    SocketType sock = INVALID_SOCKET;
#if JUCE_WINDOWS
    sock = INVALID_SOCKET;
#else
    sock = -1;
#endif
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next)
    {
        sock = openTcpSocket();
        if (sock == INVALID_SOCKET || sock < 0)
            continue;
        if (connectWithTimeout (sock, ai->ai_addr,
                                static_cast<int> (ai->ai_addrlen),
                                kConnectTimeoutMs))
            break;
        closeSocketFd (sock);
#if JUCE_WINDOWS
        sock = INVALID_SOCKET;
#else
        sock = -1;
#endif
    }
    ::freeaddrinfo (res);

    if (sock == INVALID_SOCKET || sock < 0)
    {
        disconnect ("Could not connect to " + settings.serverHost
                    + ":" + portStr);
        return;
    }

    tcpSocket = static_cast<std::intptr_t> (sock);
    setNonBlocking (sock);
    logNinjamEvent ("tcp connected to " + settings.serverHost
                    + ":" + portStr + " as "
                    + (settings.username.isEmpty() ? juce::String ("anonymous")
                                                  : settings.username));

    {
        std::lock_guard<std::mutex> lock (statusMutex);
        statusDetail = "Connected; logging in...";
    }

    recvBuf.clear();
    recvBuf.reserve (1 << 16);
    lastKeepaliveMs = juce::Time::getCurrentTime().toMilliseconds();

    // ---- frame loop -------------------------------------------------
    char tmp[16384];
    while (! quit.load())
    {
        // flush outbound queue
        {
            std::deque<std::vector<std::uint8_t>> frames;
            {
                std::lock_guard<std::mutex> lock (outMutex);
                frames.swap (outFrames);
            }
            for (auto& f : frames)
            {
                if (quit.load())
                    return;
                const int rc = sendAll (sock, reinterpret_cast<const char*> (f.data()),
                                        static_cast<int> (f.size()));
                if (rc < 0)
                {
                    logNinjamEvent ("send failed: " + socketErrorText (socketErrorCode()));
                    disconnect ("Connection lost");
                    return;
                }
                if (rc == 0)
                    logNinjamEvent ("send timed out (frame dropped)");
            }
        }

        // keepalive
        const auto nowMs = juce::Time::getCurrentTime().toMilliseconds();
        if (nowMs - lastKeepaliveMs > kKeepaliveIntervalMs)
        {
            sendKeepaliveFrame();
            lastKeepaliveMs = nowMs;
        }

        // Free interval buffers the audio thread has finished with (it
        // never deallocates them itself).
        collectRetiredBuffers();

        if (waitSocket (sock, false, kRecvTimeoutMs) <= 0)
            continue;

        const int n = recvSome (sock, tmp, sizeof (tmp));
        if (n < 0)
        {
            disconnect ("Disconnected by server");
            return;
        }
        if (n == 0)
            continue;

        recvBuf.insert (recvBuf.end(), tmp, tmp + n);

        // parse complete frames
        for (;;)
        {
            if (recvBuf.size() < kHeaderSize)
                break;
            FrameHeader hdr {};
            if (! readFrameHeader (recvBuf.data(), hdr))
            {
                disconnect ("Protocol error (bad frame header)");
                return;
            }
            if (hdr.length > kMaxFramePayload)
            {
                disconnect ("Protocol error (oversized frame)");
                return;
            }
            if (recvBuf.size() < kHeaderSize + hdr.length)
                break;

            const std::uint8_t* payload = recvBuf.data() + kHeaderSize;
            logNinjamEvent ("rx frame type=0x" + juce::String::toHexString (hdr.type)
                            + " len=" + juce::String (hdr.length));
            handleServerMessage (hdr.type, payload, hdr.length);
            if (! active.load())
                return;

            recvBuf.erase (recvBuf.begin(),
                           recvBuf.begin() + kHeaderSize + hdr.length);
        }
    }

    disconnect ("Disconnected");
}

void NinjamClient::handleServerMessage (std::uint8_t type,
                                        const std::uint8_t* payload,
                                        std::size_t len)
{
    ByteBuffer buf (payload, payload + len);

    switch (type)
    {
        case ServerAuthChallenge:
        {
            AuthChallenge ch {};
            if (! parseAuthChallenge (buf, ch))
                break;

            juce::String user = settings.username;
            juce::String pass = settings.password;
            if (user.isEmpty())
                user = "anonymous:" + juce::Uuid().toString().substring (0, 8);
            if (pass.isEmpty() && ! user.startsWithIgnoreCase ("anonymous:"))
                pass.clear();

            std::uint8_t hash[20];
            computeAuthHash (user.toStdString(), pass.toStdString(),
                             ch.challenge, hash);
            const auto auth = buildAuthUser (hash, user.toStdString(), 1,
                                             0x00020000);
            sendFrame (ClientAuthUser,
                       std::vector<std::uint8_t> (auth.begin(), auth.end()));
            break;
        }

        case ServerAuthReply:
        {
            AuthReply reply {};
            if (! parseAuthReply (buf, reply))
                break;
            if (! reply.granted)
            {
                logNinjamEvent ("auth rejected: "
                                + juce::String::fromUTF8 (reply.errorMessage.c_str()));
                disconnect (reply.errorMessage.empty()
                            ? juce::String ("Login rejected")
                            : toJuce (reply.errorMessage));
                return;
            }
            logNinjamEvent ("auth granted, maxChannels="
                            + juce::String (reply.maxChannels));
            loginGranted.store (true);
            {
                std::lock_guard<std::mutex> lock (statusMutex);
                statusDetail = "In session";
            }
            // Reference client: announce our channel once, right after
            // AUTH_REPLY -- not on every userinfo delta.
            sendChannelInfo();
            break;
        }

        case ServerConfigChange:
            handleServerConfig (payload, len);
            break;

        case ServerUserInfoChange:
            handleUserInfo (payload, len);
            break;

        case DownloadIntervalBegin:
            handleIntervalBegin (payload, len);
            break;

        case DownloadIntervalWrite:
            handleIntervalWrite (payload, len);
            break;

        case protocol::ChatMessage:
            handleChat (payload, len);
            break;

        default:
            break;   // unknown server frame: ignore
    }
}

void NinjamClient::handleServerConfig (const std::uint8_t* payload,
                                       std::size_t len)
{
    ByteBuffer buf (payload, payload + len);
    ServerConfig cfg {};
    if (! parseServerConfig (buf, cfg) || cfg.bpm <= 0 || cfg.bpi <= 0)
        return;

    pendingTempoBpm = cfg.bpm;
    pendingTempoBpi = cfg.bpi;
    logNinjamEvent ("server config bpm=" + juce::String (cfg.bpm)
                    + " bpi=" + juce::String (cfg.bpi));

    // The clock starts at its default 120/16; the first ServerConfig must
    // restart it so interval one already runs at the server's tempo rather
    // than correcting at the first boundary one interval too late.
    if (! initialTempoApplied.exchange (true))
        clockResetRequested.store (true);

    if (onTempoChanged)
        onTempoChanged (cfg.bpm, cfg.bpi);
}

void NinjamClient::handleUserInfo (const std::uint8_t* payload,
                                   std::size_t len)
{
    ByteBuffer buf (payload, payload + len);
    std::vector<UserInfoEntry> entries;
    const bool parsed = parseUserInfo (buf, entries);
    logNinjamEvent ("userinfo entries=" + juce::String ((int) entries.size())
                    + (parsed ? "" : " (PARSE FAILED)"));

    // A failed parse means at least one record was malformed; keep the
    // previous user list and wait for the next update.
    if (! parsed)
        return;

    // ServerUserInfoChange is a DELTA: the server sends the full list once
    // on join, then only changed channel records. Merge them.
    //
    // A record with active=0 and an empty name means that CHANNEL went away.
    // The server sends it both for a channel a user removed and for every
    // channel of a user who disconnected, so on its own it is not a
    // departure: a user going from two channels to one sends it too. A
    // connected user always has at least one active record (the server
    // adds an active, unnamed placeholder for a user with none), so a user
    // with no active channel left after the merge has gone.
    std::unordered_set<std::string> touched;
    for (const auto& e : entries)
    {
        if (e.channelIndex < 0 || e.channelIndex >= kMaxChannels)
            continue;
        auto& u = users[e.username];
        u.name = toJuce (e.username);
        touched.insert (e.username);
        if (static_cast<int> (u.channels.size()) <= e.channelIndex)
            u.channels.resize (static_cast<size_t> (e.channelIndex) + 1);
        auto& ch = u.channels[static_cast<size_t> (e.channelIndex)];
        ch.name = toJuce (e.channelName);
        ch.activeFlag = e.active;
        if (! e.active)
            dropStream (e.username + "#" + std::to_string (e.channelIndex));
    }

    for (const auto& name : touched)
    {
        const auto it = users.find (name);
        if (it == users.end())
            continue;
        const bool anyActive = std::any_of (it->second.channels.begin(),
                                            it->second.channels.end(),
                                            [] (const ChannelState& c) { return c.activeFlag; });
        if (! anyActive)
        {
            users.erase (it);
            dropUserPlayouts (name);
        }
    }

    // Subscribe to every channel of anyone we have not subscribed to yet.
    sendPendingUsermasks();
    publishPeersSnapshot();
}

void NinjamClient::publishPeersSnapshot()
{
    std::lock_guard<std::mutex> lock (peersMutex);
    peersSnapshot.clear();
    for (const auto& [name, u] : users)
    {
        PeerInfo pi;
        pi.userName = u.name;
        for (const auto& ch : u.channels)
            if (ch.activeFlag)
                ++pi.channelCount;
        peersSnapshot.push_back (pi);
    }
    std::sort (peersSnapshot.begin(), peersSnapshot.end(),
               [] (const PeerInfo& a, const PeerInfo& b) {
                   return a.userName.compareIgnoreCase (b.userName) < 0;
               });
}

void NinjamClient::handleIntervalBegin (const std::uint8_t* payload,
                                        std::size_t len)
{
    ByteBuffer buf (payload, payload + len);
    IntervalBegin begin {};
    if (! parseIntervalBegin (buf, begin))
        return;

    if (users.find (begin.username) == users.end())
        return;   // departed (or not yet announced): never resurrect

    const std::string streamKey = begin.username + "#"
                                + std::to_string (begin.channelIndex);

    const bool zeroGuid = std::all_of (std::begin (begin.guid), std::end (begin.guid),
                                       [] (std::uint8_t v) { return v == 0; });
    if (zeroGuid)
    {
        // Silence interval: the audio thread frees the slot a new interval
        // would have used, as the reference does.
        if (const auto it = streamSlots.find (streamKey); it != streamSlots.end())
            pushPlayoutCommand (PlayoutCommand::Kind::Silence, it->second);
        return;
    }
    if (! begin.isOggAudio())
        return;

    const int intervalLen = intervalSamplesAtomic.load();
    if (intervalLen <= 0)
        return;

    const int slot = acquireSlot (streamKey, toJuce (begin.username));
    if (slot < 0)
        return;   // out of stream slots (64 channels) or command ring full

    auto buffer = std::make_shared<StreamBuffer>();
    buffer->pcm.assign (static_cast<size_t> (intervalLen) * 2, 0.0f);
    buffer->capacityFrames = intervalLen;

    if (! pushPlayoutCommand (PlayoutCommand::Kind::Queue, slot, buffer.get()))
        return;
    liveBuffers[buffer.get()] = buffer;

    RxInterval rx;
    rx.userKey = begin.username;
    rx.streamKey = streamKey;
    rx.userName = toJuce (begin.username);
    rx.decoder = std::make_unique<chalkwalk::ninjam::VorbisDecoder>();
    rx.buffer = std::move (buffer);
    rxIntervals[guidKey (begin.guid)] = std::move (rx);
}

void NinjamClient::handleIntervalWrite (const std::uint8_t* payload,
                                        std::size_t len)
{
    ByteBuffer buf (payload, payload + len);
    IntervalWrite w {};
    if (! parseIntervalWrite (buf, w))
        return;

    auto it = rxIntervals.find (guidKey (w.guid));
    if (it == rxIntervals.end())
        return;

    auto& rx = it->second;
    if (w.audioSize > 0)
        rx.decoder->decode (w.audioData, w.audioSize);

    // Pull whatever the decoder produced so far and fold it to stereo, so
    // the audio thread can start playing a partially downloaded interval.
    const int avail = rx.decoder->available();
    const int srcCh = juce::jmax (1, rx.decoder->numChannels());
    if (avail > 0 && rx.decoder->sampleRate() > 0)
    {
        rx.sourceRate = rx.decoder->sampleRate();
        const int frames = avail / srcCh;
        const float* pcm = rx.decoder->pcm();
        const size_t base = rx.source.size();
        rx.source.resize (base + static_cast<size_t> (frames) * 2);
        for (int i = 0; i < frames; ++i)
        {
            float l = 0.0f, r = 0.0f;
            for (int c = 0; c < srcCh; ++c)
            {
                const float s = pcm[static_cast<size_t> (i) * srcCh + c];
                if (srcCh == 1)        { l += s; r += s; }
                else if ((c & 1) == 0) { l += s; }
                else                   { r += s; }
            }
            if (srcCh > 2)
            {
                l *= 2.0f / static_cast<float> ((srcCh + 1) / 2);
                r *= 2.0f / static_cast<float> (srcCh / 2);
            }
            rx.source[base + static_cast<size_t> (i) * 2]     = l;
            rx.source[base + static_cast<size_t> (i) * 2 + 1] = r;
        }
        rx.decoder->skip (frames * srcCh);
    }

    resampleInto (rx, w.isFinal);

    static std::atomic<int> decodeLogCount { 0 };
    if (w.isFinal && decodeLogCount.fetch_add (1) < 3)
        logNinjamEvent ("received interval from " + rx.userName
                        + " frames=" + juce::String (rx.buffer->writtenFrames.load())
                        + "/" + juce::String (rx.buffer->capacityFrames)
                        + " sr=" + juce::String (rx.sourceRate));

    if (w.isFinal)
        rxIntervals.erase (it);
}

void NinjamClient::resampleInto (RxInterval& rx, bool isFinal)
{
    auto& out = *rx.buffer;
    const int srcFrames = static_cast<int> (rx.source.size() / 2);
    if (srcFrames <= 0 || rx.sourceRate <= 0)
        return;

    // Output frame k sits at source position k * ratio (linear interp).
    // Until the final frame only emit output whose right-hand neighbour
    // has already been decoded; at the end, clamp to the last frame.
    const double ratio = static_cast<double> (rx.sourceRate) / settings.sampleRate;
    int k = out.writtenFrames.load (std::memory_order_relaxed);
    const int limit = out.capacityFrames;
    while (k < limit)
    {
        const double srcPos = static_cast<double> (k) * ratio;
        const int i0 = static_cast<int> (srcPos);
        if (i0 >= srcFrames)
            break;
        int i1 = i0 + 1;
        if (i1 >= srcFrames)
        {
            if (! isFinal)
                break;
            i1 = srcFrames - 1;
        }
        const float frac = static_cast<float> (srcPos - i0);
        const float* s0 = rx.source.data() + static_cast<size_t> (i0) * 2;
        const float* s1 = rx.source.data() + static_cast<size_t> (i1) * 2;
        out.pcm[static_cast<size_t> (k) * 2]     = s0[0] + (s1[0] - s0[0]) * frac;
        out.pcm[static_cast<size_t> (k) * 2 + 1] = s0[1] + (s1[1] - s0[1]) * frac;
        ++k;
    }
    // Publish after the samples are written; the audio thread reads up to
    // writtenFrames with acquire.
    out.writtenFrames.store (k, std::memory_order_release);
}

void NinjamClient::handleChat (const std::uint8_t* payload, std::size_t len)
{
    ByteBuffer buf (payload, payload + len);
    Chat chat {};
    if (! parseChat (buf, chat))
        return;

    if (! onChat)
        return;

    ChatMessage msg;
    const juce::String type = toJuce (chat.type);
    if (type == "MSG")
    {
        msg.sender = toJuce (chat.p1);
        msg.text = toJuce (chat.p2);
    }
    else if (type == "PRIVMSG")
    {
        msg.sender = toJuce (chat.p1);
        msg.text = toJuce (chat.p2);
        msg.isPrivate = true;
    }
    else if (type == "TOPIC" || type == "JOIN" || type == "PART")
    {
        msg.sender = toJuce (chat.p1);
        // JOIN / PART carry only the user name; give them readable text so
        // the chat panel shows arrivals and departures like other clients.
        const auto who = toJuce (chat.p1).upToFirstOccurrenceOf ("@", false, false);
        msg.text = type == "TOPIC" ? toJuce (chat.p2)
                 : type == "JOIN"  ? who + " joined"
                                   : who + " left";
        msg.isEvent = true;

        // The server broadcasts PART when a user disconnects; userinfo
        // deltas may not cover every departure path (e.g. lobby mode), so
        // drop the peer here too and refresh the snapshot + subscription.
        if (type == "PART" && users.erase (chat.p1) != 0)
        {
            dropUserPlayouts (chat.p1);
            publishPeersSnapshot();
        }
    }
    else
    {
        return;
    }
    onChat (msg);
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

void NinjamClient::sendFrame (std::uint8_t type,
                              const std::vector<std::uint8_t>& payload)
{
    std::vector<std::uint8_t> frame (kHeaderSize + payload.size());
    writeFrameHeader (frame.data(), type,
                      static_cast<std::uint32_t> (payload.size()));
    if (! payload.empty())
        std::memcpy (frame.data() + kHeaderSize, payload.data(), payload.size());

    {
        std::lock_guard<std::mutex> lock (outMutex);
        outFrames.push_back (std::move (frame));
    }
}

void NinjamClient::sendKeepaliveFrame()
{
    sendFrame (KeepAlive, {});
}

void NinjamClient::sendKeepalive()
{
    sendKeepaliveFrame();
}

void NinjamClient::sendChat (const juce::String& text)
{
    const auto p = buildChat ("MSG", "", text.toStdString());
    sendFrame (protocol::ChatMessage,
               std::vector<std::uint8_t> (p.begin(), p.end()));
}

void NinjamClient::sendChannelInfo()
{
    // One stereo channel, sent once after login like the reference client
    // (NotifyServerOfChannelChange on AUTH_REPLY). All our uploads use
    // channel index 0, so advertising a second channel would only show an
    // empty phantom channel to everyone else.
    const std::vector<std::string> names { settings.channelName.toStdString() };
    const auto ci = buildChannelInfo (names);
    sendFrame (ClientSetChannelInfo,
               std::vector<std::uint8_t> (ci.begin(), ci.end()));
}

void NinjamClient::sendPendingUsermasks()
{
    std::vector<std::pair<std::string, std::uint32_t>> masks;
    for (auto& [name, u] : users)
        if (! u.maskSent)
        {
            masks.emplace_back (name, 0xFFFFFFFFu);
            u.maskSent = true;
        }
    if (masks.empty())
        return;
    const auto m = buildUsermask (masks);
    sendFrame (ClientSetUsermask,
               std::vector<std::uint8_t> (m.begin(), m.end()));
}

// ---------------------------------------------------------------------------
// Upload path: streamed capture -> encoder
// ---------------------------------------------------------------------------

namespace
{
constexpr std::size_t kFirstWriteBytes = 8192;   // reference MIN_ENC_BLOCKSIZE*4
constexpr std::size_t kNextWriteBytes  = 2048;   // reference MIN_ENC_BLOCKSIZE
constexpr std::size_t kMaxWriteBytes   = 9216;   // reference MAX_ENC_BLOCKSIZE
}

void NinjamClient::commitOpenCaptureChunk() noexcept
{
    if (openCaptureChunk == nullptr)
        return;
    if (openCaptureChunk->frames > 0)
        captureRing->commitWrite();
    openCaptureChunk = nullptr;   // an empty open chunk is simply reused
}

void NinjamClient::pushCaptureMarker (CaptureChunk::Kind kind) noexcept
{
    commitOpenCaptureChunk();
    if (auto* slot = captureRing->beginWrite())
    {
        slot->kind = kind;
        slot->frames = 0;
        captureRing->commitWrite();
    }
}

void NinjamClient::audioInputAvailable (const float* left,
                                        const float* right,
                                        int numSamples) noexcept
{
    blockBoundaryCount = 0;
    blockBeatCount = 0;

    audioCallbacksInFlight.fetch_add (1);
    struct InFlightGuard
    {
        std::atomic<int>& n;
        ~InFlightGuard() { n.fetch_sub (1); }
    } guard { audioCallbacksInFlight };

    if (! active.load() || ! clock || numSamples <= 0)
        return;

    // (Re)prepare the clock at the device rate when a join requested it.
    const int prepRate = pendingPrepareRate.exchange (0);
    if (prepRate > 0)
        clock->prepare (static_cast<double> (prepRate));

    // Apply a pending tempo change (takes effect at the next boundary).
    const int pb = pendingTempoBpm.exchange (-1);
    const int pi = pendingTempoBpi.exchange (-1);
    if (pb > 0 && pi > 0)
        clock->setTempo (pb, pi);

    // First server config: rewind to an interval start so interval one
    // already runs at the server tempo. Anything half-captured on the old
    // default grid is abandoned rather than sent at the wrong length.
    if (clockResetRequested.exchange (false))
    {
        clock->reset();
        if (capturing)
        {
            if (openCaptureChunk != nullptr)
                openCaptureChunk->frames = 0;
            pushCaptureMarker (CaptureChunk::Kind::Abort);
            capturing = false;
        }
    }

    if (! clock->isValid())
        return;

    blockEvents.clear();   // capacity reserved at construction
    clock->advance (numSamples, blockEvents);
    intervalSamplesAtomic.store (clock->samplesPerInterval());

    for (const auto& e : blockEvents)
    {
        if (e.type == chalkwalk::ninjam::IntervalClock::Event::Type::IntervalStart)
        {
            if (blockBoundaryCount < kMaxBlockEvents)
                blockBoundaryOffsets[blockBoundaryCount++] = e.sampleOffset;
        }
        else if (blockBeatCount < kMaxBlockEvents)
        {
            blockBeatOffsets[blockBeatCount] = e.sampleOffset;
            blockBeatIndices[blockBeatCount] = e.beatIndex;
            ++blockBeatCount;
        }
    }

    chalkwalk::ninjam::IntervalClock::splitAtIntervalStarts (blockEvents, numSamples, blockSegments);

    const int channels = settings.channels;
    for (const auto& seg : blockSegments)
    {
        if (seg.count < 0 || seg.start + seg.count > numSamples)
            continue;

        if (capturing)
        {
            for (int i = 0; i < seg.count; ++i)
            {
                if (openCaptureChunk == nullptr)
                {
                    openCaptureChunk = captureRing->beginWrite();
                    if (openCaptureChunk == nullptr)
                        break;   // encoder far behind: drop rather than block
                    openCaptureChunk->kind = CaptureChunk::Kind::Audio;
                    openCaptureChunk->frames = 0;
                }
                const int src = seg.start + i;
                float* dst = openCaptureChunk->pcm
                           + static_cast<size_t> (openCaptureChunk->frames) * channels;
                for (int c = 0; c < channels; ++c)
                {
                    const float* ch = c == 0 ? left : right;
                    dst[c] = ch ? ch[src] : 0.0f;
                }
                if (++openCaptureChunk->frames >= kCaptureChunkFrames)
                    commitOpenCaptureChunk();
            }
        }

        // closesInterval: a new interval starts at seg.start + seg.count.
        // Like the reference on_new_interval, close the interval being sent
        // and only start broadcasting the next once we are logged in -- the
        // partial interval in progress at login is never sent.
        if (seg.closesInterval)
        {
            if (capturing)
                pushCaptureMarker (CaptureChunk::Kind::End);
            completedIntervals.fetch_add (1);
            capturing = loginGranted.load();
            if (capturing)
                pushCaptureMarker (CaptureChunk::Kind::Start);
        }
    }

    // Publish clock snapshot for the UI (atomics only).
    clockBpm.store (clock->getBpm());
    clockBpi.store (clock->getBpi());
    clockBeat.store (clock->currentBeat());
    const double phase = clock->phaseBeats();
    std::uint64_t bits = 0;
    std::memcpy (&bits, &phase, sizeof (bits));
    clockPhaseBits.store (bits);
    const double prog = clock->getBpi() > 0
        ? juce::jlimit (0.0, 1.0, phase / clock->getBpi())
        : 0.0;
    std::uint64_t pbits = 0;
    std::memcpy (&pbits, &prog, sizeof (pbits));
    clockProgressBits.store (pbits);
}

void NinjamClient::encodeThreadEntry()
{
    std::unique_ptr<chalkwalk::ninjam::VorbisEncoder> enc;
    std::uint8_t guid[16] {};
    bool headerSent = false;
    std::vector<std::uint8_t> pending;
    juce::Random rng;

    auto drain = [&] {
        while (enc && enc->available() > 0)
        {
            const int n = enc->available();
            const auto* d = static_cast<const std::uint8_t*> (enc->data());
            pending.insert (pending.end(), d, d + n);
            enc->advance (n);
        }
    };

    auto sendBegin = [&] {
        const auto begin = buildIntervalBegin (guid, 0, "OGGv", 0, {});
        sendFrame (UploadIntervalBegin,
                   std::vector<std::uint8_t> (begin.begin(), begin.end()));
        headerSent = true;
    };

    // Reference thresholds: hold the BEGIN until ~8 KB of Ogg exist, then
    // send WRITE frames every ~2 KB, each at most ~9 KB; the last of an
    // interval carries the final flag.
    auto sendWrites = [&] (bool final) {
        if (! headerSent)
        {
            if (! final && pending.size() < kFirstWriteBytes)
                return;
            sendBegin();
        }
        const std::size_t threshold = final ? 1 : kNextWriteBytes;
        while (pending.size() >= threshold)
        {
            const std::size_t n = juce::jmin (kMaxWriteBytes, pending.size());
            const bool last = final && n == pending.size();
            const auto wr = buildIntervalWrite (guid, last, pending.data(), static_cast<int> (n));
            sendFrame (UploadIntervalWrite,
                       std::vector<std::uint8_t> (wr.begin(), wr.end()));
            pending.erase (pending.begin(), pending.begin() + static_cast<std::ptrdiff_t> (n));
            if (last)
                return;
        }
        if (final)
        {
            // Nothing left over: still terminate the transfer.
            const auto wr = buildIntervalWrite (guid, true, pending.data(), 0);
            sendFrame (UploadIntervalWrite,
                       std::vector<std::uint8_t> (wr.begin(), wr.end()));
        }
    };

    for (;;)
    {
        if (quit.load())
            return;

        // The audio thread cannot signal us without risking a lock, so poll.
        // A 2 ms wait is nothing against an interval measured in seconds.
        auto* chunk = captureRing->peek();
        if (chunk == nullptr)
        {
            juce::Thread::sleep (2);
            continue;
        }

        if (! active.load())
        {
            enc.reset();
            captureRing->pop();
            continue;
        }

        try
        {
            switch (chunk->kind)
            {
                case CaptureChunk::Kind::Start:
                {
                    for (auto& g : guid)
                        g = static_cast<std::uint8_t> (rng.nextInt (256));
                    guid[0] |= 1;   // never all-zero: that means silence on the wire
                    pending.clear();
                    headerSent = false;
                    enc = std::make_unique<chalkwalk::ninjam::VorbisEncoder> (
                        settings.sampleRate, settings.channels, settings.bitrateKbps,
                        ++uploadSerial & 0x7FFFFFFF);
                    drain();   // vorbis headers
                    break;
                }
                case CaptureChunk::Kind::Audio:
                {
                    if (! enc)
                        break;
                    if (chunk->frames > 0)
                        enc->encode (chunk->pcm, chunk->frames);
                    drain();
                    sendWrites (false);
                    break;
                }
                case CaptureChunk::Kind::End:
                {
                    if (! enc)
                        break;
                    enc->encode (nullptr, 0);   // flush
                    drain();
                    sendWrites (true);
                    static std::atomic<int> encodeLogCount { 0 };
                    if (encodeLogCount.fetch_add (1) < 3)
                        logNinjamEvent ("uploaded interval (streamed)");
                    enc.reset();
                    break;
                }
                case CaptureChunk::Kind::Abort:
                {
                    if (enc && headerSent)
                    {
                        pending.clear();
                        sendWrites (true);
                    }
                    enc.reset();
                    break;
                }
            }
        }
        catch (...)
        {
            enc.reset();
        }
        captureRing->pop();
    }
}

// ---------------------------------------------------------------------------
// Playout slots: network-thread side
// ---------------------------------------------------------------------------

bool NinjamClient::pushPlayoutCommand (PlayoutCommand::Kind kind, int slot,
                                       StreamBuffer* buffer)
{
    auto* cmd = playoutCommands->beginWrite();
    if (cmd == nullptr)
        return false;
    cmd->kind = kind;
    cmd->slot = slot;
    cmd->buffer = buffer;
    playoutCommands->commitWrite();
    return true;
}

int NinjamClient::acquireSlot (const std::string& streamKey, const juce::String& userName)
{
    if (const auto it = streamSlots.find (streamKey); it != streamSlots.end())
        return it->second;

    int slot = -1;
    for (int i = 0; i < kMaxStreams; ++i)
        if (! slotInUse[static_cast<size_t> (i)])
        {
            slot = i;
            break;
        }
    if (slot < 0)
        return -1;

    float gain = 1.0f, pan = 0.0f;
    {
        std::lock_guard<std::mutex> lock (userGainsMutex);
        const auto it = userGains.find (userName.toStdString());
        if (it != userGains.end())
            gain = it->second;
        const auto pit = userPans.find (userName.toStdString());
        if (pit != userPans.end())
            pan = pit->second;
    }
    playoutSlots[static_cast<size_t> (slot)].gain.store (gain);
    playoutSlots[static_cast<size_t> (slot)].pan.store (pan);

    if (! pushPlayoutCommand (PlayoutCommand::Kind::Activate, slot))
        return -1;

    slotInUse[static_cast<size_t> (slot)] = true;
    streamSlots[streamKey] = slot;
    {
        std::lock_guard<std::mutex> lock (slotsMutex);
        slotUserNames[static_cast<size_t> (slot)] = userName;
    }
    return slot;
}

void NinjamClient::dropStream (const std::string& streamKey)
{
    const auto it = streamSlots.find (streamKey);
    if (it == streamSlots.end())
        return;
    const int slot = it->second;
    // If the command ring is momentarily full keep the mapping; the next
    // drop attempt (or leaveRoom) will release it.
    if (! pushPlayoutCommand (PlayoutCommand::Kind::Drop, slot))
        return;
    slotInUse[static_cast<size_t> (slot)] = false;
    streamSlots.erase (it);
    std::lock_guard<std::mutex> lock (slotsMutex);
    slotUserNames[static_cast<size_t> (slot)].clear();
}

void NinjamClient::dropUserPlayouts (const std::string& userKey)
{
    const std::string prefix = userKey + "#";
    std::vector<std::string> keys;
    for (const auto& [key, slot] : streamSlots)
        if (key.compare (0, prefix.size(), prefix) == 0)
            keys.push_back (key);
    for (const auto& key : keys)
        dropStream (key);

    for (auto it = rxIntervals.begin(); it != rxIntervals.end();)
    {
        if (it->second.userKey == userKey)
            it = rxIntervals.erase (it);
        else
            ++it;
    }
}

void NinjamClient::collectRetiredBuffers()
{
    while (auto* entry = retiredBuffers->peek())
    {
        liveBuffers.erase (*entry);   // the decoder may still hold its own ref
        retiredBuffers->pop();
    }
}

void NinjamClient::setUserMix (const std::unordered_map<std::string, float>& gains,
                               const std::unordered_map<std::string, float>& pans)
{
    {
        std::lock_guard<std::mutex> lock (userGainsMutex);
        userGains = gains;
        userPans = pans;
    }
    std::lock_guard<std::mutex> lock (slotsMutex);
    for (size_t i = 0; i < playoutSlots.size(); ++i)
    {
        if (slotUserNames[i].isEmpty())
            continue;
        const auto name = slotUserNames[i].toStdString();
        const auto it = gains.find (name);
        playoutSlots[i].gain.store (it != gains.end() ? it->second : 1.0f);
        const auto pit = pans.find (name);
        playoutSlots[i].pan.store (pit != pans.end() ? pit->second : 0.0f);
    }
}

void NinjamClient::setMetronome (bool enabled, float gain) noexcept
{
    metronomeOn.store (enabled);
    metronomeLevel.store (juce::jlimit (0.0f, 1.0f, gain));
}

// ---------------------------------------------------------------------------
// Audio thread: output mix
// ---------------------------------------------------------------------------

void NinjamClient::retireBuffer (StreamBuffer* buffer) noexcept
{
    if (buffer == nullptr)
        return;
    // The network thread owns the memory; this only tells it we are done.
    // If the ring were ever full the buffer stays owned until leaveRoom.
    if (auto* entry = retiredBuffers->beginWrite())
    {
        *entry = buffer;
        retiredBuffers->commitWrite();
    }
}

void NinjamClient::applyPlayoutCommands() noexcept
{
    while (auto* cmd = playoutCommands->peek())
    {
        if (cmd->slot >= 0 && cmd->slot < kMaxStreams)
        {
            auto& s = playoutSlots[static_cast<size_t> (cmd->slot)];
            switch (cmd->kind)
            {
                case PlayoutCommand::Kind::Activate:
                    retireBuffer (s.current);
                    retireBuffer (s.next[0]);
                    retireBuffer (s.next[1]);
                    s.current = s.next[0] = s.next[1] = nullptr;
                    s.pos = 0;
                    s.meterPeak.store (0.0f);
                    s.meterMs.store (0);
                    s.live = true;
                    break;
                case PlayoutCommand::Kind::Queue:
                    // Reference queue shape: slot 0 if empty, else slot 1
                    // (replacing whatever was pending there).
                    if (s.next[0] == nullptr)
                        s.next[0] = cmd->buffer;
                    else
                    {
                        retireBuffer (s.next[1]);
                        s.next[1] = cmd->buffer;
                    }
                    break;
                case PlayoutCommand::Kind::Silence:
                {
                    // Reference: free the slot a new interval would have
                    // used (next_ds[!!next_ds[0]]).
                    auto& slot = s.next[s.next[0] != nullptr ? 1 : 0];
                    retireBuffer (slot);
                    slot = nullptr;
                    break;
                }
                case PlayoutCommand::Kind::Drop:
                    retireBuffer (s.current);
                    retireBuffer (s.next[0]);
                    retireBuffer (s.next[1]);
                    s.current = s.next[0] = s.next[1] = nullptr;
                    s.live = false;
                    s.meterPeak.store (0.0f);
                    s.meterMs.store (0);
                    break;
            }
        }
        playoutCommands->pop();
    }
}

void NinjamClient::audioOutputRequested (float* left,
                                         float* right,
                                         int numSamples) noexcept
{
    audioCallbacksInFlight.fetch_add (1);
    struct InFlightGuard
    {
        std::atomic<int>& n;
        ~InFlightGuard() { n.fetch_sub (1); }
    } guard { audioCallbacksInFlight };

    if (! active.load() || numSamples <= 0)
    {
        blockBoundaryCount = 0;
        blockBeatCount = 0;
        return;
    }

    applyPlayoutCommands();

    const auto nowMs = juce::Time::getMillisecondCounter();

    auto mixRange = [&] (int from, int to)
    {
        if (to <= from)
            return;
        const int n = to - from;
        for (auto& s : playoutSlots)
        {
            if (! s.live)
                continue;
            const auto* buf = s.current;
            if (buf == nullptr)
            {
                s.pos += n;
                continue;
            }
            // Only samples already decoded are audible; a gap (late data)
            // plays as silence and the stream stays on our grid, like the
            // reference client's dump_samples re-alignment.
            const int written = buf->writtenFrames.load (std::memory_order_acquire);
            const float g = s.gain.load (std::memory_order_relaxed);
            float panL = 1.0f, panR = 1.0f;
            ninjam::panToBalanceGains (s.pan.load (std::memory_order_relaxed), panL, panR);
            const float gl = g * panL;
            const float gr = g * panR;
            float blockPeak = 0.0f;
            for (int i = 0; i < n; ++i)
            {
                const int src = s.pos + i;
                if (src >= written)
                    break;
                const float l = buf->pcm[static_cast<size_t> (src) * 2] * gl;
                const float r = buf->pcm[static_cast<size_t> (src) * 2 + 1] * gr;
                if (left != nullptr)  left[from + i] += l;
                if (right != nullptr) right[from + i] += r;
                blockPeak = juce::jmax (blockPeak, std::abs (l), std::abs (r));
            }
            s.pos += n;

            if (blockPeak > 0.0f)
            {
                const auto lastMs = s.meterMs.load (std::memory_order_relaxed);
                const double dt = static_cast<double> (nowMs - lastMs) / 1000.0;
                const float decayed = s.meterPeak.load (std::memory_order_relaxed)
                                    * static_cast<float> (std::exp (-dt / 0.3));
                if (blockPeak >= decayed)
                {
                    s.meterPeak.store (juce::jmin (1.0f, blockPeak), std::memory_order_relaxed);
                    s.meterMs.store (nowMs, std::memory_order_relaxed);
                }
            }
        }
    };

    // Local interval boundary: every stream switches to the interval queued
    // during the one just finished (reference: ds = next_ds[0]).
    auto swapAll = [&]
    {
        for (auto& s : playoutSlots)
        {
            if (! s.live)
                continue;
            retireBuffer (s.current);
            s.current = s.next[0];
            s.next[0] = s.next[1];
            s.next[1] = nullptr;
            s.pos = 0;
        }
    };

    int cursor = 0;
    for (int b = 0; b < blockBoundaryCount; ++b)
    {
        const int at = juce::jlimit (cursor, numSamples, blockBoundaryOffsets[b]);
        mixRange (cursor, at);
        swapAll();
        cursor = at;
    }
    mixRange (cursor, numSamples);
    blockBoundaryCount = 0;

    // Metronome on the capture clock; beat 0 is the higher click.
    const int sr = juce::jmax (8000, settings.sampleRate);
    const bool clickOn = metronomeOn.load();
    const float level = metronomeLevel.load();
    int nextBeat = 0;
    for (int i = 0; i < numSamples; ++i)
    {
        while (nextBeat < blockBeatCount && blockBeatOffsets[nextBeat] <= i)
        {
            const bool downbeat = blockBeatIndices[nextBeat] == 0;
            clickIncrement = juce::MathConstants<double>::twoPi
                           * (downbeat ? 1500.0 : 1000.0) / sr;
            clickLength = sr / 40;   // 25 ms
            clickRemaining = clickLength;
            clickPhase = 0.0;
            ++nextBeat;
        }
        if (clickRemaining <= 0)
            continue;
        const float env = static_cast<float> (clickRemaining) / static_cast<float> (clickLength);
        const float v = clickOn ? static_cast<float> (std::sin (clickPhase)) * env * env * level : 0.0f;
        clickPhase += clickIncrement;
        --clickRemaining;
        if (left != nullptr)  left[i] += v;
        if (right != nullptr) right[i] += v;
    }
    blockBeatCount = 0;
}

std::vector<NinjamClient::PeerInfo> NinjamClient::getPeers() const
{
    std::vector<PeerInfo> out;
    {
        std::lock_guard<std::mutex> lock (peersMutex);
        out = peersSnapshot;
    }

    // Live meters from what is actually being played (post-gain), decayed
    // so the UI reads a falling peak between loud passages.
    std::unordered_map<std::string, std::pair<float, juce::uint32>> levels;
    {
        std::lock_guard<std::mutex> lock (slotsMutex);
        const auto now = juce::Time::getMillisecondCounter();
        for (size_t i = 0; i < playoutSlots.size(); ++i)
        {
            if (slotUserNames[i].isEmpty())
                continue;
            const auto ms = playoutSlots[i].meterMs.load();
            if (ms == 0)
                continue;
            const double dt = static_cast<double> (now - ms) / 1000.0;
            const float level = playoutSlots[i].meterPeak.load()
                              * static_cast<float> (std::exp (-dt / 0.3));
            auto& entry = levels[slotUserNames[i].toStdString()];
            if (level >= entry.first)
                entry = { level, ms };
        }
    }
    for (auto& pi : out)
    {
        const auto it = levels.find (pi.userName.toStdString());
        if (it == levels.end())
            continue;
        pi.level = it->second.first;
        pi.peak = it->second.first;
        pi.lastHeardMs = static_cast<juce::int64> (it->second.second);
    }
    return out;
}

NinjamClient::ClockInfo NinjamClient::getClockInfo() const
{
    ClockInfo ci;
    ci.valid = clockBpm.load() > 0;
    ci.bpm = clockBpm.load();
    ci.bpi = clockBpi.load();
    ci.beatIndex = clockBeat.load();
    std::uint64_t bits = clockPhaseBits.load();
    double phase = 0.0;
    std::memcpy (&phase, &bits, sizeof (phase));
    ci.phaseBeats = phase;
    bits = clockProgressBits.load();
    double prog = 0.0;
    std::memcpy (&prog, &bits, sizeof (prog));
    ci.intervalProgress = prog;
    ci.intervalIndex = completedIntervals.load();
    return ci;
}
