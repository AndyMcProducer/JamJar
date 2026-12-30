#pragma once

#include "AudioEngine.h"
#include "IntervalProtocol.h"
#include "MediaFoundationVideo.h"
#include "NativeSignalingTransport.h"
#if NINJAM_HAS_AOO
#include "SonobusClient.h"
#endif
// NinjamClient.h is self-contained (chalkwalk types are forward-declared),
// so it can be included even in builds without the protocol library; only
// its .cpp is conditional.
#include "NinjamClient.h"
// JamulusClient.h is likewise self-contained; its .cpp needs the Opus
// custom-mode API and is only compiled when NINJAM_HAS_JAMULUS is set.
#include "JamulusClient.h"

#include <juce_data_structures/juce_data_structures.h>

#if NINJAM_HAS_OPUS_CODEC
 #include "CameraIntervalBridge.h"
 #include "IntervalMediaWorker.h"
 #include "RealtimeMediaWorker.h"
 #include "RemoteVideoPresenter.h"
#endif

#include <atomic>
#include <deque>
#include <memory>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace ninjam
{

// Geometry reported by the trusted bundled page for the native Direct3D
// camera preview child window. Values are device-independent page pixels;
// Main converts them to the JUCE/native coordinate system using deviceScale.
// This contains no camera data and is deliberately narrow enough to validate
// at the bridge boundary.
struct NativeGpuPreviewOverlayBounds
{
    bool visible = false;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    double deviceScale = 1.0;
};

// The only stateful surface made available to the web UI. It intentionally
// accepts a small command vocabulary and never exposes audio buffers, sockets,
// arbitrary navigation, or filesystem access to the browser. A bounded ws://
// or wss:// signalling endpoint is an explicit validated room-join setting.
class CompanionEngine final
{
public:
    // The single settings store. Anything that saves must use this one: a second
    // PropertiesFile on the same path would overwrite these values.
    [[nodiscard]] juce::PropertiesFile* getUserPreferences();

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

    struct RealtimeVideoFrame
    {
        std::uint64_t generation = 0;
        std::vector<std::uint8_t> jpeg;
    };

    // `pluginHost` skips opening a private audio device: the plugin host
    // supplies processBlock audio through AudioEngine::prepareForPlugin.
    explicit CompanionEngine (bool pluginHost = false);
    ~CompanionEngine();

    CompanionEngine(const CompanionEngine&) = delete;
    CompanionEngine& operator= (const CompanionEngine&) = delete;

    // Plugin-host audio path. Only meaningful when constructed with
    // pluginHost=true; the calls forward to the private AudioEngine.
    void preparePluginAudio (double sampleRate, int maximumBlockSize);
    void releasePluginAudio();
    void processPluginAudioBlock (const float* const* inputChannelData,
                                  int totalNumInputChannels,
                                  float* const* outputChannelData,
                                  int totalNumOutputChannels,
                                  int numSamples) noexcept;
    // Samples of decoded remote audio still sitting in the playout ring.
    // The plugin reports this as its tail length so hosts keep rendering
    // queued jam audio instead of cutting it at transport stop.
    int getRemotePlayoutQueuedSamples() const noexcept;

    juce::var dispatch (const juce::var& request);
    juce::var getState();
    [[nodiscard]] std::optional<IntervalVideoPresentation> getIntervalVideoPresentation (
        const std::string& peerId,
        std::uint64_t generation = 0) const;
    [[nodiscard]] std::optional<IntervalVideoFrame> getIntervalVideoFrame (
        const std::string& sourcePeerId,
        std::uint64_t generation,
        std::uint32_t frameIndex) const;
    [[nodiscard]] std::optional<LocalCameraPreviewFrame> getLocalCameraPreviewFrame (
        std::uint64_t generation,
        std::uint32_t frameIndex) const;
    [[nodiscard]] std::optional<RealtimeVideoFrame> getRealtimeVideoFrame (
        const std::string& sourcePeerId,
        std::uint64_t generation) const;

    // Raw depacketized H.264 access units for the WebView's WebCodecs path.
    // The JPEG snapshot route stays as the fallback; this mailbox keeps a
    // small per-peer backlog that publishState drains once per tick.
    struct RealtimeVideoAccessUnit
    {
        std::string peerId;
        std::uint64_t sequence = 0;
        std::int64_t timestampMicros = 0;
        std::int64_t durationMicros = 0;
        bool keyFrame = false;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t frameRate = 0;
        std::vector<std::uint8_t> bytes;
    };
    [[nodiscard]] std::vector<RealtimeVideoAccessUnit> drainRealtimeVideoAccessUnits();
    void queueRealtimeVideoAccessUnitForWebCodecs (const std::string& peerId,
                                                   std::span<const std::uint8_t> bytes,
                                                   std::int64_t timestampMicros,
                                                   bool keyFrame,
                                                   std::uint32_t width,
                                                   std::uint32_t height,
                                                   std::uint32_t frameRate);

    // Native-only Direct3D preview handoff. The renderer reads a shared,
    // latest-frame snapshot; no raw camera bytes ever pass through WebView2.
    // Main sets availability before a camera starts so the capture bridge can
    // choose the raw 30 fps route or retain its JPEG fallback.
    void setNativeGpuPreviewAvailable (bool available);
    // Main updates this only after the D3D child window has successfully
    // presented an actual raw camera frame. The WebView must keep its JPEG
    // safety image visible until then instead of treating device discovery as
    // proof of a live GPU preview.
    void setNativeGpuPreviewPresentationActive (bool active);
    [[nodiscard]] std::shared_ptr<const video::MediaFoundationNv12PreviewFrame>
        getLatestNativeGpuPreviewFrame() const;
    [[nodiscard]] NativeGpuPreviewOverlayBounds getNativeGpuPreviewOverlayBounds() const;
    [[nodiscard]] bool setNativeGpuPreviewOverlayBounds (NativeGpuPreviewOverlayBounds bounds);

private:
    juce::var handleRoomJoin (const juce::var& payload);
    juce::var handleRoomLeave();
#if NINJAM_HAS_AOO
    juce::var handleSonobusJoin (const juce::var& payload);
    juce::var handleSonobusPublic (const juce::var& payload);
    void leaveSonobusRoom();
#endif
#if NINJAM_HAS_NINJAM_PROTOCOL
    juce::var handleNinjamJoin (const juce::var& payload);
    void leaveNinjamRoom();
    void appendNinjamChat (const NinjamClient::ChatMessage& message);
#endif
#if NINJAM_HAS_JAMULUS
    juce::var handleJamulusJoin (const juce::var& payload);
    juce::var handleJamulusDirectory (const juce::var& payload);
    void leaveJamulusRoom();
    void appendJamulusChat (const JamulusClient::ChatMessage& message);
#endif
    juce::var handleRoomScheduleTempo (const juce::var& payload);
    juce::var handleHangoutSettings (const juce::var& payload);
    juce::var handlePlaybackUpdate (const juce::var& payload);
    juce::var handleHardwareRefresh();
    juce::var handleDeviceList();
    juce::var handleDeviceSelect (const juce::var& payload);
    juce::var handleDeviceControlPanel();
    juce::var handleMixSet (const juce::var& payload);
    juce::var handleMetronomeSet (const juce::var& payload);
    juce::var handleChatSend (const juce::var& payload);
    juce::var handlePreviewOverlayBounds (const juce::var& payload);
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
    std::optional<AudioEngine::DeviceRoute> loadAudioDevicePreference();
    void saveAudioDevicePreference (const juce::String& type,
                                    const juce::String& input,
                                    const juce::String& output,
                                    const juce::String& inputChannels,
                                    const juce::String& outputChannels);
    void restoreMetronomeGainPreference();
    void saveMetronomeGainPreference();
#if NINJAM_HAS_OPUS_CODEC
    void refreshCameraHardwareCatalog();
    void restoreCameraPreference();
    void saveCameraPreference (const video::MediaFoundationVideoCaptureSettings& settings);
#endif

    static juce::String stringProperty (const juce::var& object, const char* name);
    static double numberProperty (const juce::var& object, const char* name, double fallback);
    static bool isValidRoomId (const juce::String& roomId);
    // RoomIntervalClock is stored in the signalling server's time domain so
    // every peer serializes exactly the same epoch/boundaries in manifests.
    // This maps the local wall clock into that domain using the frozen
    // receive-time server offset established before media starts.
    [[nodiscard]] std::int64_t roomNowMicros() const noexcept;
    std::uint64_t currentIntervalId() const noexcept;
    void applyDueTimingChange();
    void syncMetronomeClock();
    [[nodiscard]] bool hasAuthoritativeMetronomeClock() const noexcept;
    void pollTransportEvents();
    void handleTransportEvent (const network::NativeSignalingTransport::Event& event);
    void updateServerClockOffset (const juce::DynamicObject& message);
    bool applyRoomSnapshot (const juce::DynamicObject& room);
    void applyHangoutEventPayload (const std::string& json);
    void upsertRoomPeer (const juce::String& id, const juce::String& name,
                         const juce::String& country = {}, const juce::String& instrument = {});
    void removeRoomPeer (const juce::String& id);
    bool applyTimingMessage (const juce::DynamicObject& message,
                             bool includesPendingTiming);
    std::optional<RoomIntervalClock> parseRoomClock (const juce::DynamicObject& timing) const;
    void scheduleLocalTimingChange (const RoomIntervalClock& serverClock);
    // Joining an interval room counts in this long before the client's own
    // beat 1. Tempo changes need at least this lead before a local boundary.
    static constexpr std::int64_t kLocalIntervalCountInMicros = 3'000'000;
    static constexpr std::int64_t kMinimumLocalTimingLeadMicros = 1'500'000;
    void publishNativeGpuPreview (video::MediaFoundationNv12PreviewFrame&& preview);
    void clearNativeGpuPreview();

#if NINJAM_HAS_OPUS_CODEC
    bool startMediaWorker();
    bool startRealtimeMediaWorker();
    // Starts the interval worker once an already-joined room has a usable
    // native audio route. This is also the safe transition point from an
    // offline camera preflight to room-clock capture.
    bool ensureJoinedRoomMedia();
    void stopMediaWorker();
    bool startCameraBridge (const video::MediaFoundationVideoCaptureSettings& settings,
                            juce::String* error = nullptr);
    bool startRealtimeCameraBridge (const video::MediaFoundationVideoCaptureSettings& settings,
                                    juce::String* error = nullptr);
    bool startCameraPreflight (const video::MediaFoundationVideoCaptureSettings& settings,
                               juce::String* error = nullptr);
    // The codec is a property of the room the capture will serve, not of the
    // stored preference: interval rooms encode with libvpx/VP8 when available
    // while realtime RTP peers only decode H.264. Deriving it at bridge start
    // keeps room transitions from carrying a stale codec into a new mode.
    [[nodiscard]] transport::CodecKind effectiveCaptureCodec() const noexcept;
    // True while this peer owns an active "webcam" hangout stream; the room
    // then republishes the owner's camera over the realtime RTP path.
    [[nodiscard]] bool hangoutWebcamStreamOwnedBySelf() const;
    void stopCameraBridge();
    void publishLocalCameraPreview (video::MediaFoundationJpegPreviewFrame&& preview);
    void clearLocalCameraPreview();
    void clearCameraCaptureFailure();
    void setCameraCaptureFailure (const juce::String& error,
                                  const juce::String& detail = {});
    void schedulePendingMediaTiming();
    void queueRemoteAudioPlan (media::RemoteAudioPlayout&& plan);
    void announceRealtimeVideoFormat (const media::H264CaptureAccessUnit& accessUnit);
#endif

#if NINJAM_HAS_AOO
    // Sonobus (AOO/aoonet) room state. The client owns its own UDP socket and
    // per-peer Opus streams; it taps AudioEngine through the realtime audio
    // endpoint hook instead of the signalling/WebRTC transport. Declared
    // BEFORE `audio` so the device (and its callback) is stopped before the
    // client is destroyed — member teardown runs in reverse order.
    std::unique_ptr<SonobusClient> sonobusClient;
#endif

    // NINJAM protocol client (TCP control + interval Ogg Vorbis). Same
    // realtime-endpoint integration as SonobusClient; declared before `audio`
    // for the same teardown-order reason. Harmless when the protocol library
    // is absent — it simply never gets joined.
    std::unique_ptr<NinjamClient> ninjamClient;

#if NINJAM_HAS_JAMULUS
    // Jamulus protocol client (UDP + Opus). Same realtime-endpoint
    // integration; declared before `audio` for the same teardown-order
    // reason.
    std::unique_ptr<JamulusClient> jamulusClient;
#endif

    AudioEngine audio;
    // Native, per-user device preferences survive WebView profile rotation and
    // are intentionally limited to hardware choices and click gain.
    juce::ApplicationProperties preferences;
    network::NativeSignalingTransport transport;
    juce::String roomId;
    juce::String peerId;
    juce::String displayName;
    // Production rooms use the Cloudflare Tunnel hostname. A caller may still
    // supply an explicit signallingUrl in room.join for a local/self-hosted
    // development server.
    juce::String signalingUrl { "wss://jamjar.connectall.cc" };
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
        juce::String country;
        juce::String instrument;
    };
    std::vector<RoomPeer> roomPeers;
    network::NativeSignalingTransport::RoomMode roomMode =
        network::NativeSignalingTransport::RoomMode::interval;
    juce::String roomKind { "jam" };
    // Latest server-authoritative hangout snapshot (stream settings plus the
    // revisioned shared playback position). Void outside hangout rooms.
    juce::var roomHangout;
    RoomIntervalClock roomClock;
    std::optional<ScheduledRoomTimingChange> pendingTimingChange;
    bool metronomeEnabled = false;
    // The constructor has a provisional clock for UI/timing preparation, but
    // it is never enough to allow audible output. This flips only after a
    // validated room snapshot has been accepted from signalling.
    bool hasAuthoritativeRoomClock = false;
    struct AppliedMetronomeClock
    {
        bool enabled = false;
        RoomIntervalClock clock;
    };
    std::optional<AppliedMetronomeClock> appliedMetronomeClock;
    // NINJAM has no RoomIntervalClock; the metronome epoch is synthesized
    // from the interval clock's beat position and re-derived on tempo
    // changes or grid drift. See syncNinjamMetronomeClock().
    std::int64_t ninjamMetronomeEpochMicros = 0;
    int ninjamMetronomeBpm = 0;
    int ninjamMetronomeBpi = 0;
    void syncNinjamMetronomeClock();
    std::atomic<std::int64_t> serverClockOffsetMicros { 0 };
    std::atomic<bool> hasServerClockOffset { false };
    bool roomJoinRequested = false;

#if NINJAM_HAS_AOO
    juce::String sonobusGroup;
    juce::String sonobusServer;
    juce::String sonobusUsername;
    mutable std::mutex sonobusChatMutex;
    std::deque<SonobusClient::ChatMessage> sonobusChatLog;
    void appendSonobusChat (const SonobusClient::ChatMessage& message);
#endif

#if NINJAM_HAS_NINJAM_PROTOCOL
    juce::String ninjamServer;
    juce::String ninjamUsername;
    mutable std::mutex ninjamChatMutex;
    std::deque<NinjamClient::ChatMessage> ninjamChatLog;
    // Stable peer ids for room.peerMix: "ninjam-N" assigned per username on
    // first sight so a volume/mute adjustment survives roster churn (the
    // sorted peer index would re-key the mix on every join/part).
    std::unordered_map<std::string, juce::String> ninjamPeerIds;
    int ninjamPeerIdCounter = 0;
#endif

#if NINJAM_HAS_JAMULUS
    juce::String jamulusServer;
    juce::String jamulusUsername;
    juce::String jamulusDirectory;
    mutable std::mutex jamulusChatMutex;
    std::deque<JamulusClient::ChatMessage> jamulusChatLog;
#endif

    // A single owned snapshot prevents the native renderer from retaining a
    // Media Foundation buffer, queuing camera work, or synchronizing with the
    // WebView. The capture worker swaps this quickly; Main reads it on its UI
    // timer and performs all D3D11 work there.
    std::atomic<bool> nativeGpuPreviewAvailable { false };
    std::atomic<bool> nativeGpuPreviewPresentationActive { false };
    mutable std::mutex nativeGpuPreviewMutex;
    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> latestNativeGpuPreviewFrame;
    mutable std::mutex nativeGpuPreviewOverlayMutex;
    NativeGpuPreviewOverlayBounds nativeGpuPreviewOverlayBounds;

#if NINJAM_HAS_OPUS_CODEC
    // This worker owns all codec/reassembly work and is stopped before the
    // transport/audio members are torn down. The WebView never receives media
    // bytes; it sees only the counters published by getState().
    std::unique_ptr<media::IntervalMediaWorker> mediaWorker;
    std::unique_ptr<media::RealtimeMediaWorker> realtimeMediaWorker;
    std::unique_ptr<video::CameraIntervalBridge> cameraBridge;
    // Interval video is decoded per peer so every remote channel strip can
    // show its own camera. Presenters are created lazily on the media worker
    // thread and read from the message/UI thread through their own internal
    // snapshot mutex; the map itself is guarded by intervalVideoPresentersMutex.
    mutable std::mutex intervalVideoPresentersMutex;
    std::unordered_map<std::string, std::unique_ptr<video::RemoteVideoPresenter>> intervalVideoPresenters;
    // The peer whose interval take most recently reached a presenter. The
    // single-focus stage keeps showing that peer's synchronized take.
    std::string focusIntervalPeerId;
    video::RealtimeVideoPresenter realtimeVideoPresenter;
    // Latest-first mailbox feeding the WebCodecs event channel. Written by
    // the event-dispatch thread inside handleNativeEvent and drained by the
    // WebView timer; each peer keeps at most kRealtimeVideoMailboxDepth units
    // so a slow page drops deltas instead of growing latency.
    struct RealtimeVideoMailboxEntry
    {
        std::uint64_t sequence = 0;
        std::int64_t timestampMicros = 0;
        std::int64_t durationMicros = 0;
        bool keyFrame = false;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t frameRate = 0;
        std::vector<std::uint8_t> bytes;
    };
    static constexpr std::size_t kRealtimeVideoMailboxDepth = 4;
    mutable std::mutex realtimeVideoMailboxMutex;
    std::unordered_map<std::string, std::deque<RealtimeVideoMailboxEntry>> realtimeVideoMailboxes;
    std::uint64_t realtimeVideoMailboxSequence = 0;
    // The interval worker admits decoded sources to the native output FIFO on
    // its own thread, while getState() reads the result from the message/UI
    // thread. These are deliberately interval peaks, not a browser-derived
    // approximation of the real-time output meter.
    struct RemotePeerIntervalMeter
    {
        float peak = 0.0f;
        std::uint64_t releasedIntervals = 0;
        std::uint64_t lastIntervalId = 0;

        // Post-fader level envelope for each queued take, one peak per
        // kPeerMeterWindowFrames, keyed to the room time the take starts
        // playing. getState() reads the window that is audible "now", so the
        // strip meter moves with what the listener actually hears.
        struct Envelope
        {
            std::int64_t boundaryRoomMicros = 0;
            std::int64_t durationMicros = 0;
            std::vector<float> peaks;
        };
        std::deque<Envelope> envelopes;
    };
    static constexpr std::size_t kPeerMeterWindowFrames = 480; // 10 ms at 48 kHz
    static float playbackLevelAt (const RemotePeerIntervalMeter& meter, std::int64_t roomMicros) noexcept;
    mutable std::mutex remotePeerIntervalMetersMutex;
    std::unordered_map<std::string, RemotePeerIntervalMeter> remotePeerIntervalMeters;
    // Per-peer live-mix state driven by room.peerMix. Both playout paths
    // (interval take mixer and the realtime worker) resolve mute/solo into
    // plain linear gains through peerMixGains() so the audio callbacks stay
    // allocation-free.
    struct RemotePeerMix
    {
        float gain = 1.0f;
        float pan = 0.0f;   // -1 left .. +1 right
        bool muted = false;
        bool solo = false;
    };
    mutable std::mutex peerMixMutex;
    std::unordered_map<std::string, RemotePeerMix> peerMix;
    [[nodiscard]] std::unordered_map<std::string, float> peerMixGains() const;
    [[nodiscard]] std::unordered_map<std::string, float> peerMixPans() const;
    juce::var handlePeerMix (const juce::var& payload);
    // Pushes the current peer mix straight into the NINJAM / Sonobus
    // clients so a fader move is heard now, not at the next getState poll.
    void pushRemoteClientMix();
    // Cached from the non-activating native device catalogue so a persisted
    // symbolic link can be restored only when it still exists.
    std::vector<video::MediaFoundationCameraDevice> cameraHardwareDevices;
    struct LocalCameraPreviewSnapshot
    {
        std::uint64_t generation = 0;
        std::int64_t captureTimestamp100ns = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> jpeg;
    };
    mutable std::mutex localCameraPreviewMutex;
    // Retain a bounded preview history so an image request for generation N
    // can finish while newer frames arrive from the 20 fps native JPEG
    // feedback worker. This stays bounded and never stores a MediaStream.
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
    struct RealtimeVideoFormat
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t frameRate = 0;
    };
    // RTP media and its small reliable format-control message can arrive in
    // either order. Retain at most one independently decodable AU per peer
    // until its format arrives, rather than losing the only useful IDR.
    struct PendingRealtimeVideoKeyframe
    {
        std::vector<std::uint8_t> bytes;
        std::int64_t timestampMicros = 0;
    };
    std::unordered_map<std::string, RealtimeVideoFormat> realtimeVideoFormats;
    std::unordered_map<std::string, PendingRealtimeVideoKeyframe> pendingRealtimeVideoKeyframes;
    std::atomic<std::int64_t> lastRealtimeVideoFormatAnnouncementMicros { 0 };
    // Realtime H.264 diagnostics: the RTP audio counters above cannot see the
    // video track, so these expose each stage of the camera -> peer -> strip
    // path while the presentation layer is being finished.
    std::atomic<std::uint64_t> realtimeVideoAccessUnitsSent { 0 };
    std::atomic<std::uint64_t> realtimeVideoSendFailures { 0 };
    std::atomic<std::uint64_t> realtimeVideoFramesReceived { 0 };
    std::atomic<std::uint64_t> realtimeVideoKeyframeEvents { 0 };
    std::atomic<std::uint64_t> realtimeVideoFormatMessages { 0 };
    std::atomic<std::uint64_t> realtimeVideoSubmitFailures { 0 };
#endif
};

} // namespace ninjam
