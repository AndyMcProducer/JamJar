#include "JamulusClient.h"

#include <opus_custom.h>
#include <limits>
#include <opus_defines.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#if JUCE_WINDOWS
 #include <winsock2.h>
 #include <ws2tcpip.h>
 #include <windows.h>
#else
 #include <sys/socket.h>
 #include <sys/types.h>
 #include <sys/time.h>
 #include <netinet/in.h>
 #include <arpa/inet.h>
 #include <netdb.h>
 #include <unistd.h>
 #include <errno.h>
#endif

namespace
{

// ---------------------------------------------------------------------------
// Protocol constants (docs/JAMULUS_PROTOCOL.md)
// ---------------------------------------------------------------------------

constexpr int kDefaultPort = 22124;
constexpr int kJamulusSampleRate = 48000;
constexpr int kFrameSizeSamples = 128;        // CT_OPUS uses 64*2-sample frames
constexpr int kMaxSplitPartPayload = 550;     // MESS_SPLIT_PART_SIZE_BYTES
constexpr juce::int64 kRetransmitMs = 400;
constexpr juce::int64 kSendTimeoutMs = 5000;
constexpr juce::int64 kAutoNetBufBlocks = 21; // AUTO_NET_BUF_SIZE_FOR_PROTOCOL

// Connection-based message ids (< 1000 are acked; 2001 = split container).
constexpr std::uint16_t kMessAckn                    = 1;
constexpr std::uint16_t kMessJittBufSize             = 10;
constexpr std::uint16_t kMessReqJittBufSize          = 11;
constexpr std::uint16_t kMessChannelGain             = 13;
constexpr std::uint16_t kMessReqChannelLevelList     = 28;
constexpr std::uint16_t kMessReqConnClientsList      = 16;
constexpr std::uint16_t kMessReqChannelInfos         = 23;
constexpr std::uint16_t kMessConnClientsList         = 24;
constexpr std::uint16_t kMessChannelInfos            = 25;
constexpr std::uint16_t kMessOpusSupported           = 26;
constexpr std::uint16_t kMessLicenceRequired         = 27;
constexpr std::uint16_t kMessNetwTransportProps      = 20;
constexpr std::uint16_t kMessReqNetwTransportProps   = 21;
constexpr std::uint16_t kMessChatText                = 18;
constexpr std::uint16_t kMessChannelPan              = 30;
constexpr std::uint16_t kMessVersionAndOs            = 29;
constexpr std::uint16_t kMessMuteStateChanged        = 31;
constexpr std::uint16_t kMessClientId                = 32;
constexpr std::uint16_t kMessRecorderState           = 33;
constexpr std::uint16_t kMessReqSplitMessSupport     = 34;
constexpr std::uint16_t kMessSplitMessSupported      = 35;
constexpr std::uint16_t kMessRawaudioSupported       = 36;
constexpr std::uint16_t kMessSpecialSplitMessage     = 2001;

// Connectionless message ids (1001..1999) — never acknowledged.
constexpr std::uint16_t kClmPingMs                   = 1001;
constexpr std::uint16_t kClmPingMsWithNumClients     = 1002;
constexpr std::uint16_t kClmServerFull               = 1003;
constexpr std::uint16_t kClmServerList               = 1006;
constexpr std::uint16_t kClmReqServerList            = 1007;
constexpr std::uint16_t kClmSendEmptyMessage         = 1008;
constexpr std::uint16_t kClmEmptyMessage             = 1009;
constexpr std::uint16_t kClmDisconnection            = 1010;
constexpr std::uint16_t kClmVersionAndOs             = 1011;
constexpr std::uint16_t kClmReqVersionAndOs          = 1012;
constexpr std::uint16_t kClmConnClientsList          = 1013;
constexpr std::uint16_t kClmReqConnClientsList       = 1014;
constexpr std::uint16_t kClmChannelLevelList         = 1015;
constexpr std::uint16_t kClmRegisterServerResp       = 1016;
constexpr std::uint16_t kClmRedServerList            = 1018;
constexpr std::uint16_t kClmServerFeatures           = 1019;
constexpr std::uint16_t kClmReqServerFeatures        = 1020;
constexpr std::uint16_t kClmWelcomeMessage           = 1021;
constexpr std::uint16_t kClmReqWelcomeMessage        = 1022;

// Coded bytes per 128-sample stereo CT_OPUS frame, indexed by quality
// (low, normal, high). Source: upstream src/client.h
// OPUS_NUM_BYTES_STEREO_*_QUALITY_DBLE_FRAMESIZE.
constexpr int kCodedBytesStereo128[3] = { 47, 71, 165 };

constexpr const char* kInstrumentNames[] = {
    "", "Acoustic Guitar", "Electric Guitar", "Keyboard",
    "Organ", "Acoustic Bass", "Electric Bass", "Drums",
    "Percussion", "Saxophone", "Clarinet", "Flute",
    "Trumpet", "Trombone", "Violin", "Voice"
};

constexpr int kInstrumentCount = static_cast<int> (sizeof (kInstrumentNames) / sizeof (kInstrumentNames[0]));

juce::String instrumentNameForIndex (int index)
{
    if (index > 0 && index < kInstrumentCount)
        return juce::String::fromUTF8 (kInstrumentNames[index]);
    return {};
}

// Jamulus sends countries as Qt 5 QLocale::Country values. Only the countries
// JamJar has flags for are mapped.
juce::String countryForWireCode (int code)
{
    struct Entry { int code; const char* iso; };
    static constexpr Entry entries[] = {
        { 10, "AR" }, { 13, "AU" }, { 14, "AT" }, { 21, "BE" }, { 30, "BR" }, { 38, "CA" },
        { 43, "CL" }, { 44, "CN" }, { 47, "CO" }, { 57, "CZ" }, { 58, "DK" }, { 64, "EG" },
        { 73, "FI" }, { 74, "FR" }, { 82, "DE" }, { 85, "GR" }, { 97, "HK" }, { 99, "IS" },
        { 100, "IN" }, { 101, "ID" }, { 104, "IE" }, { 105, "IL" }, { 106, "IT" }, { 108, "JP" },
        { 114, "KR" }, { 130, "MY" }, { 139, "MX" }, { 151, "NL" }, { 154, "NZ" }, { 157, "NG" },
        { 161, "NO" }, { 169, "PE" }, { 170, "PH" }, { 172, "PL" }, { 173, "PT" }, { 178, "RU" },
        { 190, "SG" }, { 195, "ZA" }, { 197, "ES" }, { 205, "SE" }, { 206, "CH" }, { 208, "TW" },
        { 211, "TH" }, { 217, "TR" }, { 222, "UA" }, { 224, "GB" }, { 225, "US" }, { 232, "VN" }
    };
    for (const auto& entry : entries)
        if (entry.code == code)
            return entry.iso;
    return {};
}

// ---------------------------------------------------------------------------
// Socket helpers (same pattern as SonobusClient.cpp)
// ---------------------------------------------------------------------------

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

bool openUdpSocket (SocketType& out)
{
    out = ::socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    return out != INVALID_SOCKET;
}

int socketErrorCode()
{
    return WSAGetLastError();
}

void closeSocketFd (SocketType s)
{
    if (s != INVALID_SOCKET)
        ::closesocket (s);
}

int sendDatagramTo (SocketType s, const void* data, int n,
                    const void* addr, int addrLen)
{
    const auto sent = ::sendto (s, static_cast<const char*> (data), n, 0,
                                reinterpret_cast<const sockaddr*> (addr), addrLen);
    return sent < 0 ? -1 : static_cast<int> (sent);
}

int recvDatagramFrom (SocketType s, void* buf, int capacity,
                      void* from, int* fromLen)
{
    socklen_t len = sizeof (sockaddr_storage);
    const auto n = ::recvfrom (s, static_cast<char*> (buf), capacity, 0,
                               reinterpret_cast<sockaddr*> (from), &len);
    *fromLen = static_cast<int> (len);
    return n < 0 ? -1 : static_cast<int> (n);
}

#else
using SocketType = int;
constexpr SocketType INVALID_SOCKET = -1;

void ensureNetwork() {}

bool openUdpSocket (SocketType& out)
{
    out = ::socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    return out >= 0;
}

int socketErrorCode()
{
    return errno;
}

void closeSocketFd (SocketType s)
{
    if (s != INVALID_SOCKET)
        ::close (s);
}

int sendDatagramTo (SocketType s, const void* data, int n,
                    const void* addr, int addrLen)
{
    const auto sent = ::sendto (s, static_cast<const char*> (data), n, 0,
                                reinterpret_cast<const sockaddr*> (addr), addrLen);
    return sent < 0 ? -1 : static_cast<int> (sent);
}

int recvDatagramFrom (SocketType s, void* buf, int capacity,
                      void* from, int* fromLen)
{
    socklen_t len = sizeof (sockaddr_storage);
    const auto n = ::recvfrom (s, static_cast<char*> (buf), capacity, 0,
                               reinterpret_cast<sockaddr*> (from), &len);
    *fromLen = static_cast<int> (len);
    return n < 0 ? -1 : static_cast<int> (n);
}
#endif

bool resolveIpv4 (const juce::String& host, int port, void* out, int& outLen)
{
    addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    const auto hostUtf8 = host.toRawUTF8();
    const auto portStr = juce::String (port);
    addrinfo* res = nullptr;
    if (::getaddrinfo (hostUtf8, portStr.toRawUTF8(), &hints, &res) != 0 || res == nullptr)
        return false;

    if (res->ai_family == AF_INET
        && res->ai_addrlen >= static_cast<socklen_t> (sizeof (sockaddr_in)))
    {
        std::memset (out, 0, sizeof (sockaddr_storage));
        std::memcpy (out, res->ai_addr, sizeof (sockaddr_in));
        outLen = static_cast<int> (sizeof (sockaddr_in));
        ::freeaddrinfo (res);
        return true;
    }

    ::freeaddrinfo (res);
    return false;
}

// Jamulus directory entries carry IPv4 as QHostAddress::toIPv4Address()
// (host-order u32, first octet in the high byte), serialised little-endian.
juce::String ipFromWire (std::uint32_t ip)
{
    return juce::String ((ip >> 24) & 0xFF) + "."
         + juce::String ((ip >> 16) & 0xFF) + "."
         + juce::String ((ip >> 8) & 0xFF) + "."
         + juce::String (ip & 0xFF);
}

// Host strings may be "host" or "host:port".
bool splitHostPort (juce::String input, juce::String& host, int& port, int defaultPort)
{
    input = input.trim();
    host = input;
    port = defaultPort;

    const auto colon = input.lastIndexOfChar (':');
    if (colon > 0 && input.indexOfChar (':') == colon)
    {
        const auto maybePort = input.substring (colon + 1).getIntValue();
        if (maybePort > 0 && maybePort <= 65535)
        {
            host = input.substring (0, colon).trim();
            port = maybePort;
        }
    }
    return host.isNotEmpty();
}

juce::String stripHtml (const juce::String& html)
{
    juce::String out;
    bool inTag = false;
    for (auto c : html)
    {
        if (c == '<') { inTag = true; continue; }
        if (c == '>') { inTag = false; continue; }
        if (! inTag)
            out += c;
    }
    return out.trim();
}

// Server chat arrives as HTML like "(12:34) <b>Name</b> message".
juce::String extractBold (const juce::String& html, juce::String& rest)
{
    const auto open = html.indexOf ("<b>");
    if (open < 0)
    {
        rest = html;
        return {};
    }
    const auto close = html.indexOf (open + 3, juce::StringRef ("</b>"));
    if (close < 0)
    {
        rest = html;
        return {};
    }
    auto name = html.substring (open + 3, close);
    rest = (html.substring (0, open) + html.substring (close + 4)).trim();
    return stripHtml (name);
}

double nowSeconds()
{
    using namespace std::chrono;
    return duration<double> (steady_clock::now().time_since_epoch()).count();
}

} // namespace

