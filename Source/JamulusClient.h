#pragma once

#include "AudioEngine.h"

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// Jamulus protocol client (UDP, default port 22124).
//
// Implements the wire protocol documented in the Jamulus repository
// (docs/JAMULUS_PROTOCOL.md): connectionless UDP with a reliable
// acknowledge/retransmit message layer, split-message containers, Opus
// audio at a fixed 48 kHz in custom 64/128-sample frames, per-channel
// gain/pan, chat, and the connectionless CLM_* directory protocol used to
// fetch public server lists.
//
// Threading mirrors SonobusClient/NinjamClient: the audio device thread
// only pushes/pulls preallocated lock-free rings; a codec thread encodes
// and sends Opus datagrams; a net thread owns the socket, the reliable
// protocol queue and the receive/jitter path; a browse thread handles the
// server directory. Nothing on the audio thread allocates or blocks.
class JamulusClient final : public ninjam::RealtimeAudioEndpoint
{
public:
    struct JoinSettings
    {
        juce::String serverHost;        // host or host:port, e.g. "anygenre1.jamulus.app"
        int            serverPort { 22124 };
        juce::String   userName;        // channel name shown to other clients (<=16 chars)
        juce::String   city;            // optional, <=20 chars
        int            instrument { 0 };    // Jamulus instrument table index, 0 = none
        int            skillLevel { 0 };    // 0 not set, 1 beginner, 2 intermediate, 3 professional
        int            country { 0 };       // wire-format country code, 0 = unknown
        int            quality { 1 };       // 0 low, 1 normal, 2 high (stereo byte/frame presets)
        int            sampleRate { 48000 }; // device rate; Jamulus wire rate is always 48 kHz
        int            blockSize { 512 };
        int            channels { 2 };
    };

    struct PeerInfo
    {
        int          channelId { -1 };  // server channel id, stable while connected
        juce::String userName;
        juce::String city;
        juce::String instrument;
        juce::String country;           // ISO 3166-1 alpha-2, empty when unknown
        int          skillLevel { 0 };
        float        level { 0.0f };    // 0..1 from CLM_CHANNEL_LEVEL_LIST
        bool         self { false };
    };

    struct ChatMessage
    {
        juce::String sender;
        juce::String text;
        bool         isEvent { false }; // welcome/licence/mute notices
    };

    struct ServerInfo
    {
        juce::String host;
        int          port { 22124 };
        juce::String name;
        juce::String city;
        int          maxClients { 0 };
        int          userCount { -1 };  // -1 until the occupancy ping returns
        float        pingMs { -1.0f };
        bool         permanent { false };
    };

    struct DirectorySettings
    {
        juce::String host { "anygenre1.jamulus.app" };
        int          port { 22124 };
    };

    JamulusClient();
    ~JamulusClient() override;

    JamulusClient (const JamulusClient&) = delete;
    JamulusClient& operator= (const JamulusClient&) = delete;

    void joinRoom (JoinSettings settings);
    void leaveRoom();

    // Queries a Jamulus directory (connectionless CLM protocol) for the
    // public server list. Results are available via getServers() once
    // isBrowsingDirectory() returns false.
    void browseDirectory (DirectorySettings settings);

    bool         isActive() const noexcept { return active.load (std::memory_order_acquire); }
    bool         isBrowsingDirectory() const noexcept { return browsing.load (std::memory_order_acquire); }
    juce::String getStatusDetail() const;
    float        getPingMs() const noexcept;

    std::vector<PeerInfo> getPeers() const;
    std::vector<ServerInfo> getServers() const;

    void sendChat (const juce::String& text);

    // Local monitor mix per remote channel, keyed by PeerInfo::channelId:
    // linear gain (missing = unity, clamped to the protocol's 0..2 range)
    // and pan -1 (left) .. +1 (right) (missing = centre). Forwarded to the
    // server as CHANNEL_GAIN/CHANNEL_PAN so the received mix is pre-shaped.
    void setPeerMix (const std::unordered_map<int, float>& gains,
                     const std::unordered_map<int, float>& pans);

    // Callbacks invoked on the net thread; keep them cheap. The owner must
    // marshal to the message thread before touching engine state.
    std::function<void (const ChatMessage&)> onChat;
    std::function<void()> onConnectionLost;

