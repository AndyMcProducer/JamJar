#include "SonobusClient.h"

#include "aoo/aoo_net.hpp"

#if USE_CODEC_OPUS
 #include "aoo/aoo_opus.h"
#else
 #include "aoo/aoo_pcm.h"
#endif

#include <algorithm>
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
 #include <unistd.h>
 #include <errno.h>
#endif

namespace
{

constexpr int kUdpBufferSize = 1 << 20;   // 1 MiB, matches Sonobus
constexpr int kMaxBlockSamples = 16384;   // per channel scratch capacity
constexpr int kOpusPacketSize = 600;
constexpr int kBufferSizeMs = 40;
constexpr int kInvalidSocket = -1;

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

SocketType openUdpSocket (std::intptr_t& out)
{
    const auto s = ::socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    out = static_cast<std::intptr_t> (s);
    return s;
}

int socketErrorCode()
{
    return WSAGetLastError();
}

bool isTimeoutError (int err)
{
    return err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
}

void closeSocketFd (SocketType s)
{
    if (s != INVALID_SOCKET)
        ::closesocket (s);
}

int sendDatagram (SocketType s, const char* data, int32_t n,
                  const sockaddr* addr, int addrLen)
{
    const auto sent = ::sendto (s, data, n, 0, addr, addrLen);
    return sent < 0 ? -1 : static_cast<int32_t> (sent);
}

int recvDatagram (SocketType s, char* buf, int32_t capacity,
                  sockaddr_storage* from, int* fromLen)
{
    socklen_t len = sizeof (sockaddr_storage);
    const auto n = ::recvfrom (s, buf, capacity, 0,
                               reinterpret_cast<sockaddr*> (from), &len);
    *fromLen = static_cast<int32_t> (len);
    return n < 0 ? -1 : static_cast<int32_t> (n);
}

int sockaddrLength (const sockaddr* addr)
{
    if (addr->sa_family == AF_INET)
        return static_cast<int> (sizeof (sockaddr_in));
#if defined (AF_INET6)
    if (addr->sa_family == AF_INET6)
        return static_cast<int> (sizeof (sockaddr_in6));
#endif
    return static_cast<int> (sizeof (sockaddr));
}

#else
using SocketType = int;
constexpr SocketType INVALID_SOCKET = -1;   // POSIX spelling of the Winsock name

void ensureNetwork() {}

SocketType openUdpSocket (std::intptr_t& out)
{
    const auto s = ::socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    out = s;
    return s;
}

int socketErrorCode()
{
    return errno;
}

bool isTimeoutError (int err)
{
    return err == EAGAIN || err == EWOULDBLOCK;
}

void closeSocketFd (SocketType s)
{
    if (s >= 0)
        ::close (s);
}

int sendDatagram (SocketType s, const char* data, int32_t n,
                  const sockaddr* addr, int addrLen)
{
    const auto sent = ::sendto (s, data, n, 0, addr, addrLen);
    return sent < 0 ? -1 : static_cast<int32_t> (sent);
}

int recvDatagram (SocketType s, char* buf, int32_t capacity,
                  sockaddr_storage* from, int* fromLen)
{
    socklen_t len = sizeof (sockaddr_storage);
    const auto n = ::recvfrom (s, buf, capacity, 0,
                               reinterpret_cast<sockaddr*> (from), &len);
    *fromLen = static_cast<int32_t> (len);
    return n < 0 ? -1 : static_cast<int32_t> (n);
}

int sockaddrLength (const sockaddr* addr)
{
    if (addr->sa_family == AF_INET)
        return static_cast<int> (sizeof (sockaddr_in));
#if defined (AF_INET6)
    if (addr->sa_family == AF_INET6)
        return static_cast<int> (sizeof (sockaddr_in6));
#endif
    return static_cast<int> (sizeof (sockaddr));
}
#endif

// Diagnostics for the aoonet peer handshake: every client event is appended
// to a log file so UDP hole-punch failures are visible without a debugger.
void logSonobusEvent (const juce::String& text)
{
    static const juce::File logFile = []
    {
        return juce::File::getSpecialLocation (juce::File::tempDirectory)
                   .getChildFile ("jamjar-sonobus.log");
    }();
    logFile.appendText (juce::Time::getCurrentTime().toString (true, true, true)
                        + " " + text + "\n");
}

// PeerEndpoint::addr stores a sockaddr_storage in aligned opaque storage.
inline sockaddr_storage* endpointStorage (SonobusClient::PeerEndpoint& e)
{
    return reinterpret_cast<sockaddr_storage*> (e.addr.data());
}

inline const sockaddr_storage* endpointStorage (const SonobusClient::PeerEndpoint& e)
{
    return reinterpret_cast<const sockaddr_storage*> (e.addr.data());
}

inline const sockaddr* endpointSockaddr (const SonobusClient::PeerEndpoint& e)
{
    return reinterpret_cast<const sockaddr*> (endpointStorage (e));
}

bool endpointEquals (const SonobusClient::PeerEndpoint& e,
                     const sockaddr* addr, int len)
{
    const auto* stored = endpointSockaddr (e);
    if (stored->sa_family != addr->sa_family || e.addrLen != len)
        return false;
    return std::memcmp (endpointStorage (e), addr,
                        static_cast<size_t> (juce::jmin (e.addrLen, len))) == 0;
}

juce::String endpointToString (const SonobusClient::PeerEndpoint& e)
{
    const auto* stored = endpointStorage (e);
    char host[INET6_ADDRSTRLEN] {};
    juce::String port;

    if (stored->ss_family == AF_INET)
    {
        const auto* in = reinterpret_cast<const sockaddr_in*> (stored);
        if (inet_ntop (AF_INET, &in->sin_addr, host, sizeof (host)) == nullptr)
            return {};
        port = juce::String (ntohs (in->sin_port));
    }
#if defined (AF_INET6)
    else if (stored->ss_family == AF_INET6)
    {
        const auto* in6 = reinterpret_cast<const sockaddr_in6*> (stored);
        if (inet_ntop (AF_INET6, &in6->sin6_addr, host, sizeof (host)) == nullptr)
            return {};
        return juce::String ("[") + juce::String (host) + "]:"
               + juce::String (ntohs (in6->sin6_port));
    }
#endif
    else
    {
        return {};
    }

    return juce::String (host) + ":" + port;
}


// ---------------------------------------------------------------------------
// SonoBus chat: OSC "/sb/chat" s:group s:from s:targets s:tags s:message,
// sent peer to peer over the audio socket (SonobusAudioProcessor::
// sendChatEvent / handleOtherMessage upstream). targets is a "|"-joined list
// of user names; empty means everyone.
// ---------------------------------------------------------------------------

constexpr const char* kSbChatAddress = "/sb/chat";

void appendOscString (std::vector<char>& out, const juce::String& text)
{
    const auto* utf8 = text.toRawUTF8();
    const auto len = std::strlen (utf8);
    out.insert (out.end(), utf8, utf8 + len);
    // NUL terminator, then pad to a multiple of 4 bytes.
    const auto padded = (len / 4 + 1) * 4;
    out.insert (out.end(), padded - len, '\0');
}

std::vector<char> buildSbChat (const juce::String& group, const juce::String& from,
                               const juce::String& message)
{
    std::vector<char> out;
    appendOscString (out, kSbChatAddress);
    appendOscString (out, ",sssss");
    appendOscString (out, group);
    appendOscString (out, from);
    appendOscString (out, {});   // targets: everyone
    appendOscString (out, {});   // tags
    appendOscString (out, message);
    return out;
}

// Reads one padded OSC string at pos; false if it runs off the end.
bool readOscString (const char* data, int32_t size, int32_t& pos, juce::String& out)
{
    if (pos >= size)
        return false;
    const auto* start = data + pos;
    const auto* end = static_cast<const char*> (std::memchr (start, 0, static_cast<size_t> (size - pos)));
    if (end == nullptr)
        return false;
    const auto len = static_cast<int32_t> (end - start);
    out = juce::String::fromUTF8 (start, len);
    pos += (len / 4 + 1) * 4;
    return pos <= size;
}

bool isSbChat (const char* data, int32_t size)
{
    return size >= 12 && std::memcmp (data, "/sb/chat\0", 9) == 0;
}

// Parses "/sb/chat" into from + message; false if malformed.
bool parseSbChat (const char* data, int32_t size, juce::String& from, juce::String& message)
{
    int32_t pos = 0;
    juce::String address, tags, group, targets, chatTags;
    if (! readOscString (data, size, pos, address) || address != kSbChatAddress)
        return false;
    if (! readOscString (data, size, pos, tags) || ! tags.startsWith (",sssss"))
        return false;
    return readOscString (data, size, pos, group)
        && readOscString (data, size, pos, from)
        && readOscString (data, size, pos, targets)
        && readOscString (data, size, pos, chatTags)
        && readOscString (data, size, pos, message);
}

} // namespace