// ---------------------------------------------------------------------------
// Thread wrappers
// ---------------------------------------------------------------------------

class JamulusClient::NetThread final : public juce::Thread
{
public:
    explicit NetThread (JamulusClient* o) : juce::Thread ("JamulusNet"), owner (o) {}
    void run() override { owner->netThreadEntry(); }
    JamulusClient* owner;
};

class JamulusClient::CodecThread final : public juce::Thread
{
public:
    explicit CodecThread (JamulusClient* o) : juce::Thread ("JamulusCodec"), owner (o) {}
    void run() override { owner->codecThreadEntry(); }
    JamulusClient* owner;
};

class JamulusClient::BrowseThread final : public juce::Thread
{
public:
    explicit BrowseThread (JamulusClient* o) : juce::Thread ("JamulusBrowse"), owner (o) {}
    void run() override { owner->browseThreadEntry(); }
    JamulusClient* owner;
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

JamulusClient::JamulusClient() = default;

JamulusClient::~JamulusClient()
{
    leaveRoom();
}

void JamulusClient::setStatusDetail (const juce::String& text)
{
    const std::lock_guard lock (statusMutex);
    statusDetail = text;
}

void JamulusClient::setBrowseStatus (const juce::String& text)
{
    // A directory refresh during a session must not hide the session status.
    if (! active.load (std::memory_order_acquire))
        setStatusDetail (text);
}

juce::String JamulusClient::getStatusDetail() const
{
    const std::lock_guard lock (statusMutex);
    return statusDetail;
}

float JamulusClient::getPingMs() const noexcept
{
    return pingMs.load (std::memory_order_acquire);
}

void JamulusClient::joinRoom (JoinSettings newSettings)
{
    // NAT hole punching uses the directory the server list came from.
    sessionDirectory = directorySettings;

    leaveRoom();

    settings = std::move (newSettings);
    if (settings.sampleRate <= 0)
        settings.sampleRate = 48000;
    if (settings.blockSize <= 0)
        settings.blockSize = 512;
    // Jamulus wire format is always stereo 48 kHz Opus in this client.
    settings.channels = 2;
    settings.quality = juce::jlimit (0, 2, settings.quality);

    juce::String host;
    // The engine passes the port separately; "host:port" text still wins.
    const auto givenPort = settings.serverPort > 0 && settings.serverPort <= 65535
                         ? settings.serverPort : static_cast<int> (kDefaultPort);
    int port = givenPort;
    if (! splitHostPort (settings.serverHost, host, port, givenPort))
    {
        setStatusDetail ("Jamulus server address is empty.");
        return;
    }
    settings.serverHost = host;
    settings.serverPort = port;
    if (settings.userName.isEmpty())
        settings.userName = "JamJar";

    // Jamulus channel names are limited to 16 UTF-8 bytes; city to 20.
    auto truncateUtf8 = [] (const juce::String& s, int maxBytes) {
        juce::String t = s.trim();
        while (t.getNumBytesAsUTF8() > maxBytes && t.isNotEmpty())
            t = t.dropLastCharacters (1);
        return t;
    };
    settings.userName = truncateUtf8 (settings.userName, 16);
    settings.city = truncateUtf8 (settings.city, 20);

    if (! openTransport())
        return;

    active.store (true, std::memory_order_release);
    setStatusDetail ("Connecting to Jamulus server " + host + ":"
                     + juce::String (port) + "…");
}

void JamulusClient::browseDirectory (DirectorySettings newSettings)
{
    // Browsing runs on its own thread and socket and must never end a live
    // session (the room list refreshes itself while you are in a server).
    if (browseThread != nullptr)
    {
        browseThread->signalThreadShouldExit();
        browseThread->stopThread (3000);
        browseThread.reset();
    }

    const auto previousHost = directorySettings.host;
    const auto previousPort = directorySettings.port;
    directorySettings = std::move (newSettings);
    directorySettings.host = directorySettings.host.trim();
    if (directorySettings.host.isEmpty())
        directorySettings.host = "anygenre1.jamulus.app";
    if (directorySettings.port <= 0 || directorySettings.port > 65535)
        directorySettings.port = kDefaultPort;

    // Keep showing the previous result during a refresh of the same
    // directory; the new list replaces it atomically when the fetch ends.
    if (directorySettings.host != previousHost || directorySettings.port != previousPort)
    {
        const std::lock_guard lock (serversMutex);
        serverList.clear();
    }

    browsing.store (true, std::memory_order_release);
    setBrowseStatus ("Fetching Jamulus server directory from "
                     + directorySettings.host + "…");

    browseThread = std::make_unique<BrowseThread> (this);
    browseThread->startThread();
}

bool JamulusClient::openTransport()
{
    ensureNetwork();

    if (! resolveIpv4 (settings.serverHost, settings.serverPort,
                       serverAddr.data(), serverAddrLen))
    {
        setStatusDetail ("Could not resolve Jamulus server " + settings.serverHost + ".");
        return false;
    }

    SocketType sock = INVALID_SOCKET;
    if (! openUdpSocket (sock))
    {
        setStatusDetail ("Could not create the Jamulus UDP socket.");
        return false;
    }

    int bufsize = 1 << 20;
    setsockopt (sock, SOL_SOCKET, SO_RCVBUF,
                reinterpret_cast<const char*> (&bufsize), sizeof (bufsize));
    setsockopt (sock, SOL_SOCKET, SO_SNDBUF,
                reinterpret_cast<const char*> (&bufsize), sizeof (bufsize));

    sockaddr_in bindAddr {};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = htonl (INADDR_ANY);
    bindAddr.sin_port = 0;
    if (::bind (sock, reinterpret_cast<sockaddr*> (&bindAddr), sizeof (bindAddr)) != 0)
    {
        closeSocketFd (sock);
        setStatusDetail ("Could not bind the Jamulus UDP socket.");
        return false;
    }

#if JUCE_WINDOWS
    DWORD timeoutMs = 50;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&timeoutMs), sizeof (timeoutMs));
#else
    timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 50000;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&tv), sizeof (tv));
#endif

    udpSocket = static_cast<std::intptr_t> (sock);

    // Frame-size / bitrate presets from the quality setting.
    const int quality = juce::jlimit (0, 2, settings.quality);
    codedBytesPerFrame = kCodedBytesStereo128[quality];
    // One 128-sample frame per UDP packet: what upstream sends for CT_OPUS
    // with its default 128-sample buffer (iSndCrdFrameSizeFactor 2 / 2).
    framesPerPacket = 1;
    jitterDepthFrames = 4;   // grows by itself when the network needs more

    auto pow2 = [] (int n) {
        int p = 16;
        while (p < n) p <<= 1;
        return p;
    };
    captureRing.reset (pow2 (settings.sampleRate));   // ~1 s at device rate
    playbackRing.reset (pow2 (kJamulusSampleRate / 2)); // ~0.5 s at 48 kHz
    resamplePhaseIn = 0.0;
    playing = false;
    resamplePhaseOut = 0.0;
    playMarginFrames = jitterDepthFrames * kFrameSizeSamples;
    playMinSpare = (std::numeric_limits<int>::max)();
    playWindowFrames = 0;

    pending48k.clear();
    pending48k.reserve (8192);
    framePcm.assign (kFrameSizeSamples * 2, 0);
    opusOut.assign (1275, 0);
    encodePacket.assign (framesPerPacket * (codedBytesPerFrame + 1), 0);
    packetCounter = 0;
    framesInPacket = 0;
    lastEncodeTime = 0.0;

    rxSlots = {};
    rxLastRaw = 0; rxLastExt = 0; rxHaveLast = false;
    rxDrainSeq = 0; rxDrainInit = false;
    rxMaxExt = 0;

    sendQueue.clear();
    messageCounter = 0;
    splitParts.clear();
    splitSeen.clear();
    splitReceived = 0;
    splitNumParts = 0;
    splitId = 0;

    {
        const std::lock_guard lock (peersMutex);
        peers.clear();
        channelLevels.clear();
        channelOrder.clear();
    }
    {
        const std::lock_guard lock (mixMutex);
        peerGains.clear(); peerPans.clear();
        sentGains.clear(); sentPans.clear();
        mixDirty = false;
    }

    myChannelId.store (-1, std::memory_order_release);
    joined.store (false, std::memory_order_release);
    splitSupported.store (false, std::memory_order_release);
    useSequenceCounter.store (false, std::memory_order_release);
    pingMs.store (-1.0f, std::memory_order_release);
    socketReady.store (true, std::memory_order_release);

    sessionStartMs = static_cast<juce::int64> (juce::Time::getMillisecondCounter());
    browseStartMs = 0;
    lastPingMs = 0;

    opusEncoder.store (nullptr, std::memory_order_release);
    opusDecoder.store (nullptr, std::memory_order_release);

    // Cleared before the threads start: they exit as soon as they see it set.
    quit.store (false, std::memory_order_release);
    netThread = std::make_unique<NetThread> (this);
    codecThread = std::make_unique<CodecThread> (this);
    netThread->startThread();
    codecThread->startThread();
    return true;
}

