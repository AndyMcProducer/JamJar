#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_audio_devices/juce_audio_devices.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ninjam
{

struct AudioDeviceStatus
{
    bool running = false;
    juce::String deviceType;
    juce::String inputDevice;
    juce::String outputDevice;
    double sampleRate = 0.0;
    int blockSize = 0;
    float inputPeak = 0.0f;
    float outputPeak = 0.0f;
    int queuedCaptureSamples = 0;
    int droppedCaptureSamples = 0;
    std::uint64_t captureDiscontinuityCount = 0;
    int queuedRemotePlayoutSamples = 0;
    int droppedRemotePlayoutSamples = 0;
    std::uint64_t remotePlayoutUnderrunSamples = 0;
    std::uint64_t remotePlayoutDiscontinuityCount = 0;
    bool is48kHzCompatible = false;
    int deviceErrorCount = 0;
};

// Local-only metronome state.  The click is generated in AudioEngine's native
// output callback after monitoring and remote playout have been mixed, so it
// is never captured, encoded, or sent to another musician.
struct MetronomeStatus
{
    bool enabled = false;
    bool available = false;
    float gain = 0.0f;
    double bpm = 120.0;
    std::uint32_t beatsPerInterval = 16;
};

// A single non-real-time worker receives preallocated planar PCM through
// AudioEngine::drainCapturedAudio(). The sequence is a monotonic count of
// device-input samples, not a wall-clock timestamp. A gap or generation change
// tells the worker that it must not join the preceding and following PCM.
struct CaptureDrainResult
{
    int samplesRead = 0;
    std::uint64_t firstSampleSequence = 0;
    std::uint64_t nextSampleSequence = 0; // exclusive
    std::uint32_t streamGeneration = 0;
    std::uint64_t totalDroppedSamples = 0;
    std::uint64_t totalDiscontinuities = 0;
    bool discontinuityBefore = false;
};

// Result of placing already mixed, 48 kHz remote PCM on the output timeline.
// There is one producer: the interval/codec worker. It must submit samples in
// the same order that it wants them played. The audio callback is the sole
// consumer and adds them to the optional local monitor without allocating.
struct RemotePlayoutWriteResult
{
    int samplesQueued = 0;
    int droppedSamples = 0;
    std::uint64_t totalDroppedSamples = 0;
    std::uint64_t totalDiscontinuities = 0;
    bool clearPending = false;
};

// Implemented by transports that need direct real-time audio access, e.g.
// the Sonobus/AOO peer which streams mic audio and mixes received peers into
// the output. AudioEngine invokes these methods on the device callback
// thread; implementations must not allocate, lock, or block.
// Per-peer pan as a stereo balance: -1 = hard left, 0 = centre, +1 = hard
// right. Centre leaves both sides at unity, so a stereo source keeps its
// width and level until it is panned; panning attenuates the far side
// linearly.
inline void panToBalanceGains (float pan, float& leftGain, float& rightGain) noexcept
{
    const float p = pan < -1.0f ? -1.0f : (pan > 1.0f ? 1.0f : pan);
    leftGain = p > 0.0f ? 1.0f - p : 1.0f;
    rightGain = p < 0.0f ? 1.0f + p : 1.0f;
}

// Per-peer gain lookup for maps from CompanionEngine::peerMixGains(). A peer
// with no entry plays at the map's "*" default when present -- that is how
// solo silences peers whose mix was never touched -- and at unity otherwise.
inline float peerMixGainFor (const std::unordered_map<std::string, float>& gains,
                             const std::string& peerId)
{
    if (const auto it = gains.find (peerId); it != gains.end())
        return it->second;
    if (const auto it = gains.find ("*"); it != gains.end())
        return it->second;
    return 1.0f;
}

class RealtimeAudioEndpoint
{
public:
    virtual ~RealtimeAudioEndpoint() = default;
    // `left`/`right` are the engine's selected capture lanes (post any
    // dev-tone substitution) and may be nullptr when no input is routed.
    virtual void audioInputAvailable (const float* left,
                                      const float* right,
                                      int numSamples) noexcept = 0;
    // `left`/`right` are the selected output channel buffers after local
    // monitoring and queued remote playout have been mixed in; they may be
    // nullptr when no output pair is selected. Implementations should add
    // their audio into these buffers.
    virtual void audioOutputRequested (float* left,
                                       float* right,
                                       int numSamples) noexcept = 0;
};

// Owns the native audio device. The callback only copies audio into a
// preallocated FIFO, mixes the optional local monitor, and updates atomics.
// Encoding, network transport, UI, and timing policy intentionally stay off
// this real-time thread.
class AudioEngine final : private juce::AudioIODeviceCallback
{
public:
    AudioEngine();
    ~AudioEngine() override;

    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator= (const AudioEngine&) = delete;

    // A musician's saved device route: driver type, endpoint names and
    // hex channel masks, as device.select takes them.
    struct DeviceRoute
    {
        juce::String type, input, output, inputChannels, outputChannels;
        int bufferSize = 0; // 0: the driver's own default
    };

    // Opens savedRoute directly when given (one device open), falling back to
    // the OS default if it is unavailable. Opening the default first and then
    // switching driver costs a second open plus JUCE's 1.5 s settle delay.
    juce::Result start (const DeviceRoute* savedRoute = nullptr);
    void stop();
    // True when the open device is the route's driver and endpoints.
    bool isUsingRoute (const DeviceRoute& route);

    AudioDeviceStatus getStatus() const;
    juce::var listDevices();
    juce::Result selectDevice (const juce::String& deviceType,
                               const juce::String& inputDevice,
                               const juce::String& outputDevice,
                               const juce::String& inputChannelMask = {},
                               const juce::String& outputChannelMask = {},
                               int bufferSize = 0);

    // Opens the driver's own settings window (ASIO). Most drivers block here
    // until it closes; the device is then reopened at the size chosen there.
    juce::Result showControlPanel();

    // Silences what is sent to other musicians in every kind of room. The
    // local monitor and the input meter keep following the live input.
    void setMicMuted (bool shouldBeMuted) noexcept;
    bool isMicMuted() const noexcept;

    void setLocalMonitorGain (float gain) noexcept;
    float getLocalMonitorGain() const noexcept;

    // Publishes one immutable timing snapshot for the real-time callback.
    // `anchorRoomMicros` and the current native output-sample sequence form
    // the mapping used to place beat clicks inside subsequent output blocks.
    // The call is safe from the message/signalling thread and does no device
    // I/O; click synthesis remains solely in the audio callback.
    void configureMetronome (bool enabled,
                             double bpm,
                             std::uint32_t beatsPerInterval,
                             std::int64_t roomEpochMicros,
                             std::int64_t anchorRoomMicros) noexcept;
    // Changes only the native click level. Like the timing plan, this is
    // published through the metronome snapshot so the audio callback never
    // needs to lock or touch UI state.
    void setMetronomeGain (float gain) noexcept;
    [[nodiscard]] MetronomeStatus getMetronomeStatus() const noexcept;

    // Bounded SPSC handoff from the audio callback to one interval/codec
    // worker. destination must point to preallocated planar output buffers;
    // only min(destinationChannels, 2) channels are written. A call returns
    // at most maxSamples and never allocates or takes a lock.
    //
    // This method must be called by exactly one non-real-time consumer. A
    // returned block never crosses an input discontinuity. The first returned
    // block, a device restart, or a FIFO overrun reports discontinuityBefore.
    CaptureDrainResult drainCapturedAudio (float* const* destination,
                                           int destinationChannels,
                                           int maxSamples) noexcept;

    // Bounded SPSC handoff in the other direction: the one interval/codec
    // worker supplies already mixed planar 48 kHz PCM, and the device callback
    // consumes it. The FIFO is intentionally sequential so the worker owns the
    // N+2 schedule and can insert silence before a future interval boundary.
    // No codec, locking, or allocation takes place in the callback.
    RemotePlayoutWriteResult queueRemotePlayout (const float* const* source,
                                                  int sourceChannels,
                                                  int numSamples) noexcept;
    RemotePlayoutWriteResult queueRemotePlayoutSilence (int numSamples) noexcept;

    // Asynchronously drops stale queued remote audio on the next device
    // callback. Call only from the same worker that writes playout PCM, e.g.
    // after a room-clock revision or input/device discontinuity.
    void clearRemotePlayout() noexcept;

    // Monotonic native-output sample position. It advances at the start of
    // every callback and lets the worker convert a room interval boundary into
    // an output deadline. A device restart is signalled separately through the
    // remote playout discontinuity counter.
    std::uint64_t getOutputSampleSequence() const noexcept;

    // Device-agnostic real-time entry point shared by the standalone
    // AudioDeviceManager callback and a plugin's processBlock. It performs the
    // same capture/playout/metronome work with raw planar channel pointers and
    // must only be called from the host's real-time audio thread.
    void processAudioBlock (const float* const* inputChannelData,
                            int totalNumInputChannels,
                            float* const* outputChannelData,
                            int totalNumOutputChannels,
                            int numSamples) noexcept;

    // Plugin hosts have no AudioDeviceManager to open. prepareForPlugin maps
    // the JamJar stereo lanes onto physical channels 0/1, publishes the host
    // rate, and marks the engine running; releaseForPlugin tears that state
    // down like audioDeviceStopped(). Both are message-thread calls.
    void prepareForPlugin (double pluginSampleRate, int maximumBlockSize);
    void releaseForPlugin();

    // When hosted inside a plugin, the DAW owns the audio device: start() and
    // selectDevice() must never open a second endpoint. Set before any start
    // attempt; the flag is also honoured by listDevices consumers.
    void setPluginHostMode (bool enabled) noexcept;
    [[nodiscard]] bool isPluginHostMode() const noexcept;

    // Registers at most one realtime endpoint. The pointer is stored
    // atomically and read once per audio block; callers must clear it before
    // destroying the endpoint. Passing nullptr disables the hook.
    void setRealtimeAudioEndpoint (RealtimeAudioEndpoint* endpoint) noexcept;

private:
    class CaptureRing final
    {
    public:
        static constexpr int channelCount = 2;
        static constexpr int capacitySamples = 48'000 * 12;

        struct ReadResult
        {
            int samplesRead = 0;
            std::uint64_t firstSampleSequence = 0;
            std::uint64_t nextSampleSequence = 0;
            std::uint32_t streamGeneration = 0;
            std::uint64_t totalDroppedSamples = 0;
            std::uint64_t totalDiscontinuities = 0;
            bool discontinuityBefore = false;
        };

        CaptureRing();

        void push (const float* const* input, int inputChannels, int numSamples) noexcept;
        ReadResult pop (float* const* destination,
                        int destinationChannels,
                        int maxSamples) noexcept;
        void markDiscontinuity() noexcept;
        int getReadySamples() const noexcept;
        std::uint64_t getDroppedSamples() const noexcept;
        std::uint64_t getDiscontinuityCount() const noexcept;

    private:
        void copyRange (int destinationStart,
                        const float* const* input,
                        int inputChannels,
                        int sourceStart,
                        int numSamples) noexcept;
        void stampRange (int destinationStart,
                         std::uint64_t firstSourceSequence,
                         std::uint32_t generation,
                         int numSamples) noexcept;
        void copyReadRange (float* const* destination,
                            int destinationChannels,
                            int destinationStart,
                            int sourceStart,
                            int numSamples) const noexcept;
        int contiguousReadableSamples (int start1,
                                       int size1,
                                       int start2,
                                       int size2,
                                       std::uint64_t& firstSequence,
                                       std::uint32_t& generation) const noexcept;

        juce::AbstractFifo fifo { capacitySamples };
        juce::AudioBuffer<float> samples { channelCount, capacitySamples };
        std::vector<std::uint64_t> sourceSequences;
        std::vector<std::uint32_t> streamGenerations;
        std::atomic<std::uint64_t> nextSourceSequence { 0 };
        std::atomic<std::uint64_t> droppedSamples { 0 };
        std::atomic<std::uint64_t> discontinuityCount { 0 };
        std::atomic<std::uint32_t> writeGeneration { 0 };

        // Accessed only by the single non-real-time consumer.
        std::uint64_t expectedReadSequence = 0;
        std::uint32_t expectedReadGeneration = 0;
        bool hasExpectedReadSequence = false;
    };

    class RemotePlayoutRing final
    {
    public:
        static constexpr int channelCount = 2;
        static constexpr int capacitySamples = 48'000 * 16;

        struct WriteResult
        {
            int samplesQueued = 0;
            int droppedSamples = 0;
            std::uint64_t totalDroppedSamples = 0;
            std::uint64_t totalDiscontinuities = 0;
            bool clearPending = false;
        };

        RemotePlayoutRing();

        WriteResult push (const float* const* source,
                          int sourceChannels,
                          int numSamples) noexcept;
        WriteResult pushSilence (int numSamples) noexcept;
        void mixInto (float* const* output,
                      int outputChannels,
                      int numSamples,
                      int firstOutputChannel,
                      int secondOutputChannel) noexcept;
        void requestClear() noexcept;
        int getReadySamples() const noexcept;
        std::uint64_t getDroppedSamples() const noexcept;
        std::uint64_t getUnderrunSamples() const noexcept;
        std::uint64_t getDiscontinuityCount() const noexcept;

    private:
        WriteResult beginWrite (int requestedSamples,
                                int& start1,
                                int& size1,
                                int& start2,
                                int& size2) noexcept;
        void finishWrite (WriteResult& result,
                          int writtenSamples) noexcept;
        void copyWriteRange (int destinationStart,
                             const float* const* source,
                             int sourceChannels,
                             int sourceStart,
                             int numSamples) noexcept;

        juce::AbstractFifo fifo { capacitySamples };
        juce::AudioBuffer<float> samples { channelCount, capacitySamples };
        std::atomic<std::uint64_t> droppedSamples { 0 };
        std::atomic<std::uint64_t> underrunSamples { 0 };
        std::atomic<std::uint64_t> discontinuityCount { 0 };
        // A generation handshake lets the callback discard pending material
        // without ever resetting AbstractFifo concurrently with its producer.
        // producerWriteActive covers the small prepare/copy/finishedWrite
        // window that a clear request could otherwise split.
        std::atomic<std::uint64_t> clearRequestGeneration { 0 };
        std::atomic<std::uint64_t> clearedGeneration { 0 };
        std::atomic<bool> producerWriteActive { false };
    };

    struct MetronomeSnapshot
    {
        bool enabled = false;
        double bpm = 120.0;
        std::uint32_t beatsPerInterval = 16;
        std::int64_t roomEpochMicros = 0;
        std::int64_t anchorRoomMicros = 0;
        std::uint64_t anchorOutputSample = 0;
        float gain = 0.0f;
        std::uint64_t generation = 0;
    };

    void audioDeviceAboutToStart (juce::AudioIODevice* device) override;
    void audioDeviceStopped() override;
    void audioDeviceError (const juce::String& message) override;
    void ensureAutomaticStereoOutputPair();
    void reanchorMetronome (std::int64_t roomNowMicros) noexcept;
    [[nodiscard]] MetronomeSnapshot readMetronomeSnapshot() const noexcept;
    void mixMetronomeInto (float* const* output,
                           int outputChannels,
                           int numSamples,
                           int firstOutputChannel,
                           int secondOutputChannel,
                           std::uint64_t blockStartOutputSample) noexcept;
    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData,
                                           int totalNumInputChannels,
                                           float* const* outputChannelData,
                                           int totalNumOutputChannels,
                                           int numSamples,
                                           const juce::AudioIODeviceCallbackContext& context) override;

    juce::AudioDeviceManager deviceManager;
    CaptureRing captureRing;
    RemotePlayoutRing remotePlayoutRing;

    std::atomic<bool> running { false };
    std::atomic<bool> pluginHostMode { false };
    std::atomic<double> sampleRate { 0.0 };
    std::atomic<int> blockSize { 0 };
    std::atomic<float> inputPeak { 0.0f };
    std::atomic<float> outputPeak { 0.0f };
    std::atomic<float> localMonitorGain { 0.0f };
    std::atomic<bool> micMuted { false };
    bool controlPanelOpen = false; // message thread only

    // Audio-callback-owned: a short fade so muting never clicks.
    static constexpr int micFadeScratchSamples = 8192;
    float micSendGain = 1.0f;
    std::array<std::vector<float>, 2> micFadeScratch;
    [[nodiscard]] std::array<const float*, 2> applyMicMute (std::array<const float*, 2> inputs,
                                                          int numSamples) noexcept;
    std::atomic<std::uint64_t> outputSampleSequence { 0 };
    std::atomic<bool> is48kHzCompatible { false };
    std::atomic<int> deviceErrorCount { 0 };

    // A small seqlock-style snapshot lets the real-time callback read a
    // coherent room-clock plan without taking a mutex or allocating.  Writes
    // happen only on the native control thread; a device restart merely
    // refreshes the output-sample/time anchor.
    std::atomic<std::uint64_t> metronomeConfigurationGeneration { 0 };
    std::atomic<bool> metronomeEnabled { false };
    std::atomic<double> metronomeBpm { 120.0 };
    std::atomic<std::uint32_t> metronomeBeatsPerInterval { 16 };
    std::atomic<std::int64_t> metronomeRoomEpochMicros { 0 };
    std::atomic<std::int64_t> metronomeAnchorRoomMicros { 0 };
    std::atomic<std::uint64_t> metronomeAnchorOutputSample { 0 };
    std::atomic<float> metronomeGain { 0.18f };

    // Development-only interval test signal (JAMJAR_TEST_TONE=1). When set,
    // the capture lanes are replaced by a short tone at the start of every
    // room interval whose level encodes the interval ID (0.1 * (1 + id % 4)),
    // so a second instance can prove which interval it played back.
    bool captureTestToneEnabled = false;
    float captureTestTonePhase = 0.0f;
    std::array<std::vector<float>, 2> captureTestToneScratch;
    [[nodiscard]] bool renderCaptureTestTone (int numSamples,
                                              std::uint64_t blockStartOutputSample) noexcept;

    // Audio-callback-owned click voice and beat scheduler state.
    std::uint64_t callbackMetronomeGeneration = 0;
    bool callbackMetronomeHasNextBeat = false;
    std::int64_t callbackMetronomeNextBeat = 0;
    int callbackMetronomeClickSamplesRemaining = 0;
    int callbackMetronomeClickTotalSamples = 0;
    float callbackMetronomeClickPhase = 0.0f;
    float callbackMetronomeClickPhaseIncrement = 0.0f;
    float callbackMetronomeClickGain = 0.0f;

    // The device callback sees physical channel indices (with null entries
    // for disabled channels), while the capture and remote-playout rings are
    // intentionally stereo. These atomics map the two logical JamJar lanes
    // to the user-selected physical device channels without allocating or
    // locking on the real-time callback.
    std::atomic<int> captureInputChannel0 { -1 };
    std::atomic<int> captureInputChannel1 { -1 };
    std::atomic<int> playoutOutputChannel0 { -1 };
    std::atomic<int> playoutOutputChannel1 { -1 };
    std::atomic<RealtimeAudioEndpoint*> realtimeAudioEndpoint { nullptr };
};

} // namespace ninjam