// ---------------------------------------------------------------------------
// Thread wrappers
// ---------------------------------------------------------------------------

class SonobusClient::ClientThread final : public juce::Thread
{
public:
    explicit ClientThread (SonobusClient* owner)
        : juce::Thread ("SonobusAoonetClient"), owner (owner) {}

    void run() override
    {
        if (owner->client != nullptr)
            owner->client->run();
    }

    SonobusClient* owner;
};

class SonobusClient::NetThread final : public juce::Thread
{
public:
    explicit NetThread (SonobusClient* owner)
        : juce::Thread ("SonobusNet"), owner (owner) {}

    void run() override
    {
        owner->netThreadEntry (this);
    }

    SonobusClient* owner;
};

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

SonobusClient::SonobusClient()
{
    ensureAooInitialized();
}

SonobusClient::~SonobusClient()
{
    leaveRoom();
}

void SonobusClient::ensureAooInitialized()
{
    static std::once_flag flag;
    std::call_once (flag, [] { aoo_initialize(); });
}

void SonobusClient::normaliseSettings()
{
    serverHost = settings.serverHost.trim();
    serverPort = settings.serverPort;

    if (serverHost.isEmpty())
        serverHost = "aoo.sonobus.net";
    if (serverPort <= 0 || serverPort > 65535)
        serverPort = 10998;
    if (settings.sampleRate <= 0)
        settings.sampleRate = 48000;
    if (settings.blockSize <= 0)
        settings.blockSize = 512;
    if (settings.channels < 1 || settings.channels > 2)
        settings.channels = 2;
    if (settings.opusBitrate <= 0)
        settings.opusBitrate = 64000;
}

bool SonobusClient::openTransport()
{
    ensureNetwork();

    udpSocket = kInvalidSocket;
    openUdpSocket (udpSocket);
    const auto sock = static_cast<SocketType> (udpSocket);
    if (sock == INVALID_SOCKET)
    {
        setStatusDetail ("Could not create the Sonobus UDP socket.");
        return false;
    }

    int bufsize = kUdpBufferSize;
    setsockopt (sock, SOL_SOCKET, SO_RCVBUF,
                reinterpret_cast<const char*> (&bufsize), sizeof (bufsize));
    setsockopt (sock, SOL_SOCKET, SO_SNDBUF,
                reinterpret_cast<const char*> (&bufsize), sizeof (bufsize));

    sockaddr_in bindAddr {};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = htonl (INADDR_ANY);
    bindAddr.sin_port = 0;
    if (::bind (sock, reinterpret_cast<sockaddr*> (&bindAddr),
                sizeof (bindAddr)) != 0)
    {
        closeSocketFd (sock);
        udpSocket = kInvalidSocket;
        setStatusDetail ("Could not bind the Sonobus UDP socket.");
        return false;
    }

    socklen_t bindLen = sizeof (bindAddr);
    sockaddr_in boundAddr {};
    getsockname (sock, reinterpret_cast<sockaddr*> (&boundAddr), &bindLen);
    const int udpPort = ntohs (boundAddr.sin_port);
    logSonobusEvent ("udp socket bound port=" + juce::String (udpPort));

    // The first argument is the opaque user pointer handed back to
    // udpSendFn — it must be `this`, not the raw socket handle.
    client = aoonet_client_new (this,
                                &SonobusClient::udpSendFn,
                                udpPort);
    if (client == nullptr)
    {
        closeSocketFd (sock);
        udpSocket = kInvalidSocket;
        setStatusDetail ("Could not create the aoonet client.");
        return false;
    }

    // Blind-invite sink for remote sources addressed to source id 0.
    dummySource.reset (aoo::isource::create (0));
    if (dummySource != nullptr)
    {
        dummySource->setup (settings.sampleRate, settings.blockSize, 1);
        dummySource->set_buffersize (kBufferSizeMs);
        dummySource->set_packetsize (kOpusPacketSize);
    }

    silenceBuffer.assign (kMaxBlockSamples, 0.0f);

    quit.store (false, std::memory_order_release);

    clientThread = std::make_unique<ClientThread> (this);
    clientThread->startThread();

    netThread = std::make_unique<NetThread> (this);
    netThread->startThread();

    // The aoonet password is the server account password, distinct from the
    // group password. Public sonobus.net deployments accept an empty one.
    client->connect (serverHost.toRawUTF8(), serverPort,
                     settings.username.toRawUTF8(), "");

    return true;
}