    // ---- ninjam::RealtimeAudioEndpoint --------------------------------
    // Called on the audio device thread. Must not allocate or block.
    void audioInputAvailable (const float* left,
                              const float* right,
                              int numSamples) noexcept override;
    void audioOutputRequested (float* left,
                               float* right,
                               int numSamples) noexcept override;

private:
    class NetThread;
    class CodecThread;
    class BrowseThread;

    void netThreadEntry();
    void codecThreadEntry();
    void browseThreadEntry();

    bool openTransport();
    void shutdownSession (const juce::String& reason);
    void handleDatagram (const std::uint8_t* data, std::size_t len);

    // Reliable protocol layer (net thread only unless noted).
    void queueMessage (std::uint16_t id, const std::vector<std::uint8_t>& body);
    void sendQueuedFront();
    void sendAck (std::uint8_t cnt, std::uint16_t id);
    void sendConnectionless (std::uint16_t id, const std::vector<std::uint8_t>& body);
    void pumpProtocolQueue();
    void flushPeerMix();
    void dispatchProtocolMessage (std::uint16_t id, std::uint8_t cnt,
                                  const std::uint8_t* body, std::size_t len);
    void dispatchConnectionless (std::uint16_t id,
                                 const std::uint8_t* body, std::size_t len);
    void handleSplitContainer (const std::uint8_t* body, std::size_t len);

    // Message builders/parsers (little-endian wire format).
    static void putVal (std::vector<std::uint8_t>& out, std::uint32_t value, int numBytes);
    static std::uint32_t getVal (const std::uint8_t* data, std::size_t len,
                                 std::size_t& pos, int numBytes);
    static void putString (std::vector<std::uint8_t>& out, const juce::String& text,
                           int lengthPrefixBytes = 2);
    static juce::String getString (const std::uint8_t* data, std::size_t len,
                                   std::size_t& pos, int lengthPrefixBytes = 2);
    static std::vector<std::uint8_t> buildMessageFrame (std::uint16_t id, std::uint8_t cnt,
                                                      const std::vector<std::uint8_t>& body);
    static bool parseMessageFrame (const std::uint8_t* data, std::size_t len,
                                   std::uint16_t& id, std::uint8_t& cnt,
                                   const std::uint8_t*& body, std::size_t& bodyLen);
    static std::uint16_t crc16 (const std::uint8_t* data, std::size_t len);

    // Outgoing message bodies.
    void sendChannelInfos();
    void sendNetwTransportProps();
    void sendJitterBufferSize();
    void sendConnectionlessVersion();
    void sendGainPanForChannel (int channelId, float gain, float pan);

    void handleClientId (const std::uint8_t* body, std::size_t len);
    void handleConnClientsList (const std::uint8_t* body, std::size_t len);
    void handleChatText (const std::uint8_t* body, std::size_t len);
    void handleVersionAndOs (const std::uint8_t* body, std::size_t len);
    void handleChannelLevelList (const std::uint8_t* body, std::size_t len);
    void handlePing (const std::uint8_t* body, std::size_t len);
    void handleAudioDatagram (const std::uint8_t* data, std::size_t len);
    void markJoined();
    void setStatusDetail (const juce::String& text);
    void setBrowseStatus (const juce::String& text);

    // ---- session state -------------------------------------------------
    JoinSettings settings;
    DirectorySettings directorySettings;
    DirectorySettings sessionDirectory;   // copied at joinRoom for the net thread

    std::unique_ptr<NetThread>    netThread;
    std::unique_ptr<CodecThread>  codecThread;
    std::unique_ptr<BrowseThread> browseThread;

    std::atomic<bool> active { false };
    std::atomic<bool> browsing { false };
    std::atomic<bool> quit { false };
    std::atomic<bool> joined { false };       // server assigned a channel id
    std::atomic<bool> splitSupported { false };
    std::atomic<bool> useSequenceCounter { false };
    std::atomic<int>  myChannelId { -1 };
    std::atomic<float> pingMs { -1.0f };
    std::atomic<bool> socketReady { false };

    mutable std::mutex statusMutex;
    juce::String statusDetail;