void JamulusClient::leaveRoom()
{
    // Like upstream's client, say goodbye so the server frees the channel
    // now instead of after its ~30 s timeout. Sent twice: it is unreliable UDP.
    if (active.load (std::memory_order_acquire) && udpSocket != -1)
    {
        sendConnectionless (kClmDisconnection, {});
        sendConnectionless (kClmDisconnection, {});
    }

    quit.store (true, std::memory_order_release);
    active.store (false, std::memory_order_release);
    browsing.store (false, std::memory_order_release);
    socketReady.store (false, std::memory_order_release);

    if (browseThread != nullptr)
    {
        browseThread->signalThreadShouldExit();
        browseThread->stopThread (3000);
        browseThread.reset();
    }
    if (codecThread != nullptr)
    {
        codecThread->signalThreadShouldExit();
        codecThread->stopThread (3000);
        codecThread.reset();
    }
    if (netThread != nullptr)
    {
        netThread->signalThreadShouldExit();
        netThread->stopThread (3000);
        netThread.reset();
    }

    // Close the session socket only after all threads have exited.
    if (udpSocket != -1)
    {
        closeSocketFd (static_cast<SocketType> (udpSocket));
        udpSocket = -1;
    }

    {
        const std::lock_guard lock (peersMutex);
        peers.clear();
        channelLevels.clear();
        channelOrder.clear();
    }
    {
        const std::lock_guard lock (mixMutex);
        peerGains.clear(); peerPans.clear();
        sentGains.clear(); sentPans.clear();
        mixDirty = false;
    }

    myChannelId.store (-1, std::memory_order_release);
    joined.store (false, std::memory_order_release);
    setStatusDetail ({});
}

void JamulusClient::shutdownSession (const juce::String& reason)
{
    // Runs on the net thread. It must not call leaveRoom(): that stops and
    // deletes netThread, i.e. the thread running this code. Signal the end
    // of the session instead; every worker loop exits on quit, and the
    // owner's leaveRoom() (or the next joinRoom()) joins the threads and
    // closes the socket from the message thread.
    if (! active.exchange (false, std::memory_order_acq_rel))
        return;

    setStatusDetail (reason);
    sendConnectionless (kClmDisconnection, {});
    socketReady.store (false, std::memory_order_release);
    quit.store (true, std::memory_order_release);

    if (onConnectionLost)
        onConnectionLost();
}

// ---------------------------------------------------------------------------
// Wire format helpers
// ---------------------------------------------------------------------------

void JamulusClient::putVal (std::vector<std::uint8_t>& out, std::uint32_t value, int numBytes)
{
    for (int i = 0; i < numBytes; ++i)
        out.push_back (static_cast<std::uint8_t> ((value >> (i * 8)) & 0xFF));
}

std::uint32_t JamulusClient::getVal (const std::uint8_t* data, std::size_t len,
                                     std::size_t& pos, int numBytes)
{
    std::uint32_t v = 0;
    for (int i = 0; i < numBytes; ++i)
    {
        if (pos >= len)
            return 0;
        v |= static_cast<std::uint32_t> (data[pos++]) << (i * 8);
    }
    return v;
}

void JamulusClient::putString (std::vector<std::uint8_t>& out, const juce::String& text,
                               int lengthPrefixBytes)
{
    const auto utf8 = text.toRawUTF8();
    const auto n = std::min<std::size_t> (std::strlen (utf8), 0xFFFFFF);
    putVal (out, static_cast<std::uint32_t> (n), lengthPrefixBytes);
    out.insert (out.end(), utf8, utf8 + n);
}

juce::String JamulusClient::getString (const std::uint8_t* data, std::size_t len,
                                       std::size_t& pos, int lengthPrefixBytes)
{
    const auto n = getVal (data, len, pos, lengthPrefixBytes);
    if (pos + n > len)
    {
        pos = len;
        return {};
    }
    auto s = juce::String::fromUTF8 (reinterpret_cast<const char*> (data + pos),
                                     static_cast<int> (n));
    pos += n;
    return s;
}

std::uint16_t JamulusClient::crc16 (const std::uint8_t* data, std::size_t len)
{
    // Mirrors Jamulus CCRC (util.cpp): G(x) = x^16+x^12+x^5+1, register
    // initialised to all ones, data bits shifted in MSB-first with the
    // shifted-out bit fed back to the LSB. This is not the textbook
    // CRC-CCITT form, so the results differ from a table-driven CRC16.
    constexpr std::uint32_t poly = (1u << 5) | (1u << 12);
    constexpr std::uint32_t bitOutMask = 1u << 16;
    std::uint32_t reg = ~0u;
    for (std::size_t i = 0; i < len; ++i)
    {
        for (int b = 0; b < 8; ++b)
        {
            reg <<= 1;
            if ((reg & bitOutMask) != 0)
                reg |= 1;
            if ((data[i] & (1u << (7 - b))) != 0)
                reg ^= 1;
            if ((reg & 1) != 0)
                reg ^= poly;
        }
    }
    return static_cast<std::uint16_t> (reg & 0xFFFF);
}

std::vector<std::uint8_t> JamulusClient::buildMessageFrame (
    std::uint16_t id, std::uint8_t cnt, const std::vector<std::uint8_t>& body)
{
    std::vector<std::uint8_t> frame;
    frame.reserve (9 + body.size());
    // The length field holds the size of the data only (protocol.cpp).
    const std::uint16_t dataLen = static_cast<std::uint16_t> (body.size());
    frame.push_back (0);
    frame.push_back (0);
    frame.push_back (static_cast<std::uint8_t> (id & 0xFF));
    frame.push_back (static_cast<std::uint8_t> ((id >> 8) & 0xFF));
    frame.push_back (cnt);
    frame.push_back (static_cast<std::uint8_t> (dataLen & 0xFF));
    frame.push_back (static_cast<std::uint8_t> ((dataLen >> 8) & 0xFF));
    frame.insert (frame.end(), body.begin(), body.end());

    const auto crc = crc16 (frame.data(), frame.size());
    // Transmitted inverted (one's complement).
    frame.push_back (static_cast<std::uint8_t> ((~crc) & 0xFF));
    frame.push_back (static_cast<std::uint8_t> (((~crc) >> 8) & 0xFF));
    return frame;
}

bool JamulusClient::parseMessageFrame (const std::uint8_t* data, std::size_t len,
                                       std::uint16_t& id, std::uint8_t& cnt,
                                       const std::uint8_t*& body, std::size_t& bodyLen)
{
    if (len < 9 || data[0] != 0 || data[1] != 0)
        return false;

    id = static_cast<std::uint16_t> (data[2] | (data[3] << 8));
    cnt = data[4];
    const auto dataLen = static_cast<std::size_t> (data[5] | (data[6] << 8));
    if (dataLen + 9 != len)
        return false;

    const auto received = static_cast<std::uint16_t> (data[len - 2] | (data[len - 1] << 8));
    const auto expected = static_cast<std::uint16_t> (~crc16 (data, len - 2));
    if (received != expected)
        return false;

    body = data + 7;
    bodyLen = dataLen;
    return true;
}

// ---------------------------------------------------------------------------
// Outgoing protocol
// ---------------------------------------------------------------------------

void JamulusClient::queueMessage (std::uint16_t id, const std::vector<std::uint8_t>& body)
{
    if (splitSupported.load (std::memory_order_acquire)
        && body.size() > static_cast<std::size_t> (kMaxSplitPartPayload))
    {
        const auto numParts = static_cast<std::uint32_t> (
            (body.size() + kMaxSplitPartPayload - 1) / kMaxSplitPartPayload);
        for (std::uint32_t i = 0; i < numParts; ++i)
        {
            const auto offset = static_cast<std::size_t> (i) * kMaxSplitPartPayload;
            const auto partLen = std::min<std::size_t> (kMaxSplitPartPayload,
                                                         body.size() - offset);
            std::vector<std::uint8_t> part;
            part.reserve (8 + partLen);
            putVal (part, id, 2);
            putVal (part, numParts, 1);
            putVal (part, i, 1);   // upstream: 2 bytes ID | 1 byte parts | 1 byte split cnt | data
            part.insert (part.end(),
                         body.begin() + static_cast<std::ptrdiff_t> (offset),
                         body.begin() + static_cast<std::ptrdiff_t> (offset + partLen));

            QueuedMessage qm;
            qm.cnt = messageCounter++;
            qm.id = kMessSpecialSplitMessage;
            qm.frame = buildMessageFrame (kMessSpecialSplitMessage, qm.cnt, part);
            sendQueue.push_back (std::move (qm));
        }
        return;
    }

    QueuedMessage qm;
    qm.cnt = messageCounter++;
    qm.id = id;
    qm.frame = buildMessageFrame (id, qm.cnt, body);
    sendQueue.push_back (std::move (qm));
}