void SonobusClient::joinRoom (JoinSettings newSettings)
{
    // Keep the group list on screen across the join (leaveRoom clears it);
    // the watch below keeps it current while in the group.
    std::map<juce::String, int> keptGroups;
    {
        const std::lock_guard lock (publicGroupsMutex);
        keptGroups = publicGroups;
    }

    leaveRoom();

    {
        const std::lock_guard lock (publicGroupsMutex);
        publicGroups = std::move (keptGroups);
    }

    settings = std::move (newSettings);
    normaliseSettings();
    groupName = settings.group.trim();
    browsing.store (false, std::memory_order_release);

    if (groupName.isEmpty())
    {
        setStatusDetail ("Sonobus group name is empty.");
        return;
    }

    if (! openTransport())
        return;

    // The server only accepts group operations after login completes, so the
    // join is deferred to the CONNECT_EVENT in clientEventHandler. Watch the
    // public groups too, like SonoBus does while connected.
    pendingJoin.store (true, std::memory_order_release);
    pendingWatch.store (true, std::memory_order_release);

    active.store (true, std::memory_order_release);
    setStatusDetail ("Connecting to " + serverHost + ":" + juce::String (serverPort)
                     + " and joining group '" + groupName + "'…");
}

void SonobusClient::browsePublicGroups (JoinSettings newSettings)
{
    leaveRoom();

    settings = std::move (newSettings);
    normaliseSettings();
    groupName.clear();

    {
        const std::lock_guard lock (publicGroupsMutex);
        publicGroups.clear();
    }

    if (! openTransport())
        return;

    // Deferred until login completes — see pendingWatch in clientEventHandler.
    pendingWatch.store (true, std::memory_order_release);

    browsing.store (true, std::memory_order_release);
    active.store (true, std::memory_order_release);
    setStatusDetail ("Browsing public Sonobus groups on " + serverHost
                     + ":" + juce::String (serverPort) + "…");
}

void SonobusClient::sendChat (const juce::String& text)
{
    if (! active.load (std::memory_order_acquire) || udpSocket == kInvalidSocket)
        return;
    const auto packet = buildSbChat (groupName, settings.username, text);
    const std::lock_guard lock (peersMutex);
    for (const auto& peer : peers)
        endpointReply (&peer->endpoint, packet.data(), static_cast<int32_t> (packet.size()));
}

void SonobusClient::leaveRoom()
{
    quit.store (true, std::memory_order_release);
    active.store (false, std::memory_order_release);
    browsing.store (false, std::memory_order_release);
    pendingJoin.store (false, std::memory_order_release);
    pendingWatch.store (false, std::memory_order_release);

    {
        const std::lock_guard lock (publicGroupsMutex);
        publicGroups.clear();
    }

    if (client != nullptr)
    {
        client->quit();
        client->disconnect();
    }

    if (clientThread != nullptr)
    {
        clientThread->signalThreadShouldExit();
        clientThread->stopThread (3000);
        clientThread.reset();
    }

    if (netThread != nullptr)
    {
        netThread->signalThreadShouldExit();
        netThread->stopThread (3000);
        netThread.reset();
    }

    // The aoonet client must be freed after its run() thread has exited.
    if (client != nullptr)
    {
        aoonet_client_free (client);
        client = nullptr;
    }

    teardownPeers();

    dummySource.reset();

    if (udpSocket != kInvalidSocket)
    {
        closeSocketFd (static_cast<SocketType> (udpSocket));
        udpSocket = kInvalidSocket;
    }

    groupName = juce::String();
    serverHost = juce::String();
    serverPort = 10998;
    setStatusDetail ({});
}

// ---------------------------------------------------------------------------
// Network thread: UDP receive + aoo send/event pumping
// ---------------------------------------------------------------------------

void SonobusClient::netThreadEntry (juce::Thread* thread)
{
    const auto sock = static_cast<SocketType> (udpSocket);

    // Small receive timeout so threadShouldExit is noticed promptly.
#if JUCE_WINDOWS
    DWORD timeoutMs = 20;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&timeoutMs), sizeof (timeoutMs));
#else
    timeval tv {};
    tv.tv_sec = 0;
    tv.tv_usec = 20 * 1000;
    setsockopt (sock, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*> (&tv), sizeof (tv));
