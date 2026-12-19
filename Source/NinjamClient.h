#pragma once

#include "AudioEngine.h"

#include <juce_core/juce_core.h>
#include <juce_events/juce_events.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chalkwalk::ninjam
{
    class IntervalClock;
    class VorbisDecoder;
    class VorbisEncoder;
}

// Real NINJAM protocol client (TCP control + interval Ogg Vorbis audio).
// Implements the wire protocol from docs/PROTOCOL.md of the vendored
// chalkwalk-ninjam library: anonymous-or-password login, server tempo
// (BPM/BPI), per-user channel subscriptions, interval-synchronised
// Vorbis playout, and chat/commands.
//
// Audio integration mirrors SonobusClient: the audio thread calls
// audioInputAvailable/audioOutputRequested; all network, decode and
// encode work happens on dedicated worker threads.
class NinjamClient final : public ninjam::RealtimeAudioEndpoint
{
public:
    struct JoinSettings
    {
        juce::String serverHost;        // e.g. "ninbot.com"
        int serverPort = 2049;
        juce::String username;          // empty -> anonymous:<generated>
        juce::String password;          // empty -> anonymous login
        juce::String channelName { "JamJar" };
        int sampleRate = 48000;         // device rate, used for encode/decode
        int channels = 2;               // capture channels to send
        int bitrateKbps = 128;
    };

    struct PeerInfo
    {
        juce::String userName;
        int channelCount = 0;           // active channels
        float level = 0.0f;             // recent output level 0..1 (decayed)
        float peak = 0.0f;              // last interval's peak, pre-decay
        juce::int64 lastHeardMs = 0;    // when peak was measured
    };

    struct ChatMessage
    {
        juce::String sender;
        juce::String text;
        bool isPrivate = false;
        bool isEvent = false;           // JOIN / PART / TOPIC / ERROR
    };

    struct ClockInfo
    {
        bool valid = false;
        int bpm = 120;
        int bpi = 4;
        int beatIndex = 0;
        double phaseBeats = 0.0;
        double intervalProgress = 0.0;  // 0..1 through current interval
        juce::int64 intervalIndex = 0;  // completed intervals count
    };

    NinjamClient();
    ~NinjamClient() override;

    NinjamClient (const NinjamClient&) = delete;
    NinjamClient& operator= (const NinjamClient&) = delete;

    void joinRoom (JoinSettings newSettings);
    void leaveRoom();

    bool isActive() const noexcept { return active.load(); }
    juce::String getStatusDetail() const;

    std::vector<PeerInfo> getPeers() const;
    ClockInfo getClockInfo() const;

    void sendChat (const juce::String& text);
    void sendKeepalive();

    // Per-user local monitor gains keyed by NINJAM username (1.0 = unity),
    // driven by the room.peerMix command. Applied at mix time on the net
    // thread; safe to call from any thread.
    void setUserGains (const std::unordered_map<std::string, float>& gains);

    // Interval click. NINJAM only stays in time if you play to the same
    // sample clock your intervals are cut on, so the click is rendered here
    // rather than by AudioEngine's wall-clock metronome.
    void setMetronome (bool enabled, float gain) noexcept;

    // Callbacks invoked on the network thread; keep them cheap.
    std::function<void (const ChatMessage&)> onChat;
    std::function<void (int bpm, int bpi)> onTempoChanged;
    std::function<void()> onConnectionStateChanged;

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
    class EncodeThread;

    void netThreadEntry();
    void encodeThreadEntry();

    void connectAndLogin();
    void handleServerMessage (std::uint8_t type, const std::uint8_t* payload, std::size_t len);
    void handleIntervalBegin (const std::uint8_t* payload, std::size_t len);
    void handleIntervalWrite (const std::uint8_t* payload, std::size_t len);
    void handleChat (const std::uint8_t* payload, std::size_t len);
    void handleUserInfo (const std::uint8_t* payload, std::size_t len);
    void handleServerConfig (const std::uint8_t* payload, std::size_t len);

    void sendFrame (std::uint8_t type, const std::vector<std::uint8_t>& payload);
    void sendKeepaliveFrame();
    void sendChannelInfo();
    void sendPendingUsermasks();

    void disconnect (const juce::String& reason);
    void publishPeersSnapshot();
    void dropUserPlayouts (const std::string& userKey);
    void dropStream (const std::string& streamKey);

    JoinSettings settings;
    std::unique_ptr<NetThread> netThread;
    std::unique_ptr<EncodeThread> encodeThread;

    std::atomic<bool> active { false };
    std::atomic<bool> quit { false };
    std::atomic<bool> loginGranted { false };
    std::atomic<juce::int64> completedIntervals { 0 };

    // ---- TCP ---------------------------------------------------------
    std::intptr_t tcpSocket = -1;
    std::vector<std::uint8_t> recvBuf;
    std::deque<std::vector<std::uint8_t>> outFrames;
    std::mutex outMutex;
    juce::int64 lastKeepaliveMs = 0;
    juce::String statusDetail;
    mutable std::mutex statusMutex;