void JamulusClient::sendQueuedFront()
{
    if (sendQueue.empty())
        return;
    const auto sock = static_cast<SocketType> (udpSocket);
    if (sock == INVALID_SOCKET)
        return;
    auto& front = sendQueue.front();
    front.lastSentMs = juce::Time::getMillisecondCounter();
    sendDatagramTo (sock, front.frame.data(), static_cast<int> (front.frame.size()),
                    serverAddr.data(), serverAddrLen);
}

void JamulusClient::sendAck (std::uint8_t cnt, std::uint16_t id)
{
    std::vector<std::uint8_t> body;
    putVal (body, id, 2);
    const auto frame = buildMessageFrame (kMessAckn, cnt, body);
    const auto sock = static_cast<SocketType> (udpSocket);
    if (sock != INVALID_SOCKET)
        sendDatagramTo (sock, frame.data(), static_cast<int> (frame.size()),
                        serverAddr.data(), serverAddrLen);
}

void JamulusClient::sendConnectionless (std::uint16_t id, const std::vector<std::uint8_t>& body)
{
    const auto frame = buildMessageFrame (id, 0, body);
    const auto sock = static_cast<SocketType> (udpSocket);
    if (sock != INVALID_SOCKET)
        sendDatagramTo (sock, frame.data(), static_cast<int> (frame.size()),
                        serverAddr.data(), serverAddrLen);
}

void JamulusClient::pumpProtocolQueue()
{
    const auto now = juce::Time::getMillisecondCounter();
    if (! sendQueue.empty())
    {
        auto& front = sendQueue.front();
        const auto elapsed = now - front.lastSentMs;
        if (front.lastSentMs == 0 || elapsed >= kRetransmitMs)
            sendQueuedFront();
        if (elapsed > kSendTimeoutMs)
        {
            sendQueue.pop_front();
            sendQueuedFront();
        }
    }
    if (mixDirty)
        flushPeerMix();
}

void JamulusClient::sendChannelInfos()
{
    std::vector<std::uint8_t> body;
    putVal (body, static_cast<std::uint32_t> (settings.country), 2);
    putVal (body, static_cast<std::uint32_t> (settings.instrument), 4);
    putVal (body, static_cast<std::uint32_t> (settings.skillLevel), 1);
    putString (body, settings.userName, 2);
    putString (body, settings.city, 2);
    queueMessage (kMessChannelInfos, body);
}

void JamulusClient::sendNetwTransportProps()
{
    std::vector<std::uint8_t> body;
    const auto counter = useSequenceCounter.load() ? 1u : 0u;
    // Upstream CChannel: iNetwFrameSize is ONE frame (coded bytes plus the
    // 1-byte counter when used); the block factor is frames per packet.
    const std::uint32_t baseNetwSize = static_cast<std::uint32_t> (
        codedBytesPerFrame + counter);
    putVal (body, baseNetwSize, 4);                          // iBaseNetworkPacketSize
    putVal (body, static_cast<std::uint32_t> (framesPerPacket), 2); // iNetwFrameSizeFact
    putVal (body, 2, 1);                                     // numChan (stereo)
    putVal (body, static_cast<std::uint32_t> (kJamulusSampleRate), 4);
    putVal (body, 2, 2);                                     // CT_OPUS
    putVal (body, counter, 2);                               // flags: WITH_COUNTER
    putVal (body, 0, 4);                                     // coding arg
    queueMessage (kMessNetwTransportProps, body);
}

void JamulusClient::sendJitterBufferSize()
{
    std::vector<std::uint8_t> body;
    putVal (body, static_cast<std::uint32_t> (kAutoNetBufBlocks), 2);
    queueMessage (kMessJittBufSize, body);
}

void JamulusClient::sendConnectionlessVersion()
{
    std::vector<std::uint8_t> body;
    putVal (body, 2, 1); // os id (informational)
    putString (body, "JamJar 1.0", 2);
    sendConnectionless (kClmVersionAndOs, body);
}

void JamulusClient::sendGainPanForChannel (int channelId, float gain, float pan)
{
    if (channelId < 0 || channelId > 255)
        return;

    // Upstream CreateChanGainMes / CreateChanPanMes: 1 byte channel id +
    // 2 bytes value * 2^15. Jamulus pan is 0..1 with 0.5 centre; JamJar's
    // mixer pan is -1..1 with 0 centre.
    const auto toWire = [] (float v)
    {
        return static_cast<std::uint32_t> (juce::jlimit (0, 65535, static_cast<int> (v * 32768.0f)));
    };
    {
        std::vector<std::uint8_t> body;
        putVal (body, static_cast<std::uint32_t> (channelId), 1);
        putVal (body, toWire (juce::jlimit (0.0f, 1.99f, gain)), 2);
        queueMessage (kMessChannelGain, body);
    }
    {
        std::vector<std::uint8_t> body;
        putVal (body, static_cast<std::uint32_t> (channelId), 1);
        putVal (body, toWire ((juce::jlimit (-1.0f, 1.0f, pan) + 1.0f) * 0.5f), 2);
        queueMessage (kMessChannelPan, body);
    }
}

void JamulusClient::flushPeerMix()
{
    std::unordered_map<int, float> gains;
    std::unordered_map<int, float> pans;
    {
        const std::lock_guard lock (mixMutex);
        for (const auto& [id, g] : peerGains)
            if (! sentGains.count (id) || std::abs (sentGains[id] - g) > 0.004f)
                gains[id] = g;
        for (const auto& [id, p] : peerPans)
            if (! sentPans.count (id) || std::abs (sentPans[id] - p) > 0.004f)
                pans[id] = p;
    }

    if (gains.empty() && pans.empty())
    {
        const std::lock_guard lock (mixMutex);
        mixDirty = false;
        return;
    }

    std::unordered_map<int, bool> seen;
    for (const auto& [id, g] : gains)
    {
        seen[id] = true;
        const auto it = peerPans.find (id);
        sendGainPanForChannel (id, g, it != peerPans.end() ? it->second : 0.0f);
    }
    for (const auto& [id, p] : pans)
    {
        if (seen.count (id))
            continue;
        const auto it = peerGains.find (id);
        sendGainPanForChannel (id, it != peerGains.end() ? it->second : 1.0f, p);
    }

    {
        const std::lock_guard lock (mixMutex);
        for (const auto& [id, g] : gains) sentGains[id] = g;
        for (const auto& [id, p] : pans) sentPans[id] = p;
        mixDirty = false;
    }
}

// ---------------------------------------------------------------------------
// Receive path
// ---------------------------------------------------------------------------

void JamulusClient::handleDatagram (const std::uint8_t* data, std::size_t len)
{
    std::uint16_t id = 0;
    std::uint8_t cnt = 0;
    const std::uint8_t* body = nullptr;
    std::size_t bodyLen = 0;

    if (! parseMessageFrame (data, len, id, cnt, body, bodyLen))
    {
        // Not a framed message: mixed Opus audio.
        handleAudioDatagram (data, len);
        return;
    }

    if (id == kMessSpecialSplitMessage)
    {
        // Split containers are reliable: ack each part, then reassemble.
        sendAck (cnt, id);
        handleSplitContainer (body, bodyLen);
        return;
    }

    if (id >= 1000 && id < 2000)
    {
        // Connectionless CLM_* message: never acknowledged.
        dispatchConnectionless (id, body, bodyLen);
        return;
    }

    if (id == kMessAckn)
    {
        dispatchProtocolMessage (id, cnt, body, bodyLen);
        return;
    }

    // Reliable connection-based message: ack, then dispatch.
    sendAck (cnt, id);
    dispatchProtocolMessage (id, cnt, body, bodyLen);
}

void JamulusClient::handleSplitContainer (const std::uint8_t* body, std::size_t len)
{
    // Upstream PROTMESSID_SPECIAL_SPLIT_MESSAGE:
    // 2 bytes ID | 1 byte number of parts | 1 byte split cnt | n bytes data
    if (len < 4)
        return;
    std::size_t pos = 0;
    const auto origId = static_cast<std::uint16_t> (getVal (body, len, pos, 2));
    const auto numParts = static_cast<int> (getVal (body, len, pos, 1));
    const auto partIdx = static_cast<int> (getVal (body, len, pos, 1));
    if (numParts == 0 || partIdx >= numParts)
        return;

    // (Re)start when the transfer identity changes or this is part 0.
    if (splitNumParts != numParts || splitId != origId || partIdx == 0)
    {
        splitParts.assign (static_cast<std::size_t> (numParts), {});
        splitSeen.assign (static_cast<std::size_t> (numParts), false);
        splitNumParts = numParts;
        splitId = origId;
        splitReceived = 0;
    }

    const auto idx = static_cast<std::size_t> (partIdx);
    if (splitSeen[idx])
        return; // duplicate (retransmitted) part
    splitSeen[idx] = true;
    splitParts[idx].assign (body + pos, body + len);
    ++splitReceived;

    if (splitReceived >= splitNumParts)
    {
        std::vector<std::uint8_t> whole;
        for (const auto& part : splitParts)
            whole.insert (whole.end(), part.begin(), part.end());
        const auto id = splitId;
        splitParts.clear();
        splitSeen.clear();
        splitNumParts = 0;
        splitReceived = 0;
        splitId = 0;
        dispatchProtocolMessage (id, 0, whole.data(), whole.size());
    }
}