#endif

    char buffer[2048];

    while (! thread->threadShouldExit())
    {
        sockaddr_storage from {};
        int fromLen = 0;
        const auto n = recvDatagram (sock, buffer, sizeof (buffer), &from, &fromLen);
        if (n > 0)
        {
            dispatchDatagram (buffer, n, &from, fromLen);
        }
        else if (n < 0 && ! isTimeoutError (socketErrorCode()))
        {
            setStatusDetail ("Sonobus UDP receive error "
                             + juce::String (socketErrorCode()));
        }

        // Pump pending OSC replies and events for the aoonet client.
        if (client != nullptr)
        {
            client->send();
            client->handle_events (&SonobusClient::clientEventHandler, this);
        }

        // Pump per-peer stream events and flush their reply queues.
        {
            const std::lock_guard lock (peersMutex);
            for (const auto& peer : peers)
            {
                if (peer->sink != nullptr)
                {
                    peer->sink->send();
                    peer->sink->handle_events (&SonobusClient::peerSinkEventHandler,
                                               peer.get());
                }
                if (peer->source != nullptr)
                {
                    peer->source->send();
                    peer->source->handle_events (&SonobusClient::peerSourceEventHandler,
                                                 peer.get());
                }
            }
        }

        if (dummySource != nullptr)
        {
            dummySource->send();
            // user == nullptr: the handler resolves the peer via the event
            // endpoint (this call is outside peersMutex on purpose).
            dummySource->handle_events (&SonobusClient::peerSourceEventHandler,
                                        nullptr);
        }
    }
}

void SonobusClient::dispatchDatagram (const char* data, int32_t size,
                                      const void* fromVoid, int fromLen)
{
    const auto* from = static_cast<const sockaddr*> (fromVoid);

    int32_t type = AOO_TYPE_SINK;
    int32_t id = 0;

    if (aoo_parse_pattern (data, size, &type, &id) > 0)
    {
        if (type == AOO_TYPE_SINK)
        {
            // Addressed to one of our sinks. AOO_ID_NONE means compact
            // broadcast data — offer it to every peer sink.
            const std::lock_guard lock (peersMutex);
            for (const auto& peer : peers)
            {
                if (peer->sink == nullptr)
                    continue;
                if (id != AOO_ID_NONE && id != peer->ourId)
                    continue;
                if (peer->sink->handle_message (data, size,
                                                &peer->endpoint,
                                                &SonobusClient::endpointReply) != 0)
                {
                    break;
                }
            }
            return;
        }

        // AOO_TYPE_SOURCE: addressed to one of our send sources. Resolve the
        // sending peer first so its stable endpoint can be passed through —
        // aoo echoes it back in events as the remote endpoint identity.
        Peer* sender = findPeerByEndpoint (from, fromLen);
        void* endpoint = sender != nullptr ? static_cast<void*> (&sender->endpoint) : nullptr;

        if (id == AOO_ID_WILDCARD || id == 0)
        {
            if (dummySource != nullptr && endpoint != nullptr)
                dummySource->handle_message (data, size, endpoint,
                                             &SonobusClient::endpointReply);
        }
        {
            const std::lock_guard lock (peersMutex);
            for (const auto& peer : peers)
            {
                if (peer->source == nullptr)
                    continue;
                if (id != AOO_ID_WILDCARD && id != peer->ourId)
                    continue;
                peer->source->handle_message (data, size, endpoint,
                                              &SonobusClient::endpointReply);
                if (id != AOO_ID_WILDCARD)
                    break;
            }
        }
        return;
    }

    // SonoBus's own peer messages ("/sb/..."): only chat is handled.
    if (isSbChat (data, size))
    {
        juce::String sender, message;
        if (parseSbChat (data, size, sender, message) && message.isNotEmpty() && onChat)
        {
            // Trust the known peer's name over the packet's "from" field.
            if (const auto* peer = findPeerByEndpoint (from, fromLen))
                if (peer->userName.isNotEmpty())
                    sender = peer->userName;
            ChatMessage m;
            m.sender = sender;
            m.text = message;
            onChat (m);
        }
        return;
    }

    int32_t netType = 0;
    if (aoonet_parse_pattern (data, size, &netType) > 0
        && (netType == AOO_TYPE_CLIENT || netType == AOO_TYPE_PEER))
    {
        logSonobusEvent ("rx aoonet netType=" + juce::String (netType)
                         + " bytes=" + juce::String (size));
        if (client != nullptr)
            client->handle_message (data, size, const_cast<void*> (fromVoid));
    }
}

// ---------------------------------------------------------------------------
// aoonet client events (PEER_JOIN / PEER_LEAVE / errors)
// ---------------------------------------------------------------------------

