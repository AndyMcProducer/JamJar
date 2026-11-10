#pragma once

#include "IntervalMediaWorker.h"
#include "IntervalProtocol.h"
#include "MediaFoundationVideo.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace ninjam::video
{

// The bridge owns the camera thread that sits between Media Foundation's
// device/media timestamp domain and the room-clock domain used by interval
// transport. It has no automatic startup: construct it freely, then call
// start() only after the user has explicitly enabled a selected camera.
enum class CameraIntervalBridgeError : std::uint8_t
{
    none,
    notConfigured,
    alreadyRunning,
    invalidSettings,
    invalidTimingChange,
    captureStartFailed,
    captureReadFailed,
    deliveryRejected,
    callbackFailed,
};

[[nodiscard]] const char* describeCameraIntervalBridgeError (
    CameraIntervalBridgeError error) noexcept;

struct CameraIntervalBridgeResult
{
    CameraIntervalBridgeError error = CameraIntervalBridgeError::none;
    std::string detail;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == CameraIntervalBridgeError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
};

// The H.264 delivery callback runs on the dedicated camera thread. It should
// normally move the access unit into IntervalMediaWorker::submitH264AccessUnit
// and return promptly; it must not touch the ASIO callback or WebView.
struct CameraIntervalBridgeCallbacks
{
    std::function<bool(media::H264CaptureAccessUnit&& accessUnit, std::string* reason)>
        submitAccessUnit;
    // Runs on the dedicated camera worker with an owned, bounded native JPEG
    // snapshot. It is best-effort: a slow or failing preview consumer must
    // not block interval capture, audio, or WebView. The companion normally
    // atomically swaps this into a native-only resource handoff.
    std::function<void(MediaFoundationJpegPreviewFrame&& preview)> submitPreview;
    // Runs on the dedicated camera worker with a bounded packed NV12 frame
    // intended only for the native Direct3D preview overlay. The callback
    // must atomically replace a latest-frame mailbox and return immediately;
    // it must never render or block the interval encoder.
    std::function<void(MediaFoundationNv12PreviewFrame&& preview)> submitGpuPreview;
    std::function<void(std::string_view detail)> onDiagnostic;
};

struct CameraIntervalBridgeSettings
{
    MediaFoundationVideoCaptureSettings capture;
    RoomIntervalClock initialClock;

    // Must return local timestamps in the same room-clock domain supplied to
    // IntervalMediaWorker (including any authoritative server clock offset).
    std::function<std::int64_t()> roomNowMicros;
    CameraIntervalBridgeCallbacks callbacks;

    // Live rooms retain the same native Media Foundation capture/encoder and
    // preview path, but must never wait for a musical boundary or discard
    // P-frames between interval keyframes. With this enabled every complete
    // H.264 access unit is delivered promptly with a local media timestamp.
    bool realtimePassthrough = false;

    // Direct P2P RTP has no musical boundary on which to request an IDR. A
    // bounded periodic request lets a peer that joins after capture begins
    // initialise its decoder promptly, without turning every video frame
    // into an expensive IDR.
    std::int64_t realtimeKeyframeIntervalMicros = 1'000'000;

    // Request an IDR shortly ahead of each interval boundary. A synchronous
    // MFT can only honour that request on a later input frame, so the bridge
    // accepts a nearby random-access AU and gives that one AU the exact
    // room-boundary timestamp. The implementation never retimes an AU more
    // than its small built-in early tolerance, even if a caller requests a
    // larger lead: moving an arbitrary old keyframe into the future would
    // make the interval's visual content misleading.
    std::int64_t keyframeLeadMicros = 250'000;
    std::int64_t keyframeGraceMicros = 750'000;

    // A bounded consecutive-error policy prevents a disconnected or denied
    // camera from turning the capture thread into a busy loop.
    std::uint32_t maxConsecutiveReadFailures = 5;

    [[nodiscard]] bool isValid() const noexcept;
};

struct CameraIntervalBridgeStatus
{
    bool configured = false;
    bool running = false;
    bool captureStarted = false;
    // The source reader's negotiated format. These are zero when capture is
    // inactive, so callers cannot mistake a remembered user selection for a
    // live camera format.
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;
    // The active H.264 implementation selected by Media Foundation after it
    // has completed its start-time capability/keyframe checks. `none` means
    // capture is inactive or failed before an encoder became usable.
    H264EncoderKind encoderKind = H264EncoderKind::none;
    // An upper bound for native JPEG feedback. It is kept at or below the
    // negotiated source rate and does not affect interval H.264 capture.
    std::uint32_t previewFrameRate = 0;
    // The native overlay has registered a raw-frame mailbox. It may still
    // fall back to JPEG when the selected source format exceeds the bounded
    // raw handoff budget.
    bool gpuPreviewAvailable = false;
    // True only when the bridge is currently using the raw-NV12 handoff for
    // a native GPU preview. JPEG feedback remains the fallback when false.
    bool gpuPreviewActive = false;
    std::uint32_t gpuPreviewFrameRate = 0;
    std::uint64_t activeTimingRevision = 0;
    std::int64_t nextBoundaryRoomMicros = 0;
    std::uint64_t capturedAccessUnits = 0;
    std::uint64_t deliveredAccessUnits = 0;
    std::uint64_t droppedAccessUnits = 0;
    std::uint64_t requestedKeyframes = 0;
    std::uint64_t boundaryKeyframes = 0;
    std::uint64_t timingChangesRejected = 0;
    CameraIntervalBridgeError lastError = CameraIntervalBridgeError::none;
    std::string lastDetail;
};

// Captures/encodes H.264 on exactly one Media Foundation thread, maps camera
// timestamps to the room clock, and hands resulting AUs to the interval
// worker. It deliberately does not decode or present video; that stays on the
// native presentation path so the embedded page never gets camera privileges.
class CameraIntervalBridge final
{
public:
    CameraIntervalBridge() = default;
    ~CameraIntervalBridge();

    CameraIntervalBridge(const CameraIntervalBridge&) = delete;
    CameraIntervalBridge& operator= (const CameraIntervalBridge&) = delete;

    // Starts the dedicated capture thread. The first camera activation occurs
    // inside that thread, after this explicit user-authorized call.
    [[nodiscard]] bool start (CameraIntervalBridgeSettings settings,
                              std::string* reason = nullptr);
    void stop();

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] CameraIntervalBridgeStatus getStatus() const;

    // Safe from the message/signalling thread. The new room clock is adopted
    // only at its stated future boundary; active capture is never retimed in
    // the middle of an interval.
    [[nodiscard]] bool scheduleTimingChange (ScheduledRoomTimingChange change,
                                             std::string* reason = nullptr);

    // Enumerating is permission-free and does not activate a camera.
    [[nodiscard]] static MediaFoundationVideoResult enumerateCameraDevices (
        std::vector<MediaFoundationCameraDevice>& devices);

    // Mode discovery is intentionally separate from permission-free device
    // enumeration and requires an explicit user-selected camera.
    [[nodiscard]] static MediaFoundationVideoResult enumerateCameraModes (
        const std::wstring& cameraSymbolicLink,
        std::vector<MediaFoundationCameraMode>& modes);

private:
    struct BoundaryTarget
    {
        std::uint64_t intervalId = 0;
        std::uint64_t timingRevision = 0;
        std::int64_t roomBoundaryMicros = 0;
        bool keyframeRequested = false;
    };

    void captureLoop();
    void applyPendingTimingChanges (std::int64_t nowRoomMicros);
    void updateBoundaryTarget (MediaFoundationH264Capture& capture,
                               std::int64_t nowRoomMicros);
    void handleAccessUnit (CapturedH264AccessUnit&& accessUnit,
                           std::int64_t nowRoomMicros);
    void reportError (CameraIntervalBridgeError error, std::string detail = {});
    void reportDiagnostic (std::string detail);

    [[nodiscard]] const RoomIntervalClock* clockForRoomTime (
        std::int64_t roomMicros) const noexcept;
    [[nodiscard]] std::optional<BoundaryTarget> nextBoundaryAfter (
        std::int64_t roomMicros) const noexcept;
    [[nodiscard]] bool acceptTimingChange (const ScheduledRoomTimingChange& change,
                                            std::int64_t nowRoomMicros) noexcept;
    [[nodiscard]] std::int64_t mapSourceTimestampToRoomMicros (
        std::int64_t sourceTimestamp100ns) const noexcept;

    // Lifecycle calls are expected from one owner/UI thread. The capture
    // thread keeps all Media Foundation objects local, so stop() never calls
    // Media Foundation across a COM apartment boundary.
    mutable std::mutex lifecycleMutex;
    std::thread captureThread;
    std::atomic<bool> stopRequested { false };
    std::atomic<bool> configured { false };
    std::atomic<bool> running { false };
    std::atomic<bool> captureStarted { false };
    std::atomic<std::uint32_t> captureWidth { 0 };
    std::atomic<std::uint32_t> captureHeight { 0 };
    std::atomic<std::uint32_t> captureFrameRate { 0 };
    std::atomic<H264EncoderKind> encoderKind { H264EncoderKind::none };
    std::atomic<std::uint32_t> previewFrameRate { 0 };
    std::atomic<bool> gpuPreviewAvailable { false };
    std::atomic<bool> gpuPreviewActive { false };
    std::atomic<std::uint32_t> gpuPreviewFrameRate { 0 };

    CameraIntervalBridgeSettings settings;

    // These are written only by captureLoop() after atomically draining this
    // control queue. scheduleTimingChange() is safe from the UI thread.
    mutable std::mutex controlMutex;
    std::condition_variable controlWake;
    std::deque<ScheduledRoomTimingChange> timingCommands;
    std::vector<RoomIntervalClock> clocks;
    std::optional<BoundaryTarget> boundaryTarget;

    // Camera-to-room mapping and boundary retiming are capture-thread-only.
    bool sourceAnchorValid = false;
    std::int64_t sourceAnchorTimestamp100ns = 0;
    std::int64_t sourceAnchorRoomMicros = 0;
    bool boundaryRetimingActive = false;
    std::int64_t retimingSourceTimestamp100ns = 0;
    std::int64_t retimingRoomMicros = 0;
    std::int64_t lastDeliveredRoomMicros = 0;
    bool hasDeliveredInterval = false;
    std::uint64_t lastDeliveredIntervalId = 0;
    std::int64_t lastDeliveredIntervalStartRoomMicros = 0;

    std::atomic<std::uint64_t> activeTimingRevision { 0 };
    std::atomic<std::int64_t> nextBoundaryRoomMicros { 0 };
    std::atomic<std::uint64_t> capturedAccessUnits { 0 };
    std::atomic<std::uint64_t> deliveredAccessUnits { 0 };
    std::atomic<std::uint64_t> droppedAccessUnits { 0 };
    std::atomic<std::uint64_t> requestedKeyframes { 0 };
    std::atomic<std::uint64_t> boundaryKeyframes { 0 };
    std::atomic<std::uint64_t> timingChangesRejected { 0 };
    std::atomic<CameraIntervalBridgeError> lastError { CameraIntervalBridgeError::none };
    mutable std::mutex detailMutex;
    std::string lastDetail;
};

} // namespace ninjam::video