void JamulusClient::dispatchProtocolMessage (std::uint16_t id, std::uint8_t cnt,
                                             const std::uint8_t* body, std::size_t len)
{
    switch (id)
    {
        case kMessAckn:
        {
            // body = acknowledged message id (u16). The reliable queue is
            // strictly FIFO, so popping the front on a matching id is enough.
            if (len >= 2 && ! sendQueue.empty())
            {
                std::size_t pos = 0;
                const auto ackId = getVal (body, len, pos, 2);
                if (ackId == sendQueue.front().id)
                {
                    sendQueue.pop_front();
                    sendQueuedFront();
                }
            }
            (void) cnt;
            break;
        }

        case kMessJittBufSize:
            break;

        case kMessReqJittBufSize:
            sendJitterBufferSize();
            break;

        case kMessReqChannelInfos:
            sendChannelInfos();
            break;

        case kMessReqConnClientsList:
            // A client cannot authoritatively answer peer-list requests.
            break;

        case kMessConnClientsList:
            handleConnClientsList (body, len);
            break;

        case kMessChatText:
            handleChatText (body, len);
            break;

        case kMessReqNetwTransportProps:
            sendNetwTransportProps();
            break;

        case kMessNetwTransportProps:
            break;

        case kMessOpusSupported:
        case kMessRawaudioSupported:
            break;

        case kMessLicenceRequired:
        {
            ChatMessage m;
            m.isEvent = true;
            m.sender = "Jamulus";
            m.text = "This server requires accepting a licence agreement (type "
                   + juce::String (len > 0 ? body[0] : 0) + ").";
            if (onChat) onChat (m);
            break;
        }

        case kMessVersionAndOs:
            handleVersionAndOs (body, len);
            break;

        case kMessChannelPan:
        case kMessChannelGain:
        case kMessChannelInfos:
        case kMessRecorderState:
            break;

        case kMessMuteStateChanged:
        {
            if (len >= 2 && body[0] == static_cast<std::uint8_t> (myChannelId.load()))
            {
                ChatMessage m;
                m.isEvent = true;
                m.sender = "Jamulus";
                m.text = body[1] ? "Your signal was muted by another client."
                                 : "Your signal was unmuted.";
                if (onChat) onChat (m);
            }
            break;
        }

        case kMessClientId:
            handleClientId (body, len);
            break;

        case kMessReqSplitMessSupport:
            splitSupported.store (true, std::memory_order_release);
            {
                std::vector<std::uint8_t> reply;
                queueMessage (kMessSplitMessSupported, reply);
            }
            break;

        case kMessSplitMessSupported:
            splitSupported.store (true, std::memory_order_release);
            break;

        default:
            break;
    }
}

void JamulusClient::dispatchConnectionless (std::uint16_t id,
                                           const std::uint8_t* body, std::size_t len)
{
    switch (id)
    {
        case kClmPingMs:
        case kClmPingMsWithNumClients:
            handlePing (body, len);
            break;

        case kClmServerFull:
            setStatusDetail ("Jamulus server is full.");
            break;

        case kClmDisconnection:
            shutdownSession ("Disconnected by the Jamulus server.");
            break;

        case kClmVersionAndOs:
            handleVersionAndOs (body, len);
            break;

        case kClmReqVersionAndOs:
            sendConnectionlessVersion();
            break;

        case kClmConnClientsList:
            handleConnClientsList (body, len);
            break;

        case kClmChannelLevelList:
            handleChannelLevelList (body, len);
            break;

        case kClmWelcomeMessage:
        {
            ChatMessage m;
            m.isEvent = true;
            m.sender = "Jamulus";
            // Body is a length-prefixed string; fall back to raw bytes.
            std::size_t pos = 0;
            auto str = getString (body, len, pos, 2);
            if (str.isEmpty() && pos == 0)
                str = juce::String::fromUTF8 (reinterpret_cast<const char*> (body),
                                              static_cast<int> (len));
            m.text = stripHtml (str);
            if (m.text.isNotEmpty() && onChat)
                onChat (m);
            break;
        }

        default:
            break;
    }
}

void JamulusClient::handleClientId (const std::uint8_t* body, std::size_t len)
{
    if (len < 1)
        return;
    const auto id = static_cast<int> (body[0]);
    myChannelId.store (id, std::memory_order_release);
    if (! joined.exchange (true))
        markJoined();
}

void JamulusClient::markJoined()
{
    // Post-connect handshake: announce ourselves, request the peer list and
    // channel levels, and advertise our jitter buffer size.
    sendChannelInfos();
    queueMessage (kMessReqConnClientsList, {});
    sendJitterBufferSize();
    {
        std::vector<std::uint8_t> body;
        putVal (body, 1, 1);
        queueMessage (kMessReqChannelLevelList, body);
    }
    sendNetwTransportProps();
    setStatusDetail ("Joined Jamulus channel " + juce::String (myChannelId.load()) + ".");
}

void JamulusClient::handleConnClientsList (const std::uint8_t* body, std::size_t len)
{
    // Upstream EvaluateConClientListMes: no count field — entries run back
    // to back until the body ends, each at least 12 bytes, in ascending
    // server channel id order (which the level list relies on).
    std::size_t pos = 0;
    std::unordered_map<int, PeerState> updated;
    std::vector<int> order;

    while (len - pos >= 12)
    {
        PeerState p;
        const auto chanId = static_cast<int> (getVal (body, len, pos, 1));
        p.country = static_cast<int> (getVal (body, len, pos, 2));
        const auto instr = static_cast<int> (getVal (body, len, pos, 4));
        p.skillLevel = static_cast<int> (getVal (body, len, pos, 1));
        pos += 4; // reserved
        p.userName = getString (body, len, pos, 2);
        p.city = getString (body, len, pos, 2);
        p.instrument = instrumentNameForIndex (instr);
        updated[chanId] = p;
        order.push_back (chanId);
    }

    {
        const std::lock_guard lock (peersMutex);
        channelOrder = std::move (order);
        for (auto& [id, np] : updated)
        {
            auto it = peers.find (id);
            if (it != peers.end())
                np.level = it->second.level;
            peers[id] = np;
        }
        for (auto it = peers.begin(); it != peers.end();)
        {
            if (! updated.count (it->first))
                it = peers.erase (it);
            else
                ++it;
        }
    }
}

void JamulusClient::handleChatText (const std::uint8_t* body, std::size_t len)
{
    std::size_t pos = 0;
    const auto str = getString (body, len, pos, 2);
    if (str.isEmpty())
        return;

    ChatMessage m;
    juce::String rest;
    m.sender = extractBold (str, rest);
    if (m.sender.isNotEmpty())
    {
        m.text = stripHtml (rest);
        m.isEvent = false;
    }
    else
    {
        m.sender = "Jamulus";
        m.text = stripHtml (str);
        m.isEvent = true;
    }
    if (m.text.isNotEmpty() && onChat)
        onChat (m);
}

void JamulusClient::handleVersionAndOs (const std::uint8_t* body, std::size_t len)
{
    if (len < 1)
        return;
    std::size_t pos = 1; // os id
    const auto ver = getString (body, len, pos, 2);

    // Version >= 3.6.0 enables the per-frame sequence counter.
    const auto dot1 = ver.indexOfChar ('.');
    const auto dot2 = dot1 >= 0 ? ver.indexOfChar (dot1 + 1, '.') : -1;
    if (dot1 <= 0 || dot2 <= dot1)
        return;
    const auto major = ver.substring (0, dot1).getIntValue();
    const auto minor = ver.substring (dot1 + 1, dot2).getIntValue();
    const auto patchStr = ver.substring (dot2 + 1)
        .upToFirstOccurrenceOf (" ", false, false)
        .upToFirstOccurrenceOf ("-", false, false);
    const auto patch = patchStr.getIntValue();

    if ((major > 3) || (major == 3 && minor > 6)
        || (major == 3 && minor == 6 && patch >= 0))
    {
        if (! useSequenceCounter.exchange (true))
        {
            // Counter changes the transport props — resend so the server
            // starts sequencing audio frames.
            sendNetwTransportProps();
        }
    }
}

void JamulusClient::handleChannelLevelList (const std::uint8_t* body, std::size_t len)
{
    // Upstream CLM_CHANNEL_LEVEL_LIST: one 4-bit level per connected client,
    // two per byte with the earlier client in the LOW nibble; an odd count
    // pads the last high nibble with 0xF. Entry i belongs to the i-th client
    // of the connected-clients list. Levels run 0..NUM_STEPS_LED_BAR (8).
    std::vector<float> levels;
    levels.reserve (len * 2);
    for (std::size_t b = 0; b < len; ++b)
    {
        const int lo = body[b] & 0x0F;
        const int hi = body[b] >> 4;
        levels.push_back (juce::jlimit (0.0f, 1.0f, static_cast<float> (lo) / 8.0f));
        if (b + 1 == len && hi == 0x0F)
            break;
        levels.push_back (juce::jlimit (0.0f, 1.0f, static_cast<float> (hi) / 8.0f));
    }
    {
        const std::lock_guard lock (peersMutex);
        channelLevels = std::move (levels);
        for (std::size_t k = 0; k < channelOrder.size() && k < channelLevels.size(); ++k)
            if (auto it = peers.find (channelOrder[k]); it != peers.end())
                it->second.level = channelLevels[k];
    }
}

void JamulusClient::handlePing (const std::uint8_t* body, std::size_t len)
{
    if (len < 4)
        return;
    std::size_t pos = 0;
    const auto sentMs = static_cast<juce::int64> (getVal (body, len, pos, 4));
    const auto now = static_cast<juce::int64> (juce::Time::getMillisecondCounter()
                                               - sessionStartMs);
    const auto rtt = static_cast<float> (now - sentMs);
    if (rtt >= 0.0f && rtt < 60000.0f)
        pingMs.store (rtt, std::memory_order_release);
}

// ---------------------------------------------------------------------------
// Audio receive: Opus decode -> jitter slots -> playback ring
// ---------------------------------------------------------------------------