int32_t SonobusClient::clientEventHandler (void* user,
                                           const aoo_event** events, int32_t n)
{
    auto* self = static_cast<SonobusClient*> (user);

    for (int32_t i = 0; i < n; ++i)
    {
        const auto* ev = events[i];
        if (ev == nullptr)
            continue;

        logSonobusEvent ("aoonet event type=" + juce::String (ev->type));

        switch (ev->type)
        {
            case AOONET_CLIENT_ERROR_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_event*> (ev);
                self->setStatusDetail (e->errormsg != nullptr
                                       ? juce::String::fromUTF8 (e->errormsg)
                                       : "aoonet client error");
                self->active.store (false, std::memory_order_release);
                self->browsing.store (false, std::memory_order_release);
                self->pendingJoin.store (false, std::memory_order_release);
                self->pendingWatch.store (false, std::memory_order_release);
                if (self->onConnectionLost)
                    self->onConnectionLost();
                break;
            }
            case AOONET_CLIENT_DISCONNECT_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_event*> (ev);
                // result == 1 is a user-initiated disconnect (leaveRoom);
                // result == 0 is an unexpected drop and needs recovery.
                if (e != nullptr && e->result == 0)
                {
                    self->setStatusDetail (e->errormsg != nullptr
                                           ? juce::String::fromUTF8 (e->errormsg)
                                           : "Disconnected from the Sonobus server.");
                    self->active.store (false, std::memory_order_release);
                    self->browsing.store (false, std::memory_order_release);
                    self->pendingJoin.store (false, std::memory_order_release);
                    self->pendingWatch.store (false, std::memory_order_release);
                    if (self->onConnectionLost)
                        self->onConnectionLost();
                }
                break;
            }
            case AOONET_CLIENT_CONNECT_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_event*> (ev);
                self->setStatusDetail ("Connected to " + self->serverHost
                                       + ":" + juce::String (self->serverPort)
                                       + (self->browsing.load() ? "." : ", joining group '"
                                                                + self->groupName + "'…"));

                // Login succeeded — now safe to send group operations.
                if (e->result > 0 && self->client != nullptr)
                {
                    if (self->pendingWatch.exchange (false))
                        self->client->group_watch_public (true);
                    if (self->pendingJoin.exchange (false)
                        && ! self->groupName.isEmpty())
                    {
                        self->client->group_join (self->groupName.toRawUTF8(),
                                                  self->settings.password.toRawUTF8(),
                                                  self->settings.publicRoom);
                    }
                }
                else
                {
                    // Connect or login failed — aoonet does not always follow
                    // this with a DISCONNECT event, so recover here too.
                    self->active.store (false, std::memory_order_release);
                    self->browsing.store (false, std::memory_order_release);
                    self->pendingJoin.store (false, std::memory_order_release);
                    self->pendingWatch.store (false, std::memory_order_release);
                    if (self->onConnectionLost)
                        self->onConnectionLost();
                }
                break;
            }
            case AOONET_CLIENT_GROUP_JOIN_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_group_event*> (ev);
                if (e->result > 0 && e->name != nullptr)
                {
                    self->setStatusDetail ("Joined Sonobus group '"
                                           + juce::String::fromUTF8 (e->name) + "'.");
                }
                else
                {
                    // Rejected group join (bad name/password) — the aoonet
                    // link stays up but no group means no peers, so treat it
                    // as a failed session rather than a connected room.
                    if (e != nullptr && e->errormsg != nullptr)
                        self->setStatusDetail (juce::String::fromUTF8 (e->errormsg));
                    else
                        self->setStatusDetail ("The Sonobus group join was rejected.");
                    self->active.store (false, std::memory_order_release);
                    self->browsing.store (false, std::memory_order_release);
                    if (self->onConnectionLost)
                        self->onConnectionLost();
                }
                break;
            }
            case AOONET_CLIENT_GROUP_PUBLIC_ADD_EVENT:
            case AOONET_CLIENT_GROUP_PUBLIC_DEL_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_group_event*> (ev);
                if (e->name != nullptr)
                {
                    const auto name = juce::String::fromUTF8 (e->name);
                    const std::lock_guard lock (self->publicGroupsMutex);
                    if (ev->type == AOONET_CLIENT_GROUP_PUBLIC_ADD_EVENT)
                        self->publicGroups[name] = e->result;
                    else
                        self->publicGroups.erase (name);
                }
                break;
            }
            case AOONET_CLIENT_PEER_PREJOIN_EVENT:
            case AOONET_CLIENT_PEER_JOINFAIL_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_peer_event*> (ev);
                const auto who = e->user != nullptr
                                 ? juce::String::fromUTF8 (e->user)
                                 : juce::String ("unknown");
                logSonobusEvent ((ev->type == AOONET_CLIENT_PEER_PREJOIN_EVENT
                                      ? "peer prejoin " : "peer joinfail ") + who);
                if (ev->type == AOONET_CLIENT_PEER_PREJOIN_EVENT)
                {
                    self->setStatusDetail ("Peer '" + who
                                           + "' found — establishing UDP link…");
                }
                else
                {
                    self->setStatusDetail ("Couldn't reach peer '" + who
                                           + "' over UDP (hole-punch timed out).");
                }
                break;
            }
            case AOONET_CLIENT_PEER_JOIN_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_peer_event*> (ev);
                if (e->address == nullptr || e->length <= 0)
                    break;

                const auto* addr = static_cast<const sockaddr*> (e->address);
                const int addrLen = static_cast<int> (e->length);

                if (self->findPeerByEndpoint (addr, addrLen) != nullptr)
                    break;

                auto peer = std::make_unique<SonobusClient::Peer>();
                peer->ourId = self->allocatePeerId();
                peer->userName = e->user != nullptr
                                 ? juce::String::fromUTF8 (e->user) : juce::String();
                peer->groupName = e->group != nullptr
                                  ? juce::String::fromUTF8 (e->group) : self->groupName;
                peer->endpoint.owner = self;
                peer->endpoint.addrLen = juce::jmin (
                    addrLen, static_cast<int> (SonobusClient::PeerEndpoint::storageSize));
                std::memcpy (peer->endpoint.addr.data(), addr,
                             static_cast<size_t> (peer->endpoint.addrLen));

                // Receive path: one sink per peer handles every remote source
                // (Sonobus runs several Opus streams per peer).
                peer->sink.reset (aoo::isink::create (peer->ourId));
                // Send path: one source per peer; its id equals the sink id so
                // the symmetric invite handshake resolves correctly.
                peer->source.reset (aoo::isource::create (peer->ourId));

                if (peer->sink != nullptr)
                {
                    // Accept up to maxChannels so multichannel Sonobus
                    // streams aren't truncated; audioOutputRequested folds
                    // them down to stereo for the output mix.
                    peer->sink->setup (self->settings.sampleRate,
                                       self->settings.blockSize,
                                       maxChannels);
                    peer->sink->set_buffersize (kBufferSizeMs);
                    peer->sink->set_packetsize (kOpusPacketSize);

                    int32_t flags = AOO_PROTOCOL_FLAG_COMPACT_DATA;
                    peer->sink->set_option (aoo_opt_protocol_flags,
                                            &flags, sizeof (flags));
                }
                if (peer->source != nullptr)
                {
                    peer->source->setup (self->settings.sampleRate,
                                         self->settings.blockSize,
                                         self->settings.channels);
                    peer->source->set_buffersize (kBufferSizeMs);
                    peer->source->set_packetsize (kOpusPacketSize);

                    // Stereo Opus, music-optimized, low-delay — the same
                    // shape Sonobus advertises for its main source. Falls
                    // back to float32 PCM when libopus is unavailable.
#if USE_CODEC_OPUS
                    aoo_format_opus fmt {};
                    fmt.header.codec = AOO_CODEC_OPUS;
                    fmt.header.nchannels = self->settings.channels;
                    fmt.header.samplerate = self->settings.sampleRate;
                    fmt.header.blocksize = self->settings.blockSize;
                    fmt.bitrate = self->settings.opusBitrate * self->settings.channels;
                    fmt.complexity = 10;
                    fmt.signal_type = OPUS_SIGNAL_MUSIC;
                    fmt.application_type = OPUS_APPLICATION_RESTRICTED_LOWDELAY;
#else
                    aoo_format_pcm fmt {};
                    fmt.header.codec = AOO_CODEC_PCM;
                    fmt.header.nchannels = self->settings.channels;
                    fmt.header.samplerate = self->settings.sampleRate;
                    fmt.header.blocksize = self->settings.blockSize;
                    fmt.bitdepth = AOO_PCM_FLOAT32;
#endif
                    peer->source->set_format (fmt.header);
                }

                self->setupPeerAudio (*peer);

                Peer* rawPeer = peer.get();
                {
                    const std::lock_guard lock (self->peersMutex);
                    self->peers.push_back (std::move (peer));
                }
                logSonobusEvent ("peer joined " + rawPeer->userName);
                if (self->onChat)
                {
                    ChatMessage m;
                    m.isEvent = true;
                    m.sender = rawPeer->userName;
                    m.text = rawPeer->userName + " joined";
                    self->onChat (m);
                }
                self->setStatusDetail ("Peer '" + rawPeer->userName
                                       + "' connected — audio handshake next.");

                // Ask the peer for its audio: blind invite to source id 0,
                // which their dummy source accepts and answers with a real
                // invite carrying their sink id.
                if (rawPeer->sink != nullptr)
                    rawPeer->sink->invite_source (&rawPeer->endpoint, 0,
                                                  &SonobusClient::endpointReply);
                break;
            }
            case AOONET_CLIENT_PEER_LEAVE_EVENT:
            {
                const auto* e = reinterpret_cast<const aoonet_client_peer_event*> (ev);
                if (e->address == nullptr || e->length <= 0)
                    break;
                const auto* addr = static_cast<const sockaddr*> (e->address);
                const int addrLen = static_cast<int> (e->length);

                juce::String leftName;
                {
                    const std::lock_guard lock (self->peersMutex);
                    const auto it = std::find_if (self->peers.begin(), self->peers.end(),
                        [&](const auto& p) { return endpointEquals (p->endpoint, addr, addrLen); });
                    if (it != self->peers.end())
                    {
                        leftName = (*it)->userName;
                        self->peers.erase (it);
                    }
                }
                if (leftName.isNotEmpty() && self->onChat)
                {
                    ChatMessage m;
                    m.isEvent = true;
                    m.sender = leftName;
                    m.text = leftName + " left";
                    self->onChat (m);
                }
                break;
            }
            default:
                break;
        }
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Per-peer AoO events
// ---------------------------------------------------------------------------

