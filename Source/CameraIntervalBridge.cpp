#include "CameraIntervalBridge.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace ninjam::video
{
namespace
{

constexpr std::int64_t kMicrosPerSecond = 1'000'000;
constexpr std::int64_t kTicks100nsPerMicrosecond = 10;
constexpr std::int64_t kMaximumKeyframeWindowMicros = 10 * kMicrosPerSecond;
// An encoder may not honour a force-IDR request on the immediately next
// frame. A small early retime is acceptable for an interval boundary, but an
// 800 ms (or user-configured multi-second) shift is not: it would assign an
// unrelated old image to a future musical take.
constexpr std::int64_t kMaximumEarlyKeyframeRetimingMicros = 250'000;
constexpr auto kFailureBackoff = std::chrono::milliseconds { 25 };
// Keep a very small JPEG safety path alive while the full-rate D3D overlay is
// selected. A GPU device can be available yet fail to receive or present its
// first raw camera frame; without this, the WebView would hide its known-good
// preview and leave a black rectangle. Six fps is deliberately cheap enough
// not to compete with the 30 fps raw overlay or interval H.264 encoder.
constexpr std::uint32_t kGpuPreviewSafetyJpegFrameRate = 6;

[[nodiscard]] bool fitsNativePreviewBound (
    const MediaFoundationNv12PreviewSettings& settings,
    const std::uint32_t width,
    const std::uint32_t height) noexcept
{
    // Capture settings already require even dimensions. Keep this check here
    // so a malformed caller cannot accidentally enable a fractional NV12
    // frame size before the Media Foundation worker validates it.
    if (width == 0 || height == 0 || (width & 1u) != 0 || (height & 1u) != 0)
        return false;

    const auto lumaBytes = static_cast<std::uint64_t> (width) * height;
    const auto packedBytes = lumaBytes + lumaBytes / 2u;
    return packedBytes != 0
        && packedBytes <= static_cast<std::uint64_t> (settings.maxFrameBytes);
}

[[nodiscard]] bool isFinitePositiveMicros (std::int64_t value) noexcept
{
    return value > 0 && value <= kMaximumKeyframeWindowMicros;
}

[[nodiscard]] std::int64_t addSaturated (std::int64_t left,
                                         std::int64_t right) noexcept
{
    if (right > 0 && left > std::numeric_limits<std::int64_t>::max() - right)
        return std::numeric_limits<std::int64_t>::max();
    if (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)
        return std::numeric_limits<std::int64_t>::min();
    return left + right;
}

[[nodiscard]] std::int64_t ticks100nsToMicros (std::int64_t ticks) noexcept
{
    // Media Foundation timestamps are in 100 ns ticks. Integer division is
    // intentional: exact alignment happens only at a boundary keyframe.
    return ticks / kTicks100nsPerMicrosecond;
}

[[nodiscard]] bool sameClock (const RoomIntervalClock& left,
                               const RoomIntervalClock& right) noexcept
{
    return left.firstIntervalId == right.firstIntervalId
        && left.roomEpochMicros == right.roomEpochMicros
        && left.bpm == right.bpm
        && left.beatsPerInterval == right.beatsPerInterval
        && left.revision == right.revision;
}

} // namespace

const char* describeCameraIntervalBridgeError (CameraIntervalBridgeError error) noexcept
{
    switch (error)
    {
        case CameraIntervalBridgeError::none:                return "ok";
        case CameraIntervalBridgeError::notConfigured:       return "the camera interval bridge is not configured";
        case CameraIntervalBridgeError::alreadyRunning:      return "the camera interval bridge is already running";
        case CameraIntervalBridgeError::invalidSettings:     return "the camera interval bridge settings are invalid";
        case CameraIntervalBridgeError::invalidTimingChange: return "the future camera timing revision is invalid";
        case CameraIntervalBridgeError::captureStartFailed:  return "Media Foundation camera capture could not start";
        case CameraIntervalBridgeError::captureReadFailed:   return "Media Foundation camera capture failed while reading";
        case CameraIntervalBridgeError::deliveryRejected:    return "the interval worker rejected a camera access unit";
        case CameraIntervalBridgeError::callbackFailed:      return "a camera interval bridge callback failed";
    }

    return "unknown camera interval bridge error";
}

bool CameraIntervalBridgeSettings::isValid() const noexcept
{
    return capture.isValid()
        && isNativeIntervalDurationSupported (initialClock)
        && roomNowMicros != nullptr
        && callbacks.submitAccessUnit != nullptr
        && isFinitePositiveMicros (keyframeLeadMicros)
        && isFinitePositiveMicros (keyframeGraceMicros)
        && isFinitePositiveMicros (realtimeKeyframeIntervalMicros)
        && maxConsecutiveReadFailures != 0;
}

CameraIntervalBridge::~CameraIntervalBridge()
{
    stop();
}

bool CameraIntervalBridge::start (CameraIntervalBridgeSettings requestedSettings,
                                  std::string* reason)
{
    if (! requestedSettings.isValid())
    {
        if (reason != nullptr)
            *reason = describeCameraIntervalBridgeError (CameraIntervalBridgeError::invalidSettings);
        reportError (CameraIntervalBridgeError::invalidSettings,
                     "Camera settings, room clock, or interval callback are invalid.");
        return false;
    }

    stop();

    {
        std::scoped_lock lifecycleLock { lifecycleMutex };
        settings = std::move (requestedSettings);
        stopRequested.store (false, std::memory_order_release);
        configured.store (true, std::memory_order_release);
        running.store (false, std::memory_order_release);
        captureStarted.store (false, std::memory_order_release);
        captureWidth.store (0, std::memory_order_release);
        captureHeight.store (0, std::memory_order_release);
        captureFrameRate.store (0, std::memory_order_release);
        encoderKind.store (H264EncoderKind::none, std::memory_order_release);
        previewFrameRate.store (0, std::memory_order_release);
        gpuPreviewAvailable.store (settings.callbacks.submitGpuPreview != nullptr,
                                   std::memory_order_release);
        gpuPreviewActive.store (false, std::memory_order_release);
        gpuPreviewFrameRate.store (0, std::memory_order_release);

        {
            std::scoped_lock controlLock { controlMutex };
            timingCommands.clear();
            clocks.clear();
            clocks.push_back (settings.initialClock);
            boundaryTarget.reset();
        }

        sourceAnchorValid = false;
        sourceAnchorTimestamp100ns = 0;
        sourceAnchorRoomMicros = 0;
        boundaryRetimingActive = false;
        retimingSourceTimestamp100ns = 0;
        retimingRoomMicros = 0;
        lastDeliveredRoomMicros = 0;
        hasDeliveredInterval = false;
        lastDeliveredIntervalId = 0;
        lastDeliveredIntervalStartRoomMicros = 0;

        activeTimingRevision.store (settings.initialClock.revision, std::memory_order_release);
        nextBoundaryRoomMicros.store (0, std::memory_order_release);
        capturedAccessUnits.store (0, std::memory_order_release);
        deliveredAccessUnits.store (0, std::memory_order_release);
        droppedAccessUnits.store (0, std::memory_order_release);
        requestedKeyframes.store (0, std::memory_order_release);
        boundaryKeyframes.store (0, std::memory_order_release);
        timingChangesRejected.store (0, std::memory_order_release);
        lastError.store (CameraIntervalBridgeError::none, std::memory_order_release);
        {
            std::scoped_lock detailLock { detailMutex };
            lastDetail = "Camera start requested; Media Foundation will open the device on its dedicated worker.";
        }

        captureThread = std::thread ([this] { captureLoop(); });
    }

    if (reason != nullptr)
        reason->clear();
    return true;
}

void CameraIntervalBridge::stop()
{
    std::thread threadToJoin;
    {
        std::scoped_lock lifecycleLock { lifecycleMutex };
        stopRequested.store (true, std::memory_order_release);
        controlWake.notify_all();

        if (captureThread.joinable())
            threadToJoin = std::move (captureThread);
    }

    if (threadToJoin.joinable())
        threadToJoin.join();

    running.store (false, std::memory_order_release);
    captureStarted.store (false, std::memory_order_release);
    captureWidth.store (0, std::memory_order_release);
    captureHeight.store (0, std::memory_order_release);
    captureFrameRate.store (0, std::memory_order_release);
    encoderKind.store (H264EncoderKind::none, std::memory_order_release);
    previewFrameRate.store (0, std::memory_order_release);
    gpuPreviewAvailable.store (false, std::memory_order_release);
    gpuPreviewActive.store (false, std::memory_order_release);
    gpuPreviewFrameRate.store (0, std::memory_order_release);
    nextBoundaryRoomMicros.store (0, std::memory_order_release);
}

bool CameraIntervalBridge::isRunning() const noexcept
{
    return running.load (std::memory_order_acquire);
}

CameraIntervalBridgeStatus CameraIntervalBridge::getStatus() const
{
    CameraIntervalBridgeStatus status;
    status.configured = configured.load (std::memory_order_acquire);
    status.running = running.load (std::memory_order_acquire);
    status.captureStarted = captureStarted.load (std::memory_order_acquire);
    status.width = captureWidth.load (std::memory_order_acquire);
    status.height = captureHeight.load (std::memory_order_acquire);
    status.frameRate = captureFrameRate.load (std::memory_order_acquire);
    status.encoderKind = encoderKind.load (std::memory_order_acquire);
    status.previewFrameRate = previewFrameRate.load (std::memory_order_acquire);
    status.gpuPreviewAvailable = gpuPreviewAvailable.load (std::memory_order_acquire);
    status.gpuPreviewActive = gpuPreviewActive.load (std::memory_order_acquire);
    status.gpuPreviewFrameRate = gpuPreviewFrameRate.load (std::memory_order_acquire);
    status.activeTimingRevision = activeTimingRevision.load (std::memory_order_acquire);
    status.nextBoundaryRoomMicros = nextBoundaryRoomMicros.load (std::memory_order_acquire);
    status.capturedAccessUnits = capturedAccessUnits.load (std::memory_order_acquire);
    status.deliveredAccessUnits = deliveredAccessUnits.load (std::memory_order_acquire);
    status.droppedAccessUnits = droppedAccessUnits.load (std::memory_order_acquire);
    status.requestedKeyframes = requestedKeyframes.load (std::memory_order_acquire);
    status.boundaryKeyframes = boundaryKeyframes.load (std::memory_order_acquire);
    status.timingChangesRejected = timingChangesRejected.load (std::memory_order_acquire);
    status.lastError = lastError.load (std::memory_order_acquire);

    std::scoped_lock detailLock { detailMutex };
    status.lastDetail = lastDetail;
    return status;
}

bool CameraIntervalBridge::scheduleTimingChange (ScheduledRoomTimingChange change,
                                                  std::string* reason)
{
    if (! configured.load (std::memory_order_acquire))
    {
        if (reason != nullptr)
            *reason = describeCameraIntervalBridgeError (CameraIntervalBridgeError::notConfigured);
        return false;
    }

    if (! isNativeIntervalDurationSupported (change.clock)
        || change.effectiveFromInterval != change.clock.firstIntervalId)
    {
        if (reason != nullptr)
            *reason = describeCameraIntervalBridgeError (CameraIntervalBridgeError::invalidTimingChange);
        ++timingChangesRejected;
        reportError (CameraIntervalBridgeError::invalidTimingChange,
                     "Rejected a malformed future camera timing revision.");
        return false;
    }

    {
        std::scoped_lock controlLock { controlMutex };
        if (timingCommands.size() >= 8)
        {
            if (reason != nullptr)
                *reason = "Too many future camera timing revisions are queued.";
            ++timingChangesRejected;
            return false;
        }

        timingCommands.push_back (std::move (change));
    }

    controlWake.notify_one();
    if (reason != nullptr)
        reason->clear();
    return true;
}

MediaFoundationVideoResult CameraIntervalBridge::enumerateCameraDevices (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    return MediaFoundationH264Capture::enumerateCameraDevices (devices);
}

MediaFoundationVideoResult CameraIntervalBridge::enumerateCameraModes (
    const std::wstring& cameraSymbolicLink,
    std::vector<MediaFoundationCameraMode>& modes)
{
    return MediaFoundationH264Capture::enumerateCameraModes (cameraSymbolicLink, modes);
}

void CameraIntervalBridge::captureLoop()
{
    try
    {
        MediaFoundationH264Capture capture;
        // A Direct3D overlay registers a raw-NV12 mailbox. Its synchronous
        // capture copy is bounded before the source opens; if the selected
        // format is too large, retain the JPEG WebView route instead. A small
        // JPEG safety snapshot also stays active alongside the raw path so a
        // failed first D3D presentation never produces a black preview pane.
        auto captureSettings = settings.capture;
        const auto requestedGpuPreview = settings.callbacks.submitGpuPreview != nullptr
            && fitsNativePreviewBound (captureSettings.nativePreview,
                                       captureSettings.width, captureSettings.height);
        captureSettings.nativePreview.enabled = requestedGpuPreview;
        captureSettings.nativePreview.maxFrameRate = std::min (
            captureSettings.nativePreview.maxFrameRate, captureSettings.frameRate);
        // The raw D3D path is preferred, but availability alone is not proof
        // that it has presented a camera frame. Retain a low-rate JPEG safety
        // snapshot alongside it, so the page has a real fallback while the
        // overlay warms up or if a driver rejects its raw presentation path.
        captureSettings.localPreview.enabled = settings.callbacks.submitPreview != nullptr;
        // The preview is a bounded native JPEG convenience, never a second
        // full-rate video pipeline. Never ask it to work faster than its
        // camera source, and keep it especially light while D3D is active.
        captureSettings.localPreview.maxFrameRate = std::min (
            captureSettings.localPreview.maxFrameRate, captureSettings.frameRate);
        if (requestedGpuPreview)
            captureSettings.localPreview.maxFrameRate = std::min (
                captureSettings.localPreview.maxFrameRate, kGpuPreviewSafetyJpegFrameRate);
        auto startResult = capture.start (captureSettings);
        if (! startResult)
        {
            reportError (CameraIntervalBridgeError::captureStartFailed,
                         startResult.detail.empty()
                             ? describeMediaFoundationVideoError (startResult.error)
                             : startResult.detail);
            return;
        }

        // A NINJAM-style interval can only be independently decoded when its
        // first AU is a boundary IDR. The bridge deliberately drops ordinary
        // P-frames while waiting for that AU, so accepting an MFT that cannot
        // force keyframes would otherwise leave the user with an apparently
        // running camera that can never emit a valid take.
        auto captureStatus = capture.getStatus();
        if (captureSettings.nativePreview.enabled
            && ! fitsNativePreviewBound (captureSettings.nativePreview,
                                         captureStatus.width, captureStatus.height))
        {
            // A source is allowed to negotiate a different actual type than
            // requested. Reopen before reading any samples so an oversized
            // raw copy cannot leave the camera without either preview route.
            // JPEG applies its independent downscale/bound after this restart.
            capture.stop();
            captureSettings.nativePreview.enabled = false;
            captureSettings.localPreview.enabled = settings.callbacks.submitPreview != nullptr;
            startResult = capture.start (captureSettings);
            if (! startResult)
            {
                reportError (CameraIntervalBridgeError::captureStartFailed,
                             startResult.detail.empty()
                                 ? describeMediaFoundationVideoError (startResult.error)
                                 : startResult.detail);
                return;
            }
            captureStatus = capture.getStatus();
        }
        if (! captureStatus.keyframeRequestSupported)
        {
            capture.stop();
            reportError (CameraIntervalBridgeError::captureStartFailed,
                         "The selected H.264 encoder cannot force boundary keyframes.");
            return;
        }

        // A live RTP receiver must be able to begin decode promptly, but it
        // must not wait for a BPM/BPI boundary. Request an opening IDR and a
        // modest periodic cadence so a peer which joins later gets a clean
        // decoder entry point even when no RTCP PLI has been emitted yet.
        std::int64_t nextRealtimeKeyframeRequestMicros = 0;
        if (settings.realtimePassthrough)
        {
            capture.requestKeyFrame();
            ++requestedKeyframes;
            const auto now = settings.roomNowMicros();
            if (now > 0)
                nextRealtimeKeyframeRequestMicros = now + settings.realtimeKeyframeIntervalMicros;
        }

        // Publish the source-reader format only after Media Foundation has
        // successfully negotiated it. A device is allowed to return a valid
        // actual type which differs from the requested selection.
        captureWidth.store (captureStatus.width, std::memory_order_release);
        captureHeight.store (captureStatus.height, std::memory_order_release);
        captureFrameRate.store (captureStatus.frameRate, std::memory_order_release);
        encoderKind.store (captureStatus.encoderKind, std::memory_order_release);
        previewFrameRate.store (captureSettings.localPreview.enabled
                                    ? std::min (captureSettings.localPreview.maxFrameRate,
                                                captureStatus.frameRate)
                                    : 0u,
                                std::memory_order_release);
        gpuPreviewAvailable.store (settings.callbacks.submitGpuPreview != nullptr,
                                   std::memory_order_release);
        gpuPreviewActive.store (captureSettings.nativePreview.enabled,
                                std::memory_order_release);
        gpuPreviewFrameRate.store (captureSettings.nativePreview.enabled
                                        ? std::min (captureSettings.nativePreview.maxFrameRate,
                                                    captureStatus.frameRate)
                                        : 0u,
                                   std::memory_order_release);

        captureStarted.store (true, std::memory_order_release);
        running.store (true, std::memory_order_release);
        reportDiagnostic ("Camera capture started on the dedicated Media Foundation worker.");

        std::uint32_t consecutiveFailures = 0;
        while (! stopRequested.load (std::memory_order_acquire))
        {
            const auto nowBeforeRead = settings.roomNowMicros();
            if (nowBeforeRead <= 0)
            {
                reportError (CameraIntervalBridgeError::invalidSettings,
                             "The room clock callback returned an invalid timestamp.");
                break;
            }

            if (! settings.realtimePassthrough)
            {
                applyPendingTimingChanges (nowBeforeRead);
                updateBoundaryTarget (capture, nowBeforeRead);
            }
            else if (nextRealtimeKeyframeRequestMicros > 0
                     && nowBeforeRead >= nextRealtimeKeyframeRequestMicros)
            {
                capture.requestKeyFrame();
                ++requestedKeyframes;
                nextRealtimeKeyframeRequestMicros = nowBeforeRead
                                                   + settings.realtimeKeyframeIntervalMicros;
            }

            auto read = capture.readNext();
            // A D3D-aware MFT may only reveal that it rejects system-memory
            // input on the first source sample. MediaFoundationH264Capture
            // can then safely retry that untouched sample with its software
            // fallback, so refresh the externally visible backend here rather
            // than leaving the WebView claiming GPU H.264 for the session.
            const auto liveEncoderKind = capture.getStatus().encoderKind;
            const auto previousEncoderKind = encoderKind.exchange (
                liveEncoderKind, std::memory_order_acq_rel);
            if (previousEncoderKind != liveEncoderKind)
            {
                reportDiagnostic (liveEncoderKind == H264EncoderKind::software
                                      ? "Camera H.264 capture switched to the software fallback."
                                      : "Camera H.264 encoder backend changed.");
            }

            // A source sample can have yielded a perfectly good local preview
            // before a later H.264 input/output step reports an error. The
            // preview is observational, so publish it first instead of
            // unnecessarily turning a transient encoder fault into a black
            // local camera pane.
            if (read.hasNativePreviewFrame && settings.callbacks.submitGpuPreview)
            {
                try
                {
                    settings.callbacks.submitGpuPreview (std::move (read.nativePreviewFrame));
                }
                catch (...)
                {
                    // The raw overlay mailbox is observational. A renderer
                    // fault must never affect H.264 interval capture.
                    reportDiagnostic ("Dropped a native GPU camera preview after its consumer threw.");
                }
            }

            if (read.hasPreviewFrame && settings.callbacks.submitPreview)
            {
                try
                {
                    settings.callbacks.submitPreview (std::move (read.previewFrame));
                }
                catch (...)
                {
                    // Preview is intentionally observational. Do not convert
                    // a consumer/UI fault into a camera or interval failure.
                    reportDiagnostic ("Dropped a native camera preview after its consumer threw.");
                }
            }

            if (! read.result)
            {
                ++consecutiveFailures;
                reportError (CameraIntervalBridgeError::captureReadFailed,
                             read.result.detail.empty()
                                 ? describeMediaFoundationVideoError (read.result.error)
                                 : read.result.detail);

                if (consecutiveFailures >= settings.maxConsecutiveReadFailures)
                    break;

                std::unique_lock controlLock { controlMutex };
                controlWake.wait_for (controlLock, kFailureBackoff, [this]
                {
                    return stopRequested.load (std::memory_order_acquire)
                        || ! timingCommands.empty();
                });
                continue;
            }

            consecutiveFailures = 0;
            const auto nowAfterRead = settings.roomNowMicros();
            if (nowAfterRead <= 0)
            {
                reportError (CameraIntervalBridgeError::invalidSettings,
                             "The room clock callback returned an invalid timestamp.");
                break;
            }

            if (! settings.realtimePassthrough)
            {
                applyPendingTimingChanges (nowAfterRead);
                updateBoundaryTarget (capture, nowAfterRead);
            }

            if (read.hasAccessUnit)
                handleAccessUnit (std::move (read.accessUnit), nowAfterRead);
        }

        // This stays on the same thread that created the COM/MFT objects.
        // stop() above only requests shutdown and joins this loop.
        capture.stop();
    }
    catch (const std::exception& exception)
    {
        reportError (CameraIntervalBridgeError::callbackFailed,
                     std::string { "Camera worker stopped after an exception: " } + exception.what());
    }
    catch (...)
    {
        reportError (CameraIntervalBridgeError::callbackFailed,
                     "Camera worker stopped after an unknown exception.");
    }

    running.store (false, std::memory_order_release);
    captureStarted.store (false, std::memory_order_release);
    captureWidth.store (0, std::memory_order_release);
    captureHeight.store (0, std::memory_order_release);
    captureFrameRate.store (0, std::memory_order_release);
    encoderKind.store (H264EncoderKind::none, std::memory_order_release);
    previewFrameRate.store (0, std::memory_order_release);
    gpuPreviewActive.store (false, std::memory_order_release);
    gpuPreviewFrameRate.store (0, std::memory_order_release);
    nextBoundaryRoomMicros.store (0, std::memory_order_release);
}

void CameraIntervalBridge::applyPendingTimingChanges (const std::int64_t nowRoomMicros)
{
    std::deque<ScheduledRoomTimingChange> commands;
    {
        std::scoped_lock controlLock { controlMutex };
        commands.swap (timingCommands);
    }

    for (const auto& change : commands)
    {
        if (! acceptTimingChange (change, nowRoomMicros))
        {
            ++timingChangesRejected;
            reportError (CameraIntervalBridgeError::invalidTimingChange,
                         "Rejected a non-continuous or no-longer-future camera timing revision.");
            continue;
        }

        // A target belonging to the old clock might no longer be the next
        // valid boundary after a scheduled BPM/BPI revision.
        if (boundaryTarget.has_value()
            && boundaryTarget->roomBoundaryMicros >= change.clock.roomEpochMicros)
            boundaryTarget.reset();
    }
}

void CameraIntervalBridge::updateBoundaryTarget (MediaFoundationH264Capture& capture,
                                                  const std::int64_t nowRoomMicros)
{
    if (boundaryTarget.has_value()
        && nowRoomMicros > addSaturated (boundaryTarget->roomBoundaryMicros,
                                         settings.keyframeGraceMicros))
    {
        reportDiagnostic ("The requested boundary keyframe did not arrive in time; targeting the next interval.");
        boundaryTarget.reset();
    }

    if (! boundaryTarget.has_value())
    {
        boundaryTarget = nextBoundaryAfter (nowRoomMicros);

        // A forced keyframe may have been prepared before its future room
        // boundary. Do not request/retime another keyframe to that already
        // assigned timestamp while local time is still approaching it.
        for (int guard = 0; boundaryTarget.has_value()
                            && lastDeliveredRoomMicros != 0
                            && boundaryTarget->roomBoundaryMicros <= lastDeliveredRoomMicros
                            && guard < 64;
             ++guard)
        {
            boundaryTarget = nextBoundaryAfter (boundaryTarget->roomBoundaryMicros);
        }
    }

    if (! boundaryTarget.has_value())
    {
        nextBoundaryRoomMicros.store (0, std::memory_order_release);
        return;
    }

    nextBoundaryRoomMicros.store (boundaryTarget->roomBoundaryMicros, std::memory_order_release);
    if (! boundaryTarget->keyframeRequested
        && nowRoomMicros >= boundaryTarget->roomBoundaryMicros - settings.keyframeLeadMicros)
    {
        capture.requestKeyFrame();
        boundaryTarget->keyframeRequested = true;
        ++requestedKeyframes;
    }
}

void CameraIntervalBridge::handleAccessUnit (CapturedH264AccessUnit&& accessUnit,
                                              const std::int64_t nowRoomMicros)
{
    ++capturedAccessUnits;
    if (accessUnit.captureTimestamp100ns < 0 || accessUnit.durationMicros == 0
        || accessUnit.bytes.empty()
        || accessUnit.bytes.size() > transport::kMaxVideoEncodedBytes
        || accessUnit.codecConfig.size() > transport::kMaximumVideoCodecConfigBytes)
    {
        ++droppedAccessUnits;
        reportDiagnostic ("Dropped an invalid encoded camera access unit.");
        return;
    }

    if (! sourceAnchorValid)
    {
        sourceAnchorTimestamp100ns = accessUnit.captureTimestamp100ns;
        sourceAnchorRoomMicros = nowRoomMicros;
        sourceAnchorValid = true;
    }

    const auto rawRoomTimestamp = mapSourceTimestampToRoomMicros (accessUnit.captureTimestamp100ns);
    if (rawRoomTimestamp <= 0)
    {
        ++droppedAccessUnits;
        reportDiagnostic ("Dropped a camera access unit whose source timestamp cannot be mapped to room time.");
        return;
    }

    if (settings.realtimePassthrough)
    {
        media::H264CaptureAccessUnit output;
        output.captureRoomPtsMicros = rawRoomTimestamp;
        output.durationMicros = accessUnit.durationMicros;
        output.randomAccess = accessUnit.randomAccess;
        output.codec = accessUnit.codec;
        output.bytes = std::move (accessUnit.bytes);
        output.codecConfig = std::move (accessUnit.codecConfig);
        output.width = accessUnit.width;
        output.height = accessUnit.height;
        output.frameRate = accessUnit.frameRate;

        std::string deliveryReason;
        bool delivered = false;
        try
        {
            delivered = settings.callbacks.submitAccessUnit (std::move (output), &deliveryReason);
        }
        catch (const std::exception& exception)
        {
            reportError (CameraIntervalBridgeError::callbackFailed,
                         std::string { "The realtime camera delivery callback threw: " } + exception.what());
            return;
        }
        catch (...)
        {
            reportError (CameraIntervalBridgeError::callbackFailed,
                         "The realtime camera delivery callback threw an unknown exception.");
            return;
        }

        if (! delivered)
        {
            ++droppedAccessUnits;
            reportError (CameraIntervalBridgeError::deliveryRejected,
                         deliveryReason.empty() ? "The realtime RTP transport rejected an encoded camera access unit."
                                                : deliveryReason);
            return;
        }

        lastDeliveredRoomMicros = rawRoomTimestamp;
        ++deliveredAccessUnits;
        return;
    }

    auto outputRoomTimestamp = rawRoomTimestamp;
    if (boundaryTarget.has_value()
        && boundaryTarget->keyframeRequested
        && accessUnit.randomAccess)
    {
        // Decide against the *source* room timestamp, not merely read time:
        // encoding/capture latency can make a frame arrive after the musical
        // boundary even though it belongs to the previous take. A force-IDR
        // requested early is allowed a deliberately small early tolerance;
        // accepting any arbitrary old IDR here would move visual content by
        // hundreds of milliseconds into a future interval.
        const auto earlyTolerance = std::min (settings.keyframeLeadMicros,
                                              kMaximumEarlyKeyframeRetimingMicros);
        const auto earliestEligibleTimestamp = addSaturated (
            boundaryTarget->roomBoundaryMicros, -earlyTolerance);
        const auto latestEligibleTimestamp = addSaturated (
            boundaryTarget->roomBoundaryMicros, settings.keyframeGraceMicros);

        if (nowRoomMicros <= latestEligibleTimestamp
            && rawRoomTimestamp >= earliestEligibleTimestamp
            && rawRoomTimestamp <= latestEligibleTimestamp)
        {
            // This is the sole intentional timestamp retime: a nearby
            // requested random-access AU is placed at the shared boundary.
            // Later AUs use their source deltas from this keyframe so PTS
            // remains monotonic and native frame spacing is preserved.
            outputRoomTimestamp = boundaryTarget->roomBoundaryMicros;
            boundaryRetimingActive = true;
            retimingSourceTimestamp100ns = accessUnit.captureTimestamp100ns;
            retimingRoomMicros = outputRoomTimestamp;
            activeTimingRevision.store (boundaryTarget->timingRevision, std::memory_order_release);
            ++boundaryKeyframes;
            boundaryTarget.reset();
            nextBoundaryRoomMicros.store (0, std::memory_order_release);
        }
    }

    if (outputRoomTimestamp == rawRoomTimestamp && boundaryRetimingActive)
    {
        if (accessUnit.captureTimestamp100ns < retimingSourceTimestamp100ns)
        {
            ++droppedAccessUnits;
            reportDiagnostic ("Dropped a camera access unit older than the boundary keyframe.");
            return;
        }

        outputRoomTimestamp = addSaturated (
            retimingRoomMicros,
            ticks100nsToMicros (accessUnit.captureTimestamp100ns - retimingSourceTimestamp100ns));
    }

    const auto* clock = clockForRoomTime (outputRoomTimestamp);
    if (clock == nullptr || outputRoomTimestamp < clock->roomEpochMicros
        || (lastDeliveredRoomMicros != 0 && outputRoomTimestamp < lastDeliveredRoomMicros))
    {
        ++droppedAccessUnits;
        reportDiagnostic ("Dropped an out-of-order or pre-epoch camera access unit.");
        return;
    }

    const auto intervalId = clock->intervalIdAtMicros (outputRoomTimestamp);
    const auto intervalStart = clock->intervalStartMicros (intervalId);
    const auto beginsNewInterval = ! hasDeliveredInterval
                                || intervalId != lastDeliveredIntervalId;

    // The video encoder deliberately rejects a whole interval when its first
    // AU is not an exact-boundary IDR. Enforce that contract at the bridge so
    // P-frames arriving after a late/missed boundary keyframe cannot poison
    // the next interval before a usable IDR is received. This also keeps
    // startup silent until the first independently decodable interval.
    if ((hasDeliveredInterval && intervalId < lastDeliveredIntervalId)
        || (! beginsNewInterval && intervalStart != lastDeliveredIntervalStartRoomMicros)
        || (beginsNewInterval
            && (! accessUnit.randomAccess || outputRoomTimestamp != intervalStart)))
    {
        ++droppedAccessUnits;
        reportDiagnostic ("Dropped a camera access unit while waiting for an exact-boundary IDR.");
        return;
    }

    media::H264CaptureAccessUnit output;
    output.captureRoomPtsMicros = outputRoomTimestamp;
    output.durationMicros = accessUnit.durationMicros;
    output.randomAccess = accessUnit.randomAccess;
    output.codec = accessUnit.codec;
    output.bytes = std::move (accessUnit.bytes);
    output.codecConfig = std::move (accessUnit.codecConfig);
    output.width = accessUnit.width;
    output.height = accessUnit.height;
    output.frameRate = accessUnit.frameRate;

    // The last frame before a room boundary can straddle it: its capture
    // duration reaches into the next interval, which the encode pipeline
    // rejects as accessUnitSpansIntervalBoundary. Clamp presentation to the
    // boundary — the next interval opens with its own IDR anyway.
    const auto intervalEndMicros = clock->intervalStartMicros (intervalId + 1u);
    if (intervalEndMicros > outputRoomTimestamp)
    {
        const auto remainingMicros = intervalEndMicros - outputRoomTimestamp;
        if (remainingMicros >= 1
            && static_cast<std::int64_t> (output.durationMicros) > remainingMicros)
        {
            output.durationMicros = static_cast<std::uint32_t> (remainingMicros);
        }
    }

    std::string deliveryReason;
    bool delivered = false;
    try
    {
        delivered = settings.callbacks.submitAccessUnit (std::move (output), &deliveryReason);
    }
    catch (const std::exception& exception)
    {
        reportError (CameraIntervalBridgeError::callbackFailed,
                     std::string { "The camera delivery callback threw: " } + exception.what());
        return;
    }
    catch (...)
    {
        reportError (CameraIntervalBridgeError::callbackFailed,
                     "The camera delivery callback threw an unknown exception.");
        return;
    }

    if (! delivered)
    {
        ++droppedAccessUnits;
        reportError (CameraIntervalBridgeError::deliveryRejected,
                     deliveryReason.empty()
                         ? "The interval worker rejected an encoded camera access unit."
                         : deliveryReason);
        return;
    }

    lastDeliveredRoomMicros = outputRoomTimestamp;
    if (beginsNewInterval)
    {
        hasDeliveredInterval = true;
        lastDeliveredIntervalId = intervalId;
        lastDeliveredIntervalStartRoomMicros = intervalStart;
    }
    activeTimingRevision.store (clock->revision, std::memory_order_release);
    ++deliveredAccessUnits;
}

void CameraIntervalBridge::reportError (CameraIntervalBridgeError error, std::string detail)
{
    lastError.store (error, std::memory_order_release);
    reportDiagnostic (std::move (detail));
}

void CameraIntervalBridge::reportDiagnostic (std::string detail)
{
    {
        std::scoped_lock detailLock { detailMutex };
        lastDetail = detail;
    }

    if (! settings.callbacks.onDiagnostic)
        return;

    try
    {
        settings.callbacks.onDiagnostic (detail);
    }
    catch (...)
    {
        // A diagnostic callback cannot be used to report its own failure.
        lastError.store (CameraIntervalBridgeError::callbackFailed, std::memory_order_release);
    }
}

const RoomIntervalClock* CameraIntervalBridge::clockForRoomTime (
    const std::int64_t roomMicros) const noexcept
{
    if (clocks.empty())
        return nullptr;

    const RoomIntervalClock* selected = &clocks.front();
    for (const auto& clock : clocks)
    {
        if (clock.roomEpochMicros > roomMicros)
            break;
        selected = &clock;
    }
    return selected;
}

std::optional<CameraIntervalBridge::BoundaryTarget> CameraIntervalBridge::nextBoundaryAfter (
    const std::int64_t roomMicros) const noexcept
{
    const auto* activeClock = clockForRoomTime (roomMicros);
    if (activeClock == nullptr)
        return std::nullopt;

    BoundaryTarget result;
    if (roomMicros < activeClock->roomEpochMicros)
    {
        result.intervalId = activeClock->firstIntervalId;
        result.timingRevision = activeClock->revision;
        result.roomBoundaryMicros = activeClock->roomEpochMicros;
    }
    else
    {
        const auto currentInterval = activeClock->intervalIdAtMicros (roomMicros);
        if (currentInterval == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;

        result.intervalId = currentInterval + 1;
        result.timingRevision = activeClock->revision;
        result.roomBoundaryMicros = activeClock->intervalStartMicros (result.intervalId);
    }

    // A future BPM/BPI revision owns its exact epoch boundary even when the
    // old clock's projection would otherwise reach a later boundary.
    for (const auto& clock : clocks)
    {
        if (clock.roomEpochMicros > roomMicros
            && clock.roomEpochMicros < result.roomBoundaryMicros)
        {
            result.intervalId = clock.firstIntervalId;
            result.timingRevision = clock.revision;
            result.roomBoundaryMicros = clock.roomEpochMicros;
        }
    }

    return result.roomBoundaryMicros > roomMicros
        ? std::optional<BoundaryTarget> { result }
        : std::nullopt;
}

bool CameraIntervalBridge::acceptTimingChange (const ScheduledRoomTimingChange& change,
                                                const std::int64_t nowRoomMicros) noexcept
{
    if (! change.clock.isValid()
        || change.effectiveFromInterval != change.clock.firstIntervalId
        || clocks.empty())
        return false;

    const auto* current = clockForRoomTime (nowRoomMicros);
    if (current == nullptr || change.effectiveFromInterval <= current->intervalIdAtMicros (nowRoomMicros))
        return false;

    const RoomIntervalClock* previous = &clocks.front();
    for (const auto& clock : clocks)
    {
        if (clock.firstIntervalId >= change.effectiveFromInterval)
            break;
        previous = &clock;
    }

    if (change.clock.roomEpochMicros
        != previous->intervalStartMicros (change.effectiveFromInterval))
        return false;

    for (const auto& clock : clocks)
    {
        if (clock.firstIntervalId == change.clock.firstIntervalId)
            return sameClock (clock, change.clock);
        if (clock.revision == change.clock.revision)
            return false;
    }

    clocks.push_back (change.clock);
    std::sort (clocks.begin(), clocks.end(), [] (const RoomIntervalClock& left,
                                                  const RoomIntervalClock& right)
    {
        return left.firstIntervalId < right.firstIntervalId;
    });
    return true;
}

std::int64_t CameraIntervalBridge::mapSourceTimestampToRoomMicros (
    const std::int64_t sourceTimestamp100ns) const noexcept
{
    if (! sourceAnchorValid)
        return 0;

    const auto sourceDelta = sourceTimestamp100ns - sourceAnchorTimestamp100ns;
    return addSaturated (sourceAnchorRoomMicros, ticks100nsToMicros (sourceDelta));
}

} // namespace ninjam::video