void JamulusClient::handleAudioDatagram (const std::uint8_t* data, std::size_t len)
{
    if (opusDecoder.load (std::memory_order_acquire) == nullptr)
        return;

    const auto stride = codedBytesPerFrame + (useSequenceCounter.load() ? 1 : 0);
    if (stride <= 1 || len < static_cast<std::size_t> (stride))
        return;
    if (len % static_cast<std::size_t> (stride) != 0)
        return;
    const auto numFrames = static_cast<int> (len / stride);
    if (numFrames <= 0 || numFrames > 8)
        return;

    auto* dec = static_cast<OpusCustomDecoder*> (
        opusDecoder.load (std::memory_order_acquire));

    for (int f = 0; f < numFrames; ++f)
    {
        const auto* frameData = data + static_cast<std::size_t> (f) * stride;
        std::uint32_t extSeq = 0;

        if (useSequenceCounter.load())
        {
            const auto raw = static_cast<std::uint32_t> (frameData[codedBytesPerFrame]);
            if (! rxHaveLast)
            {
                // Numbering restarts here. The offset leaves room below for
                // packets that overtook this one.
                rxLastExt = raw + 256;
                rxLastRaw = raw;
                rxHaveLast = true;
                rxDrainInit = false;
            }
            else
            {
                const auto diff = static_cast<std::uint32_t> ((raw - rxLastRaw) & 0xFF);
                if (diff < 128)
                    rxLastExt += diff;
                else
                    rxLastExt = static_cast<std::uint32_t> (
                        static_cast<std::int32_t> (rxLastExt) + static_cast<std::int32_t> (diff) - 256);
                rxLastRaw = raw;
            }
            extSeq = rxLastExt;
        }
        else
        {
            extSeq = ++rxLastExt;
        }

        // Start in step with the stream, and again after a long break.
        if (! rxDrainInit || std::abs (static_cast<std::int32_t> (extSeq - rxDrainSeq)) > 64)
        {
            rxDrainSeq = extSeq;
            rxMaxExt = extSeq;
            rxDrainInit = true;
        }
        rxMaxExt = juce::jmax (rxMaxExt, extSeq);

        std::array<std::int16_t, kFrameSizeSamples * 2> pcm16 {};
        if (dec != nullptr)
        {
            const auto decoded = opus_custom_decode (dec, frameData, codedBytesPerFrame,
                                                     pcm16.data(), kFrameSizeSamples);
            if (decoded <= 0)
                std::fill (pcm16.begin(), pcm16.end(), std::int16_t { 0 });
        }

        auto& slot = rxSlots[extSeq & (kRxSlotCount - 1)];
        for (int i = 0; i < kFrameSizeSamples * 2; ++i)
            slot.pcm[static_cast<std::size_t> (i)] =
                static_cast<float> (pcm16[static_cast<std::size_t> (i)]) / 32768.0f;
        slot.seq = extSeq;
        slot.valid = true;

        // Queue every frame that is next in line. A missing one is waited for
        // briefly (it may just be late), then replaced by silence. Frames
        // behind rxDrainSeq arrived too late and are never looked at again.
        constexpr std::uint32_t reorderWindow = 3;
        while (rxDrainSeq <= rxMaxExt)
        {
            auto& s = rxSlots[rxDrainSeq & (kRxSlotCount - 1)];
            if (s.valid && s.seq == rxDrainSeq)
            {
                playbackRing.write (s.pcm.data(), kFrameSizeSamples);
                s.valid = false;
            }
            else if (rxMaxExt - rxDrainSeq >= reorderWindow)
            {
                const std::array<float, kFrameSizeSamples * 2> silence {};
                playbackRing.write (silence.data(), kFrameSizeSamples);
            }
            else
            {
                break;
            }
            ++rxDrainSeq;
        }
    }
}

// ---------------------------------------------------------------------------
// Net thread
// ---------------------------------------------------------------------------

void JamulusClient::netThreadEntry()
{
    const auto sock = static_cast<SocketType> (udpSocket);

    int decErr = 0;
    auto* decMode = opus_custom_mode_create (kJamulusSampleRate,
                                             kFrameSizeSamples, &decErr);
    if (decMode != nullptr)
    {
        auto* dec = opus_custom_decoder_create (decMode, 2, &decErr);
        opusDecoder.store (dec, std::memory_order_release);
    }

    // Servers behind NAT only answer an address the directory has told them
    // about: on CLM_REQ_SERVER_LIST the directory asks every listed server
    // to send CLM_EMPTY_MESSAGE to the requester, which opens the server's
    // NAT to this socket. Upstream gets this for free because one socket
    // both lists and connects; JamJar connects on its own socket, so ask the
    // directory again from here until the server answers.
    sockaddr_storage dirAddr {};
    int dirAddrLen = 0;
    const bool haveDirectory = sessionDirectory.host.isNotEmpty()
        && resolveIpv4 (sessionDirectory.host, sessionDirectory.port, &dirAddr, dirAddrLen);
    juce::int64 lastPunchMs = 0;
    auto punch = [&]
    {
        if (! haveDirectory)
            return;
        const auto frame = buildMessageFrame (kClmReqServerList, 0, {});
        sendDatagramTo (sock, frame.data(), static_cast<int> (frame.size()),
                        &dirAddr, dirAddrLen);
        lastPunchMs = juce::Time::getMillisecondCounter();
    };
    punch();

    // Announce presence. No CLM welcome request: the server already sends
    // its welcome message as chat once the channel is up, so asking for it
    // too showed it twice.
    sendConnectionlessVersion();
    sendNetwTransportProps();

    juce::int64 lastActivityMs = juce::Time::getMillisecondCounter();
    bool sawAnyPacket = false;

    std::vector<std::uint8_t> buf (65536);
    sockaddr_storage from {};
    int fromLen = 0;

    while (! quit.load (std::memory_order_acquire))
    {
        const auto now = juce::Time::getMillisecondCounter();

        fromLen = 0;
        const auto n = recvDatagramFrom (sock, buf.data(),
                                         static_cast<int> (buf.size()), &from, &fromLen);
        if (n > 0)
        {
            const auto* a = reinterpret_cast<const sockaddr_in*> (&from);
            const auto* b = reinterpret_cast<const sockaddr_in*> (serverAddr.data());
            if (a->sin_addr.s_addr == b->sin_addr.s_addr
                && ntohs (a->sin_port) == ntohs (b->sin_port))
            {
                // Only the server counts: the directory's reply to the NAT
                // punch also lands on this socket.
                sawAnyPacket = true;
                lastActivityMs = now;
                handleDatagram (buf.data(), static_cast<std::size_t> (n));
            }
        }
        else if (n < 0)
        {
            const auto err = socketErrorCode();
#if JUCE_WINDOWS
            const bool timeout = (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK);
#else
            const bool timeout = (err == EAGAIN || err == EWOULDBLOCK || err == EINTR);
#endif
            if (! timeout)
            {
                shutdownSession ("Jamulus socket error " + juce::String (err) + ".");
                break;
            }
        }

        pumpProtocolQueue();

        // Until the server answers, keep the NAT path open and say hello
        // again (the first packets may have hit a closed NAT and been lost).
        if (! sawAnyPacket && now - lastPunchMs >= 1500)
        {
            punch();
            sendConnectionlessVersion();
            sendNetwTransportProps();
        }

        if (joined.load (std::memory_order_acquire) && now - lastPingMs >= 2000)
        {
            lastPingMs = now;
            std::vector<std::uint8_t> body;
            putVal (body, static_cast<std::uint32_t> (now - sessionStartMs), 4);
            sendConnectionless (kClmPingMs, body);
        }

        if (! sawAnyPacket && now - sessionStartMs > 15000)
        {
            shutdownSession ("No response from Jamulus server "
                             + settings.serverHost + ":" + juce::String (settings.serverPort) + ".");
            break;
        }
        if (joined.load (std::memory_order_acquire) && now - lastActivityMs > 30000)
        {
            shutdownSession ("Jamulus server stopped responding.");
            break;
        }
    }

    auto* dec = static_cast<OpusCustomDecoder*> (
        opusDecoder.load (std::memory_order_acquire));
    if (dec != nullptr)
        opus_custom_decoder_destroy (dec);
    opusDecoder.store (nullptr, std::memory_order_release);
    if (decMode != nullptr)
        opus_custom_mode_destroy (decMode);
}

// ---------------------------------------------------------------------------
// Codec thread: capture ring -> resample -> Opus encode -> UDP
// ---------------------------------------------------------------------------