int32_t SonobusClient::peerSinkEventHandler (void* user,
                                             const aoo_event** events, int32_t n)
{
    auto* peer = static_cast<SonobusClient::Peer*> (user);
    if (peer == nullptr)
        return 1;

    for (int32_t i = 0; i < n; ++i)
    {
        const auto* ev = events[i];
        if (ev == nullptr)
            continue;

        switch (ev->type)
        {
            case AOO_SOURCE_ADD_EVENT:
                // A remote source started streaming to us.
                peer->connected.store (true, std::memory_order_release);
                break;
            case AOO_SOURCE_STATE_EVENT:
            {
                const auto* e = reinterpret_cast<const aoo_source_state_event*> (ev);
                peer->audioActive.store (e->state == AOO_SOURCE_STATE_PLAY,
                                         std::memory_order_release);
                break;
            }
            case AOO_SOURCE_FORMAT_EVENT:
            {
                // The event itself doesn't carry the format — fetch it so we
                // know how many channels this remote source is streaming.
                const auto* e = reinterpret_cast<const aoo_sink_event*> (ev);
                aoo_format_storage fmt {};
                if (peer->sink != nullptr
                    && peer->sink->get_source_format (e->endpoint, e->id, fmt) == 1)
                {
                    const int nc = juce::jlimit (1, maxChannels,
                                                 fmt.header.nchannels);
                    int prev = peer->channelCount.load (std::memory_order_relaxed);
                    while (nc > prev
                           && ! peer->channelCount.compare_exchange_weak (
                                   prev, nc, std::memory_order_release,
                                   std::memory_order_relaxed))
                    {
                    }
                }
                break;
            }
            default:
                // SOURCE_FORMAT / SOURCE_REMOVE / BLOCK_* are informational.
                break;
        }
    }
    return 1;
}