    // ---- socket ---------------------------------------------------------
    // Owned by the net thread; the codec thread sends audio datagrams via
    // sendto on the same socket once socketReady is set.
    std::intptr_t udpSocket { -1 };
    // sockaddr_storage (128 bytes, max_align_t-aligned) kept as opaque
    // storage so this header stays free of winsock/sys socket headers; the
    // .cpp reinterprets it (same pattern as SonobusClient::PeerEndpoint).
    std::array<std::max_align_t, 128 / sizeof (std::max_align_t) + 1> serverAddr {};
    int             serverAddrLen { 0 };

    // ---- reliable protocol queue (net thread only) ----------------------
    struct QueuedMessage
    {
        std::vector<std::uint8_t> frame;
        std::uint8_t  cnt { 0 };
        std::uint16_t id { 0 };
        juce::int64   lastSentMs { 0 };
    };
    std::deque<QueuedMessage> sendQueue;
    std::uint8_t  messageCounter { 0 };
    juce::int64   lastQueuePumpMs { 0 };

    // ---- incoming split-message reassembly (net thread only) ------------
    // One entry per part (upstream container: id, numParts, partIdx, data;
    // no total length), joined in order once every part has arrived.
    std::vector<std::vector<std::uint8_t>> splitParts;
    std::vector<bool> splitSeen;
    int splitReceived { 0 };
    std::uint16_t splitId { 0 };
    int splitNumParts { 0 };

    // ---- peers ----------------------------------------------------------
    struct PeerState
    {
        juce::String userName;
        juce::String city;
        juce::String instrument;
        int          skillLevel { 0 };
        int          country { 0 };
        float        level { 0.0f };
    };
    mutable std::mutex peersMutex;
    std::unordered_map<int, PeerState> peers;   // channelId -> info
    std::vector<float> channelLevels;           // in channelOrder order
    std::vector<int>   channelOrder;            // channel ids as the server listed them

    // Local mix sent to the server (channelId -> gain/pan).
    mutable std::mutex mixMutex;
    std::unordered_map<int, float> peerGains;
    std::unordered_map<int, float> peerPans;
    std::unordered_map<int, float> sentGains;
    std::unordered_map<int, float> sentPans;
    bool mixDirty { false };

    // ---- SPSC float rings (frames = stereo pairs) ------------------------
    struct FloatRing
    {
        void reset (int frameCapacity)
        {
            buf.assign (static_cast<std::size_t> (frameCapacity) * 2, 0.0f);
            mask = static_cast<std::uint32_t> (frameCapacity) - 1u;
            w.store (0, std::memory_order_release);
            r.store (0, std::memory_order_release);
        }

        // Producer: write up to n frames; returns frames actually written.
        int write (const float* src, int n) noexcept
        {
            const auto wp = w.load (std::memory_order_relaxed);
            const auto rp = r.load (std::memory_order_acquire);
            const auto freeFrames = static_cast<std::uint32_t> (mask) + 1u - (wp - rp);
            const auto toWrite = juce::jmin<std::uint32_t> (static_cast<std::uint32_t> (n), freeFrames);
            for (std::uint32_t i = 0; i < toWrite; ++i)
            {
                const auto idx = (wp + i) & mask;
                buf[static_cast<std::size_t> (idx) * 2]     = src[static_cast<std::size_t> (i) * 2];
                buf[static_cast<std::size_t> (idx) * 2 + 1] = src[static_cast<std::size_t> (i) * 2 + 1];
            }
            w.store (wp + toWrite, std::memory_order_release);
            return static_cast<int> (toWrite);
        }

        // Producer variant: overwrite oldest when full (playback jitter ring).
        int writeDropOldest (const float* src, int n) noexcept
        {
            auto rp = r.load (std::memory_order_relaxed);
            const auto wp0 = w.load (std::memory_order_relaxed);
            if (wp0 - rp + static_cast<std::uint32_t> (n) > mask + 1u)
            {
                rp = wp0 + static_cast<std::uint32_t> (n) - (mask + 1u);
                r.store (rp, std::memory_order_release);
            }
            return write (src, n);
        }