void JamulusClient::codecThreadEntry()
{
    while (! socketReady.load (std::memory_order_acquire)
           && ! quit.load (std::memory_order_acquire))
        juce::Thread::sleep (5);

    const auto sock = static_cast<SocketType> (udpSocket);
    if (sock == INVALID_SOCKET)
        return;

    int encErr = 0;
    auto* encMode = opus_custom_mode_create (kJamulusSampleRate,
                                             kFrameSizeSamples, &encErr);
    auto* enc = encMode != nullptr
        ? opus_custom_encoder_create (encMode, 2, &encErr)
        : nullptr;
    if (enc != nullptr)
    {
        // Constant bit rate, as upstream (OPUS_SET_VBR (0), complexity 1 for
        // the double-size frame encoder). No OPUS_SET_BITRATE: with CBR and a
        // bitrate set, Opus 1.5's standalone opus_custom_encode() calls
        // ec_enc_shrink() on a null range coder and crashes. Passing the exact
        // coded-byte count to opus_custom_encode() gives the same CBR frame.
        opus_custom_encoder_ctl (enc, OPUS_SET_VBR (0));
        opus_custom_encoder_ctl (enc, OPUS_SET_COMPLEXITY (1));
    }
    opusEncoder.store (enc, std::memory_order_release);

    // Device frames per 48 kHz output frame.
    const double ratioIn = static_cast<double> (settings.sampleRate)
                           / static_cast<double> (kJamulusSampleRate);
    std::array<float, 2> previousInput {};

    std::vector<float> interleaved;
    interleaved.reserve (8192);
    std::vector<float> resampleBuf;
    resampleBuf.reserve (8192);
    std::vector<float> frameFloat;

    // With no audio device running, send silence in real time (one 128-sample
    // frame every ~2.667 ms) to hold the channel. Never pad between the
    // blocks of a running device: that would chop up the player's sound.
    double lastCaptureTime = nowSeconds();
    const double framePeriodSec = kFrameSizeSamples / static_cast<double> (kJamulusSampleRate);
    double nextSilenceTime = 0.0;

    while (! quit.load (std::memory_order_acquire))
    {
        const auto availFrames = captureRing.available();
        if (availFrames > 0)
        {
            const auto toRead = juce::jmin<std::uint32_t> (availFrames, 4096);
            interleaved.resize (static_cast<std::size_t> (toRead) * 2);
            captureRing.read (interleaved.data(), static_cast<int> (toRead));

            // Linear resampling that carries on across blocks: the last input
            // frame of the previous block sits at position -1, and
            // resamplePhaseIn is where the next output frame falls.
            const auto numIn = static_cast<int> (toRead);
            resampleBuf.clear();
            while (resamplePhaseIn < numIn - 1)
            {
                const auto idx = static_cast<int> (std::floor (resamplePhaseIn));
                const auto frac = static_cast<float> (resamplePhaseIn - idx);
                for (std::size_t ch = 0; ch < 2; ++ch)
                {
                    const auto a = idx < 0 ? previousInput[ch]
                                           : interleaved[static_cast<std::size_t> (idx) * 2 + ch];
                    const auto b = interleaved[static_cast<std::size_t> (idx + 1) * 2 + ch];
                    resampleBuf.push_back (a + (b - a) * frac);
                }
                resamplePhaseIn += ratioIn;
            }
            resamplePhaseIn -= numIn;
            previousInput = { interleaved[static_cast<std::size_t> (numIn - 1) * 2],
                              interleaved[static_cast<std::size_t> (numIn - 1) * 2 + 1] };
            lastCaptureTime = nowSeconds();

            pending48k.insert (pending48k.end(), resampleBuf.begin(), resampleBuf.end());
        }

        const auto pendingSamples = static_cast<int> (pending48k.size() / 2);
        const auto nowT = nowSeconds();
        const bool haveFrame = pendingSamples >= kFrameSizeSamples;
        const bool mayPad = ! haveFrame && nowT - lastCaptureTime > 0.25
                         && nowT >= nextSilenceTime;

        if (haveFrame || mayPad)
        {
            // Take exactly one 128-frame block; zero-pad if starving.
            frameFloat.assign (static_cast<std::size_t> (kFrameSizeSamples) * 2, 0.0f);
            const auto take = juce::jmin<int> (kFrameSizeSamples, pendingSamples);
            if (take > 0)
                std::memcpy (frameFloat.data(), pending48k.data(),
                             static_cast<std::size_t> (take) * 2 * sizeof (float));
            pending48k.erase (pending48k.begin(),
                              pending48k.begin() + static_cast<std::ptrdiff_t> (take) * 2);

            for (int i = 0; i < kFrameSizeSamples * 2; ++i)
            {
                const auto v = juce::jlimit (-1.0f, 1.0f, frameFloat[static_cast<std::size_t> (i)]);
                framePcm[static_cast<std::size_t> (i)] =
                    static_cast<std::int16_t> (v * 32767.0f);
            }

            if (enc != nullptr)
            {
                const auto written = opus_custom_encode (
                    enc, framePcm.data(), kFrameSizeSamples,
                    opusOut.data(), codedBytesPerFrame);
                const auto codedLen = written > 0 ? written : 0;
                // Upstream CConvBuf layout: each frame is its coded bytes,
                // then (only once the counter is negotiated) one sequence byte.
                const auto counter = useSequenceCounter.load (std::memory_order_acquire) ? 1 : 0;
                const auto stride = static_cast<std::size_t> (codedBytesPerFrame + counter);
                const auto slot = static_cast<std::size_t> (framesInPacket);
                auto* dst = encodePacket.data() + slot * stride;
                std::memset (dst, 0, static_cast<std::size_t> (codedBytesPerFrame));
                std::memcpy (dst, opusOut.data(),
                             static_cast<std::size_t> (std::min<int> (codedLen, codedBytesPerFrame)));
                if (counter != 0)
                    dst[codedBytesPerFrame] = packetCounter;
                ++packetCounter;
                ++framesInPacket;

                if (framesInPacket >= framesPerPacket)
                {
                    framesInPacket = 0;
                    sendDatagramTo (sock, encodePacket.data(),
                                    static_cast<int> (stride * static_cast<std::size_t> (framesPerPacket)),
                                    serverAddr.data(), serverAddrLen);
                    lastEncodeTime = nowT;
                }
            }

            if (! haveFrame)
                nextSilenceTime = nowT + framePeriodSec;
            else
                nextSilenceTime = nowT; // real data keeps us on schedule
        }

        if (! haveFrame)
            juce::Thread::sleep (1);
    }

    if (enc != nullptr)
        opus_custom_encoder_destroy (enc);
    opusEncoder.store (nullptr, std::memory_order_release);
    if (encMode != nullptr)
        opus_custom_mode_destroy (encMode);
}

// ---------------------------------------------------------------------------
// Browse thread: directory fetch + occupancy ping
// ---------------------------------------------------------------------------

void JamulusClient::browseThreadEntry()
{
    ensureNetwork();
    browseStartMs = juce::Time::getMillisecondCounter();

    sockaddr_storage dirAddr {};
    int dirAddrLen = 0;
    if (! resolveIpv4 (directorySettings.host, directorySettings.port,
                       &dirAddr, dirAddrLen))
    {
        setBrowseStatus ("Could not resolve Jamulus directory "
                         + directorySettings.host + ".");
        browsing.store (false, std::memory_order_release);
        return;
    }

    SocketType sock = INVALID_SOCKET;
    if (! openUdpSocket (sock))
    {
        setBrowseStatus ("Could not create the directory UDP socket.");
        browsing.store (false, std::memory_order_release);
        return;
    }
    int bufsize = 1 << 16;
    setsockopt (sock, SOL_SOCKET, SO_RCVBUF,
                reinterpret_cast<const char*> (&bufsize), sizeof (bufsize));

#if JUCE_WINDOWS
    DWORD timeoutMs = 100;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&timeoutMs), sizeof (timeoutMs));
#else
    timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&tv), sizeof (tv));
