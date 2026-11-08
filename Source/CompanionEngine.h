#pragma once

#include "AudioEngine.h"
#include "IntervalProtocol.h"
#include "NativeSignalingTransport.h"

#if NINJAM_HAS_OPUS_CODEC
 #include "CameraIntervalBridge.h"
 #include "IntervalMediaWorker.h"
 #include "RemoteVideoPresenter.h"
#endif

#include <atomic>
#include <deque>
#include <memory>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ninjam
{

// The only stateful surface made available to the web UI. It intentionally
// accepts a small command vocabulary and never exposes audio buffers, sockets,
// arbitrary navigation, or filesystem access to the browser. A bounded ws://
// or wss:// signalling endpoint is an explicit validated room-join setting.
class CompanionEngine final
{
public:
    // These are deliberately narrow handoffs used by WebViewHost's one
    // custom-resource route. The page receives neither a camera object nor
    // H.264 packets: only bounded JPEG frames and timing metadata owned by
    // native code.
    struct IntervalVideoFrameTiming
    {
        std::int64_t presentationOffsetMicros = 0;
        std::uint32_t presentationDurationMicros = 0;
    };

    struct IntervalVideoPresentation
    {
        std::uint64_t generation = 0;
        std::string peerId;
        std::uint64_t intervalId = 0;
        std::uint64_t timingRevision = 0;
        std::int64_t playoutBoundaryRoomMicros = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<IntervalVideoFrameTiming> frames;
    };

    struct IntervalVideoFrame
    {
        std::uint64_t generation = 0;
        std::uint32_t frameIndex = 0;
        std::vector<std::uint8_t> jpeg;
    };

    // A current local-camera snapshot is deliberately separate from delayed
    // interval presentation. It proves that the native camera opened during
    // offline preflight, while still exposing only a bounded JPEG through the
    // WebView custom resource provider.
    struct LocalCameraPreviewFrame
    {
        std::uint64_t generation = 0;
        std::uint32_t frameIndex = 0;
        std::vector<std::uint8_t> jpeg;
    };

    CompanionEngine();
    ~CompanionEngine();

    CompanionEngine(const CompanionEngine&) = delete;
    CompanionEngine& operator= (const CompanionEngine&) = delete;

    juce::var dispatch (const juce::var& request);
    juce::var getState();
    [[nodiscard]] std::optional<IntervalVideoPresentation> getIntervalVideoPresentation (
        std::uint64_t generation = 0) const;
    [[nodiscard]] std::optional<IntervalVideoFrame> getIntervalVideoFrame (
        std::uint64_t generation,
        std::uint32_t frameIndex) const;
    [[nodiscard]] std::optional<LocalCameraPreviewFrame> getLocalCameraPreviewFrame (
        std::uint64_t generation,
        std::uint32_t frameIndex) const;

private:
    juce::var handleRoomJoin (const juce::var& payload);
    juce::var handleRoomLeave();
    juce::var handleRoomScheduleTempo (const juce::var& payload);
    juce::var handleHardwareRefresh();
    juce::var handleDeviceList();
    juce::var handleDeviceSelect (const juce::var& payload);
    juce::var handleMixSet (const juce::var& payload);
    juce::var handleMetronomeSet (const juce::var& payload);
    juce::var handleChatSend (const juce::var& payload);
#if NINJAM_HAS_OPUS_CODEC
    juce::var handleVideoStart (const juce::var& payload);
    juce::var handleVideoStop();
    juce::var handleVideoDeviceList();
    juce::var handleVideoCapabilities (const juce::var& payload);
#endif

    juce::var makeResponse (bool ok,
                            const juce::String& error = {},
                            const juce::var& payload = {});
    [[nodiscard]] juce::var makeHardwareState() const;
    void refreshAudioHardwareCatalog();
#if NINJAM_HAS_OPUS_CODEC
    void refreshCameraHardwareCatalog();
#endif

    static juce::String stringProperty (const juce::var& object, const char* name);
    static double numberProperty (const juce::var& object, const char* name, double fallback);
    static bool isValidRoomId (const juce::String& roomId);
    std::uint64_t currentIntervalId() const noexcept;
    void applyDueTimingChange();
    void syncMetronomeClock();
    [[nodiscard]] RoomIntervalClock makeLocalMetronomeClock() const;
    void pollTransportEvents();
    void handleTransportEvent (const network::NativeSignalingTransport::Event& event);
    void updateServerClockOffset (const juce::DynamicObject& message);
    bool applyRoomSnapshot (const juce::DynamicObject& room);
    void upsertRoomPeer (const juce::String& id, const juce::String& name);
    void removeRoomPeer (const juce::String& id);
    bool applyTimingMessage (const juce::DynamicObject& message,
                             bool includesPendingTiming);
    std::optional<RoomIntervalClock> parseRoomClock (const juce::DynamicObject& timing) const;

#if NINJAM_HAS_OPUS_CODEC
    bool startMediaWorker();
    void stopMediaWorker();
    bool startCameraBridge (const video::MediaFoundationVideoCaptureSettings& settings,
                            juce::String* error = nullptr);
    bool startCameraPreflight (const video::MediaFoundationVideoCaptureSettings& settings,
                               juce::String* error = nullptr);
    void stopCameraBridge();
    void publishLocalCameraPreview (video::MediaFoundationJpegPreviewFrame&& preview);
    void clearLocalCameraPreview();
    void clearCameraCaptureFailure();
    void setCameraCaptureFailure (const juce::String& error,
                                  const juce::String& detail = {});
    void schedulePendingMediaTiming();
    void queueRemoteAudioPlan (media::RemoteAudioPlayout&& plan);
#endif

    AudioEngine audio;
    network::NativeSignalingTransport transport;
    juce::String roomId;
    juce::String peerId;
    juce::String displayName;
    juce::String signalingUrl { "ws://127.0.0.1:8787" };
    juce::String hostPeerId;
    juce::String lastChatPreview;
    juce::String startupError;
    juce::String lastNetworkError;
    juce::String lastNetworkDetail;
    // Hardware catalogues are native-owned snapshots. The WebView receives
    // them through the normal state-event channel rather than needing a
    // one-shot Promise completion during its first navigation.
    juce::var audioHardwareCatalog;
    juce::var cameraHardwareCatalog;
    juce::String audioHardwareError;
    juce::String cameraHardwareError;
    std::uint64_t hardwareRevision = 0;
    struct RoomPeer
    {
        juce::String id;
        juce::String displayName;
    };
    std::vector<RoomPeer> roomPeers;
    RoomIntervalClock roomClock;
    std::optional<ScheduledRoomTimingChange> pendingTimingChange;
    bool metronomeEnabled = false;
    std::optional<RoomIntervalClock> localMetronomeClock;
    struct AppliedMetronomeClock
    {
        bool enabled = false;
        bool local = false;
        RoomIntervalClock clock;
    };
    std::optional<AppliedMetronomeClock> appliedMetronomeClock;
    std::int64_t serverClockOffsetMicros = 0;
    bool hasServerClockOffset = false;
    bool roomJoinRequested = false;

#if NINJAM_HAS_OPUS_CODEC
    // This worker owns all codec/reassembly work and is stopped before the
    // transport/audio members are torn down. The WebView never receives media
    // bytes; it sees only the counters published by getState().
    std::unique_ptr<media::IntervalMediaWorker> mediaWorker;
    std::unique_ptr<video::CameraIntervalBridge> cameraBridge;
    video::RemoteVideoPresenter remoteVideoPresenter;
    struct LocalCameraPreviewSnapshot
    {
        std::uint64_t generation = 0;
        std::int64_t captureTimestamp100ns = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> jpeg;
    };
    mutable std::mutex localCameraPreviewMutex;
    // Retain a tiny history so an image request for generation N can finish
    // if N+1 arrives on the 5 fps camera worker just before WebView2 asks for
    // the resource. This stays bounded and never stores a MediaStream.
    std::deque<std::shared_ptr<const LocalCameraPreviewSnapshot>> localCameraPreviewSnapshots;
    std::atomic<std::uint64_t> nextLocalCameraPreviewGeneration { 0 };
    video::MediaFoundationVideoCaptureSettings cameraCaptureSettings;
    bool cameraCaptureEnabled = false;
    // A Media Foundation worker can fail after video.start has returned.
    // Keep that terminal state after the bridge is torn down so the WebView
    // can show the actual reason instead of falling back to "camera off".
    juce::String cameraCaptureError;
    juce::String cameraCaptureDetail;
    // True only while the standalone hardware preflight bridge is consuming
    // access units locally. It must be replaced before room media is sent.
    bool cameraPreflightActive = false;
    std::uint64_t mediaWorkerScheduledRevision = 0;
    std::uint64_t cameraBridgeScheduledRevision = 0;
    std::int64_t lastQueuedRemoteAudioBoundaryMicros = 0;
#endif
};

} // namespace ninjam
