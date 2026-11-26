#pragma once

#include "IntervalMediaWorker.h"
#include "MediaFoundationVideo.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ninjam::video
{

// This is deliberately an interval presenter, not a WebRTC video-track
// renderer. It receives an already authenticated/reassembled NJVU payload on
// IntervalMediaWorker's non-real-time thread, decodes its independently
// decodable H.264 interval, and publishes an immutable, bounded JPEG-frame
// presentation for the WebView resource provider. It never enumerates or
// activates a camera.
enum class RemoteVideoPresenterError : std::uint8_t
{
    none,
    invalidSettings,
    emptyPlayout,
    manifestConstructionFailed,
    payloadParseFailed,
    payloadNotIndependentlyDecodable,
    codecConfigUnavailable,
    decoderConfigurationFailed,
    decoderFailed,
    noDecodedFrame,
    decodedFrameInvalid,
    imageAllocationFailed,
    wicUnavailable,
    jpegEncodingFailed,
    snapshotTooLarge,
    unsupportedPlatform,
    unsupportedCodec,
};

[[nodiscard]] const char* describeRemoteVideoPresenterError (
    RemoteVideoPresenterError error) noexcept;

struct RemoteVideoPresenterSettings
{
    // The H.264 decoder is intentionally created and destroyed on the media
    // worker for every independently-decodable interval.  That avoids keeping
    // a COM/MFT object alive across a worker restart, while NINJAM-style
    // interval keyframes make the small setup cost acceptable.
    MediaFoundationH264DecoderSettings decoderSettings;

    // The WebView fetches JPEG frames through a native resource callback.
    // Bound both the uncompressed conversion buffer and externally visible
    // presentation so a remote peer cannot make an unbounded UI asset.
    std::uint32_t maxPresentationWidth = 1'280;
    std::uint32_t maxPresentationHeight = 720;
    // H.264 remains at the selected native camera rate; this only bounds the
    // JPEG display sequence generated for an interval. At 720p, converting
    // every 30 fps frame for an eight-second take can exceed both the
    // preparation window and UI memory budget.
    std::uint32_t maxPresentationFrameRate = 15;
    std::uint32_t jpegQuality = 82; // WIC's 1..100 quality scale.
    std::size_t maxRgbBytes = 16 * 1024 * 1024;
    std::size_t maxSnapshotBytes = 4 * 1024 * 1024; // one JPEG frame
    std::size_t maxFramesPerPresentation = kMaximumNativeVideoPresentationFrames;
    std::size_t maxPresentationBytes = 32 * 1024 * 1024;
    std::size_t maxRetainedPresentations = 2;

    [[nodiscard]] bool isValid() const noexcept;
};

// One web-ready frame from a decoded delayed interval. Its timestamp is
// relative to `RemoteVideoSnapshot::playoutBoundaryRoomMicros`, not to when
// the receiver happened to decode it. This allows the page to preload bytes
// early without showing a future take before its shared N+2 boundary.
struct RemoteVideoFrame
{
    std::vector<std::uint8_t> jpegBytes;
    std::int64_t presentationOffsetMicros = 0;
    std::uint32_t presentationDurationMicros = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// A shared_ptr<const RemoteVideoSnapshot> is safe for the WebView resource
// callback to retain after the media worker has published newer intervals.
// Frame vectors and all metadata are immutable from that point onward.
struct RemoteVideoSnapshot
{
    std::string mimeType = "image/jpeg";
    std::string peerId;

    // Keep the complete shared A/V metadata, rather than reducing it to a
    // visual-only timestamp.  This lets the page label a frame with its exact
    // interval/revision and makes the N+2 relationship inspectable.
    AvIntervalMetadata metadata;
    std::int64_t playoutBoundaryRoomMicros = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint64_t sequence = 0;
    std::string status = "ready";
    std::vector<RemoteVideoFrame> frames;
};

struct RemoteVideoPresenterStatus
{
    bool hasSnapshot = false;
    std::uint64_t submittedIntervals = 0;
    std::uint64_t parsedIntervals = 0;
    std::uint64_t decodedFrames = 0;
    std::uint64_t publishedSnapshots = 0;
    std::uint64_t rejectedIntervals = 0;
    std::uint64_t oversizedSnapshots = 0;
    std::uint64_t latestIntervalId = 0;
    std::uint64_t latestTimingRevision = 0;
    RemoteVideoPresenterError lastError = RemoteVideoPresenterError::none;
    std::string detail;
};

class RemoteVideoPresenter final
{
public:
    RemoteVideoPresenter() = default;
    explicit RemoteVideoPresenter (RemoteVideoPresenterSettings settings);

    RemoteVideoPresenter (const RemoteVideoPresenter&) = delete;
    RemoteVideoPresenter& operator= (const RemoteVideoPresenter&) = delete;

    // Call before starting (or after stopping) the IntervalMediaWorker. It is
    // intentionally not synchronized with submit(); the media worker owns all
    // decode work and configuration changes must not race that thread.
    [[nodiscard]] bool configure (RemoteVideoPresenterSettings settings,
                                  std::string* reason = nullptr);
    [[nodiscard]] const RemoteVideoPresenterSettings& getSettings() const noexcept
    {
        return settings;
    }

    // Called by IntervalMediaWorkerCallbacks::onRemoteVideo on that worker's
    // thread. It parses the retained NJVU payload again against a bounded
    // synthetic manifest, so this layer has no dependency on the receive
    // pipeline's transient parse views.
    [[nodiscard]] bool submit (media::RemoteVideoPlayout&& playout,
                               std::string* reason = nullptr) noexcept;

    // The returned pointer is an immutable, thread-safe handoff for a
    // WebView2 resource request. It is null until the first complete interval
    // presentation has been published. A bounded history lets N remain
    // available while N+1 is decoded in the preparation lookahead.
    [[nodiscard]] std::shared_ptr<const RemoteVideoSnapshot> getLatestSnapshot() const;
    [[nodiscard]] std::shared_ptr<const RemoteVideoSnapshot> getSnapshot (
        std::uint64_t sequence) const;
    [[nodiscard]] RemoteVideoPresenterStatus getStatus() const;

    // Safe from the UI thread once no submit() is in flight. It does not
    // interact with Media Foundation or camera hardware.
    void clearSnapshot();

private:
    void recordFailure (RemoteVideoPresenterError error, std::string detail) noexcept;
    void recordSuccess (const RemoteVideoSnapshot& snapshot) noexcept;

    RemoteVideoPresenterSettings settings;

    mutable std::mutex snapshotMutex;
    std::deque<std::shared_ptr<const RemoteVideoSnapshot>> snapshots;

    std::atomic<std::uint64_t> submittedIntervals { 0 };
    std::atomic<std::uint64_t> parsedIntervals { 0 };
    std::atomic<std::uint64_t> decodedFrames { 0 };
    std::atomic<std::uint64_t> publishedSnapshots { 0 };
    std::atomic<std::uint64_t> rejectedIntervals { 0 };
    std::atomic<std::uint64_t> oversizedSnapshots { 0 };
    std::atomic<std::uint64_t> latestIntervalId { 0 };
    std::atomic<std::uint64_t> latestTimingRevision { 0 };
    std::atomic<RemoteVideoPresenterError> lastError { RemoteVideoPresenterError::none };
    std::atomic<bool> hasSnapshot { false };
    mutable std::mutex detailMutex;
    std::string lastDetail;
};

// The realtime counterpart keeps one Media Foundation decoder per remote
// peer. It accepts one already-depacketized Annex-B H.264 access unit at a
// time and publishes only the latest bounded JPEG snapshot to the WebView
// resource provider. No camera, RTP track, socket, or raw NV12 frame crosses
// the page boundary.
struct RealtimeVideoSnapshot
{
    std::string peerId;
    std::uint64_t generation = 0;
    std::int64_t timestampMicros = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> jpegBytes;
};

class RealtimeVideoPresenter final
{
public:
    RealtimeVideoPresenter();
    ~RealtimeVideoPresenter();

    RealtimeVideoPresenter (const RealtimeVideoPresenter&) = delete;
    RealtimeVideoPresenter& operator= (const RealtimeVideoPresenter&) = delete;

    [[nodiscard]] bool submit (std::string peerId,
                               std::span<const std::uint8_t> accessUnit,
                               std::uint32_t width,
                               std::uint32_t height,
                               std::uint32_t frameRate,
                               std::int64_t timestampMicros,
                               bool keyFrame,
                               std::string* reason = nullptr);
    // The snapshot with the highest generation across all peers, kept for
    // the single-focus stage view.
    [[nodiscard]] std::shared_ptr<const RealtimeVideoSnapshot> getLatestSnapshot() const;
    [[nodiscard]] std::shared_ptr<const RealtimeVideoSnapshot> getLatestSnapshot (
        const std::string& peerId) const;
    // Every peer's newest snapshot, for per-peer channel-strip previews.
    [[nodiscard]] std::vector<std::shared_ptr<const RealtimeVideoSnapshot>> getLatestSnapshots() const;
    void removePeer (const std::string& peerId);
    [[nodiscard]] std::uint64_t getSubmittedAccessUnits() const noexcept
    {
        return submittedAccessUnits.load (std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t getDecodedFrames() const noexcept
    {
        return decodedOutputFrames.load (std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t getPublishedSnapshots() const noexcept
    {
        return publishedSnapshots.load (std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t getConvertFailures() const noexcept
    {
        return convertFailures.load (std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t getSubmitFailures() const noexcept
    {
        return submitFailures.load (std::memory_order_relaxed);
    }
    [[nodiscard]] std::string getLastFailureDetail() const
    {
        const std::lock_guard lock (mutex);
        return lastFailureDetail;
    }
    void clear();

private:
    struct DecoderState;

    // Decode work is deliberately kept off the caller's thread: submit() runs
    // on the engine message thread for every inbound RTP access unit, and a
    // synchronous Media Foundation decode plus NV12->BGR->JPEG conversion per
    // frame saturates that thread badly enough to starve command dispatch.
    // Access units are queued here and a single worker owns every decoder, so
    // the MFT owner-thread constraint still holds.
    struct PendingAccessUnit
    {
        std::string peerId;
        std::vector<std::uint8_t> bytes;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t frameRate = 0;
        std::int64_t timestampMicros = 0;
        bool keyFrame = false;
    };

    enum class WorkItemKind : std::uint8_t
    {
        accessUnit,
        clearAll,
        removePeer,
    };

    struct WorkItem
    {
        WorkItemKind kind = WorkItemKind::accessUnit;
        std::string peerId;
        PendingAccessUnit accessUnit;
    };

    void workerLoop() noexcept;
    void processAccessUnit (const PendingAccessUnit& item);
    bool enqueueWorkItem (WorkItem&& item);

    mutable std::mutex mutex;
    std::unordered_map<std::string, std::unique_ptr<DecoderState>> decoders;
    std::unordered_map<std::string, std::shared_ptr<const RealtimeVideoSnapshot>> latestSnapshots;
    std::shared_ptr<const RealtimeVideoSnapshot> latestSnapshot;
    std::uint64_t nextGeneration = 0;

    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<WorkItem> queue;
    bool stopping = false;
    std::thread workerThread;
    std::atomic<std::uint64_t> submittedAccessUnits { 0 };
    std::atomic<std::uint64_t> decodedOutputFrames { 0 };
    std::atomic<std::uint64_t> publishedSnapshots { 0 };
    std::atomic<std::uint64_t> convertFailures { 0 };
    std::atomic<std::uint64_t> submitFailures { 0 };
    std::string lastFailureDetail;
    RemoteVideoPresenterSettings settings;
};

} // namespace ninjam::video