#endif

    struct RawEntry
    {
        juce::String host;
        int port { kDefaultPort };
        juce::String name;
        juce::String city;
        int maxClients { 0 };
        bool permanent { false };
        bool hasFull { false };
        float pingMs { -1.0f };
        int userCount { -1 };
    };
    std::unordered_map<juce::String, RawEntry> entries;

    auto sendClmFrame = [&] (SocketType s, const sockaddr_storage* addr, int addrLen,
                             std::uint16_t id, const std::vector<std::uint8_t>& body) {
        const auto frame = buildMessageFrame (id, 0, body);
        sendDatagramTo (s, frame.data(), static_cast<int> (frame.size()), addr, addrLen);
    };

    // Like the official connect dialog: show servers the moment the
    // directory's list arrives, ping each one as soon as it is known, and
    // fill in pings as they come back.
    const auto t0 = juce::Time::getMillisecondCounter();
    juce::int64 firstListMs = 0;
    int reqCount = 0;
    juce::int64 lastReq = 0;
    bool resent = false;
    bool pinged = false;
    bool dirty = false;
    juce::int64 lastPublishMs = 0;

    auto pingEntry = [&] (const RawEntry& e)
    {
        sockaddr_storage sa {};
        int saLen = 0;
        if (! resolveIpv4 (e.host, e.port, &sa, saLen))
            return;
        std::vector<std::uint8_t> body;
        putVal (body, static_cast<std::uint32_t> (juce::Time::getMillisecondCounter() - browseStartMs), 4);
        putVal (body, 0, 1); // 1-byte client count (CLM_PING_MS_WITHNUMCLIENTS)
        sendClmFrame (sock, &sa, saLen, kClmPingMsWithNumClients, body);
        pinged = true;
    };

    auto publish = [&]
    {
        std::vector<ServerInfo> out;
        out.reserve (entries.size());
        for (const auto& [key, e] : entries)
        {
            ServerInfo si;
            si.host = e.host;
            si.port = e.port;
            si.name = e.name;
            si.city = e.city;
            si.maxClients = e.maxClients;
            si.userCount = e.userCount;
            si.pingMs = e.pingMs;
            si.permanent = e.permanent;
            out.push_back (si);
        }
        // Lowest ping first, like the official client's default; servers that
        // have not answered a ping follow, then those registered without a name.
        std::sort (out.begin(), out.end(), [] (const ServerInfo& a, const ServerInfo& b) {
            const bool aPinged = a.pingMs >= 0.0f, bPinged = b.pingMs >= 0.0f;
            if (aPinged != bPinged)
                return aPinged;
            if (a.name.isEmpty() != b.name.isEmpty())
                return b.name.isEmpty();
            if (aPinged && a.pingMs != b.pingMs)
                return a.pingMs < b.pingMs;
            return a.name.compareIgnoreCase (b.name) < 0;
        });
        {
            const std::lock_guard lock (serversMutex);
            serverList = std::move (out);
        }
        dirty = false;
        lastPublishMs = juce::Time::getMillisecondCounter();
    };

    // Full CLM_SERVER_LIST datagrams routinely exceed 4 KB; on Windows a
    // short buffer makes recvfrom fail with WSAEMSGSIZE and drop the list.
    std::vector<std::uint8_t> buf (65536);
    sockaddr_storage from {};
    int fromLen = 0;

    while (! juce::Thread::currentThreadShouldExit())
    {
        const auto now = juce::Time::getMillisecondCounter();
        if (firstListMs != 0 ? now - firstListMs >= 3500 : now - t0 >= 6000)
            break;

        if (dirty && now - lastPublishMs >= 100)
            publish();

        if (firstListMs == 0 && now - lastReq >= 900 && reqCount < 5)
        {
            lastReq = now;
            ++reqCount;
            sendClmFrame (sock, &dirAddr, dirAddrLen, kClmReqServerList, {});
        }

        // One more ping round for servers whose first reply was lost.
        if (firstListMs != 0 && ! resent && now - firstListMs >= 1200)
        {
            resent = true;
            for (const auto& [key, e] : entries)
                pingEntry (e);
        }

        fromLen = 0;
        const auto n = recvDatagramFrom (sock, buf.data(),
                                         static_cast<int> (buf.size()), &from, &fromLen);
        if (n <= 0)
            continue;

        std::uint16_t id = 0;
        std::uint8_t cnt = 0;
        const std::uint8_t* body = nullptr;
        std::size_t bodyLen = 0;
        if (! parseMessageFrame (buf.data(), static_cast<std::size_t> (n),
                                 id, cnt, body, bodyLen))
            continue;

        if (id == kClmServerList || id == kClmRedServerList)
        {
            const bool reduced = (id == kClmRedServerList);
            std::size_t pos = 0;
            while (pos + (reduced ? 7 : 12) <= bodyLen)
            {
                RawEntry e;
                const auto ip = getVal (body, bodyLen, pos, 4);
                e.port = static_cast<int> (getVal (body, bodyLen, pos, 2));
                e.host = ipFromWire (ip);
                // The directory lists itself first as 0.0.0.0:0 (it also
                // hosts a server); substitute the address we queried.
                if (ip == 0)
                {
                    const auto* din = reinterpret_cast<const sockaddr_in*> (&dirAddr);
                    e.host = ipFromWire (ntohl (din->sin_addr.s_addr));
                    if (e.port == 0)
                        e.port = directorySettings.port;
                }
                const auto key = e.host + ":" + juce::String (e.port);

                if (reduced)
                {
                    e.name = getString (body, bodyLen, pos, 1);
                }
                else
                {
                    pos += 2; // country
                    e.maxClients = static_cast<int> (getVal (body, bodyLen, pos, 1));
                    e.permanent = getVal (body, bodyLen, pos, 1) != 0;
                    e.name = getString (body, bodyLen, pos, 2);
                    getString (body, bodyLen, pos, 2); // unused field
                    e.city = getString (body, bodyLen, pos, 2);
                    e.hasFull = true;
                }

                auto it = entries.find (key);
                if (it == entries.end())
                {
                    entries[key] = e;
                    pingEntry (e);
                }
                else
                {
                    if (e.hasFull || ! it->second.hasFull)
                    {
                        if (e.name.isNotEmpty())  it->second.name = e.name;
                        if (e.city.isNotEmpty())  it->second.city = e.city;
                        if (e.maxClients > 0)     it->second.maxClients = e.maxClients;
                        it->second.permanent = it->second.permanent || e.permanent;
                        it->second.hasFull = it->second.hasFull || e.hasFull;
                    }
                }
            }
            if (firstListMs == 0)
                firstListMs = juce::Time::getMillisecondCounter();
            dirty = true;
        }
        else if (id == kClmPingMsWithNumClients)
        {
            std::size_t pos = 0;
            const auto sentMs = static_cast<juce::int64> (getVal (body, bodyLen, pos, 4));
            const auto numClients = static_cast<int> (getVal (body, bodyLen, pos, 1));
            // Take the time after the (up to 100 ms) blocking receive, not the
            // loop-top "now", or round trips read short or even negative.
            const auto elapsed = static_cast<juce::int64> (
                juce::Time::getMillisecondCounter() - browseStartMs);
            const auto rtt = static_cast<float> (elapsed - sentMs);
            if (rtt < 0.0f || rtt > 60000.0f)
                continue;

            const auto* fin = reinterpret_cast<const sockaddr_in*> (&from);
            const auto hostIp = ipFromWire (ntohl (fin->sin_addr.s_addr));
            const auto port = static_cast<int> (ntohs (fin->sin_port));
            const auto key = hostIp + ":" + juce::String (port);
            auto it = entries.find (key);
            if (it != entries.end())
            {
                it->second.port = port;
                // Keep the best of the repeated pings, like a min-RTT probe.
                if (it->second.pingMs < 0.0f || rtt < it->second.pingMs)
                    it->second.pingMs = rtt;
                it->second.userCount = numClients;
                dirty = true;
            }
        }
    }

    closeSocketFd (sock);
    publish();
    browsing.store (false, std::memory_order_release);
    setBrowseStatus ("Jamulus directory: " + juce::String (serverList.size())
                     + " servers" + (pinged ? " (pinged)" : "") + ".");
}

// ---------------------------------------------------------------------------
// Public queries / controls
// ---------------------------------------------------------------------------

std::vector<JamulusClient::PeerInfo> JamulusClient::getPeers() const
{
    std::vector<PeerInfo> out;
    const std::lock_guard lock (peersMutex);
    out.reserve (peers.size());
    const auto myId = myChannelId.load();
    for (const auto& [id, p] : peers)
    {
        PeerInfo pi;
        pi.channelId = id;
        pi.userName = p.userName;
        pi.city = p.city;
        pi.instrument = p.instrument;
        pi.country = countryForWireCode (p.country);
        pi.skillLevel = p.skillLevel;
        pi.level = p.level;
        pi.self = (id == myId);
        out.push_back (pi);
    }
    return out;
}

std::vector<JamulusClient::ServerInfo> JamulusClient::getServers() const
{
    const std::lock_guard lock (serversMutex);
    return serverList;
}

void JamulusClient::sendChat (const juce::String& text)
{
    if (! active.load (std::memory_order_acquire) || ! joined.load())
        return;
    std::vector<std::uint8_t> body;
    putString (body, text.trim(), 2);
    queueMessage (kMessChatText, body);
}

void JamulusClient::setPeerMix (const std::unordered_map<int, float>& gains,
                               const std::unordered_map<int, float>& pans)
{
    {
        const std::lock_guard lock (mixMutex);
        peerGains = gains;
        peerPans = pans;
        mixDirty = true;
    }
}

// ---------------------------------------------------------------------------
// Audio endpoint (device thread — no allocation, no blocking)
// ---------------------------------------------------------------------------

void JamulusClient::audioInputAvailable (const float* left,
                                         const float* right,
                                         int numSamples) noexcept
{
    if (! active.load (std::memory_order_acquire) || numSamples <= 0)
        return;

    constexpr int kChunk = 512;
    float buf[kChunk * 2];
    int done = 0;
    while (done < numSamples)
    {
        const auto n = juce::jmin (kChunk, numSamples - done);
        for (int i = 0; i < n; ++i)
        {
            const auto l = left != nullptr ? left[done + i] : 0.0f;
            const auto r = right != nullptr ? right[done + i] : 0.0f;
            buf[static_cast<std::size_t> (i) * 2]     = l;
            buf[static_cast<std::size_t> (i) * 2 + 1] = r;
        }
        // If the ring is full, drop the oldest samples to stay live.
        const auto avail = captureRing.available();
        if (avail + static_cast<std::uint32_t> (n) > captureRing.capacity())
        {
            const auto excess = juce::jmin<std::uint32_t> (
                avail + static_cast<std::uint32_t> (n) - captureRing.capacity(), avail);
            if (excess > 0)
                captureRing.r.fetch_add (excess, std::memory_order_acq_rel);
        }
        captureRing.write (buf, n);
        done += n;
    }
}

void JamulusClient::audioOutputRequested (float* left,
                                          float* right,
                                          int numSamples) noexcept
{
    if (left == nullptr || right == nullptr || numSamples <= 0)
        return;

    // The buffers already hold the local monitor: only ever add to them.
    if (! active.load (std::memory_order_acquire))
        return;

    // 48 kHz server frames consumed per device sample.
    const double step = static_cast<double> (kJamulusSampleRate)
                        / static_cast<double> (settings.sampleRate);
    const auto start = playbackRing.readPos();
    const auto available = static_cast<int> (playbackRing.available());
    const auto needed = static_cast<int> (resamplePhaseOut + numSamples * step) + 2;
    auto skipped = 0;

    if (! playing)
    {
        // Wait for this block plus a margin for network jitter, and drop
        // anything older so the delay starts out as short as intended.
        if (available < needed + playMarginFrames)
            return;
        playing = true;
        skipped = available - needed - playMarginFrames;
        playMinSpare = (std::numeric_limits<int>::max)();
        playWindowFrames = 0;
    }
    else if (available < needed)
    {
        // Ran dry: buffer up again with a little more margin.
        playMarginFrames = juce::jmin (playMarginFrames + kFrameSizeSamples, 24 * kFrameSizeSamples);
        playing = false;
        return;
    }

    auto position = static_cast<std::uint32_t> (start + static_cast<std::uint32_t> (skipped));
    for (int i = 0; i < numSamples; ++i)
    {
        float a[2], b[2];
        playbackRing.peekPair (position, a, b);
        const auto frac = static_cast<float> (resamplePhaseOut);
        left[i]  += a[0] + (b[0] - a[0]) * frac;
        right[i] += a[1] + (b[1] - a[1]) * frac;

        resamplePhaseOut += step;
        while (resamplePhaseOut >= 1.0)
        {
            resamplePhaseOut -= 1.0;
            ++position;
        }
    }

    // The two sound cards' clocks drift apart. If the queue never got short
    // during the last two seconds, drop the surplus delay in one step.
    const auto consumed = static_cast<int> (position - start);
    playMinSpare = juce::jmin (playMinSpare, available - consumed);
    playWindowFrames += consumed;
    if (playWindowFrames >= 2 * kJamulusSampleRate)
    {
        if (playMinSpare > playMarginFrames + 4 * kFrameSizeSamples)
            position += static_cast<std::uint32_t> (playMinSpare - playMarginFrames);
        playMinSpare = (std::numeric_limits<int>::max)();
        playWindowFrames = 0;
    }

    playbackRing.r.store (position, std::memory_order_release);
}