    // ---- session -----------------------------------------------------
    // IntervalClock is confined to the audio thread; the network thread
    // communicates tempo/sample-rate changes through these pending flags.
    std::unique_ptr<chalkwalk::ninjam::IntervalClock> clock;
    std::atomic<int> pendingPrepareRate { 0 };
    std::atomic<int> pendingTempoBpm { -1 };
    std::atomic<int> pendingTempoBpi { -1 };
    std::atomic<bool> clockResetRequested { false };
    std::atomic<bool> initialTempoApplied { false };
    std::atomic<int> intervalSamplesAtomic { 0 };

    // Clock snapshot published by the audio thread for getClockInfo().
    std::atomic<int> clockBpm { 0 };
    std::atomic<int> clockBpi { 0 };
    std::atomic<int> clockBeat { 0 };
    std::atomic<std::uint64_t> clockPhaseBits { 0 };
    std::atomic<std::uint64_t> clockProgressBits { 0 };

    struct ChannelState
    {
        juce::String name;
        bool activeFlag = false;
    };
    struct UserState
    {
        juce::String name;
        std::vector<ChannelState> channels;
        bool maskSent = false;
    };
    std::unordered_map<std::string, UserState> users;   // net thread only
    mutable std::mutex peersMutex;
    std::vector<PeerInfo> peersSnapshot;

    // ---- download (remote -> us) --------------------------------------
    // Mirrors the reference NJClient: every remote channel has a `current`
    // interval and two `next` slots. DOWNLOAD_INTERVAL_BEGIN puts a fresh,
    // still-empty buffer into the first free next slot; WRITE frames decode
    // into it as they arrive (streaming, no wait for the final frame); and
    // at every LOCAL interval boundary the audio thread promotes next[0] to
    // current and plays it from sample 0. That is what makes everyone's
    // audio line up with our own interval grid, one interval late.
    struct StreamBuffer
    {
        std::vector<float> pcm;          // interleaved stereo, device rate
        int capacityFrames = 0;          // == local interval length
        std::atomic<int> writtenFrames { 0 };
    };
    struct UserPlayout
    {
        juce::String userName;
        std::shared_ptr<StreamBuffer> current;
        std::shared_ptr<StreamBuffer> next[2];
        int pos = 0;                     // frame offset into current
        float gain = 1.0f;               // local per-user monitor gain
        float meterPeak = 0.0f;          // audible peak, decayed in getPeers
        juce::uint32 meterMs = 0;
    };
    std::unordered_map<std::string, UserPlayout> userPlayouts;  // playoutMutex
    std::vector<std::shared_ptr<StreamBuffer>> retiredBuffers;  // playoutMutex
    mutable std::mutex playoutMutex;

    std::unordered_map<std::string, float> userGains;        // userGainsMutex
    std::mutex userGainsMutex;

    struct RxInterval
    {
        std::string userKey;
        std::string streamKey;
        juce::String userName;
        std::unique_ptr<chalkwalk::ninjam::VorbisDecoder> decoder;
        std::shared_ptr<StreamBuffer> buffer;
        std::vector<float> source;       // decoded, folded to stereo, source rate
        int sourceRate = 0;
    };
    std::unordered_map<std::string, RxInterval> rxIntervals; // net thread only
    void resampleInto (RxInterval& rx, bool isFinal);

    // ---- upload (us -> remote) ----------------------------------------
    // Streamed like the reference client: the audio thread hands capture to
    // the encoder in small chunks while the interval is in progress; the
    // encoder sends UPLOAD_INTERVAL_BEGIN once the first ~8 KB of Ogg exist
    // and then WRITE frames as data accumulates, so the server can relay
    // each interval to listeners while it is still being played.
    struct CaptureChunk
    {
        enum class Kind { Start, Audio, End, Abort };
        Kind kind = Kind::Audio;
        std::vector<float> pcm;          // interleaved, settings.channels
    };
    void pushCaptureChunk (CaptureChunk::Kind kind);
    void flushCaptureAccumulator();
    std::vector<float> captureAccum;     // audio thread only
    int captureAccumFrames = 0;          // audio thread only
    bool capturing = false;              // audio thread only
    std::deque<CaptureChunk> encodeQueue;
    std::mutex encodeMutex;
    std::condition_variable encodeCv;
    int uploadSerial = 0;

    // ---- audio-thread handoff from input to output callback ----------
    static constexpr int kMaxBlockEvents = 32;
    int blockBoundaryCount = 0;
    int blockBoundaryOffsets[kMaxBlockEvents] {};
    int blockBeatCount = 0;
    int blockBeatOffsets[kMaxBlockEvents] {};
    int blockBeatIndices[kMaxBlockEvents] {};

    // ---- metronome (rendered from the same sample clock as capture) ---
    std::atomic<bool> metronomeOn { false };
    std::atomic<float> metronomeLevel { 0.18f };
    int clickRemaining = 0;
    int clickLength = 0;
    double clickPhase = 0.0;
    double clickIncrement = 0.0;
};