int32_t SonobusClient::peerSourceEventHandler (void* user,
                                               const aoo_event** events, int32_t n)
{
    for (int32_t i = 0; i < n; ++i)
    {
        const auto* ev = events[i];
        if (ev == nullptr)
            continue;

        // Resolve which peer this event belongs to. For per-peer sources the
        // caller passes the Peer directly; for the dummy source (user ==
        // nullptr) we recover it from the event's remote endpoint pointer.
        Peer* peer = static_cast<Peer*> (user);
        const auto* srcEv = reinterpret_cast<const aoo_source_event*> (ev);

        if (peer == nullptr)
        {
            auto* endpoint = static_cast<PeerEndpoint*> (srcEv->endpoint);
            if (endpoint == nullptr || endpoint->owner == nullptr)
                continue;
            auto* owner = endpoint->owner;
            const std::lock_guard lock (owner->peersMutex);
            for (const auto& p : owner->peers)
            {
                if (&p->endpoint == endpoint)
                {
                    peer = p.get();
                    break;
                }
            }
            if (peer == nullptr)
                continue;
        }

        auto* remoteEndpoint = static_cast<PeerEndpoint*> (srcEv->endpoint);
        if (remoteEndpoint == nullptr)
            continue;

        switch (ev->type)
        {
            case AOO_INVITE_EVENT:
            {
                // A remote sink invited our source. e->id is their sink id,
                // which equals their source id (Sonobus convention).
                peer->remoteSinkId = srcEv->id;

                int32_t flags = AOO_PROTOCOL_FLAG_COMPACT_DATA;
                peer->source->add_sink (remoteEndpoint, peer->remoteSinkId,
                                        &SonobusClient::endpointReply);
                peer->source->set_sinkoption (remoteEndpoint, peer->remoteSinkId,
                                              aoo_opt_protocol_flags,
                                              &flags, sizeof (flags));
                peer->source->start();
                peer->sendActive.store (true, std::memory_order_release);
                peer->connected.store (true, std::memory_order_release);

                // Invite their source back so we receive their audio.
                if (peer->sink != nullptr)
                    peer->sink->invite_source (remoteEndpoint,
                                               peer->remoteSinkId,
                                               &SonobusClient::endpointReply);
                break;
            }
            case AOO_UNINVITE_EVENT:
            {
                peer->source->remove_sink (remoteEndpoint, srcEv->id);
                peer->sendActive.store (false, std::memory_order_release);
                break;
            }
            case AOO_CHANGECODEC_EVENT:
                // We always send Opus; politely ignore codec change requests.
                break;
            default:
                // PING etc. — no action needed for MVP.
                break;
        }
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Peer helpers
// ---------------------------------------------------------------------------

SonobusClient::Peer* SonobusClient::findPeerByEndpoint (const void* addrVoid,
                                                        int len) const
{
    const auto* addr = static_cast<const sockaddr*> (addrVoid);
    if (addr == nullptr || len <= 0)
        return nullptr;

    const std::lock_guard lock (peersMutex);
    for (const auto& peer : peers)
    {
        if (endpointEquals (peer->endpoint, addr, len))
            return peer.get();
    }
    return nullptr;
}

int32_t SonobusClient::allocatePeerId() const
{
    std::vector<bool> used;
    {
        const std::lock_guard lock (peersMutex);
        for (const auto& peer : peers)
        {
            if (peer->ourId >= static_cast<int32_t> (used.size()))
                used.resize (static_cast<size_t> (peer->ourId) + 1, false);
            used[static_cast<size_t> (peer->ourId)] = true;
        }
    }
    for (size_t i = 1; i < used.size(); ++i)
        if (! used[i])
            return static_cast<int32_t> (i);
    return static_cast<int32_t> (used.size() + 1);
}

void SonobusClient::setupPeerAudio (Peer& peer)
{
    // Scratch buffers for sink->process — one region per possible channel,
    // sized for the largest expected block. Allocated once on the control
    // thread, never on the RT thread.
    peer.scratch.assign (kMaxBlockSamples * maxChannels, 0.0f);
    for (int ch = 0; ch < maxChannels; ++ch)
    {
        peer.channelPtrs[static_cast<size_t> (ch)]
            = reinterpret_cast<aoo_sample*> (
                  peer.scratch.data() + static_cast<size_t> (ch) * kMaxBlockSamples);
        peer.channelLevels[static_cast<size_t> (ch)].store (0.0f,
                                                          std::memory_order_relaxed);
    }
}

void SonobusClient::teardownPeers()
{
    const std::lock_guard lock (peersMutex);
    peers.clear();
}

// ---------------------------------------------------------------------------
// aoo reply / send callbacks
// ---------------------------------------------------------------------------

int32_t SonobusClient::endpointReply (void* user, const char* data, int32_t n)
{
    auto* endpoint = static_cast<PeerEndpoint*> (user);
    if (endpoint == nullptr || endpoint->owner == nullptr
        || endpoint->owner->udpSocket == kInvalidSocket)
        return -1;

    const auto sock = static_cast<SocketType> (endpoint->owner->udpSocket);
    return sendDatagram (sock, data, n, endpointSockaddr (*endpoint),
                         sockaddrLength (endpointSockaddr (*endpoint)));
}

int32_t SonobusClient::udpSendFn (void* user, const char* data, int32_t n, void* addr)
{
    auto* self = static_cast<SonobusClient*> (user);
    if (self == nullptr || self->udpSocket == kInvalidSocket || addr == nullptr)
        return -1;

    const auto* sa = static_cast<const sockaddr*> (addr);
    const auto sock = static_cast<SocketType> (self->udpSocket);
    const auto sent = sendDatagram (sock, data, n, sa, sockaddrLength (sa));
    int destPort = 0;
    if (sa->sa_family == AF_INET)
        destPort = ntohs (reinterpret_cast<const sockaddr_in*> (sa)->sin_port);
    if (sent < 0)
        logSonobusEvent ("udp sendto failed err=" + juce::String (socketErrorCode())
                         + " destPort=" + juce::String (destPort));
    else
        logSonobusEvent ("udp tx " + juce::String (sent) + "B -> :"
                         + juce::String (destPort));
    return sent;
}

// ---------------------------------------------------------------------------
// Audio-thread hooks
// ---------------------------------------------------------------------------

void SonobusClient::audioInputAvailable (const float* left,
                                         const float* right,
                                         int numSamples) noexcept
{
    if (! active.load (std::memory_order_acquire) || numSamples <= 0
        || numSamples > kMaxBlockSamples)
        return;

    const float* inL = left != nullptr ? left : silenceBuffer.data();
    const float* inR = right != nullptr ? right : silenceBuffer.data();
    const aoo_sample* channels[2] = { inL, inR };
    const auto now = aoo_osctime_get();

    const std::lock_guard lock (peersMutex);
    for (const auto& peer : peers)
    {
        if (peer->source == nullptr)
            continue;
        // Every peer encoder receives the same stereo capture. Sources
        // buffer internally until a sink attaches and the source is started.
        peer->source->process (channels, numSamples, now);
    }
    if (dummySource != nullptr)
        dummySource->process (channels, numSamples, now);
}

void SonobusClient::audioOutputRequested (float* left,
                                          float* right,
                                          int numSamples) noexcept
{
    if (! active.load (std::memory_order_acquire) || numSamples <= 0
        || numSamples > kMaxBlockSamples || left == nullptr || right == nullptr)
        return;

    const auto now = aoo_osctime_get();

    const std::lock_guard lock (peersMutex);
    for (const auto& peer : peers)
    {
        if (peer->sink == nullptr || peer->scratch.empty())
            continue;

        int nch = peer->channelCount.load (std::memory_order_relaxed);
        if (nch <= 0)
            nch = 2; // format not seen yet — assume stereo
        nch = juce::jlimit (1, maxChannels, nch);

        std::memset (peer->scratch.data(), 0,
                     sizeof (float) * kMaxBlockSamples * maxChannels);

        // The sink always writes maxChannels regions; only the first nch
        // carry this stream's channels.
        peer->sink->process (peer->channelPtrs.data(), numSamples, now);

        // Per-channel peak meters for the UI, then fold the stream down to
        // the stereo output pair: mono duplicates, stereo passes through,
        // and wider layouts fold even channels left / odd channels right
        // with each side normalised by its channel count.
        float peak = 0.0f;
        const int leftCount = (nch + 1) / 2;
        const int rightCount = nch / 2;
        const float leftGain = 1.0f / static_cast<float> (juce::jmax (1, leftCount));
        const float rightGain = nch > 2
                              ? 1.0f / static_cast<float> (juce::jmax (1, rightCount))
                              : 1.0f;

        for (int ch = 0; ch < nch; ++ch)
        {
            const auto* buf = peer->scratch.data()
                              + static_cast<size_t> (ch) * kMaxBlockSamples;
            float chPeak = 0.0f;
            for (int i = 0; i < numSamples; ++i)
                chPeak = juce::jmax (chPeak, std::abs (buf[static_cast<size_t> (i)]));
            peer->channelLevels[static_cast<size_t> (ch)].store (
                chPeak, std::memory_order_relaxed);
            peak = juce::jmax (peak, chPeak);
        }
        for (int ch = nch; ch < maxChannels; ++ch)
            peer->channelLevels[static_cast<size_t> (ch)].store (
                0.0f, std::memory_order_relaxed);

        // Local monitor mix: fader gain and balance-style pan.
        const float mixGain = peer->gain.load (std::memory_order_relaxed);
        float panLeft = 1.0f, panRight = 1.0f;
        ninjam::panToBalanceGains (peer->pan.load (std::memory_order_relaxed), panLeft, panRight);
        const float outLeft = mixGain * panLeft;
        const float outRight = mixGain * panRight;

        if (nch == 1)
        {
            const auto* c0 = peer->scratch.data();
            for (int i = 0; i < numSamples; ++i)
            {
                const float s = c0[static_cast<size_t> (i)];
                left[i] += s * outLeft;
                right[i] += s * outRight;
            }
        }
        else
        {
            for (int ch = 0; ch < nch; ++ch)
            {
                const auto* buf = peer->scratch.data()
                                  + static_cast<size_t> (ch) * kMaxBlockSamples;
                const bool toLeft = nch <= 2 ? (ch == 0) : (ch % 2 == 0);
                const float gain = (toLeft ? leftGain : rightGain)
                                 * (toLeft ? outLeft : outRight);
                float* dst = toLeft ? left : right;
                for (int i = 0; i < numSamples; ++i)
                    dst[i] += buf[static_cast<size_t> (i)] * gain;
            }
        }

        // Meter what is heard: post-fader.
        peer->level.store (peak * mixGain, std::memory_order_relaxed);
    }
}

void SonobusClient::setPeerMix (const std::unordered_map<int, float>& gains,
                                const std::unordered_map<int, float>& pans)
{
    const std::lock_guard lock (peersMutex);
    for (const auto& peer : peers)
    {
        const auto g = gains.find (peer->ourId);
        peer->gain.store (g != gains.end() ? juce::jlimit (0.0f, 2.0f, g->second) : 1.0f,
                          std::memory_order_relaxed);
        const auto p = pans.find (peer->ourId);
        peer->pan.store (p != pans.end() ? juce::jlimit (-1.0f, 1.0f, p->second) : 0.0f,
                         std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

std::vector<SonobusClient::PeerInfo> SonobusClient::getPeers() const
{
    std::vector<PeerInfo> result;
    const std::lock_guard lock (peersMutex);
    result.reserve (peers.size());
    for (const auto& peer : peers)
    {
        PeerInfo info;
        info.id = peer->ourId;
        info.userName = peer->userName.isNotEmpty() ? peer->userName
                                                  : juce::String ("Peer ") + juce::String (peer->ourId);
        info.groupName = peer->groupName;
        info.address = endpointToString (peer->endpoint);
        info.connected = peer->connected.load (std::memory_order_acquire);
        info.audioActive = peer->audioActive.load (std::memory_order_acquire);
        info.level = peer->level.load (std::memory_order_relaxed);

        int nc = peer->channelCount.load (std::memory_order_relaxed);
        if (nc <= 0)
            nc = 2;
        nc = juce::jlimit (1, maxChannels, nc);
        info.channelCount = nc;
        info.channelLevels.reserve (static_cast<size_t> (nc));
        for (int ch = 0; ch < nc; ++ch)
            info.channelLevels.push_back (
                peer->channelLevels[static_cast<size_t> (ch)].load (
                    std::memory_order_relaxed));
        result.push_back (std::move (info));
    }
    return result;
}

std::vector<SonobusClient::PublicGroupInfo> SonobusClient::getPublicGroups() const
{
    std::vector<PublicGroupInfo> result;
    const std::lock_guard lock (publicGroupsMutex);
    result.reserve (publicGroups.size());
    for (const auto& [name, count] : publicGroups)
        result.push_back ({ name, count });
    std::sort (result.begin(), result.end(),
               [] (const PublicGroupInfo& a, const PublicGroupInfo& b)
               { return a.name.compareIgnoreCase (b.name) < 0; });
    return result;
}

juce::String SonobusClient::getServerAddress() const
{
    return serverHost + ":" + juce::String (serverPort);
}

juce::String SonobusClient::getStatusDetail() const
{
    const std::lock_guard lock (statusMutex);
    return statusDetailText;
}

void SonobusClient::setStatusDetail (const juce::String& text)
{
    const std::lock_guard lock (statusMutex);
    statusDetailText = text;
}

