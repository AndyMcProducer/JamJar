#pragma once

#include <juce_core/juce_core.h>
#include "aoo/aoo.hpp"
#include "aoo/aoo_net.h"
#include "AudioEngine.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

// Minimal AOO/aoonet client that joins Sonobus rooms.
//
// One UDP socket carries both the aoonet peer-discovery traffic (routed to
// aoonet_client::handle_message) and the per-peer AoO audio streams. A
// dedicated thread runs aoonet_client::run() for the TCP signalling
// connection to the server, while a second thread loops on UDP recvfrom and
// dispatches datagrams to the right sink/source and pumps pending OSC
// replies. The audio callback thread feeds each peer's aoo::isource and
// mixes every peer's aoo::isink output through AudioEngine's
// RealtimeAudioEndpoint hook.
//
// The header deliberately avoids platform socket types so it stays portable;
// the .cpp maps them onto Winsock/POSIX internally.
class SonobusClient final : public ninjam::RealtimeAudioEndpoint
{
public:
    struct JoinSettings
    {
        juce::String serverHost   { "aoo.sonobus.net" };
        int            serverPort { 10998 };
        juce::String   username;
        juce::String   group;
        juce::String   password;
        bool           publicRoom { false };
        int            sampleRate  { 48000 };
        int            blockSize   { 512 };
        int            channels    { 2 };
        int            opusBitrate { 64000 }; // bits per second per channel
    };

    // Maximum channel count accepted from a remote Sonobus source. Sonobus
    // can stream multichannel Opus (sendChannels > 2); extra channels are
    // folded down to stereo for monitoring and reported per-channel.
    static constexpr int maxChannels = 8;

    struct PeerInfo
    {
        int          id { 0 };     // client-assigned, stable while connected
        juce::String userName;
        juce::String groupName;
        juce::String address;
        bool         connected   { false };
        bool         audioActive { false };
        float        level       { 0.0f };
        int           channelCount { 2 };
        // Per-channel peak levels, size == channelCount (empty until the
        // remote stream's format is known).
        std::vector<float> channelLevels;
    };

    // One line of SonoBus group chat, or a join/leave notice.
    struct ChatMessage
    {
        juce::String sender;
        juce::String text;
        bool         isEvent { false };
    };

    struct PublicGroupInfo
    {
        juce::String name;
        int          userCount { 0 };
    };

    SonobusClient();
    ~SonobusClient() override;

    SonobusClient (const SonobusClient&) = delete;
    SonobusClient& operator= (const SonobusClient&) = delete;

    void joinRoom (JoinSettings settings);
    // Connects to the aoonet server and watches the public group directory
    // without joining any group — the pre-join browser used by the native
    // room view's group list.
    void browsePublicGroups (JoinSettings settings);
    void leaveRoom();

    bool isActive() const noexcept { return active.load (std::memory_order_acquire); }
    bool isBrowsing() const noexcept { return browsing.load (std::memory_order_acquire); }
    juce::String getGroup() const { return groupName; }
    juce::String getServerAddress() const;
    juce::String getStatusDetail() const;

    // Returns the current peer list (thread-safe snapshot).
    std::vector<PeerInfo> getPeers() const;

    // Local monitor mix per peer, keyed by PeerInfo::id: linear gain
    // (missing = unity) and pan -1 (left) .. +1 (right) (missing = centre).
    void setPeerMix (const std::unordered_map<int, float>& gains,
                     const std::unordered_map<int, float>& pans);

    // Public Sonobus groups seen since browsing started (thread-safe).
    std::vector<PublicGroupInfo> getPublicGroups() const;

    // Fired (on the client's net thread) when the aoonet session ends
    // unexpectedly — server disconnect, login failure, or a rejected group
    // join. Not fired for user-initiated leaveRoom(). The owner must marshal
    // to the message thread before touching engine state.
    std::function<void()> onConnectionLost;

    // Fired (on a client thread) for incoming SonoBus chat and for peers
    // joining or leaving. The owner must marshal before touching its state.
    std::function<void (const ChatMessage&)> onChat;

    // Sends a chat line to every peer in the group, the way SonoBus does:
    // an OSC "/sb/chat" message straight to each peer's endpoint.
    void sendChat (const juce::String& text);