        // Consumer: read up to n frames; returns frames actually read.
        int read (float* dst, int n) noexcept
        {
            const auto rp = r.load (std::memory_order_relaxed);
            const auto wp = w.load (std::memory_order_acquire);
            const auto avail = wp - rp;
            const auto toRead = juce::jmin<std::uint32_t> (static_cast<std::uint32_t> (n), avail);
            for (std::uint32_t i = 0; i < toRead; ++i)
            {
                const auto idx = (rp + i) & mask;
                dst[static_cast<std::size_t> (i) * 2]     = buf[static_cast<std::size_t> (idx) * 2];
                dst[static_cast<std::size_t> (i) * 2 + 1] = buf[static_cast<std::size_t> (idx) * 2 + 1];
            }
            r.store (rp + toRead, std::memory_order_release);
            return static_cast<int> (toRead);
        }

        // Peek frame at absolute position pos (must satisfy pos < w and
        // pos >= r for valid data; caller guarantees via available()).
        void peekFrame (std::uint32_t pos, float* dst) const noexcept
        {
            const auto idx = pos & mask;
            dst[0] = buf[static_cast<std::size_t> (idx) * 2];
            dst[1] = buf[static_cast<std::size_t> (idx) * 2 + 1];
        }

        // Peek two consecutive frames for interpolation.
        void peekPair (std::uint32_t pos, float* a, float* b) const noexcept
        {
            peekFrame (pos, a);
            peekFrame (pos + 1u, b);
        }

        std::uint32_t available() const noexcept
        {
            return w.load (std::memory_order_acquire) - r.load (std::memory_order_acquire);
        }
        std::uint32_t writePos() const noexcept { return w.load (std::memory_order_acquire); }
        std::uint32_t readPos() const noexcept { return r.load (std::memory_order_acquire); }
        std::uint32_t capacity() const noexcept { return mask + 1u; }

        std::vector<float> buf;
        std::uint32_t mask { 0 };
        std::atomic<std::uint32_t> w { 0 };
        std::atomic<std::uint32_t> r { 0 };
    };

    FloatRing captureRing;    // device-rate interleaved stereo (audio -> codec)
    FloatRing playbackRing;   // 48 kHz interleaved stereo (net -> audio)

    // ---- receive jitter path (net thread writes, audio thread reads) ------
    // Each slot holds one decoded 128-sample stereo Opus frame at 48 kHz,
    // indexed by the low bits of an extended sequence number.
    static constexpr int kRxSlotCount = 256;
    static constexpr int kRxFrameSamples = 128;
    struct RxSlot
    {
        std::array<float, kRxFrameSamples * 2> pcm {};
        std::uint32_t seq { 0 };
        bool         valid { false };
    };
    std::array<RxSlot, kRxSlotCount> rxSlots {};
    // Extended (unwrapped) receive sequence state — net thread only.
    std::uint32_t rxLastRaw { 0 };
    std::uint32_t rxLastExt { 0 };
    bool          rxHaveLast { false };
    std::uint32_t rxDrainSeq { 0 };
    bool          rxDrainInit { false };
    std::atomic<std::uint32_t> rxMaxExt { 0 };
    std::atomic<bool> rxStarted { false };

    // Opus objects: encoder owned by the codec thread, decoder by the net
    // thread; each creates its own opus_custom_mode locally.
    std::atomic<void*> opusEncoder { nullptr };
    std::atomic<void*> opusDecoder { nullptr };

    // Codec-thread encode state.
    std::vector<float> pending48k;           // interleaved stereo float at 48 kHz
    std::vector<std::int16_t> framePcm;      // 128 frames * 2ch int16
    std::vector<std::uint8_t> opusOut;
    std::vector<std::uint8_t> encodePacket;  // framesPerPacket datagrams
    std::uint8_t packetCounter { 0 };
    int framesInPacket { 0 };               // frames already in encodePacket
    double resamplePhaseIn { 0.0 };
    double lastEncodeTime { 0.0 };

    // Audio-thread output resampler state.
    double resamplePhaseOut { 0.0 };
    std::uint32_t playCursor { 0 };
    bool playCursorInit { false };

    int codedBytesPerFrame { 71 };           // stereo normal quality default
    int framesPerPacket { 1 };
    int jitterDepthFrames { 12 };

    juce::int64 sessionStartMs { 0 };
    juce::int64 browseStartMs { 0 };
    juce::int64 lastPingMs { 0 };

    // Browse results (browse thread writes, callers read under mutex).
    mutable std::mutex serversMutex;
    std::vector<ServerInfo> serverList;
};
