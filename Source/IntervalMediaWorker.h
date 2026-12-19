#pragma once

#include "AudioEngine.h"
#include "AudioIntervalEncodePipeline.h"
#include "AvIntervalPlayoutScheduler.h"
#include "IntervalReceivePipeline.h"
#include "VideoIntervalEncodePipeline.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace ninjam::media
{

// H.264 capture is intentionally handed into this worker only after a camera
// / Media Foundation thread has finished encoding it.  The worker copies it
// into a bounded queue, groups it with the same RoomIntervalClock used for
// audio, and emits manifest + fragment envelopes on its outbound callback.
struct H264CaptureAccessUnit
{
    std::int64_t captureRoomPtsMicros = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    // h264 or vp8; the struct name is historical and predates VP8 interval
    // capture. The codec rides with every access unit so a room can mix
    // takes encoded by different peer builds.
    transport::CodecKind codec = transport::CodecKind::h264;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> codecConfig;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;
};

// A source inside one pre-boundary audio plan. `interleavedPcm` is 48 kHz
// mono/stereo and contains exactly metadata.audioSampleCount * channels
// values. Sources that share a plan have the same target room boundary and
// must be mixed, not queued one after another.
struct RemoteAudioSource
{
    std::string peerId;
    AvIntervalMetadata metadata;
    std::uint8_t channels = 0;
    std::vector<float> interleavedPcm;
};

// A complete group of remote sources for one output boundary. It is emitted
// before `playoutBoundaryRoomMicros`, rather than at that boundary, so the
// native output FIFO can insert silence then a single mixed PCM block. The
// callback must preserve this target timestamp; it must not play the block
// immediately when it is received.
struct RemoteAudioPlayout
{
    std::int64_t playoutBoundaryRoomMicros = 0;
    std::uint64_t intervalId = 0;
    std::uint64_t timingRevision = 0;
    std::vector<RemoteAudioSource> sources;
};

// `encodedIntervalPayload` is the validated NJVU payload received from a
// peer.  It deliberately remains encoded here: the output consumer owns the
// platform H.264 decoder/presenter and can preserve the interval's video PTS
// instead of treating it as a live WebRTC track.
struct RemoteVideoPlayout
{
    std::string peerId;
    AvIntervalMetadata metadata;
    std::int64_t playoutBoundaryRoomMicros = 0;
    transport::CodecKind codec = transport::CodecKind::h264;
    std::vector<std::uint8_t> encodedIntervalPayload;
};

enum class IntervalMediaWorkerError : std::uint8_t
{
    none,
    notConfigured,
    alreadyRunning,
    invalidSettings,
    audioDeviceNotAt48k,
    audioPipelineConfigurationFailed,
    videoPipelineConfigurationFailed,
    playoutSchedulerConfigurationFailed,
    timingChangeRejected,
    inboundQueueFull,
    inboundWireTooLarge,
    videoQueueFull,
    videoAccessUnitInvalid,
    receiveRejected,
    audioEncodeFailed,
    videoEncodeFailed,
    outboundManifestFailed,
    outboundSendFailed,
    playoutRejected,
};

[[nodiscard]] const char* describeIntervalMediaWorkerError (
    IntervalMediaWorkerError error) noexcept;

// The callbacks execute on the worker thread, never on the ASIO callback,
// libdatachannel callback, or WebView thread.  `sendIntervalWire` receives a
// transient view which must be copied/sent before it returns.  It is called in
// manifest-then-fragment order, with audio emitted before video for work that
// completed in the same worker iteration. Remote callbacks run when a paired
// interval enters its bounded pre-roll horizon; `onRemoteAudio` gets every
// peer source for a common boundary as one mix plan.
struct IntervalMediaWorkerCallbacks
{
    std::function<bool(std::span<const std::uint8_t> wire, std::string* reason)> sendIntervalWire;
    std::function<void(RemoteAudioPlayout&&)> onRemoteAudio;
    // Invoked at the same pre-boundary preparation horizon as onRemoteAudio.
    // The recipient must retain playoutBoundaryRoomMicros and avoid making the
    // decoded visual visible before that room-clock boundary.
    std::function<void(RemoteVideoPlayout&&)> onRemoteVideo;
    std::function<void(const playout::AvPlayoutIssue&)> onPlayoutIssue;
    std::function<void(std::string_view)> onDiagnostic;
};

struct IntervalMediaWorkerSettings
{
    // The worker drains this engine from exactly one background consumer. It
    // is non-owning and must outlive stop()/the worker destructor.
    AudioEngine* audioEngine = nullptr;
    RoomIntervalClock initialClock;

    // AudioEngine currently captures two planar channels.  Sending mono is
    // also supported; the worker uses the first device channel in that case.
    std::uint8_t captureChannels = 2;
    std::size_t captureDrainSamples = 4'800; // 100 ms at 48 kHz
    std::size_t maxCaptureDrainsPerIteration = 16;
    double maxBufferedAudioSeconds = 60.0;
    std::size_t maxCompletedIntervalsPerCall = 8;
    int opusBitrateBps = 96'000;

    // Video is optional at the capture edge.  Keep the room-wide video
    // requirement false for mixed camera/audio-only rooms: each received
    // video manifest then establishes video as required for just that peer
    // and interval, so its audio/video still release together at N+delay.
    bool enableVideoCapture = true;
    std::size_t maxQueuedVideoAccessUnits = 4'096;
    std::size_t maxQueuedVideoBytes = transport::kMaxVideoEncodedBytes;

    // A complete H.264 interval can contain hundreds of DataChannel
    // fragments. Retain a bounded unsent queue and retry after SCTP applies
    // back-pressure, rather than dropping the remainder of the interval in
    // one burst. Audio always takes priority over this video backlog.
    std::size_t maxQueuedOutboundBytes = 8 * 1024 * 1024;
    std::size_t maxOutboundPacketsPerIteration = 4;

    std::uint64_t playoutDelayIntervals = 2;
    // NINJAM-style interval rooms: each peer runs its own interval timeline
    // (own epoch, own beat 1) and shares only BPM/BPI. Inbound takes are then
    // validated against the shared BPM/BPI of their revision rather than this
    // worker's clock, and each completed take is re-stamped onto the first of
    // this worker's own future intervals that leaves time to prepare it.
    // playoutDelayIntervals must be 0 in this mode: the mapping is the delay.
    bool perPeerIntervalClocks = false;
    // Extra slack, on top of the preparation lookahead, between a take's
    // manifest arriving and the local boundary it is mapped to.
    std::int64_t peerTakeArrivalMarginMicros = 750'000;
    // Native FIFO pre-roll horizon. Complete A/V pairs are handed to output
    // consumers this many room-clock microseconds before their N+delay
    // boundary. Keep it below the native FIFO duration; four seconds leaves
    // room for callback jitter while avoiding a large future audio queue.
    std::int64_t playoutPreparationLookaheadMicros = 4'000'000;
    // A camera interval gets until this close to its boundary to complete.
    // After that, audio must release by itself rather than skipping a whole
    // musical take because H.264 fragments are slow or absent.
    std::int64_t optionalVideoGraceMicros = 750'000;
    playout::AvPlayoutRequirements playoutRequirements {};
    receive::IntervalReceivePipelineSettings receiveSettings {};

    // Both inbound queues are protected by a normal mutex because their
    // producers are non-real-time transport/camera threads.  Limits prevent
    // a peer or stalled camera from accumulating unbounded memory.
    std::size_t maxQueuedInboundMessages = 512;
    std::size_t maxQueuedInboundBytes = 8 * 1024 * 1024;

    // Return a timestamp in the *local room-clock domain* used by
    // RoomIntervalClock.  CompanionEngine supplies server-offset-adjusted
    // wall time here.  monotonicNowMicros is local only and is used for
    // bounded fragment expiry; it must never be used to schedule playout.
    std::function<std::int64_t()> roomNowMicros;
    std::function<std::int64_t()> monotonicNowMicros;

    IntervalMediaWorkerCallbacks callbacks;

    [[nodiscard]] bool isValid() const noexcept;
};

struct IntervalMediaWorkerStatus
{
    bool configured = false;
    bool running = false;
    bool captureFormatAccepted = false;
    std::uint64_t activeTimingRevision = 0;
    std::size_t queuedInboundMessages = 0;
    std::size_t queuedInboundBytes = 0;
    std::size_t queuedVideoAccessUnits = 0;
    std::size_t queuedVideoBytes = 0;
    std::size_t activeReassemblies = 0;
    std::size_t pendingPlayoutUnits = 0;
    std::size_t queuedOutboundPackets = 0;
    std::size_t queuedOutboundBytes = 0;
    std::uint64_t outboundAudioIntervals = 0;
    std::uint64_t outboundVideoIntervals = 0;
    std::uint64_t outboundWirePackets = 0;
    std::uint64_t outboundBackpressureCount = 0;
    std::uint64_t droppedOutboundVideoIntervals = 0;
    std::uint64_t inboundWirePackets = 0;
    std::uint64_t receivedAudioIntervals = 0;
    std::uint64_t receivedVideoIntervals = 0;
    // Count streams handed to the pre-roll output callbacks. Actual audio
    // starts later at each plan's playoutBoundaryRoomMicros.
    std::uint64_t releasedAudioIntervals = 0;
    std::uint64_t releasedVideoIntervals = 0;
    std::uint64_t captureDiscontinuities = 0;
    std::uint64_t rejectedInboundPackets = 0;
    std::uint64_t playoutIssues = 0;
    IntervalMediaWorkerError lastError = IntervalMediaWorkerError::none;
    std::string lastDetail;
};

// Owns the non-real-time part of the companion's interval media path:
//
//   AudioEngine capture -> exact Opus intervals -> DataChannel envelopes
//   DataChannel envelopes -> reassembly/decode -> synchronized N+2 release
//   encoded H.264 access units -> exact video intervals -> envelopes
//
// It has no socket, WebView, or camera permission logic.  Callers can therefore
// wire it to NativeSignalingTransport, ASIO playout, and Media Foundation
// independently without moving codec or allocation work onto a real-time
// callback.
class IntervalMediaWorker final
{
public:
    IntervalMediaWorker() = default;
    ~IntervalMediaWorker();

    IntervalMediaWorker(const IntervalMediaWorker&) = delete;
    IntervalMediaWorker& operator= (const IntervalMediaWorker&) = delete;

    // configure() stops a previous run before replacing its state.  It does
    // not open an audio device or a camera; those remain owned by callers.
    [[nodiscard]] bool configure (IntervalMediaWorkerSettings settings,
                                  std::string* reason = nullptr);
    [[nodiscard]] bool start (std::string* reason = nullptr);
    void stop();

    [[nodiscard]] bool isConfigured() const noexcept;
    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] IntervalMediaWorkerStatus getStatus() const;

    // Thread-safe producers.  Both copy/move data into bounded queues and
    // return promptly.  They are safe from libdatachannel/camera threads, but
    // must never be called on the ASIO callback.
    [[nodiscard]] bool submitInboundWire (std::string peerId,
                                          std::vector<std::uint8_t> wire,
                                          std::string* reason = nullptr);
    [[nodiscard]] bool submitH264AccessUnit (H264CaptureAccessUnit accessUnit,
                                             std::string* reason = nullptr);

    // Schedule a future BPM/BPI revision.  The worker validates the same
    // continuous boundary rule as the playout scheduler, drains old-revision
    // encoders through that boundary, and creates fresh codec state for the
    // new independent intervals.  It never retimes an active interval.
    [[nodiscard]] bool scheduleTimingChange (ScheduledRoomTimingChange change,
                                             std::string* reason = nullptr);

private:
    struct InboundWire
    {
        std::string peerId;
        std::vector<std::uint8_t> wire;
    };

    struct PendingTimingCommand
    {
        ScheduledRoomTimingChange change;
    };

    struct PendingOutboundInterval
    {
        std::uint64_t intervalId = 0;
        std::vector<std::vector<std::uint8_t>> wirePackets;
        std::size_t nextPacket = 0;
        std::size_t remainingBytes = 0;
    };

    [[nodiscard]] bool initialisePipelines (std::string* reason);
    [[nodiscard]] bool configureEncodersForClock (const RoomIntervalClock& clock,
                                                   std::uint64_t firstIntervalId,
                                                   std::string* reason);
    [[nodiscard]] bool processTimingCommands (std::int64_t nowRoomMicros);
    [[nodiscard]] bool transitionThroughPendingTiming (std::int64_t roomPtsMicros);
    void workerLoop();
    void drainCapturedAudio (std::int64_t nowRoomMicros);
    void appendCapturedFrames (std::int64_t captureStartRoomMicros,
                               std::size_t firstFrame,
                               std::size_t frameCount);
    void processQueuedVideo (std::int64_t nowRoomMicros);
    void appendVideoAccessUnit (H264CaptureAccessUnit&& accessUnit);
    void processInboundWires (std::int64_t nowRoomMicros,
                              std::int64_t nowMonotonicMicros);
    void processInboundWire (InboundWire&& inbound,
                             std::int64_t nowRoomMicros,
                             std::int64_t nowMonotonicMicros);
    void submitReceivedAudio (receive::ReceivedAudioInterval&& audio,
                              std::int64_t nowRoomMicros);
    void submitReceivedVideo (receive::ReceivedVideoInterval&& video,
                              std::int64_t nowRoomMicros);
    void pollPlayout (std::int64_t nowRoomMicros);
    void flushOutbound();
    [[nodiscard]] bool queueOutboundInterval (bool audio,
                                               std::uint64_t intervalId,
                                               std::vector<std::vector<std::uint8_t>> wirePackets);
    [[nodiscard]] bool sendNextOutboundIntervalPacket (bool audio);
    void publishOutboundQueueStatus() noexcept;
    void reportError (IntervalMediaWorkerError error, std::string detail = {});
    void reportDiagnostic (std::string detail);

    [[nodiscard]] const RoomIntervalClock* clockForInterval (
        std::uint64_t intervalId) const noexcept;
    [[nodiscard]] const RoomIntervalClock* clockForRevision (
        std::uint64_t intervalId,
        std::uint64_t revision) const noexcept;
    [[nodiscard]] bool playoutBoundaryFor (std::uint64_t intervalId,
                                            std::uint64_t revision,
                                            std::int64_t& boundaryRoomMicros) const noexcept;
    [[nodiscard]] std::int64_t monotonicDeadlineForManifest (
        const transport::IntervalStreamManifest& manifest,
        std::int64_t nowRoomMicros,
        std::int64_t nowMonotonicMicros) const noexcept;
    [[nodiscard]] static std::int64_t samplesToMicros (std::uint64_t samples) noexcept;
    [[nodiscard]] const RoomIntervalClock* clockForTimingRevision (
        std::uint64_t revision) const noexcept;
    [[nodiscard]] std::uint64_t localIntervalAtMicros (std::int64_t roomMicros) const noexcept;
    // Per-peer clock mode: the local interval a peer's take plays in. Assigns
    // one on first sight (audio and video manifests share it); false drops it.
    [[nodiscard]] bool localTargetForPeerTake (const std::string& peerId,
                                               std::uint64_t senderIntervalId,
                                               std::uint64_t timingRevision,
                                               std::int64_t nowRoomMicros,
                                               bool assign,
                                               std::uint64_t& localIntervalId);
    [[nodiscard]] bool restampPeerTake (const std::string& peerId,
                                        AvIntervalMetadata& metadata,
                                        std::int64_t nowRoomMicros);

    IntervalMediaWorkerSettings settings;
    AudioIntervalEncodePipeline audioEncoder;
    video::VideoIntervalEncodePipeline videoEncoder;
    std::unique_ptr<receive::IntervalReceivePipeline> receivePipeline;
    playout::AvIntervalPlayoutScheduler playoutScheduler;
    std::vector<RoomIntervalClock> clocks;
    std::vector<ScheduledRoomTimingChange> pendingTiming;
    RoomIntervalClock activeClock;
    struct PeerTakeKey
    {
        std::string peerId;
        std::uint64_t senderIntervalId = 0;
        std::uint64_t timingRevision = 0;
        [[nodiscard]] bool operator< (const PeerTakeKey& other) const noexcept
        {
            if (peerId != other.peerId)
                return peerId < other.peerId;
            if (senderIntervalId != other.senderIntervalId)
                return senderIntervalId < other.senderIntervalId;
            return timingRevision < other.timingRevision;
        }
    };
    std::map<PeerTakeKey, std::uint64_t> peerTakeTargets;
    std::map<std::string, std::uint64_t> lastPeerTakeTarget;

    // All members below this line are only accessed by workerLoop(), except
    // the producer queues guarded by queueMutex and the atomics/status text.
    std::vector<float> capturePlanar[2];
    std::vector<float> captureInterleaved;
    std::vector<EncodedAudioInterval> pendingAudioOutbound;
    std::vector<video::EncodedVideoInterval> pendingVideoOutbound;
    std::deque<PendingOutboundInterval> outboundAudioQueue;
    std::deque<PendingOutboundInterval> outboundVideoQueue;
    std::size_t queuedOutboundBytes = 0;
    bool captureAnchorValid = false;
    std::uint64_t captureAnchorSequence = 0;
    std::int64_t captureAnchorRoomMicros = 0;
    std::int64_t lastCaptureEndRoomMicros = 0;

    mutable std::mutex queueMutex;
    std::condition_variable queueWake;
    std::deque<InboundWire> inboundQueue;
    std::deque<H264CaptureAccessUnit> videoQueue;
    std::deque<PendingTimingCommand> timingQueue;
    std::size_t queuedInboundBytes = 0;
    std::size_t queuedVideoBytes = 0;

    std::thread workerThread;
    std::atomic<bool> configured { false };
    std::atomic<bool> running { false };
    std::atomic<bool> captureFormatAccepted { false };
    std::atomic<std::uint64_t> activeTimingRevision { 0 };
    std::atomic<std::size_t> activeReassemblies { 0 };
    std::atomic<std::size_t> pendingPlayoutUnits { 0 };
    std::atomic<std::size_t> queuedOutboundPackets { 0 };
    std::atomic<std::size_t> queuedOutboundBytesForStatus { 0 };
    std::atomic<std::uint64_t> outboundAudioIntervals { 0 };
    std::atomic<std::uint64_t> outboundVideoIntervals { 0 };
    std::atomic<std::uint64_t> outboundWirePackets { 0 };
    std::atomic<std::uint64_t> outboundBackpressureCount { 0 };
    std::atomic<std::uint64_t> droppedOutboundVideoIntervals { 0 };
    std::atomic<std::uint64_t> inboundWirePackets { 0 };
    std::atomic<std::uint64_t> receivedAudioIntervals { 0 };
    std::atomic<std::uint64_t> receivedVideoIntervals { 0 };
    std::atomic<std::uint64_t> releasedAudioIntervals { 0 };
    std::atomic<std::uint64_t> releasedVideoIntervals { 0 };
    std::atomic<std::uint64_t> captureDiscontinuities { 0 };
    std::atomic<std::uint64_t> rejectedInboundPackets { 0 };
    std::atomic<std::uint64_t> playoutIssues { 0 };
    std::atomic<IntervalMediaWorkerError> lastError { IntervalMediaWorkerError::none };
    mutable std::mutex detailMutex;
    std::string lastDetail;
};

} // namespace ninjam::media