    // --- ninjam::RealtimeAudioEndpoint -------------------------------------
    // Called on the audio device thread. Must not allocate or block.
    void audioInputAvailable (const float* left,
                              const float* right,
                              int numSamples) noexcept override;
    void audioOutputRequested (float* left,
                               float* right,
                               int numSamples) noexcept override;

    // Stable address identity for one remote peer. `addr` stores a
    // sockaddr_storage (128 bytes, max_align_t-aligned); embedded in Peer so
    // its address can be handed to aoo as the opaque endpoint pointer.
    // Public only so the .cpp's socket helpers can reinterpret the storage.
    struct PeerEndpoint
    {
        static constexpr std::size_t storageSize = 128;
        std::array<std::max_align_t, storageSize / sizeof (std::max_align_t) + 1> addr {};
        int                 addrLen { 0 };
        SonobusClient*      owner { nullptr };
    };

private:
    struct Peer
    {
        int32_t                 ourId { 0 };
        int32_t                 remoteSinkId { AOO_ID_NONE };
        juce::String            userName;
        juce::String            groupName;
        PeerEndpoint            endpoint;
        aoo::isink::pointer     sink;
        aoo::isource::pointer   source;
        std::atomic<bool>       connected { false };
        std::atomic<bool>       sendActive { false };
        std::atomic<bool>       audioActive { false };
        std::atomic<float>      level { 0.0f };
        std::atomic<float>      gain { 1.0f };   // local monitor gain
        std::atomic<float>      pan { 0.0f };    // -1 left .. +1 right
        // Channel count advertised by the remote stream's format message;
        // 0 until known. Capped at maxChannels.
        std::atomic<int>        channelCount { 0 };
        // Per-channel peak meters, written by the audio thread.
        std::array<std::atomic<float>, maxChannels> channelLevels {};
        // Scratch buffers used by the audio thread for sink->process output:
        // maxChannels regions of kMaxBlockSamples floats each, plus the
        // pointer array aoo expects.
        std::vector<float>      scratch;
        std::array<aoo_sample*, maxChannels> channelPtrs {};
    };

    class ClientThread;
    class NetThread;

    void netThreadEntry (juce::Thread* thread);
    void normaliseSettings();
    bool openTransport();
    void dispatchDatagram (const char* data, int32_t size,
                           const void* from, int fromLen);
    Peer* findPeerByEndpoint (const void* addr, int len) const;
    int32_t allocatePeerId() const;
    void setupPeerAudio (Peer& peer);
    void teardownPeers();
    void ensureAooInitialized();
    void setStatusDetail (const juce::String& text);

    // aoo callbacks (static, called from aoo-managed contexts)
    static int32_t endpointReply (void* user, const char* data, int32_t n);
    static int32_t udpSendFn (void* user, const char* data, int32_t n, void* addr);
    static int32_t clientEventHandler (void* user, const aoo_event** events, int32_t n);
    static int32_t peerSinkEventHandler (void* user, const aoo_event** events, int32_t n);
    static int32_t peerSourceEventHandler (void* user, const aoo_event** events, int32_t n);

    JoinSettings                  settings;
    juce::String                  groupName;
    juce::String                  serverHost;
    int                           serverPort { 10998 };

    std::atomic<bool>             active { false };
    std::atomic<bool>             browsing { false };
    std::atomic<bool>             quit { false };

    // Server commands that must wait for the login handshake to complete —
    // aoonet rejects group operations sent before AOONET_CLIENT_CONNECT_EVENT.
    std::atomic<bool>             pendingJoin { false };
    std::atomic<bool>             pendingWatch { false };

    // Native socket handle (SOCKET on Windows, int elsewhere); -1 = invalid.
    std::intptr_t                 udpSocket { -1 };
    aoonet_client*                client { nullptr };
    aoo::isource::pointer         dummySource;

    std::unique_ptr<ClientThread> clientThread;
    std::unique_ptr<NetThread>    netThread;

    mutable std::mutex            peersMutex;
    std::vector<std::unique_ptr<Peer>> peers;

    mutable std::mutex            publicGroupsMutex;
    std::map<juce::String, int>   publicGroups;

    mutable std::mutex            statusMutex;
    juce::String                  statusDetailText;

    // Read-only silence fed to encoders when an input lane is absent.
    std::vector<float>            silenceBuffer;
};
