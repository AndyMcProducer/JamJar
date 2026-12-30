#include "CompanionEngine.h"
#include "Vp8IntervalCodec.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#if NINJAM_HAS_AOO
#include "md5/md5.h"
#endif

namespace ninjam
{
namespace
{

// At the 20 fps native preview cap this preserves up to 400 ms of resources,
// giving WebView2 time to decode a JPEG without turning preview history into
// unbounded media storage.
constexpr std::size_t maximumLocalCameraPreviewSnapshots = 8;
constexpr std::size_t maximumNativeGpuPreviewBytes = 8U * 1024U * 1024U;
constexpr double maximumNativeOverlayCoordinate = 32'768.0;
constexpr double maximumNativeOverlayExtent = 16'384.0;
constexpr double minimumNativeOverlayScale = 0.25;
constexpr double maximumNativeOverlayScale = 8.0;

constexpr const char* audioPreferencePresentKey = "audio.selection.present";
constexpr const char* audioPreferenceTypeKey = "audio.selection.type";
constexpr const char* audioPreferenceInputKey = "audio.selection.input";
constexpr const char* audioPreferenceOutputKey = "audio.selection.output";
constexpr const char* audioPreferenceInputChannelsKey = "audio.selection.inputChannels";
constexpr const char* audioPreferenceOutputChannelsKey = "audio.selection.outputChannels";
constexpr const char* audioPreferenceBufferSizeKey = "audio.selection.bufferSize";
constexpr const char* metronomePreferenceGainKey = "metronome.gain";
#if NINJAM_HAS_OPUS_CODEC
constexpr const char* cameraPreferencePresentKey = "camera.selection.present";
constexpr const char* cameraPreferenceSymbolicLinkKey = "camera.selection.symbolicLink";
constexpr const char* cameraPreferenceWidthKey = "camera.selection.width";
constexpr const char* cameraPreferenceHeightKey = "camera.selection.height";
constexpr const char* cameraPreferenceFrameRateKey = "camera.selection.frameRate";
constexpr const char* cameraPreferenceBitrateKey = "camera.selection.bitrateBps";
#endif

juce::PropertiesFile::Options makePreferenceOptions()
{
    juce::PropertiesFile::Options options;
    options.applicationName = "JamJar";
    options.filenameSuffix = ".settings";
    // On Windows this resolves to %AppData%\\JamJar\\JamJar.settings. It
    // intentionally keeps native hardware choices separate from WebView2's
    // PID-scoped browser profile.
    options.folderName = "JamJar";
    options.osxLibrarySubFolder = "Application Support";
    options.storageFormat = juce::PropertiesFile::storeAsXML;
    options.millisecondsBeforeSaving = 0;
    return options;
}

#if NINJAM_HAS_AOO
// VDO.Ninja-compatible peer id: the first half of the base64 MD5 of
// "group + name" — the same derivation Sonobus uses, so JamJar clients and
// Sonobus clients resolve each other's video pushes identically.
[[nodiscard]] juce::String sonobusVideoIdFor (const juce::String& group,
                                              const juce::String& name,
                                              bool screenShare = false)
{
    const auto material = (group + name + (screenShare ? "@S" : "")).toUTF8();
    MD5_CTX context {};
    MD5_Init (&context);
    MD5_Update (&context, material.getAddress(),
                static_cast<unsigned long> (material.sizeInBytes()));
    std::array<unsigned char, 16> digest {};
    MD5_Final (digest.data(), &context);
    auto id = juce::Base64::toBase64 (digest.data(), static_cast<int> (digest.size()));
    id = id.substring (0, id.length() / 2).replaceCharacters ("+/=", "XYZ");
    return id;
}
#endif

[[nodiscard]] bool isValidNativeGpuPreviewOverlayBounds (
    const NativeGpuPreviewOverlayBounds& bounds) noexcept
{
    if (! bounds.visible)
        return true;

    return std::isfinite (bounds.x)
        && std::isfinite (bounds.y)
        && std::isfinite (bounds.width)
        && std::isfinite (bounds.height)
        && std::isfinite (bounds.deviceScale)
        && bounds.x >= -maximumNativeOverlayCoordinate
        && bounds.x <= maximumNativeOverlayCoordinate
        && bounds.y >= -maximumNativeOverlayCoordinate
        && bounds.y <= maximumNativeOverlayCoordinate
        && bounds.width > 0.0
        && bounds.width <= maximumNativeOverlayExtent
        && bounds.height > 0.0
        && bounds.height <= maximumNativeOverlayExtent
        && bounds.deviceScale >= minimumNativeOverlayScale
        && bounds.deviceScale <= maximumNativeOverlayScale;
}

[[nodiscard]] const char* encoderKindName (const video::H264EncoderKind kind) noexcept
{
    switch (kind)
    {
        case video::H264EncoderKind::hardware: return "hardware";
        case video::H264EncoderKind::software: return "software";
        case video::H264EncoderKind::vp8:      return "vp8";
        case video::H264EncoderKind::none:     return "none";
    }

    return "none";
}

juce::var makeObject()
{
    return juce::var { new juce::DynamicObject() };
}

juce::DynamicObject& objectFor (juce::var& value)
{
    jassert (value.getDynamicObject() != nullptr);
    return *value.getDynamicObject();
}

std::int64_t wallClockNowMicros() noexcept
{
    return static_cast<std::int64_t> (juce::Time::getCurrentTime().toMilliseconds()) * 1'000;
}

std::int64_t wallClockNowMilliseconds() noexcept
{
    return static_cast<std::int64_t> (juce::Time::getCurrentTime().toMilliseconds());
}

std::int64_t monotonicNowMicros() noexcept
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds> (now).count();
}

bool sameRoomClock (const RoomIntervalClock& left, const RoomIntervalClock& right) noexcept
{
    return left.firstIntervalId == right.firstIntervalId
        && left.roomEpochMicros == right.roomEpochMicros
        && left.bpm == right.bpm
        && left.beatsPerInterval == right.beatsPerInterval
        && left.revision == right.revision;
}

std::optional<double> finiteNumberProperty (const juce::DynamicObject& object, const char* name)
{
    const auto value = object.getProperty (name);
    if (! value.isInt() && ! value.isInt64() && ! value.isDouble())
        return std::nullopt;

    const auto number = static_cast<double> (value);
    return std::isfinite (number) ? std::optional<double> { number } : std::nullopt;
}

std::optional<std::uint64_t> unsignedIntegerProperty (const juce::DynamicObject& object,
                                                       const char* name)
{
    const auto number = finiteNumberProperty (object, name);
    if (! number.has_value() || *number < 0.0 || std::floor (*number) != *number
        || *number > static_cast<double> (std::numeric_limits<std::int64_t>::max()))
        return std::nullopt;

    return static_cast<std::uint64_t> (*number);
}

std::optional<std::int64_t> positiveIntegerProperty (const juce::DynamicObject& object,
                                                      const char* name)
{
    const auto number = finiteNumberProperty (object, name);
    if (! number.has_value() || *number <= 0.0 || std::floor (*number) != *number
        || *number > static_cast<double> (std::numeric_limits<std::int64_t>::max()))
        return std::nullopt;

    return static_cast<std::int64_t> (*number);
}

bool parseJsonObject (const std::string& json,
                      juce::var& parsed,
                      const juce::DynamicObject*& object)
{
    if (json.empty() || json.size() > 64 * 1024)
        return false;

    if (const auto result = juce::JSON::parse (
            juce::String::fromUTF8 (json.data(), static_cast<int> (json.size())), parsed);
        result.failed())
        return false;

    object = parsed.getDynamicObject();
    return object != nullptr;
}

bool isNetworkIdentifier (const juce::String& value)
{
    if (value.length() < 3 || value.length() > 64)
        return false;

    const auto isAsciiAlphanumeric = [] (juce::juce_wchar character)
    {
        return (character >= 'a' && character <= 'z')
            || (character >= 'A' && character <= 'Z')
            || (character >= '0' && character <= '9');
    };

    if (! isAsciiAlphanumeric (value[0]))
        return false;

    for (int index = 1; index < value.length(); ++index)
    {
        const auto character = value[index];
        if (! isAsciiAlphanumeric (character) && character != '_' && character != '-')
            return false;
    }

    return true;
}

bool isValidDisplayName (const juce::String& value)
{
    const auto trimmed = value.trim();
    if (trimmed.isEmpty() || trimmed.length() > 48)
        return false;

    for (int index = 0; index < trimmed.length(); ++index)
    {
        const auto character = trimmed[index];
        if (character <= 0x1f || character == 0x7f)
            return false;
    }

    return true;
}

juce::String makePeerId()
{
    return "peer-" + juce::Uuid().toString();
}

} // namespace

CompanionEngine::CompanionEngine (bool pluginHost)
{
    preferences.setStorageParameters (makePreferenceOptions());

    // A real coordinator will replace this with a synchronized, signed epoch.
    // Keeping it future-facing now makes the client state and wire model clear:
    // all peers must agree on BPM/BPI and an upcoming interval-zero boundary.
    roomClock.roomEpochMicros = juce::Time::getCurrentTime().toMilliseconds() * 1'000 + 10'000'000;
    roomClock.bpm = 120.0;
    roomClock.beatsPerInterval = 16;
    roomClock.revision = 1;

    // Inside a plugin the DAW owns the audio endpoint: never open a private
    // device, and never restore a saved device route that would fight the
    // host's own driver configuration.
    audio.setPluginHostMode (pluginHost);

    if (! pluginHost)
    {
        // Open the musician's saved route (an explicit, previously successful
        // choice) directly, so startup opens one device instead of the OS
        // default followed by a driver switch. A renamed or removed endpoint
        // falls back to the default and says so.
        const auto savedRoute = loadAudioDevicePreference();
        if (const auto result = audio.start (savedRoute.has_value() ? &*savedRoute : nullptr);
            result.failed())
        {
            startupError = result.getErrorMessage();
        }
        else if (savedRoute.has_value() && ! audio.isUsingRoute (*savedRoute))
        {
            audioHardwareError = "Saved audio setup is unavailable; using the default device instead.";
        }
    }

    // Populate native-owned snapshots before the first WebView navigation.
    // The page receives these over the ordinary state channel, so a one-shot
    // native-function completion cannot leave every hardware control disabled.
    refreshAudioHardwareCatalog();
#if NINJAM_HAS_OPUS_CODEC
    refreshCameraHardwareCatalog();
    // Device enumeration does not activate a camera. A matching saved link
    // can therefore be reinstated as a *selection* without ever requesting
    // capture permission or starting a preflight worker.
    restoreCameraPreference();
#endif
    restoreMetronomeGainPreference();

    // The provisional clock is deliberately never authoritative for clicks.
    // syncMetronomeClock configures a muted callback until a validated room
    // snapshot arrives through the native signalling transport.
    syncMetronomeClock();
}

void CompanionEngine::preparePluginAudio (double sampleRate, int maximumBlockSize)
{
    audio.prepareForPlugin (sampleRate, maximumBlockSize);
}

void CompanionEngine::releasePluginAudio()
{
    audio.releaseForPlugin();
}

void CompanionEngine::processPluginAudioBlock (const float* const* inputChannelData,
                                               int totalNumInputChannels,
                                               float* const* outputChannelData,
                                               int totalNumOutputChannels,
                                               int numSamples) noexcept
{
    audio.processAudioBlock (inputChannelData, totalNumInputChannels,
                             outputChannelData, totalNumOutputChannels, numSamples);
}

int CompanionEngine::getRemotePlayoutQueuedSamples() const noexcept
{
    return audio.getStatus().queuedRemotePlayoutSamples;
}

CompanionEngine::~CompanionEngine()
{
#if NINJAM_HAS_AOO
    leaveSonobusRoom();
#endif
#if NINJAM_HAS_NINJAM_PROTOCOL
    leaveNinjamRoom();
#endif
#if NINJAM_HAS_OPUS_CODEC
    stopMediaWorker();
#endif
    transport.disconnect();
    preferences.saveIfNeeded();
}

std::optional<CompanionEngine::IntervalVideoPresentation>
CompanionEngine::getIntervalVideoPresentation (const std::string& sourcePeerId,
                                               const std::uint64_t generation) const
{
#if NINJAM_HAS_OPUS_CODEC
    std::shared_ptr<const video::RemoteVideoSnapshot> snapshot;
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        const auto& effectivePeer = sourcePeerId.empty() ? focusIntervalPeerId : sourcePeerId;
        const auto presenter = intervalVideoPresenters.find (effectivePeer);
        if (presenter != intervalVideoPresenters.end() && presenter->second != nullptr)
            snapshot = generation == 0 ? presenter->second->getLatestSnapshot()
                                       : presenter->second->getSnapshot (generation);
    }
    if (snapshot == nullptr || snapshot->sequence == 0 || snapshot->frames.empty()
        || snapshot->playoutBoundaryRoomMicros <= 0)
        return std::nullopt;

    IntervalVideoPresentation result;
    result.generation = snapshot->sequence;
    result.peerId = snapshot->peerId;
    result.intervalId = snapshot->metadata.intervalId;
    result.timingRevision = snapshot->metadata.timingRevision;
    result.playoutBoundaryRoomMicros = snapshot->playoutBoundaryRoomMicros;
    result.width = snapshot->width;
    result.height = snapshot->height;
    result.frames.reserve (snapshot->frames.size());
    for (const auto& frame : snapshot->frames)
        result.frames.push_back ({ frame.presentationOffsetMicros,
                                   frame.presentationDurationMicros });
    return result;
#else
    return std::nullopt;
#endif
}

std::optional<CompanionEngine::IntervalVideoFrame>
CompanionEngine::getIntervalVideoFrame (const std::string& sourcePeerId,
                                        const std::uint64_t generation,
                                        const std::uint32_t frameIndex) const
{
#if NINJAM_HAS_OPUS_CODEC
    std::shared_ptr<const video::RemoteVideoSnapshot> snapshot;
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        const auto& effectivePeer = sourcePeerId.empty() ? focusIntervalPeerId : sourcePeerId;
        const auto presenter = intervalVideoPresenters.find (effectivePeer);
        if (presenter != intervalVideoPresenters.end() && presenter->second != nullptr)
            snapshot = presenter->second->getSnapshot (generation);
    }
    if (snapshot == nullptr || frameIndex >= snapshot->frames.size())
        return std::nullopt;

    const auto& source = snapshot->frames[frameIndex];
    if (source.jpegBytes.empty())
        return std::nullopt;

    IntervalVideoFrame result;
    result.generation = generation;
    result.frameIndex = frameIndex;
    result.jpeg = source.jpegBytes;
    return result;
#else
    juce::ignoreUnused (generation, frameIndex);
    return std::nullopt;
#endif
}

std::optional<CompanionEngine::LocalCameraPreviewFrame>
CompanionEngine::getLocalCameraPreviewFrame (const std::uint64_t generation,
                                             const std::uint32_t frameIndex) const
{
#if NINJAM_HAS_OPUS_CODEC
    if (generation == 0 || frameIndex != 0)
        return std::nullopt;

    std::shared_ptr<const LocalCameraPreviewSnapshot> snapshot;
    {
        const std::lock_guard lock { localCameraPreviewMutex };
        for (const auto& candidate : localCameraPreviewSnapshots)
        {
            if (candidate != nullptr && candidate->generation == generation)
            {
                snapshot = candidate;
                break;
            }
        }
    }

    if (snapshot == nullptr || snapshot->generation != generation || snapshot->jpeg.empty())
        return std::nullopt;

    LocalCameraPreviewFrame result;
    result.generation = snapshot->generation;
    result.frameIndex = 0;
    result.jpeg = snapshot->jpeg;
    return result;
#else
    juce::ignoreUnused (generation, frameIndex);
    return std::nullopt;
#endif
}

std::optional<CompanionEngine::RealtimeVideoFrame>
CompanionEngine::getRealtimeVideoFrame (const std::string& sourcePeerId,
                                        const std::uint64_t generation) const
{
#if NINJAM_HAS_OPUS_CODEC
    const auto snapshot = sourcePeerId.empty() ? realtimeVideoPresenter.getLatestSnapshot()
                                               : realtimeVideoPresenter.getLatestSnapshot (sourcePeerId);
    // The generation query is only a cache-buster: the presenter publishes a
    // new snapshot several times per second, so by the time WebView2 fetches
    // the resource the requested generation is already stale. Serve the
    // latest snapshot instead of exact-matching, which made nearly every
    // realtime frame request miss and flicker the image.
    if (generation == 0 || snapshot == nullptr || snapshot->jpegBytes.empty())
        return std::nullopt;

    RealtimeVideoFrame result;
    result.generation = snapshot->generation;
    result.jpeg = snapshot->jpegBytes;
    return result;
#else
    juce::ignoreUnused (generation);
    return std::nullopt;
#endif
}

void CompanionEngine::queueRealtimeVideoAccessUnitForWebCodecs (
    const std::string& peerId,
    const std::span<const std::uint8_t> bytes,
    const std::int64_t timestampMicros,
    const bool keyFrame,
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t frameRate)
{
    if (peerId.empty() || bytes.empty() || frameRate == 0)
        return;

    const std::lock_guard lock { realtimeVideoMailboxMutex };
    auto& mailbox = realtimeVideoMailboxes[peerId];
    RealtimeVideoMailboxEntry entry;
    entry.sequence = ++realtimeVideoMailboxSequence;
    entry.timestampMicros = timestampMicros;
    entry.durationMicros = std::max<std::int64_t> (1, 1'000'000ll / frameRate);
    entry.keyFrame = keyFrame;
    entry.width = width;
    entry.height = height;
    entry.frameRate = frameRate;
    entry.bytes.assign (bytes.begin(), bytes.end());

    // A full mailbox means the page is behind: drop the oldest delta frame,
    // but never drop a queued keyframe in favour of a delta.
    if (mailbox.size() >= kRealtimeVideoMailboxDepth)
    {
        const auto drop = std::find_if (mailbox.begin(), mailbox.end(),
                                        [] (const RealtimeVideoMailboxEntry& e) { return ! e.keyFrame; });
        if (drop != mailbox.end())
            mailbox.erase (drop);
        else
            mailbox.pop_front();
    }
    mailbox.push_back (std::move (entry));
}

std::vector<CompanionEngine::RealtimeVideoAccessUnit>
CompanionEngine::drainRealtimeVideoAccessUnits()
{
    std::vector<RealtimeVideoAccessUnit> result;
    const std::lock_guard lock { realtimeVideoMailboxMutex };
    for (auto& [peerId, mailbox] : realtimeVideoMailboxes)
    {
        for (auto& entry : mailbox)
        {
            RealtimeVideoAccessUnit unit;
            unit.peerId = peerId;
            unit.sequence = entry.sequence;
            unit.timestampMicros = entry.timestampMicros;
            unit.durationMicros = entry.durationMicros;
            unit.keyFrame = entry.keyFrame;
            unit.width = entry.width;
            unit.height = entry.height;
            unit.frameRate = entry.frameRate;
            unit.bytes = std::move (entry.bytes);
            result.push_back (std::move (unit));
        }
        mailbox.clear();
    }
    return result;
}

void CompanionEngine::setNativeGpuPreviewAvailable (const bool available)
{
    const auto previouslyAvailable = nativeGpuPreviewAvailable.exchange (
        available, std::memory_order_acq_rel);

    if (! available)
        nativeGpuPreviewPresentationActive.store (false, std::memory_order_release);

    // Availability is established by Main before the user starts a camera.
    // If a D3D device is later torn down, immediately discard the raw frame
    // rather than leaving a stale image visible over the WebView fallback.
    if (! available && previouslyAvailable)
        clearNativeGpuPreview();
}

void CompanionEngine::setNativeGpuPreviewPresentationActive (const bool active)
{
    // A late present completion after D3D has been torn down must not cause
    // the WebView to hide its JPEG safety image again.
    const auto canPresent = nativeGpuPreviewAvailable.load (std::memory_order_acquire);
    nativeGpuPreviewPresentationActive.store (active && canPresent,
                                              std::memory_order_release);
}

std::shared_ptr<const video::MediaFoundationNv12PreviewFrame>
CompanionEngine::getLatestNativeGpuPreviewFrame() const
{
    const std::lock_guard lock { nativeGpuPreviewMutex };
    return latestNativeGpuPreviewFrame;
}

NativeGpuPreviewOverlayBounds CompanionEngine::getNativeGpuPreviewOverlayBounds() const
{
    const std::lock_guard lock { nativeGpuPreviewOverlayMutex };
    return nativeGpuPreviewOverlayBounds;
}

bool CompanionEngine::setNativeGpuPreviewOverlayBounds (NativeGpuPreviewOverlayBounds bounds)
{
    if (! isValidNativeGpuPreviewOverlayBounds (bounds))
        return false;

    if (! bounds.visible)
    {
        // A hidden panel does not need stale geometry. Normalizing it avoids
        // an accidental resurrection if a page reload reports visibility
        // before its next layout measurement.
        bounds.x = 0.0;
        bounds.y = 0.0;
        bounds.width = 0.0;
        bounds.height = 0.0;
        bounds.deviceScale = 1.0;
    }

    const std::lock_guard lock { nativeGpuPreviewOverlayMutex };
    nativeGpuPreviewOverlayBounds = bounds;
    return true;
}

void CompanionEngine::publishNativeGpuPreview (
    video::MediaFoundationNv12PreviewFrame&& preview)
{
    // Defence in depth for the UI-thread handoff: Media Foundation already
    // bounds the source copy, but the renderer must never receive malformed
    // dimensions or an arbitrary byte vector from a camera callback.
    if (! nativeGpuPreviewAvailable.load (std::memory_order_acquire)
        || preview.generation == 0
        || preview.width < 16 || preview.height < 16
        || (preview.width & 1u) != 0 || (preview.height & 1u) != 0)
        return;

    const auto lumaBytes = static_cast<std::uint64_t> (preview.width) * preview.height;
    const auto packedBytes = lumaBytes + lumaBytes / 2u;
    if (packedBytes == 0
        || packedBytes > maximumNativeGpuPreviewBytes
        || packedBytes != preview.nv12Bytes.size())
        return;

    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> snapshot =
        std::make_shared<video::MediaFoundationNv12PreviewFrame> (std::move (preview));
    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> replaced;
    {
        const std::lock_guard lock { nativeGpuPreviewMutex };
        replaced = std::move (latestNativeGpuPreviewFrame);
        latestNativeGpuPreviewFrame = std::move (snapshot);
    }
    // `replaced` is released outside the mailbox lock. A renderer holding it
    // remains safe, while the camera worker never waits for GPU presentation.
}

void CompanionEngine::clearNativeGpuPreview()
{
    std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> replaced;
    {
        const std::lock_guard lock { nativeGpuPreviewMutex };
        replaced = std::move (latestNativeGpuPreviewFrame);
    }
}

juce::var CompanionEngine::dispatch (const juce::var& request)
{
    const auto* object = request.getDynamicObject();

    if (object == nullptr)
        return makeResponse (false, "The companion command must be an object.");

    auto method = stringProperty (request, "method");
    if (method.isEmpty())
        method = stringProperty (request, "command");
    const auto payload = object->hasProperty ("payload") ? object->getProperty ("payload") : juce::var {};

    if (method == "room.join")
        return handleRoomJoin (payload);

    if (method == "room.leave")
        return handleRoomLeave();

    if (method == "room.scheduleTempo")
        return handleRoomScheduleTempo (payload);

#if NINJAM_HAS_AOO
    if (method == "sonobus.public")
        return handleSonobusPublic (payload);
#endif

#if NINJAM_HAS_JAMULUS
    if (method == "jamulus.directory")
        return handleJamulusDirectory (payload);
#endif

    if (method == "room.hangoutSettings")
        return handleHangoutSettings (payload);

    if (method == "room.playbackUpdate")
        return handlePlaybackUpdate (payload);

    if (method == "room.peerMix")
        return handlePeerMix (payload);

    if (method == "hardware.refresh")
        return handleHardwareRefresh();

    if (method == "device.list")
        return handleDeviceList();

    if (method == "device.select")
        return handleDeviceSelect (payload);

    if (method == "device.controlPanel")
        return handleDeviceControlPanel();

    if (method == "mix.set")
        return handleMixSet (payload);

    if (method == "metronome.set")
        return handleMetronomeSet (payload);

    if (method == "chat.send")
        return handleChatSend (payload);

    if (method == "preview.overlayBounds")
        return handlePreviewOverlayBounds (payload);

#if NINJAM_HAS_OPUS_CODEC
    if (method == "video.start")
        return handleVideoStart (payload);

    if (method == "video.stop")
        return handleVideoStop();

    if (method == "video.devices")
        return handleVideoDeviceList();

    if (method == "video.capabilities")
        return handleVideoCapabilities (payload);
#endif

    return makeResponse (false, "Unknown companion command: " + method);
}

juce::var CompanionEngine::getState()
{
    pollTransportEvents();
    applyDueTimingChange();
    syncMetronomeClock();

#if NINJAM_HAS_OPUS_CODEC
    // Camera activation happens asynchronously on its dedicated COM worker.
    // If Windows denies the device or no suitable encoder exists, revert the
    // interval worker to audio-only instead of leaving every remote audio
    // take waiting forever for a video stream that will never arrive.
    if (cameraCaptureEnabled && cameraBridge != nullptr)
    {
        const auto cameraStatus = cameraBridge->getStatus();
        if (! cameraStatus.running
            && cameraStatus.lastError != video::CameraIntervalBridgeError::none)
        {
            const auto detail = juce::String::fromUTF8 (cameraStatus.lastDetail.c_str());
            const auto failure = detail.isNotEmpty()
                ? detail
                : juce::String::fromUTF8 (video::describeCameraIntervalBridgeError (
                    cameraStatus.lastError));
            setCameraCaptureFailure (failure, detail);
            stopMediaWorker();
            if (transport.getStatus().joined)
                (void) startMediaWorker();
            lastNetworkError = cameraCaptureError;
            lastNetworkDetail = "Camera capture failed; audio-only interval media was restored.";
        }
    }
#endif

    auto root = makeObject();
    auto& rootObject = objectFor (root);

    rootObject.setProperty ("protocolVersion", 1);
    rootObject.setProperty ("application", "JamJar");

    const auto audioStatus = audio.getStatus();
    auto audioState = makeObject();
    auto& audioObject = objectFor (audioState);
    audioObject.setProperty ("running", audioStatus.running);
    audioObject.setProperty ("deviceType", audioStatus.deviceType);
    audioObject.setProperty ("inputDevice", audioStatus.inputDevice);
    audioObject.setProperty ("outputDevice", audioStatus.outputDevice);
    audioObject.setProperty ("sampleRate", audioStatus.sampleRate);
    audioObject.setProperty ("blockSize", audioStatus.blockSize);
    audioObject.setProperty ("inputPeak", audioStatus.inputPeak);
    audioObject.setProperty ("outputPeak", audioStatus.outputPeak);
    audioObject.setProperty ("localMonitorGain", audio.getLocalMonitorGain());
    audioObject.setProperty ("micMuted", audio.isMicMuted());
    audioObject.setProperty ("queuedCaptureSamples", audioStatus.queuedCaptureSamples);
    audioObject.setProperty ("droppedCaptureSamples", audioStatus.droppedCaptureSamples);
    audioObject.setProperty ("captureDiscontinuityCount",
                             static_cast<juce::int64> (audioStatus.captureDiscontinuityCount));
    audioObject.setProperty ("queuedRemotePlayoutSamples", audioStatus.queuedRemotePlayoutSamples);
    audioObject.setProperty ("droppedRemotePlayoutSamples", audioStatus.droppedRemotePlayoutSamples);
    audioObject.setProperty ("remotePlayoutUnderrunSamples",
                             static_cast<juce::int64> (audioStatus.remotePlayoutUnderrunSamples));
    audioObject.setProperty ("remotePlayoutDiscontinuityCount",
                             static_cast<juce::int64> (audioStatus.remotePlayoutDiscontinuityCount));
    audioObject.setProperty ("is48kHzCompatible", audioStatus.is48kHzCompatible);
    audioObject.setProperty ("deviceErrorCount", audioStatus.deviceErrorCount);
    if (startupError.isNotEmpty())
        audioObject.setProperty ("startupError", startupError);
    rootObject.setProperty ("audio", audioState);
    rootObject.setProperty ("hardware", makeHardwareState());

    const auto nativeTransportStatus = transport.getStatus();

    const auto metronomeStatus = audio.getMetronomeStatus();
    const auto metronomeClockAuthoritative = hasAuthoritativeMetronomeClock();
    auto metronomeState = makeObject();
    auto& metronomeObject = objectFor (metronomeState);
#if NINJAM_HAS_NINJAM_PROTOCOL
    // In a NINJAM session the click is rendered by NinjamClient, so the
    // AudioEngine metronome is deliberately off; report the user's choice.
    const bool ninjamClick = ninjamClient != nullptr && ninjamClient->isActive();
#else
    constexpr bool ninjamClick = false;
#endif
    const bool clickEnabled = ninjamClick ? metronomeEnabled : metronomeStatus.enabled;
    metronomeObject.setProperty ("enabled", metronomeClockAuthoritative && clickEnabled);
    metronomeObject.setProperty ("available", metronomeClockAuthoritative && metronomeStatus.available);
    metronomeObject.setProperty ("gain", metronomeStatus.gain);
    metronomeObject.setProperty ("bpm", metronomeStatus.bpm);
    metronomeObject.setProperty ("bpi", static_cast<int> (metronomeStatus.beatsPerInterval));
    if (roomMode == network::NativeSignalingTransport::RoomMode::realtime)
        metronomeObject.setProperty ("detail", "Realtime rooms do not use a BPM/BPI metronome.");
#if NINJAM_HAS_JAMULUS
    else if (jamulusClient != nullptr && jamulusClient->isActive())
        metronomeObject.setProperty ("detail", "Jamulus rooms do not use a BPM/BPI metronome.");
#endif
    else if (! metronomeStatus.available)
        metronomeObject.setProperty ("detail", "Select an audio output before using the native metronome.");
    else if (! metronomeClockAuthoritative)
        metronomeObject.setProperty ("detail", "Join a room and wait for its authoritative BPM/BPI clock before using the native metronome.");
    else if (! clickEnabled)
        metronomeObject.setProperty ("detail", "Native metronome is off.");
    else
        metronomeObject.setProperty ("detail", "Native click follows the authoritative room BPM/BPI clock.");
    rootObject.setProperty ("metronome", metronomeState);

    auto transportState = makeObject();
    auto& transportObject = objectFor (transportState);
    transportObject.setProperty ("kind", roomMode == network::NativeSignalingTransport::RoomMode::realtime
                                             ? "native-webrtc-rtp" : "native-webrtc-datachannel");
    transportObject.setProperty ("implementation", roomMode == network::NativeSignalingTransport::RoomMode::realtime
                                                       ? "native-signaling-and-direct-rtp"
                                                       : "native-signaling-and-datachannels");
#if NINJAM_HAS_LIBDATACHANNEL
    transportObject.setProperty ("linked", true);
    transportObject.setProperty ("signalingOpen", nativeTransportStatus.signalingOpen);
    transportObject.setProperty ("joined", nativeTransportStatus.joined);
    transportObject.setProperty ("peerConnectionCount",
                                 static_cast<juce::int64> (nativeTransportStatus.peerConnectionCount));
    transportObject.setProperty ("readyDataChannelPeerCount",
                                 static_cast<juce::int64> (nativeTransportStatus.readyDataChannelPeerCount));
    transportObject.setProperty ("readyRealtimeMediaPeerCount",
                                 static_cast<juce::int64> (nativeTransportStatus.readyRealtimeMediaPeerCount));
    transportObject.setProperty ("droppedEventCount",
                                 static_cast<juce::int64> (nativeTransportStatus.droppedEventCount));
    transportObject.setProperty ("signalingUrl", signalingUrl);
    transportObject.setProperty ("peerId", peerId);
#if NINJAM_HAS_AOO
    // While a Sonobus session or browse is live its client owns the real
    // connection status (aoonet login, group join, errors) — surface it on
    // the shared detail line so failures are visible in every UI.
    if (sonobusClient != nullptr
        && (sonobusClient->isActive() || sonobusClient->isBrowsing()))
    {
        const auto sonobusDetail = sonobusClient->getStatusDetail();
        transportObject.setProperty ("detail", sonobusDetail.isNotEmpty()
                                                   ? sonobusDetail
                                                   : lastNetworkDetail);
    }
    else
#endif
#if NINJAM_HAS_JAMULUS
    if (jamulusClient != nullptr
        && (jamulusClient->isActive() || jamulusClient->isBrowsingDirectory()))
    {
        const auto jamulusDetail = jamulusClient->getStatusDetail();
        transportObject.setProperty ("detail", jamulusDetail.isNotEmpty()
                                                   ? jamulusDetail
                                                   : lastNetworkDetail);
    }
    else
#endif
    transportObject.setProperty ("detail", lastNetworkDetail);
    if (lastNetworkError.isNotEmpty())
        transportObject.setProperty ("error", lastNetworkError);
#else
    transportObject.setProperty ("linked", false);
    transportObject.setProperty ("detail",
                                 "The native transport abstraction is present, but libdatachannel is not linked in this build.");
#endif
    rootObject.setProperty ("transport", transportState);

    auto roomState = makeObject();
    auto& roomObject = objectFor (roomState);
    roomObject.setProperty ("id", roomId);
    roomObject.setProperty ("kind", roomKind);
    roomObject.setProperty ("hangout", roomHangout);
#if NINJAM_HAS_AOO
    // Browsing the public group directory keeps the aoonet transport alive
    // without joining a group, so it must not count as an active room.
    const auto sonobusActive = sonobusClient != nullptr && sonobusClient->isActive()
                               && ! sonobusClient->isBrowsing();
#else
    constexpr bool sonobusActive = false;
#endif
#if NINJAM_HAS_NINJAM_PROTOCOL
    const auto ninjamActive = ninjamClient != nullptr && ninjamClient->isActive();
#else
    constexpr bool ninjamActive = false;
#endif
#if NINJAM_HAS_JAMULUS
    const auto jamulusActive = jamulusClient != nullptr && jamulusClient->isActive();
#else
    constexpr bool jamulusActive = false;
#endif
    NinjamClient::ClockInfo ninjamClock;
    if (ninjamActive && ninjamClient != nullptr)
        ninjamClock = ninjamClient->getClockInfo();
    roomObject.setProperty ("mode", ninjamActive ? "ninjam"
                                      : jamulusActive ? "jamulus"
                                      : sonobusActive ? "sonobus"
                                      : roomMode == network::NativeSignalingTransport::RoomMode::realtime
                                            ? "realtime" : "interval");
    roomObject.setProperty ("joinRequested", roomJoinRequested || sonobusActive || ninjamActive || jamulusActive);
    roomObject.setProperty ("connected", sonobusActive || ninjamActive || jamulusActive || nativeTransportStatus.joined);
    roomObject.setProperty ("clockState", roomMode == network::NativeSignalingTransport::RoomMode::realtime
                                ? (nativeTransportStatus.joined ? "not-applicable"
                                                                : (nativeTransportStatus.signalingOpen ? "joining" : "not-started"))
                                : nativeTransportStatus.joined
                                ? (hasServerClockOffset.load (std::memory_order_acquire)
                                       ? "synchronized" : "authoritative-clock")
                                : (nativeTransportStatus.signalingOpen ? "joining" : "not-started"));
    roomObject.setProperty ("hostPeerId", hostPeerId);
    roomObject.setProperty ("peerId", peerId);
    roomObject.setProperty ("peerCount", static_cast<juce::int64> (roomPeers.size()));

#if NINJAM_HAS_OPUS_CODEC
    std::unordered_map<std::string, RemotePeerIntervalMeter> peerIntervalMeters;
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        peerIntervalMeters = remotePeerIntervalMeters;
    }
#endif

    juce::Array<juce::var> peers;
#if NINJAM_HAS_JAMULUS
    if (jamulusActive && jamulusClient != nullptr)
    {
        // Jamulus channels surface through the same peer list. The server
        // channel id is stable for the session, so "jamulus-<id>" is a safe
        // room.peerMix key.
        const auto jamulusPeers = jamulusClient->getPeers();
        peers.ensureStorageAllocated (static_cast<int> (jamulusPeers.size()));
        const auto mixGains = peerMixGains();
        const auto mixPans = peerMixPans();
        std::unordered_map<int, float> jamulusPeerGains;
        std::unordered_map<int, float> jamulusPeerPans;
        for (const auto& info : jamulusPeers)
        {
            const auto peerKey = ("jamulus-" + juce::String (info.channelId)).toStdString();
            jamulusPeerGains[info.channelId] = ninjam::peerMixGainFor (mixGains, peerKey);
            if (const auto p = mixPans.find (peerKey); p != mixPans.end())
                jamulusPeerPans[info.channelId] = p->second;

            auto peerState = makeObject();
            auto& peerObject = objectFor (peerState);
            peerObject.setProperty ("id", "jamulus-" + juce::String (info.channelId));
            peerObject.setProperty ("displayName", info.userName);
            peerObject.setProperty ("country", info.country);
            peerObject.setProperty ("instrument", info.instrument.isNotEmpty()
                                                       ? info.instrument
                                                       : juce::String ("jamulus"));
            peerObject.setProperty ("self", info.self);
            peerObject.setProperty ("host", false);
            peerObject.setProperty ("intervalPeak", 0.0f);
            peerObject.setProperty ("level", info.level);
            peerObject.setProperty ("channels", 2);
            peerObject.setProperty ("channelLevels", juce::var {});
            peerObject.setProperty ("releasedAudioIntervals", 0);
            peerObject.setProperty ("lastReleasedInterval", 0);
            peers.add (peerState);
        }
        jamulusClient->setPeerMix (jamulusPeerGains, jamulusPeerPans);
        roomObject.setProperty ("peerCount", static_cast<juce::int64> (peers.size()));
    }
    else
#endif
#if NINJAM_HAS_AOO
    if (sonobusActive && sonobusClient != nullptr)
    {
        // Sonobus peers surface through the same peer list so the existing
        // strip/meter UI works unchanged. The endpoint address doubles as a
        // stable peer id for the session.
        const auto sonobusPeers = sonobusClient->getPeers();
        peers.ensureStorageAllocated (static_cast<int> (sonobusPeers.size()));
        // The id must pass isNetworkIdentifier or room.peerMix rejects every
        // fader move: an "ip:port" address does not, so use the client's own
        // per-peer id, stable for as long as that peer stays connected.
        const auto sonobusGains = peerMixGains();
        const auto sonobusPans = peerMixPans();
        std::unordered_map<int, float> sonobusPeerGains;
        std::unordered_map<int, float> sonobusPeerPans;
        int sonobusIndex = 0;
        {
            // Your own strip first, like a JamJar room: SonoBus peer lists
            // never include yourself. It meters the live input.
            auto selfState = makeObject();
            auto& selfObject = objectFor (selfState);
            selfObject.setProperty ("id", "sonobus-self");
            selfObject.setProperty ("displayName", sonobusUsername);
            selfObject.setProperty ("country", juce::String());
            selfObject.setProperty ("instrument", sonobusGroup);
            selfObject.setProperty ("self", true);
            selfObject.setProperty ("host", false);
            selfObject.setProperty ("intervalPeak", 0.0f);
            selfObject.setProperty ("level", 0.0f);
            selfObject.setProperty ("channels", 2);
            selfObject.setProperty ("channelLevels", juce::var {});
            selfObject.setProperty ("releasedAudioIntervals", 0);
            selfObject.setProperty ("lastReleasedInterval", 0);
            peers.add (selfState);
        }
        for (const auto& info : sonobusPeers)
        {
            const auto sonobusPeerId = juce::String ("sonobus-") + juce::String (info.id);
            sonobusPeerGains[info.id] = ninjam::peerMixGainFor (sonobusGains, sonobusPeerId.toStdString());
            if (const auto p = sonobusPans.find (sonobusPeerId.toStdString()); p != sonobusPans.end())
                sonobusPeerPans[info.id] = p->second;

            auto peerState = makeObject();
            auto& peerObject = objectFor (peerState);
            peerObject.setProperty ("id", sonobusPeerId);
            peerObject.setProperty ("displayName", info.userName);
            peerObject.setProperty ("country", juce::String());
            peerObject.setProperty ("instrument", info.groupName);
            peerObject.setProperty ("self", false);
            peerObject.setProperty ("host", false);
            peerObject.setProperty ("intervalPeak", 0.0f);
            peerObject.setProperty ("level", info.level);
            peerObject.setProperty ("channels", info.channelCount);
            juce::Array<juce::var> channelLevels;
            channelLevels.ensureStorageAllocated (
                static_cast<int> (info.channelLevels.size()));
            for (const auto chLevel : info.channelLevels)
                channelLevels.add (chLevel);
            peerObject.setProperty ("channelLevels", juce::var { channelLevels });
            peerObject.setProperty ("videoId",
                                    sonobusVideoIdFor (sonobusGroup, info.userName));
            peerObject.setProperty ("releasedAudioIntervals", 0);
            peerObject.setProperty ("lastReleasedInterval", 0);
            peers.add (peerState);
            ++sonobusIndex;
        }
        sonobusClient->setPeerMix (sonobusPeerGains, sonobusPeerPans);
        roomObject.setProperty ("peerCount", static_cast<juce::int64> (peers.size()));
    }
#if NINJAM_HAS_NINJAM_PROTOCOL
    else if (ninjamActive && ninjamClient != nullptr)
    {
        // NINJAM users surface through the same peer list; the username is
        // the stable id for the session. Peer ids are assigned once per
        // username (not by sorted index) so room.peerMix gain/mute settings
        // survive peers joining and leaving.
        const auto ninjamPeers = ninjamClient->getPeers();
        peers.ensureStorageAllocated (static_cast<int> (ninjamPeers.size()));
        const auto mixGains = peerMixGains();
        const auto mixPans = peerMixPans();
        std::unordered_map<std::string, float> userGains;
        std::unordered_map<std::string, float> userPans;
        {
            // NINJAM's user list never includes yourself; add your own strip.
            auto selfState = makeObject();
            auto& selfObject = objectFor (selfState);
            selfObject.setProperty ("id", "ninjam-self");
            selfObject.setProperty ("displayName", ninjamUsername);
            selfObject.setProperty ("country", juce::String());
            selfObject.setProperty ("instrument", juce::String ("ninjam"));
            selfObject.setProperty ("self", true);
            selfObject.setProperty ("host", false);
            selfObject.setProperty ("intervalPeak", 0.0f);
            selfObject.setProperty ("level", 0.0f);
            selfObject.setProperty ("channels", 2);
            selfObject.setProperty ("channelLevels", juce::var {});
            selfObject.setProperty ("releasedAudioIntervals", 0);
            selfObject.setProperty ("lastReleasedInterval", 0);
            peers.add (selfState);
        }
        for (const auto& info : ninjamPeers)
        {
            const auto nameKey = info.userName.toStdString();
            auto [idIt, inserted] = ninjamPeerIds.emplace (
                nameKey, juce::String());
            if (inserted)
                idIt->second = "ninjam-" + juce::String (++ninjamPeerIdCounter);
            const auto& peerIdForUser = idIt->second;

            userGains.emplace (nameKey,
                ninjam::peerMixGainFor (mixGains, peerIdForUser.toStdString()));
            const auto panIt = mixPans.find (peerIdForUser.toStdString());
            userPans.emplace (nameKey, panIt != mixPans.end() ? panIt->second : 0.0f);

            auto peerState = makeObject();
            auto& peerObject = objectFor (peerState);
            peerObject.setProperty ("id", peerIdForUser);
            peerObject.setProperty ("displayName", info.userName);
            peerObject.setProperty ("country", juce::String());
            peerObject.setProperty ("instrument", juce::String ("ninjam"));
            peerObject.setProperty ("self", false);
            peerObject.setProperty ("host", false);
            peerObject.setProperty ("intervalPeak", 0.0f);
            peerObject.setProperty ("level", info.level);
            peerObject.setProperty ("channels", info.channelCount);
            peerObject.setProperty ("channelLevels", juce::var {});
            peerObject.setProperty ("releasedAudioIntervals", 0);
            peerObject.setProperty ("lastReleasedInterval", 0);
            peers.add (peerState);
        }
        ninjamClient->setUserMix (userGains, userPans);
        roomObject.setProperty ("peerCount", static_cast<juce::int64> (peers.size()));
    }
#endif
    else
#endif
    {
    peers.ensureStorageAllocated (static_cast<int> (roomPeers.size()));
    for (const auto& peer : roomPeers)
    {
        auto peerState = makeObject();
        auto& peerObject = objectFor (peerState);
        peerObject.setProperty ("id", peer.id);
        peerObject.setProperty ("displayName", peer.displayName);
        peerObject.setProperty ("country", peer.country);
        peerObject.setProperty ("instrument", peer.instrument);
        peerObject.setProperty ("self", peer.id == peerId);
        peerObject.setProperty ("host", peer.id == hostPeerId);
#if NINJAM_HAS_OPUS_CODEC
        const auto meter = peerIntervalMeters.find (peer.id.toStdString());
        peerObject.setProperty ("intervalPeak", meter != peerIntervalMeters.end()
                                                     ? meter->second.peak : 0.0f);
        peerObject.setProperty ("level", meter != peerIntervalMeters.end()
                                              ? playbackLevelAt (meter->second, roomNowMicros()) : 0.0f);
        peerObject.setProperty ("releasedAudioIntervals",
                                static_cast<juce::int64> (meter != peerIntervalMeters.end()
                                                               ? meter->second.releasedIntervals : 0));
        peerObject.setProperty ("lastReleasedInterval",
                                static_cast<juce::int64> (meter != peerIntervalMeters.end()
                                                               ? meter->second.lastIntervalId : 0));
#else
        peerObject.setProperty ("intervalPeak", 0.0f);
        peerObject.setProperty ("level", 0.0f);
        peerObject.setProperty ("releasedAudioIntervals", 0);
        peerObject.setProperty ("lastReleasedInterval", 0);
#endif
        peers.add (peerState);
    }
    }
    roomObject.setProperty ("peers", juce::var { peers });
    const auto intervalRoom = roomMode == network::NativeSignalingTransport::RoomMode::interval;
    const auto ninjamIntervalSeconds = ninjamClock.valid && ninjamClock.bpm > 0
        ? (60.0 * ninjamClock.bpi) / ninjamClock.bpm : 0.0;
    roomObject.setProperty ("bpm", ninjamActive ? static_cast<double> (ninjamClock.bpm)
                                      : intervalRoom ? roomClock.bpm : 0.0);
    roomObject.setProperty ("beatsPerInterval", ninjamActive ? ninjamClock.bpi
                                      : intervalRoom ? static_cast<int> (roomClock.beatsPerInterval) : 0);
    roomObject.setProperty ("intervalDurationSeconds", ninjamActive ? ninjamIntervalSeconds
                                      : intervalRoom ? roomClock.intervalDurationSeconds() : 0.0);
    roomObject.setProperty ("currentInterval", static_cast<juce::int64> (ninjamActive
                                ? ninjamClock.intervalIndex
                                : intervalRoom ? currentIntervalId() : 0));
    roomObject.setProperty ("currentIntervalStartMicros", static_cast<juce::int64> (
                                ninjamActive
                                ? roomNowMicros() - static_cast<std::int64_t> (
                                      ninjamIntervalSeconds * ninjamClock.intervalProgress * 1'000'000.0)
                                : intervalRoom ? roomClock.intervalStartMicros (currentIntervalId()) : 0));
    roomObject.setProperty ("roomEpochMicros", static_cast<juce::int64> (
                                intervalRoom ? roomClock.roomEpochMicros : 0));
    // Keep the UI's phase/counter view in the same server-time domain as the
    // interval manifests and native audio worker. A browser-local wall clock
    // may differ slightly from the server epoch used above.
    roomObject.setProperty ("nowMicros", static_cast<juce::int64> (roomNowMicros()));
    roomObject.setProperty ("timingRevision", static_cast<juce::int64> (roomClock.revision));

    if (pendingTimingChange.has_value())
    {
        auto pending = makeObject();
        auto& pendingObject = objectFor (pending);
        pendingObject.setProperty ("bpm", pendingTimingChange->clock.bpm);
        pendingObject.setProperty ("bpi", static_cast<int> (pendingTimingChange->clock.beatsPerInterval));
        pendingObject.setProperty ("applyAtInterval",
                                   static_cast<juce::int64> (pendingTimingChange->effectiveFromInterval));
        pendingObject.setProperty ("revision", static_cast<juce::int64> (pendingTimingChange->clock.revision));
        roomObject.setProperty ("pendingTiming", pending);
    }
    else
    {
        roomObject.setProperty ("pendingTiming", juce::var {});
    }
    rootObject.setProperty ("room", roomState);

#if NINJAM_HAS_AOO
    auto sonobusState = makeObject();
    auto& sonobusObject = objectFor (sonobusState);
    sonobusObject.setProperty ("available", true);
    sonobusObject.setProperty ("active", sonobusActive);
    sonobusObject.setProperty ("group", sonobusGroup);
    sonobusObject.setProperty ("server", sonobusServer);
    sonobusObject.setProperty ("username", sonobusUsername);
    sonobusObject.setProperty ("selfVideoId",
                               sonobusVideoIdFor (sonobusGroup, sonobusUsername));
    sonobusObject.setProperty ("browsing",
                               sonobusClient != nullptr && sonobusClient->isBrowsing());

    juce::Array<juce::var> publicGroups;
    if (sonobusClient != nullptr)
    {
        const auto groups = sonobusClient->getPublicGroups();
        publicGroups.ensureStorageAllocated (static_cast<int> (groups.size()));
        for (const auto& group : groups)
        {
            auto groupState = makeObject();
            auto& groupObject = objectFor (groupState);
            groupObject.setProperty ("name", group.name);
            groupObject.setProperty ("userCount",
                                     static_cast<juce::int64> (group.userCount));
            publicGroups.add (groupState);
        }
    }
    sonobusObject.setProperty ("publicGroups", juce::var { publicGroups });
    if (sonobusClient != nullptr)
        sonobusObject.setProperty ("detail", sonobusClient->getStatusDetail());

    juce::Array<juce::var> sonobusPeers;
    if (sonobusClient != nullptr)
    {
        const auto peerInfos = sonobusClient->getPeers();
        sonobusPeers.ensureStorageAllocated (static_cast<int> (peerInfos.size()));
        for (const auto& info : peerInfos)
        {
            auto peerState = makeObject();
            auto& peerObject = objectFor (peerState);
            peerObject.setProperty ("displayName", info.userName);
            peerObject.setProperty ("group", info.groupName);
            peerObject.setProperty ("address", info.address);
            peerObject.setProperty ("connected", info.connected);
            peerObject.setProperty ("audioActive", info.audioActive);
            peerObject.setProperty ("level", info.level);
            peerObject.setProperty ("channels", info.channelCount);
            juce::Array<juce::var> channelLevels;
            channelLevels.ensureStorageAllocated (
                static_cast<int> (info.channelLevels.size()));
            for (const auto chLevel : info.channelLevels)
                channelLevels.add (chLevel);
            peerObject.setProperty ("channelLevels", juce::var { channelLevels });
            peerObject.setProperty ("videoId",
                                    sonobusVideoIdFor (sonobusGroup, info.userName));
            sonobusPeers.add (peerState);
        }
    }
    sonobusObject.setProperty ("peers", juce::var { sonobusPeers });

    juce::Array<juce::var> sonobusChat;
    {
        std::lock_guard<std::mutex> lock (sonobusChatMutex);
        sonobusChat.ensureStorageAllocated (static_cast<int> (sonobusChatLog.size()));
        for (const auto& message : sonobusChatLog)
        {
            auto chatState = makeObject();
            auto& chatObject = objectFor (chatState);
            chatObject.setProperty ("sender", message.sender);
            chatObject.setProperty ("text", message.text);
            chatObject.setProperty ("event", message.isEvent);
            sonobusChat.add (chatState);
        }
    }
    sonobusObject.setProperty ("chat", juce::var { sonobusChat });
    sonobusObject.setProperty ("peerCount",
                               static_cast<juce::int64> (sonobusPeers.size()));
    rootObject.setProperty ("sonobus", sonobusState);
#else
    auto sonobusState = makeObject();
    objectFor (sonobusState).setProperty ("available", false);
    objectFor (sonobusState).setProperty ("detail",
        "This build was compiled without the AOO/Sonobus library.");
    rootObject.setProperty ("sonobus", sonobusState);
#endif

#if NINJAM_HAS_NINJAM_PROTOCOL
    auto ninjamState = makeObject();
    auto& ninjamObject = objectFor (ninjamState);
    ninjamObject.setProperty ("available", true);
    ninjamObject.setProperty ("active", ninjamActive);
    ninjamObject.setProperty ("server", ninjamServer);
    ninjamObject.setProperty ("username", ninjamUsername);
    if (ninjamClient != nullptr)
        ninjamObject.setProperty ("detail", ninjamClient->getStatusDetail());

    auto ninjamClockState = makeObject();
    auto& ninjamClockObject = objectFor (ninjamClockState);
    ninjamClockObject.setProperty ("valid", ninjamClock.valid);
    ninjamClockObject.setProperty ("bpm", ninjamClock.bpm);
    ninjamClockObject.setProperty ("bpi", ninjamClock.bpi);
    ninjamClockObject.setProperty ("beatIndex", ninjamClock.beatIndex);
    ninjamClockObject.setProperty ("phaseBeats", ninjamClock.phaseBeats);
    ninjamClockObject.setProperty ("intervalProgress", ninjamClock.intervalProgress);
    ninjamClockObject.setProperty ("intervalIndex",
                                   static_cast<juce::int64> (ninjamClock.intervalIndex));
    ninjamObject.setProperty ("clock", ninjamClockState);

    juce::Array<juce::var> ninjamChat;
    {
        std::lock_guard<std::mutex> lock (ninjamChatMutex);
        ninjamChat.ensureStorageAllocated (
            static_cast<int> (ninjamChatLog.size()));
        for (const auto& message : ninjamChatLog)
        {
            auto chatState = makeObject();
            auto& chatObject = objectFor (chatState);
            chatObject.setProperty ("sender", message.sender);
            chatObject.setProperty ("text", message.text);
            chatObject.setProperty ("private", message.isPrivate);
            chatObject.setProperty ("event", message.isEvent);
            ninjamChat.add (chatState);
        }
    }
    ninjamObject.setProperty ("chat", juce::var { ninjamChat });
    rootObject.setProperty ("ninjam", ninjamState);
#else
    auto ninjamState = makeObject();
    objectFor (ninjamState).setProperty ("available", false);
    objectFor (ninjamState).setProperty ("detail",
        "This build was compiled without the NINJAM protocol library.");
    rootObject.setProperty ("ninjam", ninjamState);
#endif

#if NINJAM_HAS_JAMULUS
    auto jamulusState = makeObject();
    auto& jamulusObject = objectFor (jamulusState);
    jamulusObject.setProperty ("available", true);
    jamulusObject.setProperty ("active", jamulusActive);
    jamulusObject.setProperty ("server", jamulusServer);
    jamulusObject.setProperty ("username", jamulusUsername);
    jamulusObject.setProperty ("directory", jamulusDirectory);
    if (jamulusClient != nullptr)
    {
        jamulusObject.setProperty ("detail", jamulusClient->getStatusDetail());
        jamulusObject.setProperty ("browsing", jamulusClient->isBrowsingDirectory());
        jamulusObject.setProperty ("pingMs", static_cast<double> (jamulusClient->getPingMs()));

        juce::Array<juce::var> servers;
        const auto serverInfos = jamulusClient->getServers();
        servers.ensureStorageAllocated (static_cast<int> (serverInfos.size()));
        for (const auto& info : serverInfos)
        {
            auto serverState = makeObject();
            auto& serverObj = objectFor (serverState);
            serverObj.setProperty ("host", info.host);
            serverObj.setProperty ("port", static_cast<juce::int64> (info.port));
            serverObj.setProperty ("name", info.name);
            serverObj.setProperty ("city", info.city);
            serverObj.setProperty ("maxClients", static_cast<juce::int64> (info.maxClients));
            serverObj.setProperty ("userCount", static_cast<juce::int64> (info.userCount));
            serverObj.setProperty ("pingMs", static_cast<double> (info.pingMs));
            serverObj.setProperty ("permanent", info.permanent);
            servers.add (serverState);
        }
        jamulusObject.setProperty ("servers", juce::var { servers });

        juce::Array<juce::var> jamulusChat;
        {
            std::lock_guard<std::mutex> lock (jamulusChatMutex);
            jamulusChat.ensureStorageAllocated (
                static_cast<int> (jamulusChatLog.size()));
            for (const auto& message : jamulusChatLog)
            {
                auto chatState = makeObject();
                auto& chatObject = objectFor (chatState);
                chatObject.setProperty ("sender", message.sender);
                chatObject.setProperty ("text", message.text);
                chatObject.setProperty ("event", message.isEvent);
                jamulusChat.add (chatState);
            }
        }
        jamulusObject.setProperty ("chat", juce::var { jamulusChat });
    }
    else
    {
        jamulusObject.setProperty ("browsing", false);
        jamulusObject.setProperty ("pingMs", -1.0);
        jamulusObject.setProperty ("servers", juce::var {});
        jamulusObject.setProperty ("chat", juce::var {});
    }
    rootObject.setProperty ("jamulus", jamulusState);
#else
    auto jamulusState = makeObject();
    objectFor (jamulusState).setProperty ("available", false);
    objectFor (jamulusState).setProperty ("detail",
        "This build was compiled without Jamulus protocol support.");
    rootObject.setProperty ("jamulus", jamulusState);
#endif

    auto mediaState = makeObject();
    auto& mediaObject = objectFor (mediaState);
#if NINJAM_HAS_OPUS_CODEC
    const auto mediaStatus = mediaWorker != nullptr ? mediaWorker->getStatus()
                                                     : media::IntervalMediaWorkerStatus {};
    const auto realtimeStatus = realtimeMediaWorker != nullptr ? realtimeMediaWorker->getStatus()
                                                                : media::RealtimeMediaWorkerStatus {};
    const auto realtimeRoom = roomMode == network::NativeSignalingTransport::RoomMode::realtime;
    mediaObject.setProperty ("available", true);
    mediaObject.setProperty ("mode", realtimeRoom ? "realtime" : "interval");
    mediaObject.setProperty ("configured", realtimeRoom ? realtimeStatus.configured : mediaStatus.configured);
    mediaObject.setProperty ("running", realtimeRoom ? realtimeStatus.running : mediaStatus.running);
    mediaObject.setProperty ("strictAv", ! realtimeRoom && cameraCaptureEnabled);
    mediaObject.setProperty ("captureFormatAccepted", realtimeRoom ? realtimeStatus.captureFormatAccepted
                                                                     : mediaStatus.captureFormatAccepted);
    mediaObject.setProperty ("activeTimingRevision",
                             static_cast<juce::int64> (mediaStatus.activeTimingRevision));
    mediaObject.setProperty ("pendingPlayoutUnits",
                             static_cast<juce::int64> (mediaStatus.pendingPlayoutUnits));
    mediaObject.setProperty ("queuedOutboundPackets",
                             static_cast<juce::int64> (mediaStatus.queuedOutboundPackets));
    mediaObject.setProperty ("queuedOutboundBytes",
                             static_cast<juce::int64> (mediaStatus.queuedOutboundBytes));
    mediaObject.setProperty ("activeReassemblies",
                             static_cast<juce::int64> (mediaStatus.activeReassemblies));
    mediaObject.setProperty ("outboundAudioIntervals",
                             static_cast<juce::int64> (mediaStatus.outboundAudioIntervals));
    mediaObject.setProperty ("outboundVideoIntervals",
                             static_cast<juce::int64> (mediaStatus.outboundVideoIntervals));
    mediaObject.setProperty ("outboundWirePackets",
                             static_cast<juce::int64> (mediaStatus.outboundWirePackets));
    mediaObject.setProperty ("outboundBackpressureCount",
                             static_cast<juce::int64> (mediaStatus.outboundBackpressureCount));
    mediaObject.setProperty ("droppedOutboundVideoIntervals",
                             static_cast<juce::int64> (mediaStatus.droppedOutboundVideoIntervals));
    mediaObject.setProperty ("inboundWirePackets",
                             static_cast<juce::int64> (mediaStatus.inboundWirePackets));
    mediaObject.setProperty ("receivedAudioIntervals",
                             static_cast<juce::int64> (mediaStatus.receivedAudioIntervals));
    mediaObject.setProperty ("receivedVideoIntervals",
                             static_cast<juce::int64> (mediaStatus.receivedVideoIntervals));
    mediaObject.setProperty ("releasedAudioIntervals",
                             static_cast<juce::int64> (mediaStatus.releasedAudioIntervals));
    mediaObject.setProperty ("releasedVideoIntervals",
                             static_cast<juce::int64> (mediaStatus.releasedVideoIntervals));
    mediaObject.setProperty ("captureDiscontinuities",
                             static_cast<juce::int64> (mediaStatus.captureDiscontinuities));
    mediaObject.setProperty ("rejectedInboundPackets",
                             static_cast<juce::int64> (mediaStatus.rejectedInboundPackets));
    mediaObject.setProperty ("playoutIssues",
                             static_cast<juce::int64> (mediaStatus.playoutIssues));
    mediaObject.setProperty ("lastError",
                             realtimeRoom ? juce::String::fromUTF8 (realtimeStatus.lastError.c_str())
                                          : juce::String::fromUTF8 (describeIntervalMediaWorkerError (mediaStatus.lastError)));
    mediaObject.setProperty ("detail", realtimeRoom
                                  ? "Direct RTP Opus is active; realtime H.264 presentation is being completed."
                                  : juce::String::fromUTF8 (mediaStatus.lastDetail.c_str()));
    mediaObject.setProperty ("realtimeEncodedPackets",
                             static_cast<juce::int64> (realtimeStatus.encodedPackets));
    mediaObject.setProperty ("realtimeSentPackets",
                             static_cast<juce::int64> (realtimeStatus.sentPackets));
    mediaObject.setProperty ("realtimeReceivedPackets",
                             static_cast<juce::int64> (realtimeStatus.receivedPackets));
    mediaObject.setProperty ("realtimeDecodedPackets",
                             static_cast<juce::int64> (realtimeStatus.decodedPackets));
    mediaObject.setProperty ("realtimeVideoAccessUnitsSent",
                             static_cast<juce::int64> (realtimeVideoAccessUnitsSent.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoSendFailures",
                             static_cast<juce::int64> (realtimeVideoSendFailures.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoFramesReceived",
                             static_cast<juce::int64> (realtimeVideoFramesReceived.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoKeyframeEvents",
                             static_cast<juce::int64> (realtimeVideoKeyframeEvents.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoFormatMessages",
                             static_cast<juce::int64> (realtimeVideoFormatMessages.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoSubmitFailures",
                             static_cast<juce::int64> (realtimeVideoSubmitFailures.load (
                                 std::memory_order_acquire)));
    mediaObject.setProperty ("realtimeVideoPresenterSubmitted",
                             static_cast<juce::int64> (realtimeVideoPresenter.getSubmittedAccessUnits()));
    mediaObject.setProperty ("realtimeVideoPresenterDecoded",
                             static_cast<juce::int64> (realtimeVideoPresenter.getDecodedFrames()));
    mediaObject.setProperty ("realtimeVideoPresenterPublished",
                             static_cast<juce::int64> (realtimeVideoPresenter.getPublishedSnapshots()));
    mediaObject.setProperty ("realtimeVideoPresenterConvertFailures",
                             static_cast<juce::int64> (realtimeVideoPresenter.getConvertFailures()));
    mediaObject.setProperty ("realtimeVideoPresenterSubmitFailures",
                             static_cast<juce::int64> (realtimeVideoPresenter.getSubmitFailures()));
    mediaObject.setProperty ("realtimeVideoPresenterLastFailure",
                             juce::String::fromUTF8 (
                                 realtimeVideoPresenter.getLastFailureDetail().c_str()));
#else
    mediaObject.setProperty ("available", false);
    mediaObject.setProperty ("detail", "This build has no native Opus media worker.");
#endif
    rootObject.setProperty ("media", mediaState);

    auto videoState = makeObject();
    auto& videoObject = objectFor (videoState);
#if NINJAM_HAS_OPUS_CODEC
    const auto cameraStatus = cameraBridge != nullptr ? cameraBridge->getStatus()
                                                       : video::CameraIntervalBridgeStatus {};
    video::RemoteVideoPresenterStatus remoteVideoStatus {};
    std::shared_ptr<const video::RemoteVideoSnapshot> focusIntervalSnapshot;
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        const auto focus = intervalVideoPresenters.find (focusIntervalPeerId);
        if (focus != intervalVideoPresenters.end() && focus->second != nullptr)
        {
            remoteVideoStatus = focus->second->getStatus();
            focusIntervalSnapshot = focus->second->getLatestSnapshot();
        }
    }
    const auto gpuPreview = getLatestNativeGpuPreviewFrame();
    const auto gpuPreviewAvailable = nativeGpuPreviewAvailable.load (std::memory_order_acquire);
    const auto gpuPreviewRouteActive = gpuPreviewAvailable && cameraStatus.gpuPreviewActive;
    // Do not let the embedded UI cover its JPEG safety image with a native
    // child HWND until the renderer has actually presented a raw camera frame.
    // A configured D3D device or a queued mailbox snapshot is not enough.
    const auto gpuPreviewActive = gpuPreviewRouteActive && gpuPreview != nullptr
        && nativeGpuPreviewPresentationActive.load (std::memory_order_acquire);
    std::shared_ptr<const LocalCameraPreviewSnapshot> localPreview;
    {
        const std::lock_guard lock { localCameraPreviewMutex };
        if (! localCameraPreviewSnapshots.empty())
            localPreview = localCameraPreviewSnapshots.back();
    }
    videoObject.setProperty ("available", true);
    videoObject.setProperty ("requested", cameraCaptureEnabled);
    videoObject.setProperty ("running", cameraStatus.running);
    videoObject.setProperty ("preflight", cameraPreflightActive);
    videoObject.setProperty ("captureStarted", cameraStatus.captureStarted);
    // This is merely the persisted symbolic-link selection. It never means
    // native capture has been started or that the camera has been activated.
    videoObject.setProperty ("cameraSymbolicLink",
                             juce::String (cameraCaptureSettings.cameraSymbolicLink.c_str()));
    // The requested values persist across a room-clock rebuild; the live
    // values below remain zero until Media Foundation has negotiated a source
    // type. That lets the WebView distinguish a chosen format from reality.
    videoObject.setProperty ("requestedWidth", static_cast<int> (cameraCaptureSettings.width));
    videoObject.setProperty ("requestedHeight", static_cast<int> (cameraCaptureSettings.height));
    videoObject.setProperty ("requestedFrameRate", static_cast<int> (cameraCaptureSettings.frameRate));
    videoObject.setProperty ("requestedBitrateBps",
                             static_cast<juce::int64> (
                                 cameraCaptureSettings.targetBitrateBitsPerSecond));
    videoObject.setProperty ("width", static_cast<int> (cameraStatus.width));
    videoObject.setProperty ("height", static_cast<int> (cameraStatus.height));
    videoObject.setProperty ("frameRate", static_cast<int> (cameraStatus.frameRate));
    videoObject.setProperty ("encoderKind", encoderKindName (cameraStatus.encoderKind));
    videoObject.setProperty ("previewFrameRate",
                             static_cast<int> (cameraStatus.previewFrameRate));
    // The page receives only mode/metadata. The raw NV12 bytes are consumed
    // by Main's native Direct3D child window and never become a WebView
    // resource, even while the bundled page controls the overlay geometry.
    videoObject.setProperty ("gpuPreviewAvailable", gpuPreviewAvailable);
    videoObject.setProperty ("gpuPreviewActive", gpuPreviewActive);
    videoObject.setProperty ("gpuPreviewFrameRate",
                             static_cast<int> (gpuPreviewActive
                                                    ? cameraStatus.gpuPreviewFrameRate
                                                    : 0));
    if (gpuPreviewActive)
    {
        videoObject.setProperty (
            "gpuPreviewDetail",
            "Native Direct3D preview is receiving bounded NV12 frames; camera interval H.264 remains separate.");
    }
    else if (gpuPreviewRouteActive && cameraStatus.running)
    {
        videoObject.setProperty (
            "gpuPreviewDetail",
            "Native Direct3D preview is waiting for its first camera frame; the JPEG safety preview remains visible.");
    }
    else if (gpuPreviewAvailable && cameraStatus.running && cameraStatus.previewFrameRate != 0)
    {
        videoObject.setProperty (
            "gpuPreviewDetail",
            "The selected camera format exceeds the raw preview bound, so the 20 fps JPEG WebView fallback is active.");
    }
    else if (gpuPreviewAvailable)
    {
        videoObject.setProperty (
            "gpuPreviewDetail",
            "Native Direct3D preview is available and will activate when the camera starts.");
    }
    else
    {
        videoObject.setProperty (
            "gpuPreviewDetail",
            "Native Direct3D preview is unavailable; the bounded JPEG WebView fallback remains enabled.");
    }
    if (gpuPreview != nullptr)
    {
        videoObject.setProperty ("gpuPreviewGeneration",
                                 static_cast<juce::int64> (gpuPreview->generation));
        videoObject.setProperty ("gpuPreviewWidth", static_cast<int> (gpuPreview->width));
        videoObject.setProperty ("gpuPreviewHeight", static_cast<int> (gpuPreview->height));
        videoObject.setProperty ("gpuPreviewCaptureTimestamp100ns",
                                 static_cast<juce::int64> (gpuPreview->captureTimestamp100ns));
    }
    videoObject.setProperty ("activeTimingRevision",
                             static_cast<juce::int64> (cameraStatus.activeTimingRevision));
    videoObject.setProperty ("capturedAccessUnits",
                             static_cast<juce::int64> (cameraStatus.capturedAccessUnits));
    videoObject.setProperty ("deliveredAccessUnits",
                             static_cast<juce::int64> (cameraStatus.deliveredAccessUnits));
    videoObject.setProperty ("droppedAccessUnits",
                             static_cast<juce::int64> (cameraStatus.droppedAccessUnits));
    videoObject.setProperty ("requestedKeyframes",
                             static_cast<juce::int64> (cameraStatus.requestedKeyframes));
    videoObject.setProperty ("boundaryKeyframes",
                             static_cast<juce::int64> (cameraStatus.boundaryKeyframes));
    videoObject.setProperty ("lastError",
                             juce::String::fromUTF8 (video::describeCameraIntervalBridgeError (
                                 cameraStatus.lastError)));
    videoObject.setProperty ("error", cameraCaptureError);
    const auto nativeCameraDetail = juce::String::fromUTF8 (cameraStatus.lastDetail.c_str());
    videoObject.setProperty ("detail", nativeCameraDetail.isNotEmpty()
                                        ? nativeCameraDetail
                                        : cameraCaptureDetail);
    videoObject.setProperty ("remotePresentationAvailable", remoteVideoStatus.hasSnapshot);
    videoObject.setProperty ("remoteSubmittedIntervals",
                             static_cast<juce::int64> (remoteVideoStatus.submittedIntervals));
    videoObject.setProperty ("remotePublishedSnapshots",
                             static_cast<juce::int64> (remoteVideoStatus.publishedSnapshots));
    videoObject.setProperty ("remoteRejectedIntervals",
                             static_cast<juce::int64> (remoteVideoStatus.rejectedIntervals));
    videoObject.setProperty ("remotePresenterError",
                             juce::String::fromUTF8 (video::describeRemoteVideoPresenterError (
                                 remoteVideoStatus.lastError)));
    videoObject.setProperty ("remotePresenterDetail",
                             juce::String::fromUTF8 (remoteVideoStatus.detail.c_str()));

    videoObject.setProperty ("localPreviewAvailable", localPreview != nullptr);
    if (localPreview != nullptr)
    {
        // This is current local capture feedback, not interval media: do not
        // attach a room boundary or N+2 timing claim to it.
        videoObject.setProperty ("localPreviewGeneration",
                                 static_cast<juce::int64> (localPreview->generation));
        videoObject.setProperty ("localPreviewWidth", static_cast<int> (localPreview->width));
        videoObject.setProperty ("localPreviewHeight", static_cast<int> (localPreview->height));
        videoObject.setProperty ("localPreviewCaptureTimestamp100ns",
                                 static_cast<juce::int64> (localPreview->captureTimestamp100ns));
    }

    if (focusIntervalSnapshot != nullptr)
    {
        const auto& snapshot = *focusIntervalSnapshot;
        // The media worker publishes this during its preparation lookahead.
        // WebViewHost can preload frame resources now, but its page scheduler
        // must not render any of them before this exact N+2 room boundary.
        videoObject.setProperty ("remotePresentationGeneration",
                                 static_cast<juce::int64> (snapshot.sequence));
        videoObject.setProperty ("remotePeerId",
                                 juce::String::fromUTF8 (snapshot.peerId.c_str()));
        videoObject.setProperty ("remoteIntervalId",
                                 static_cast<juce::int64> (snapshot.metadata.intervalId));
        videoObject.setProperty ("remoteTimingRevision",
                                 static_cast<juce::int64> (snapshot.metadata.timingRevision));
        videoObject.setProperty ("remotePlayoutBoundaryMicros",
                                 static_cast<juce::int64> (snapshot.playoutBoundaryRoomMicros));
        videoObject.setProperty ("remoteFrameCount",
                                 static_cast<juce::int64> (snapshot.frames.size()));
        videoObject.setProperty ("remoteFrameWidth", static_cast<int> (snapshot.width));
        videoObject.setProperty ("remoteFrameHeight", static_cast<int> (snapshot.height));
    }

    if (const auto snapshot = realtimeVideoPresenter.getLatestSnapshot(); snapshot != nullptr)
    {
        videoObject.setProperty ("realtimePresentationAvailable", true);
        videoObject.setProperty ("realtimePresentationGeneration",
                                 static_cast<juce::int64> (snapshot->generation));
        videoObject.setProperty ("realtimePeerId",
                                 juce::String::fromUTF8 (snapshot->peerId.c_str()));
        videoObject.setProperty ("realtimeFrameWidth", static_cast<int> (snapshot->width));
        videoObject.setProperty ("realtimeFrameHeight", static_cast<int> (snapshot->height));
    }
    else
    {
        videoObject.setProperty ("realtimePresentationAvailable", false);
    }

    // Per-peer camera feeds for the channel strips. Interval entries carry
    // their frame count so the page can request the newest decoded frame;
    // realtime entries refresh on every published generation.
    juce::Array<juce::var> remoteVideos;
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        for (const auto& entry : intervalVideoPresenters)
        {
            if (entry.second == nullptr)
                continue;
            const auto snapshot = entry.second->getLatestSnapshot();
            if (snapshot == nullptr || snapshot->frames.empty())
                continue;
            auto item = makeObject();
            auto& object = objectFor (item);
            object.setProperty ("peerId", juce::String::fromUTF8 (snapshot->peerId.c_str()));
            object.setProperty ("kind", "interval");
            object.setProperty ("generation", static_cast<juce::int64> (snapshot->sequence));
            object.setProperty ("frameCount", static_cast<juce::int64> (snapshot->frames.size()));
            object.setProperty ("width", static_cast<int> (snapshot->width));
            object.setProperty ("height", static_cast<int> (snapshot->height));
            remoteVideos.add (item);
        }
    }
    for (const auto& snapshot : realtimeVideoPresenter.getLatestSnapshots())
    {
        if (snapshot == nullptr)
            continue;
        auto item = makeObject();
        auto& object = objectFor (item);
        object.setProperty ("peerId", juce::String::fromUTF8 (snapshot->peerId.c_str()));
        object.setProperty ("kind", "realtime");
        object.setProperty ("generation", static_cast<juce::int64> (snapshot->generation));
        object.setProperty ("width", static_cast<int> (snapshot->width));
        object.setProperty ("height", static_cast<int> (snapshot->height));
        remoteVideos.add (item);
    }
    videoObject.setProperty ("remoteVideos", juce::var { remoteVideos });
#else
    videoObject.setProperty ("available", false);
    videoObject.setProperty ("encoderKind", "none");
    videoObject.setProperty ("gpuPreviewAvailable", false);
    videoObject.setProperty ("gpuPreviewActive", false);
    videoObject.setProperty ("gpuPreviewFrameRate", 0);
    videoObject.setProperty ("gpuPreviewDetail",
                             "This build has no native Direct3D camera preview.");
    videoObject.setProperty ("detail", "This build has no native video capture bridge.");
#endif
    rootObject.setProperty ("video", videoState);

    auto chatState = makeObject();
    objectFor (chatState).setProperty ("lastPreview", lastChatPreview);
    objectFor (chatState).setProperty ("transported", false);
    rootObject.setProperty ("chat", chatState);

    juce::Array<juce::var> commands;
    for (const auto* command : { "room.join", "room.leave", "room.scheduleTempo", "room.peerMix", "hardware.refresh", "device.list", "device.select", "device.controlPanel", "mix.set", "metronome.set", "chat.send", "preview.overlayBounds",
#if NINJAM_HAS_AOO
                                  "sonobus.public",
#endif
#if NINJAM_HAS_OPUS_CODEC
                                  "video.start", "video.stop", "video.devices", "video.capabilities",
#endif
                                })
        commands.add (command);
    rootObject.setProperty ("commands", juce::var { commands });

    return root;
}

juce::var CompanionEngine::handleRoomJoin (const juce::var& payload)
{
#if NINJAM_HAS_AOO
    // Sonobus rooms bypass the signalling/WebRTC transport entirely: the
    // AOO client owns its own server connection and peer UDP streams.
    if (stringProperty (payload, "mode").trim().toLowerCase() == "sonobus")
        return handleSonobusJoin (payload);

    // Joining a JamJar room supersedes any active Sonobus session.
    leaveSonobusRoom();
#endif

#if NINJAM_HAS_NINJAM_PROTOCOL
    // NINJAM rooms are likewise an independent TCP transport with its own
    // interval clock — no signalling server, no WebRTC.
    if (stringProperty (payload, "mode").trim().toLowerCase() == "ninjam")
        return handleNinjamJoin (payload);

#if NINJAM_HAS_JAMULUS
    if (stringProperty (payload, "mode").trim().toLowerCase() == "jamulus")
        return handleJamulusJoin (payload);

    leaveJamulusRoom();
#endif

    leaveNinjamRoom();
#endif

    auto requestedRoom = stringProperty (payload, "roomId");
    if (requestedRoom.isEmpty())
        requestedRoom = stringProperty (payload, "room");

    requestedRoom = requestedRoom.trim();

    if (! isValidRoomId (requestedRoom))
        return makeResponse (false, "Room IDs must be 3-64 characters, start with a letter or number, and use only letters, numbers, underscores, or hyphens.");

    auto requestedModeText = stringProperty (payload, "mode").trim().toLowerCase();
    auto requestedRoomMode = requestedModeText.isEmpty() || requestedModeText == "interval"
        ? network::NativeSignalingTransport::RoomMode::interval
        : requestedModeText == "realtime"
            ? network::NativeSignalingTransport::RoomMode::realtime
            : static_cast<network::NativeSignalingTransport::RoomMode> (255);
    if (requestedRoomMode != network::NativeSignalingTransport::RoomMode::interval
        && requestedRoomMode != network::NativeSignalingTransport::RoomMode::realtime)
    {
        return makeResponse (false, "Room mode must be either interval or realtime.");
    }

    auto requestedKind = stringProperty (payload, "kind").trim().toLowerCase();
    if (requestedKind.isEmpty())
        requestedKind = "jam";
    if (requestedKind != "jam" && requestedKind != "hangout")
        return makeResponse (false, "Room kind must be either jam or hangout.");
    // The signalling service always pairs hangout rooms with realtime mode;
    // a stray interval request would only produce a room-mode mismatch.
    if (requestedKind == "hangout")
        requestedRoomMode = network::NativeSignalingTransport::RoomMode::realtime;

    auto requestedSignalingUrl = stringProperty (payload, "signalingUrl").trim();
    if (requestedSignalingUrl.isEmpty())
        requestedSignalingUrl = signalingUrl;

    if (requestedSignalingUrl.length() > 2048
        || (! requestedSignalingUrl.startsWithIgnoreCase ("ws://")
            && ! requestedSignalingUrl.startsWithIgnoreCase ("wss://")))
    {
        return makeResponse (false, "The signalling URL must be a bounded ws:// or wss:// address.");
    }

    auto requestedDisplayName = stringProperty (payload, "displayName").trim();
    if (requestedDisplayName.isEmpty())
        requestedDisplayName = "JamJar musician";

    if (requestedDisplayName.length() > 48)
        return makeResponse (false, "Display names are limited to 48 characters.");

    auto requestedPeerId = stringProperty (payload, "peerId").trim();
    if (requestedPeerId.isEmpty())
        requestedPeerId = makePeerId();

    if (! isNetworkIdentifier (requestedPeerId))
        return makeResponse (false, "Peer IDs must be 3-64 signalling identifiers.");

    // An initial timing proposal matters only if this creates the room. The
    // server ignores it when joining an existing room and responds with that
    // room's authoritative BPM/BPI/epoch instead. Six seconds clears every
    // deployed server's minimum lead (older servers require five); a room at
    // the default 120/16 sends no proposal and takes the server's own,
    // shorter default start lead.
    const auto startEpochMs = wallClockNowMilliseconds() + 6'000;
    RoomIntervalClock proposedClock;
    proposedClock.roomEpochMicros = startEpochMs * 1'000;
    proposedClock.bpm = roomClock.isValid() ? roomClock.bpm : 120.0;
    proposedClock.beatsPerInterval = roomClock.isValid() ? roomClock.beatsPerInterval : 16;
    proposedClock.revision = 1;

    network::NativeSignalingTransport::Config config;
    config.signalingUrl = requestedSignalingUrl.toStdString();
    config.roomId = requestedRoom.toStdString();
    config.peerId = requestedPeerId.toStdString();
    config.displayName = requestedDisplayName.toStdString();
    config.country = stringProperty (payload, "country").trim().toUpperCase().toStdString();
    config.instrument = stringProperty (payload, "instrument").trim().toStdString();
    if (const auto* joinObject = payload.getDynamicObject())
    {
        const auto listed = joinObject->getProperty ("listed");
        if (listed.isBool() || listed.isInt() || listed.isInt64() || listed.isDouble())
            config.roomListed = static_cast<bool> (listed);
    }
    config.roomMode = requestedRoomMode;
    config.roomKind = requestedKind.toStdString();
    const auto usesServerDefaultTiming = proposedClock.bpm == 120.0
                                      && proposedClock.beatsPerInterval == 16;
    if (requestedRoomMode == network::NativeSignalingTransport::RoomMode::interval
        && ! usesServerDefaultTiming)
    {
        config.initialTiming = network::NativeSignalingTransport::InitialTiming {
            proposedClock.bpm,
            proposedClock.beatsPerInterval,
            startEpochMs,
        };
    }

    // Relay credentials are accepted only as explicit join configuration.
    // They are passed directly to the native WebRTC layer and deliberately
    // never echoed into getState(), diagnostics, or the embedded WebView.
    const auto iceServersValue = payload.getDynamicObject() != nullptr
                               ? payload.getDynamicObject()->getProperty ("iceServers")
                               : juce::var {};
    if (! iceServersValue.isVoid() && ! iceServersValue.isUndefined())
    {
        const auto* iceServers = iceServersValue.getArray();
        if (iceServers == nullptr || iceServers->size() > 16)
            return makeResponse (false, "iceServers must be an array containing at most 16 STUN/TURN entries.");

        for (const auto& serverValue : *iceServers)
        {
            const auto* server = serverValue.getDynamicObject();
            if (server == nullptr)
                return makeResponse (false, "Each iceServers entry must be an object.");

            const auto url = server->getProperty ("url").toString().trim();
            const auto username = server->getProperty ("username").toString();
            const auto credential = server->getProperty ("credential").toString();
            const auto supportedScheme = url.startsWithIgnoreCase ("stun:")
                                      || url.startsWithIgnoreCase ("turn:")
                                      || url.startsWithIgnoreCase ("turns:");
            if (! supportedScheme || url.length() > 1024
                || username.length() > 1024 || credential.length() > 1024)
            {
                return makeResponse (false,
                                     "Each ICE URL must be a bounded stun:, turn:, or turns: address.");
            }

            config.iceServers.push_back ({ url.toStdString(),
                                            username.toStdString(),
                                            credential.toStdString() });
        }
    }

    config.relayOnly = juce::SystemStats::getEnvironmentVariable ("JAMJAR_RELAY_ONLY", {}) == "1";

    // A new connection has no authoritative clock until its validated welcome
    // snapshot arrives. Arm the click now, but keep it silent until that
    // snapshot makes the BPM/BPI epoch authoritative. This starts the
    // metronome on the first shared beat rather than making a newly created
    // room wait for an extra manual toggle.
    hasAuthoritativeRoomClock = false;
    metronomeEnabled = requestedRoomMode == network::NativeSignalingTransport::RoomMode::interval;
    syncMetronomeClock();

#if NINJAM_HAS_OPUS_CODEC
    // A joining operation starts a new room-clock generation. Stop the old
    // codec worker before replacing its clock or transport underneath it.
    // Preserve an explicit offline camera preflight request: the worker is
    // rebuilt only after the authoritative room clock arrives, where the
    // camera bridge is reopened against that shared epoch.
    const auto resumeCameraAfterJoin = cameraCaptureEnabled;
    const auto preservedCameraSettings = cameraCaptureSettings;
    stopMediaWorker();
    cameraCaptureEnabled = resumeCameraAfterJoin;
    cameraCaptureSettings = preservedCameraSettings;
#endif

    roomId = requestedRoom;
    peerId = requestedPeerId;
    displayName = requestedDisplayName;
    signalingUrl = requestedSignalingUrl;
    roomMode = requestedRoomMode;
    roomKind = requestedKind;
    roomHangout = juce::var {};
    hostPeerId.clear();
    roomPeers.clear();
#if NINJAM_HAS_OPUS_CODEC
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        remotePeerIntervalMeters.clear();
    }
#endif
    roomClock = proposedClock;
    pendingTimingChange.reset();
    hasServerClockOffset.store (false, std::memory_order_release);
    serverClockOffsetMicros.store (0, std::memory_order_release);
    lastNetworkError.clear();
    lastNetworkDetail = juce::CharPointer_UTF8 ("Opening native signalling connection…");

    std::string reason;
    if (! transport.connect (std::move (config), &reason))
    {
        roomJoinRequested = false;
        lastNetworkError = juce::String::fromUTF8 (reason.c_str());
        lastNetworkDetail = "Native signalling connection could not be opened.";
        return makeResponse (false, lastNetworkError);
    }

    roomJoinRequested = true;

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty (
        "detail", requestedRoomMode == network::NativeSignalingTransport::RoomMode::interval
            ? "Opening the native signalling connection. The room clock will be replaced by the server-authoritative BPM/BPI epoch on welcome."
            : "Opening the native realtime room. Direct RTP media starts after native peer tracks open; this room has no BPM/BPI clock.");
    return makeResponse (true, {}, payloadState);
}

#if NINJAM_HAS_AOO
juce::var CompanionEngine::handleSonobusJoin (const juce::var& payload)
{
    // Sonobus is an independent transport: leave any JamJar room first so the
    // realtime audio endpoint and peer lists stay unambiguous.
    handleRoomLeave();
    leaveSonobusRoom();

    auto group = stringProperty (payload, "room");
    if (group.isEmpty())
        group = stringProperty (payload, "roomId");
    group = group.trim();
    if (group.isEmpty() || group.length() > 128)
        return makeResponse (false, "Sonobus group names must be 1-128 characters.");

    auto server = stringProperty (payload, "sonobusServer").trim();
    if (server.isEmpty())
        server = "aoo.sonobus.net";
    if (server.length() > 253
        || server.containsAnyOf (" \t\r\n/"))
    {
        return makeResponse (false, "The Sonobus server must be a plain host name or address.");
    }

    const auto portValue = numberProperty (payload, "sonobusPort", 10998.0);
    const auto port = static_cast<int> (portValue);
    if (! std::isfinite (portValue) || port < 1 || port > 65535)
        return makeResponse (false, "The Sonobus port must be between 1 and 65535.");

    auto username = stringProperty (payload, "displayName").trim();
    if (username.isEmpty())
        username = "JamJar";
    if (username.length() > 64)
        return makeResponse (false, "Sonobus user names are limited to 64 characters.");

    const auto password = stringProperty (payload, "sonobusPassword");

    bool publicRoom = false;
    if (const auto* object = payload.getDynamicObject())
    {
        const auto listed = object->getProperty ("sonobusPublic");
        if (listed.isBool() || listed.isInt() || listed.isInt64() || listed.isDouble())
            publicRoom = static_cast<bool> (listed);
    }

    const auto deviceStatus = audio.getStatus();
    SonobusClient::JoinSettings joinSettings;
    joinSettings.serverHost = server;
    joinSettings.serverPort = port;
    joinSettings.username = username;
    joinSettings.group = group;
    joinSettings.password = password;
    joinSettings.publicRoom = publicRoom;
    joinSettings.sampleRate = deviceStatus.sampleRate > 0
                              ? static_cast<int> (deviceStatus.sampleRate) : 48000;
    joinSettings.blockSize = deviceStatus.blockSize > 0
                             ? deviceStatus.blockSize : 512;
    joinSettings.channels = 2;

    if (sonobusClient == nullptr)
        sonobusClient = std::make_unique<SonobusClient>();
    {
        std::lock_guard<std::mutex> lock (sonobusChatMutex);
        sonobusChatLog.clear();
    }
    // Client threads call this; the log has its own lock.
    sonobusClient->onChat = [this] (const SonobusClient::ChatMessage& message) {
        appendSonobusChat (message);
    };
    sonobusClient->onConnectionLost = [this]
    {
        // Runs on the client's net thread — hop to the message thread before
        // touching engine state. A dead session must not leave the room
        // flagged as joining/connected.
        juce::MessageManager::callAsync ([this]
        {
            roomJoinRequested = false;
            if (sonobusClient != nullptr)
                lastNetworkDetail = sonobusClient->getStatusDetail();
        });
    };

    // The client object stays alive for the engine's lifetime; leaveRoom()
    // only drops the connection, so the endpoint pointer registered with
    // AudioEngine can never dangle while a callback is in flight.
    sonobusClient->joinRoom (std::move (joinSettings));
    audio.setRealtimeAudioEndpoint (sonobusClient.get());

    sonobusGroup = group;
    sonobusServer = server + ":" + juce::String (port);
    sonobusUsername = username;
    roomId = group;
    roomJoinRequested = true;
    roomPeers.clear();
    hostPeerId.clear();
    lastNetworkError.clear();
    lastNetworkDetail = "Joining Sonobus group '" + group + "' via "
                        + sonobusServer + ".";

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty (
        "detail", "Joining the Sonobus group. Remote peers appear once the "
                  "aoonet handshake completes; audio flows peer-to-peer over UDP.");
    return makeResponse (true, {}, payloadState);
}

juce::var CompanionEngine::handleSonobusPublic (const juce::var& payload)
{
#if NINJAM_HAS_AOO
    // While in a group the client already watches the public group list, so
    // a refresh has nothing to do — and leaving would drop the session.
    if (sonobusClient != nullptr && sonobusClient->isActive() && ! sonobusClient->isBrowsing())
    {
        auto payloadState = makeObject();
        objectFor (payloadState).setProperty ("accepted", true);
        objectFor (payloadState).setProperty ("browsing", false);
        objectFor (payloadState).setProperty ("detail", "The group list updates live while you are in a group.");
        return makeResponse (true, {}, payloadState);
    }

    // Browsing replaces a browse-only Sonobus connection but leaves JamJar
    // rooms untouched — the picked group only joins once the user selects it.
    leaveSonobusRoom();

    auto server = stringProperty (payload, "sonobusServer").trim();
    if (server.isEmpty())
        server = "aoo.sonobus.net";
    if (server.length() > 253
        || server.containsAnyOf (" \t\r\n/"))
    {
        return makeResponse (false, "The Sonobus server must be a plain host name or address.");
    }

    const auto portValue = numberProperty (payload, "sonobusPort", 10998.0);
    const auto port = static_cast<int> (portValue);
    if (! std::isfinite (portValue) || port < 1 || port > 65535)
        return makeResponse (false, "The Sonobus port must be between 1 and 65535.");

    auto username = stringProperty (payload, "displayName").trim();
    if (username.isEmpty())
        username = "JamJar";
    if (username.length() > 64)
        return makeResponse (false, "Sonobus user names are limited to 64 characters.");

    const auto deviceStatus = audio.getStatus();
    SonobusClient::JoinSettings browseSettings;
    browseSettings.serverHost = server;
    browseSettings.serverPort = port;
    browseSettings.username = username;
    browseSettings.sampleRate = deviceStatus.sampleRate > 0
                              ? static_cast<int> (deviceStatus.sampleRate) : 48000;
    browseSettings.blockSize = deviceStatus.blockSize > 0
                             ? deviceStatus.blockSize : 512;
    browseSettings.channels = 2;

    if (sonobusClient == nullptr)
        sonobusClient = std::make_unique<SonobusClient>();
    sonobusClient->onConnectionLost = [this]
    {
        juce::MessageManager::callAsync ([this]
        {
            roomJoinRequested = false;
            if (sonobusClient != nullptr)
                lastNetworkDetail = sonobusClient->getStatusDetail();
        });
    };

    sonobusClient->browsePublicGroups (std::move (browseSettings));

    sonobusServer = server + ":" + juce::String (port);
    sonobusUsername = username;
    lastNetworkError.clear();
    lastNetworkDetail = "Browsing public Sonobus groups via " + sonobusServer + ".";

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty ("browsing", true);
    objectFor (payloadState).setProperty (
        "detail", "Connected to the Sonobus server and watching its public "
                  "group directory. Pick a group to join it.");
    return makeResponse (true, {}, payloadState);
#else
    return makeResponse (false, "Sonobus support is not available in this build.");
#endif
}

void CompanionEngine::appendSonobusChat (const SonobusClient::ChatMessage& message)
{
    std::lock_guard<std::mutex> lock (sonobusChatMutex);
    sonobusChatLog.push_back (message);
    while (sonobusChatLog.size() > 200)
        sonobusChatLog.pop_front();
}

void CompanionEngine::leaveSonobusRoom()
{
    if (sonobusClient == nullptr)
        return;

    audio.setRealtimeAudioEndpoint (nullptr);
    sonobusClient->leaveRoom();
    sonobusGroup.clear();
    sonobusServer.clear();
    sonobusUsername.clear();
}
#endif

#if NINJAM_HAS_NINJAM_PROTOCOL
juce::var CompanionEngine::handleNinjamJoin (const juce::var& payload)
{
    // NINJAM is an independent transport: leave any JamJar room and any
    // Sonobus session first so the realtime audio endpoint stays unambiguous.
    handleRoomLeave();
#if NINJAM_HAS_AOO
    leaveSonobusRoom();
#endif
    leaveNinjamRoom();

    // The "room" is the server itself; accept "host" or "host:port".
    auto server = stringProperty (payload, "ninjamServer").trim();
    if (server.isEmpty())
        server = stringProperty (payload, "room").trim();
    if (server.isEmpty())
        server = stringProperty (payload, "roomId").trim();

    int port = 2049;
    const auto colon = server.lastIndexOfChar (':');
    if (colon > 0 && ! server.containsChar ('/'))
    {
        const auto tail = server.substring (colon + 1);
        if (tail.containsOnly ("0123456789") && tail.isNotEmpty())
        {
            port = tail.getIntValue();
            server = server.substring (0, colon);
        }
    }

    if (server.isEmpty() || server.length() > 253
        || server.containsAnyOf (" \t\r\n/"))
    {
        return makeResponse (false, "The NINJAM server must be a plain host name or address, optionally with :port.");
    }
    if (port < 1 || port > 65535)
        return makeResponse (false, "The NINJAM port must be between 1 and 65535.");

    const auto portValue = numberProperty (payload, "ninjamPort", static_cast<double> (port));
    if (std::isfinite (portValue) && portValue >= 1 && portValue <= 65535
        && portValue != static_cast<double> (port))
        port = static_cast<int> (portValue);

    // NINJAM user names are server credentials: public servers like ninbot
    // only accept "anonymous:" logins or registered accounts. Without an
    // account, log in the way the standard client does, "anonymous:<name>",
    // so others see the profile name (the server shows it as name@ip).
    auto username = stringProperty (payload, "ninjamUsername").trim();
    if (username.length() > 64)
        return makeResponse (false, "NINJAM user names are limited to 64 characters.");
    juce::String chatName = username;
    if (username.isEmpty())
    {
        // Keep to characters NINJAM servers accept in a user name.
        juce::String safe;
        for (auto c : stringProperty (payload, "displayName").trim())
            if (juce::CharacterFunctions::isLetterOrDigit (c) || c == '_' || c == '-')
                safe += juce::String::charToString (c);
        safe = safe.substring (0, 32);
        if (safe.isNotEmpty() && safe != "JamJarmusician")
        {
            username = "anonymous:" + safe;
            chatName = safe;
        }
    }

    const auto password = stringProperty (payload, "ninjamPassword");
    auto channelName = stringProperty (payload, "ninjamChannel").trim();
    if (channelName.isEmpty())
        channelName = "JamJar";
    if (channelName.length() > 64)
        channelName = channelName.substring (0, 64);

    const auto deviceStatus = audio.getStatus();
    NinjamClient::JoinSettings joinSettings;
    joinSettings.serverHost = server;
    joinSettings.serverPort = port;
    joinSettings.username = username;
    joinSettings.password = password;
    joinSettings.channelName = channelName;
    joinSettings.sampleRate = deviceStatus.sampleRate > 0
                              ? static_cast<int> (deviceStatus.sampleRate) : 48000;
    joinSettings.channels = 2;

    if (ninjamClient == nullptr)
        ninjamClient = std::make_unique<NinjamClient>();

    ninjamClient->onChat = [this] (const NinjamClient::ChatMessage& message) {
        appendNinjamChat (message);
    };
    ninjamClient->onTempoChanged = [this] (int bpm, int bpi) {
        // Tempo is server-authoritative in NINJAM; the interval deck reads
        // it through getState(). Nothing else to do here.
        (void) bpm; (void) bpi;
    };
    ninjamClient->onConnectionStateChanged = [this]
    {
        juce::MessageManager::callAsync ([this]
        {
            roomJoinRequested = false;
            if (ninjamClient != nullptr)
                lastNetworkDetail = ninjamClient->getStatusDetail();
        });
    };

    ninjamClient->joinRoom (std::move (joinSettings));
    audio.setRealtimeAudioEndpoint (ninjamClient.get());

    ninjamServer = server + ":" + juce::String (port);
    ninjamUsername = chatName.isEmpty()
        ? juce::String ("anonymous")
        : chatName;
    roomId = server;
    roomJoinRequested = true;
    roomPeers.clear();
    ninjamPeerIds.clear();
    ninjamPeerIdCounter = 0;
    hostPeerId.clear();
    {
        std::lock_guard<std::mutex> lock (ninjamChatMutex);
        ninjamChatLog.clear();
    }
    lastNetworkError.clear();
    lastNetworkDetail = "Connecting to NINJAM server " + ninjamServer + ".";

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty (
        "detail", "Connecting to the NINJAM server. The session clock comes "
                  "from the server's BPM/BPI; remote interval audio follows "
                  "with roughly one interval of playout delay.");
    return makeResponse (true, {}, payloadState);
}

void CompanionEngine::leaveNinjamRoom()
{
    if (ninjamClient == nullptr)
        return;

    audio.setRealtimeAudioEndpoint (nullptr);
    ninjamClient->leaveRoom();
    ninjamClient->setUserMix ({}, {});
    ninjamPeerIds.clear();
    ninjamPeerIdCounter = 0;
    ninjamServer.clear();
    ninjamUsername.clear();
}

void CompanionEngine::appendNinjamChat (const NinjamClient::ChatMessage& message)
{
    std::lock_guard<std::mutex> lock (ninjamChatMutex);
    ninjamChatLog.push_back (message);
    while (ninjamChatLog.size() > 200)
        ninjamChatLog.pop_front();
}
#endif

#if NINJAM_HAS_JAMULUS
juce::var CompanionEngine::handleJamulusJoin (const juce::var& payload)
{
    // Jamulus is an independent UDP transport: leave any JamJar room and any
    // other external session first so the realtime audio endpoint stays
    // unambiguous.
    handleRoomLeave();
#if NINJAM_HAS_AOO
    leaveSonobusRoom();
#endif
#if NINJAM_HAS_NINJAM_PROTOCOL
    leaveNinjamRoom();
#endif
    leaveJamulusRoom();

    // The "room" is the server itself; accept "host" or "host:port".
    auto server = stringProperty (payload, "jamulusServer").trim();
    if (server.isEmpty())
        server = stringProperty (payload, "room").trim();
    if (server.isEmpty())
        server = stringProperty (payload, "roomId").trim();

    int port = 22124;
    const auto colon = server.lastIndexOfChar (':');
    if (colon > 0 && ! server.containsChar ('/'))
    {
        const auto tail = server.substring (colon + 1);
        if (tail.containsOnly ("0123456789") && tail.isNotEmpty())
        {
            port = tail.getIntValue();
            server = server.substring (0, colon);
        }
    }

    if (server.isEmpty() || server.length() > 253
        || server.containsAnyOf (" \t\r\n/"))
    {
        return makeResponse (false, "The Jamulus server must be a plain host name or address, optionally with :port.");
    }
    if (port < 1 || port > 65535)
        return makeResponse (false, "The Jamulus port must be between 1 and 65535.");

    const auto portValue = numberProperty (payload, "jamulusPort", static_cast<double> (port));
    if (std::isfinite (portValue) && portValue >= 1 && portValue <= 65535
        && portValue != static_cast<double> (port))
        port = static_cast<int> (portValue);

    // The Jamulus "user name" is the channel name other clients see; it is
    // not a credential. Default to the JamJar display name.
    auto userName = stringProperty (payload, "jamulusUsername").trim();
    if (userName.isEmpty())
        userName = stringProperty (payload, "displayName").trim();
    if (userName.isEmpty())
        userName = "JamJar";
    if (userName.length() > 64)
        return makeResponse (false, "Jamulus channel names are limited to 64 characters.");

    const auto city = stringProperty (payload, "jamulusCity").trim();
    const auto instrumentValue = numberProperty (payload, "jamulusInstrument", -1.0);
    const auto skillValue = numberProperty (payload, "jamulusSkill", 0.0);
    const auto countryValue = numberProperty (payload, "jamulusCountry", 0.0);
    const auto qualityValue = numberProperty (payload, "jamulusQuality", 1.0);
    const auto quality = static_cast<int> (qualityValue);
    if (std::isfinite (qualityValue) && (quality < 0 || quality > 2))
        return makeResponse (false, "Jamulus audio quality must be 0 (low), 1 (normal) or 2 (high).");

    const auto deviceStatus = audio.getStatus();
    JamulusClient::JoinSettings joinSettings;
    joinSettings.serverHost = server;
    joinSettings.serverPort = port;
    joinSettings.userName = userName;
    joinSettings.city = city;
    joinSettings.instrument = std::isfinite (instrumentValue)
                              ? juce::jlimit (0, 64, static_cast<int> (instrumentValue)) : 0;
    joinSettings.skillLevel = std::isfinite (skillValue)
                              ? juce::jlimit (0, 3, static_cast<int> (skillValue)) : 0;
    joinSettings.country = std::isfinite (countryValue)
                           ? juce::jlimit (0, 65535, static_cast<int> (countryValue)) : 0;
    joinSettings.quality = quality;
    joinSettings.sampleRate = deviceStatus.sampleRate > 0
                              ? static_cast<int> (deviceStatus.sampleRate) : 48000;
    joinSettings.blockSize = deviceStatus.blockSize > 0
                             ? deviceStatus.blockSize : 512;
    joinSettings.channels = 2;

    if (jamulusClient == nullptr)
        jamulusClient = std::make_unique<JamulusClient>();

    jamulusClient->onChat = [this] (const JamulusClient::ChatMessage& message) {
        // Callbacks arrive on the client's net thread — marshal before
        // touching engine state.
        juce::MessageManager::callAsync ([this, message] { appendJamulusChat (message); });
    };
    jamulusClient->onConnectionLost = [this]
    {
        // The client only signals from its net thread; joining its threads
        // and closing the socket happens here, on the message thread. Skip
        // it if a newer session became active before this ran.
        juce::MessageManager::callAsync ([this]
        {
            if (jamulusClient == nullptr || jamulusClient->isActive())
                return;
            roomJoinRequested = false;
            lastNetworkDetail = jamulusClient->getStatusDetail();
            leaveJamulusRoom();
        });
    };

    // The client object stays alive for the engine's lifetime; leaveRoom()
    // only drops the connection, so the endpoint pointer registered with
    // AudioEngine can never dangle while a callback is in flight.
    jamulusClient->joinRoom (std::move (joinSettings));
    audio.setRealtimeAudioEndpoint (jamulusClient.get());

    jamulusServer = server + ":" + juce::String (port);
    jamulusUsername = userName;
    roomId = server;
    roomJoinRequested = true;
    roomPeers.clear();
    hostPeerId.clear();
    {
        std::lock_guard<std::mutex> lock (jamulusChatMutex);
        jamulusChatLog.clear();
    }
    lastNetworkError.clear();
    lastNetworkDetail = "Connecting to Jamulus server " + jamulusServer + ".";

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty (
        "detail", "Connecting to the Jamulus server. Remote channels and chat "
                  "appear once the UDP handshake completes; there is no "
                  "BPM/BPI clock in Jamulus rooms.");
    return makeResponse (true, {}, payloadState);
}

juce::var CompanionEngine::handleJamulusDirectory (const juce::var& payload)
{
    // Browsing the directory is connectionless and runs beside any live
    // Jamulus session (the list refreshes itself while you are in a server).

    auto directory = stringProperty (payload, "jamulusDirectory").trim();
    if (directory.isEmpty())
        directory = stringProperty (payload, "directory").trim();
    if (directory.isEmpty())
        directory = "anygenre1.jamulus.app";
    if (directory.length() > 253 || directory.containsAnyOf (" \t\r\n/"))
        return makeResponse (false, "The Jamulus directory must be a plain host name or address.");

    int port = 22124;
    const auto colon = directory.lastIndexOfChar (':');
    if (colon > 0 && ! directory.containsChar ('/'))
    {
        const auto tail = directory.substring (colon + 1);
        if (tail.containsOnly ("0123456789") && tail.isNotEmpty())
        {
            port = tail.getIntValue();
            directory = directory.substring (0, colon);
        }
    }
    if (port < 1 || port > 65535)
        return makeResponse (false, "The Jamulus directory port must be between 1 and 65535.");

    const auto portValue = numberProperty (payload, "jamulusDirectoryPort",
                                           static_cast<double> (port));
    if (std::isfinite (portValue) && portValue >= 1 && portValue <= 65535
        && portValue != static_cast<double> (port))
        port = static_cast<int> (portValue);

    auto username = stringProperty (payload, "displayName").trim();
    if (username.isEmpty())
        username = "JamJar";
    if (username.length() > 64)
        return makeResponse (false, "Jamulus channel names are limited to 64 characters.");

    if (jamulusClient == nullptr)
        jamulusClient = std::make_unique<JamulusClient>();

    JamulusClient::DirectorySettings directorySettings;
    directorySettings.host = directory;
    directorySettings.port = port;
    jamulusClient->browseDirectory (directorySettings);

    jamulusDirectory = directory + ":" + juce::String (port);
    if (! jamulusClient->isActive())
    {
        jamulusUsername = username;
        lastNetworkError.clear();
        lastNetworkDetail = "Fetching the Jamulus server directory from " + jamulusDirectory + ".";
    }

    auto payloadState = makeObject();
    objectFor (payloadState).setProperty ("accepted", true);
    objectFor (payloadState).setProperty ("networkStarted", true);
    objectFor (payloadState).setProperty ("browsing", true);
    objectFor (payloadState).setProperty (
        "detail", "Fetching the public Jamulus server list. Pick a server to join it.");
    return makeResponse (true, {}, payloadState);
}

void CompanionEngine::leaveJamulusRoom()
{
    if (jamulusClient == nullptr)
        return;

    audio.setRealtimeAudioEndpoint (nullptr);
    jamulusClient->leaveRoom();
    jamulusClient->setPeerMix ({}, {});
    jamulusServer.clear();
    jamulusUsername.clear();
    jamulusDirectory.clear();
}

void CompanionEngine::appendJamulusChat (const JamulusClient::ChatMessage& message)
{
    std::lock_guard<std::mutex> lock (jamulusChatMutex);
    jamulusChatLog.push_back (message);
    while (jamulusChatLog.size() > 200)
        jamulusChatLog.pop_front();
}
#endif

juce::var CompanionEngine::handleRoomLeave()
{
#if NINJAM_HAS_AOO
    leaveSonobusRoom();
#endif
#if NINJAM_HAS_NINJAM_PROTOCOL
    leaveNinjamRoom();
#endif
#if NINJAM_HAS_JAMULUS
    leaveJamulusRoom();
#endif
#if NINJAM_HAS_OPUS_CODEC
    stopMediaWorker();
#endif
    transport.disconnect();
    roomId.clear();
    roomKind = "jam";
    roomHangout = juce::var {};
    hostPeerId.clear();
    roomPeers.clear();
#if NINJAM_HAS_OPUS_CODEC
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        remotePeerIntervalMeters.clear();
    }
#endif
    pendingTimingChange.reset();
    roomJoinRequested = false;
    hasAuthoritativeRoomClock = false;
    metronomeEnabled = false;
    syncMetronomeClock();
    lastNetworkDetail = "Left the room and closed native peer connections.";
    return makeResponse (true);
}

juce::var CompanionEngine::handleRoomScheduleTempo (const juce::var& payload)
{
    if (roomMode == network::NativeSignalingTransport::RoomMode::realtime)
        return makeResponse (false, "Realtime rooms have no BPM/BPI interval clock.");

    const auto bpm = numberProperty (payload, "bpm", 0.0);
    const auto rawBpi = numberProperty (payload, "bpi", 0.0);

    if (! std::isfinite (bpm) || bpm < 20.0 || bpm > 400.0)
        return makeResponse (false, "BPM must be between 20 and 400.");

    if (! std::isfinite (rawBpi) || rawBpi < 1.0 || rawBpi > 256.0
        || std::round (rawBpi) != rawBpi)
        return makeResponse (false, "BPI must be a whole number between 1 and 256.");

    const auto bpi = static_cast<std::uint32_t> (std::llround (rawBpi));
    if ((static_cast<double> (bpi) * 60.0) / bpm > kMaximumNativeIntervalSeconds)
    {
        return makeResponse (false,
                             "This native media build supports BPM/BPI intervals up to 12 seconds.");
    }

    const auto transportStatus = transport.getStatus();
    if (transportStatus.joined)
    {
        // The signalling server approves the BPM/BPI revision. Interval
        // numbers are per client now, so a UI's local "apply at interval"
        // means nothing to the server: every client switches at its own next
        // boundary once the revision arrives.
        const std::optional<std::uint64_t> requestedBoundary;

        std::string reason;
        if (! transport.scheduleTiming (bpm, bpi, requestedBoundary, &reason))
        {
            lastNetworkError = juce::String::fromUTF8 (reason.c_str());
            return makeResponse (false, lastNetworkError);
        }

        lastNetworkError.clear();
        lastNetworkDetail = "Submitted BPM/BPI revision for room-host approval.";
        auto submitted = makeObject();
        auto& submittedObject = objectFor (submitted);
        submittedObject.setProperty ("bpm", bpm);
        submittedObject.setProperty ("bpi", static_cast<int> (bpi));
        submittedObject.setProperty ("serverAuthoritative", true);
        return makeResponse (true, {}, submitted);
    }

    // Offline preview mode still follows the same future-boundary rule. Once
    // joined, this branch is never used: the server owns the BPM/BPI revision.
    const auto effectiveFrom = currentIntervalId() + 1;
    auto nextClock = roomClock;
    nextClock.firstIntervalId = effectiveFrom;
    nextClock.roomEpochMicros = roomClock.intervalStartMicros (effectiveFrom);
    nextClock.bpm = bpm;
    nextClock.beatsPerInterval = bpi;
    nextClock.revision = roomClock.revision + 1;

    pendingTimingChange = ScheduledRoomTimingChange { nextClock, effectiveFrom };

    auto accepted = makeObject();
    auto& acceptedObject = objectFor (accepted);
    acceptedObject.setProperty ("bpm", bpm);
    acceptedObject.setProperty ("bpi", static_cast<int> (nextClock.beatsPerInterval));
    acceptedObject.setProperty ("applyAtInterval", static_cast<juce::int64> (effectiveFrom));
    acceptedObject.setProperty ("timingRevision", static_cast<juce::int64> (nextClock.revision));
    return makeResponse (true, {}, accepted);
}

juce::var CompanionEngine::handleHangoutSettings (const juce::var& payload)
{
    if (roomKind != "hangout")
        return makeResponse (false, "Hangout settings only apply inside a hangout room.");

    const auto* object = payload.getDynamicObject();
    if (object == nullptr)
        return makeResponse (false, "Hangout settings must be an object.");

    // Whitelist the fields the signalling service understands; anything else
    // the page sends is dropped before it reaches the room broadcast.
    auto fields = makeObject();
    auto& fieldsObject = objectFor (fields);
    static const char* allowedKeys[] = {
        "streamMode", "streamUrl", "streamTitle", "streamGame",
        "streamActive", "gamePlayers", "streamChat", "streamBg",
        "tipJarEnabled", "tipJarUrl"
    };
    for (const auto* key : allowedKeys)
    {
        const auto value = object->getProperty (key);
        if (! value.isVoid() && ! value.isUndefined())
            fieldsObject.setProperty (key, value);
    }

    const auto json = juce::JSON::toString (fields).toStdString();
    std::string reason;
    if (! transport.sendHangoutSettings (json, &reason))
    {
        lastNetworkError = juce::String::fromUTF8 (reason.c_str());
        return makeResponse (false, lastNetworkError);
    }

    lastNetworkError.clear();
    lastNetworkDetail = "Hangout stream settings sent.";
    return makeResponse (true);
}

juce::var CompanionEngine::handlePlaybackUpdate (const juce::var& payload)
{
    if (roomKind != "hangout")
        return makeResponse (false, "Shared playback only applies inside a hangout room.");

    const auto* object = payload.getDynamicObject();
    if (object == nullptr)
        return makeResponse (false, "Playback update must be an object.");

    auto fields = makeObject();
    auto& fieldsObject = objectFor (fields);
    for (const auto* key : { "paused", "position", "videoId" })
    {
        const auto value = object->getProperty (key);
        if (! value.isVoid() && ! value.isUndefined())
            fieldsObject.setProperty (key, value);
    }

    const auto json = juce::JSON::toString (fields).toStdString();
    std::string reason;
    if (! transport.sendPlaybackUpdate (json, &reason))
    {
        lastNetworkError = juce::String::fromUTF8 (reason.c_str());
        return makeResponse (false, lastNetworkError);
    }

    lastNetworkError.clear();
    lastNetworkDetail = "Submitted shared playback update.";
    return makeResponse (true);
}

std::unordered_map<std::string, float> CompanionEngine::peerMixGains() const
{
    std::unordered_map<std::string, RemotePeerMix> snapshot;
    {
        const std::lock_guard lock { peerMixMutex };
        snapshot = peerMix;
    }

    auto soloActive = false;
    for (const auto& [id, mix] : snapshot)
        soloActive = soloActive || mix.solo;

    std::unordered_map<std::string, float> gains;
    gains.reserve (snapshot.size());
    for (const auto& [id, mix] : snapshot)
    {
        auto gain = juce::jlimit (0.0f, 2.0f, mix.gain);
        if (mix.muted || (soloActive && ! mix.solo))
            gain = 0.0f;
        gains.emplace (id, gain);
    }
    // While anything is soloed, every peer without an entry (never touched
    // in the mixer) must fall silent too. "*" can never be a real peer id:
    // isNetworkIdentifier only admits alphanumerics, '-' and '_'.
    if (soloActive)
        gains.emplace ("*", 0.0f);
    return gains;
}

std::unordered_map<std::string, float> CompanionEngine::peerMixPans() const
{
    const std::lock_guard lock { peerMixMutex };
    std::unordered_map<std::string, float> pans;
    pans.reserve (peerMix.size());
    for (const auto& [id, mix] : peerMix)
        if (mix.pan != 0.0f)
            pans.emplace (id, juce::jlimit (-1.0f, 1.0f, mix.pan));
    return pans;
}

#if NINJAM_HAS_OPUS_CODEC
float CompanionEngine::playbackLevelAt (const RemotePeerIntervalMeter& meter,
                                        const std::int64_t roomMicros) noexcept
{
    for (const auto& envelope : meter.envelopes)
    {
        const auto offset = roomMicros - envelope.boundaryRoomMicros;
        if (offset < 0 || offset >= envelope.durationMicros || envelope.peaks.empty())
            continue;

        // The UI polls at ~20 Hz; report the loudest of the last ~50 ms so
        // short transients between polls still register on the meter.
        const auto index = static_cast<std::size_t> (
            offset * static_cast<std::int64_t> (kIntervalAudioSampleRate)
            / 1'000'000 / static_cast<std::int64_t> (kPeerMeterWindowFrames));
        auto level = 0.0f;
        for (std::size_t back = 0; back < 5 && back <= index; ++back)
            if (index - back < envelope.peaks.size())
                level = juce::jmax (level, envelope.peaks[index - back]);
        return level;
    }
    return 0.0f;
}
#endif

juce::var CompanionEngine::handlePeerMix (const juce::var& payload)
{
    const auto* object = payload.getDynamicObject();
    if (object == nullptr)
        return makeResponse (false, "Peer mix must be an object.");

    const auto peer = stringProperty (payload, "peerId").trim();
    if (! isNetworkIdentifier (peer))
        return makeResponse (false, "Peer mix requires a valid peerId.");

    RemotePeerMix mix;
    {
        const std::lock_guard lock { peerMixMutex };
        const auto existing = peerMix.find (peer.toStdString());
        if (existing != peerMix.end())
            mix = existing->second;
    }

    if (object->hasProperty ("gain"))
    {
        const auto gain = finiteNumberProperty (*object, "gain");
        if (! gain.has_value() || *gain < 0.0 || *gain > 2.0)
            return makeResponse (false, "Peer gain must be a finite value between 0.0 and 2.0.");
        mix.gain = static_cast<float> (*gain);
    }
    if (object->hasProperty ("pan"))
    {
        const auto pan = finiteNumberProperty (*object, "pan");
        if (! pan.has_value() || *pan < -1.0 || *pan > 1.0)
            return makeResponse (false, "Peer pan must be a finite value between -1.0 (left) and 1.0 (right).");
        mix.pan = static_cast<float> (*pan);
    }
    if (object->hasProperty ("muted"))
    {
        const auto muted = object->getProperty ("muted");
        if (! (muted.isBool() || muted.isInt() || muted.isInt64() || muted.isDouble()))
            return makeResponse (false, "Peer muted must be a boolean.");
        mix.muted = static_cast<bool> (muted);
    }
    if (object->hasProperty ("solo"))
    {
        const auto solo = object->getProperty ("solo");
        if (! (solo.isBool() || solo.isInt() || solo.isInt64() || solo.isDouble()))
            return makeResponse (false, "Peer solo must be a boolean.");
        mix.solo = static_cast<bool> (solo);
    }

    {
        const std::lock_guard lock { peerMixMutex };
        peerMix[peer.toStdString()] = mix;
    }
    pushRemoteClientMix();
    return makeResponse (true);
}

void CompanionEngine::pushRemoteClientMix()
{
    const auto gains = peerMixGains();
    const auto pans = peerMixPans();
    const auto panFor = [&pans] (const std::string& id)
    {
        const auto it = pans.find (id);
        return it != pans.end() ? it->second : 0.0f;
    };

#if NINJAM_HAS_NINJAM_PROTOCOL
    if (ninjamClient != nullptr && ninjamClient->isActive())
    {
        std::unordered_map<std::string, float> userGains;
        std::unordered_map<std::string, float> userPans;
        for (const auto& [userName, id] : ninjamPeerIds)
        {
            const auto key = id.toStdString();
            userGains.emplace (userName, ninjam::peerMixGainFor (gains, key));
            userPans.emplace (userName, panFor (key));
        }
        ninjamClient->setUserMix (userGains, userPans);
    }
#endif
#if NINJAM_HAS_AOO
    if (sonobusClient != nullptr && sonobusClient->isActive())
    {
        std::unordered_map<int, float> peerGains;
        std::unordered_map<int, float> peerPans;
        for (const auto& info : sonobusClient->getPeers())
        {
            const auto key = ("sonobus-" + juce::String (info.id)).toStdString();
            peerGains[info.id] = ninjam::peerMixGainFor (gains, key);
            peerPans[info.id] = panFor (key);
        }
        sonobusClient->setPeerMix (peerGains, peerPans);
    }
#endif
#if NINJAM_HAS_JAMULUS
    if (jamulusClient != nullptr && jamulusClient->isActive())
    {
        std::unordered_map<int, float> peerGains;
        std::unordered_map<int, float> peerPans;
        for (const auto& info : jamulusClient->getPeers())
        {
            const auto key = ("jamulus-" + juce::String (info.channelId)).toStdString();
            peerGains[info.channelId] = ninjam::peerMixGainFor (gains, key);
            peerPans[info.channelId] = panFor (key);
        }
        jamulusClient->setPeerMix (peerGains, peerPans);
    }
#endif
}

juce::var CompanionEngine::makeHardwareState() const
{
    auto state = makeObject();
    auto& object = objectFor (state);
    object.setProperty ("revision", static_cast<juce::int64> (hardwareRevision));
    object.setProperty ("audioCatalog", audioHardwareCatalog);
    object.setProperty ("audioError", audioHardwareError);
    object.setProperty ("cameraDevices", cameraHardwareCatalog);
    object.setProperty ("cameraError", cameraHardwareError);
    return state;
}

void CompanionEngine::refreshAudioHardwareCatalog()
{
    // Scanning remains entirely native. This snapshot is small device metadata
    // only; the page never receives an audio handle or a driver object.
    audioHardwareCatalog = audio.listDevices();
    ++hardwareRevision;
}

juce::PropertiesFile* CompanionEngine::getUserPreferences()
{
    return preferences.getUserSettings();
}

std::optional<AudioEngine::DeviceRoute> CompanionEngine::loadAudioDevicePreference()
{
    auto* settings = getUserPreferences();
    if (settings == nullptr || ! settings->getBoolValue (audioPreferencePresentKey, false))
        return std::nullopt;

    AudioEngine::DeviceRoute route;
    route.type = settings->getValue (audioPreferenceTypeKey).trim();
    route.input = settings->getValue (audioPreferenceInputKey);
    route.output = settings->getValue (audioPreferenceOutputKey);
    route.inputChannels = settings->getValue (audioPreferenceInputChannelsKey);
    route.outputChannels = settings->getValue (audioPreferenceOutputChannelsKey);
    route.bufferSize = settings->getIntValue (audioPreferenceBufferSizeKey, 0);

    // A valid user selection always names its driver. Ignore a partial or
    // hand-edited settings file instead of turning an OS default into an
    // implicit saved route.
    if (route.type.isEmpty())
        return std::nullopt;

    return route;
}

void CompanionEngine::saveAudioDevicePreference (const juce::String& type,
                                                  const juce::String& input,
                                                  const juce::String& output,
                                                  const juce::String& inputChannels,
                                                  const juce::String& outputChannels)
{
    if (auto* settings = getUserPreferences())
    {
        // A buffer size belongs to its driver type.
        if (settings->getValue (audioPreferenceTypeKey) != type)
            settings->removeValue (audioPreferenceBufferSizeKey);
        settings->setValue (audioPreferencePresentKey, true);
        settings->setValue (audioPreferenceTypeKey, type);
        settings->setValue (audioPreferenceInputKey, input);
        settings->setValue (audioPreferenceOutputKey, output);
        settings->setValue (audioPreferenceInputChannelsKey, inputChannels);
        settings->setValue (audioPreferenceOutputChannelsKey, outputChannels);
        (void) preferences.saveIfNeeded();
    }
}

void CompanionEngine::restoreMetronomeGainPreference()
{
    auto* settings = getUserPreferences();
    if (settings == nullptr || ! settings->containsKey (metronomePreferenceGainKey))
        return;

    const auto gain = settings->getDoubleValue (metronomePreferenceGainKey, -1.0);
    if (std::isfinite (gain) && gain >= 0.0 && gain <= 1.0)
        audio.setMetronomeGain (static_cast<float> (gain));
}

void CompanionEngine::saveMetronomeGainPreference()
{
    if (auto* settings = getUserPreferences())
    {
        settings->setValue (metronomePreferenceGainKey,
                            static_cast<double> (audio.getMetronomeStatus().gain));
        (void) preferences.saveIfNeeded();
    }
}

#if NINJAM_HAS_OPUS_CODEC

void CompanionEngine::refreshCameraHardwareCatalog()
{
    cameraHardwareDevices.clear();
    const auto result = video::CameraIntervalBridge::enumerateCameraDevices (cameraHardwareDevices);

    juce::Array<juce::var> values;
    if (result)
    {
        values.ensureStorageAllocated (static_cast<int> (cameraHardwareDevices.size()));
        for (const auto& device : cameraHardwareDevices)
        {
            auto item = makeObject();
            auto& object = objectFor (item);
            object.setProperty ("cameraSymbolicLink", juce::String (device.symbolicLink.c_str()));
            object.setProperty ("name", juce::String (device.friendlyName.c_str()));
            values.add (item);
        }
        cameraHardwareError.clear();
    }
    else
    {
        cameraHardwareDevices.clear();
        cameraHardwareError = juce::String::fromUTF8 (
            result.detail.empty() ? video::describeMediaFoundationVideoError (result.error)
                                  : result.detail.c_str());
    }

    cameraHardwareCatalog = juce::var { values };
    ++hardwareRevision;
}

void CompanionEngine::restoreCameraPreference()
{
    auto* settings = getUserPreferences();
    if (settings == nullptr || ! settings->getBoolValue (cameraPreferencePresentKey, false))
        return;

    const auto savedSymbolicLink = settings->getValue (cameraPreferenceSymbolicLinkKey).trim();
    if (savedSymbolicLink.isEmpty())
        return;

    const auto matchingDevice = std::find_if (
        cameraHardwareDevices.begin(), cameraHardwareDevices.end(),
        [&savedSymbolicLink] (const video::MediaFoundationCameraDevice& device)
        {
            return juce::String (device.symbolicLink.c_str()) == savedSymbolicLink;
        });
    if (matchingDevice == cameraHardwareDevices.end())
    {
        cameraCaptureDetail = "Saved camera is not currently available; choose another camera before starting capture.";
        return;
    }

    auto requested = cameraCaptureSettings;
    const auto width = settings->getIntValue (cameraPreferenceWidthKey,
                                              static_cast<int> (requested.width));
    const auto height = settings->getIntValue (cameraPreferenceHeightKey,
                                               static_cast<int> (requested.height));
    const auto frameRate = settings->getIntValue (cameraPreferenceFrameRateKey,
                                                  static_cast<int> (requested.frameRate));
    const auto bitrate = settings->getIntValue (cameraPreferenceBitrateKey,
                                                static_cast<int> (requested.targetBitrateBitsPerSecond));
    if (width <= 0 || height <= 0 || frameRate <= 0 || bitrate <= 0)
    {
        cameraCaptureDetail = "Saved camera format is invalid; choose a format before starting capture.";
        return;
    }

    requested.cameraSymbolicLink = matchingDevice->symbolicLink;
    requested.width = static_cast<std::uint32_t> (width);
    requested.height = static_cast<std::uint32_t> (height);
    requested.frameRate = static_cast<std::uint32_t> (frameRate);
    requested.targetBitrateBitsPerSecond = static_cast<std::uint32_t> (bitrate);
    if (! requested.isValid())
    {
        cameraCaptureDetail = "Saved camera format is no longer supported; choose a format before starting capture.";
        return;
    }

    cameraCaptureSettings = requested;
    // Do not set cameraCaptureEnabled or instantiate a bridge here. Restoring
    // a preference must not cause Windows camera permission/access at launch.
    cameraCaptureEnabled = false;
    cameraCaptureDetail = "Saved camera and format are ready; start capture when you are ready.";
}

void CompanionEngine::saveCameraPreference (
    const video::MediaFoundationVideoCaptureSettings& settings)
{
    if (settings.cameraSymbolicLink.empty() || ! settings.isValid())
        return;

    if (auto* preferencesFile = getUserPreferences())
    {
        preferencesFile->setValue (cameraPreferencePresentKey, true);
        preferencesFile->setValue (cameraPreferenceSymbolicLinkKey,
                                   juce::String (settings.cameraSymbolicLink.c_str()));
        preferencesFile->setValue (cameraPreferenceWidthKey, static_cast<int> (settings.width));
        preferencesFile->setValue (cameraPreferenceHeightKey, static_cast<int> (settings.height));
        preferencesFile->setValue (cameraPreferenceFrameRateKey, static_cast<int> (settings.frameRate));
        preferencesFile->setValue (cameraPreferenceBitrateKey,
                                   static_cast<int> (settings.targetBitrateBitsPerSecond));
        (void) preferences.saveIfNeeded();
    }
}

#endif // NINJAM_HAS_OPUS_CODEC

juce::var CompanionEngine::handleHardwareRefresh()
{
    refreshAudioHardwareCatalog();
#if NINJAM_HAS_OPUS_CODEC
    refreshCameraHardwareCatalog();
#else
    cameraHardwareCatalog = juce::var { juce::Array<juce::var> {} };
    cameraHardwareError = "This build has no native camera capture bridge.";
    ++hardwareRevision;
#endif
    return makeResponse (true, {}, makeHardwareState());
}

juce::var CompanionEngine::handleDeviceList()
{
    refreshAudioHardwareCatalog();
    return makeResponse (true, {}, audioHardwareCatalog);
}

juce::var CompanionEngine::handleDeviceSelect (const juce::var& payload)
{
    const auto type = stringProperty (payload, "type");
    const auto input = stringProperty (payload, "input");
    const auto output = stringProperty (payload, "output");
    // Channel layouts are bounded hexadecimal masks supplied only by the
    // native device catalogue. AudioEngine validates them again before a
    // driver is touched, so a page cannot select arbitrary physical lanes.
    const auto inputChannels = stringProperty (payload, "inputChannels");
    const auto outputChannels = stringProperty (payload, "outputChannels");
    const auto bufferSize = static_cast<int> (numberProperty (payload, "bufferSize", 0.0));

    if (const auto result = audio.selectDevice (type,
                                                input,
                                                output,
                                                inputChannels,
                                                outputChannels,
                                                bufferSize);
        result.failed())
    {
        audioHardwareError = result.getErrorMessage();
        refreshAudioHardwareCatalog();
        return makeResponse (false, audioHardwareError);
    }

    startupError.clear();
    audioHardwareError.clear();
    refreshAudioHardwareCatalog();
    if (const auto* selected = audioHardwareCatalog.getDynamicObject())
    {
        // Persist the route that JUCE actually opened (including any
        // automatic stereo pair it normalized), rather than a transient UI
        // payload that may intentionally omit fields while changing driver.
        saveAudioDevicePreference (selected->getProperty ("selectedType").toString(),
                                   selected->getProperty ("selectedInput").toString(),
                                   selected->getProperty ("selectedOutput").toString(),
                                   selected->getProperty ("selectedInputChannels").toString(),
                                   selected->getProperty ("selectedOutputChannels").toString());
    }

    // Only an explicit choice is remembered; otherwise the driver decides.
    if (bufferSize > 0)
        if (auto* settings = getUserPreferences())
        {
            settings->setValue (audioPreferenceBufferSizeKey, audio.getStatus().blockSize);
            (void) preferences.saveIfNeeded();
        }

#if NINJAM_HAS_OPUS_CODEC
    // Joining can legitimately happen before the musician has selected a
    // 48 kHz ASIO/device route. Before this retry, that order left a full
    // capture FIFO with no worker to drain, encode, or send it until the user
    // left and rejoined. A successful hardware selection is the natural
    // native transition point to begin room media without reconnecting.
    const auto needsJoinedMedia = roomMode == network::NativeSignalingTransport::RoomMode::realtime
        ? realtimeMediaWorker == nullptr
        : hasAuthoritativeRoomClock && mediaWorker == nullptr;
    if (transport.getStatus().joined && needsJoinedMedia)
    {
        if (ensureJoinedRoomMedia())
            lastNetworkError.clear();
        // Keep device.select successful even if the newly opened route cannot
        // support interval media. The returned hardware catalogue lets the UI
        // retain the valid selection while its native media diagnostic explains
        // what still needs attention (for example, a non-48 kHz clock).
    }
#endif

    return makeResponse (true, {}, audioHardwareCatalog);
}

juce::var CompanionEngine::handleDeviceControlPanel()
{
    const auto result = audio.showControlPanel();
    if (result.wasOk())
    {
        // The driver's panel now owns the buffer size; a size remembered
        // from our own menu must not override it at the next start.
        if (auto* settings = getUserPreferences())
        {
            settings->removeValue (audioPreferenceBufferSizeKey);
            (void) preferences.saveIfNeeded();
        }
    }
    refreshAudioHardwareCatalog();
    return makeResponse (result.wasOk(), result.getErrorMessage());
}

juce::var CompanionEngine::handleMixSet (const juce::var& payload)
{
    if (const auto* object = payload.getDynamicObject(); object != nullptr && object->hasProperty ("micMuted"))
    {
        const auto micMuted = object->getProperty ("micMuted");
        if (! micMuted.isBool())
            return makeResponse (false, "micMuted must be a boolean.");
        audio.setMicMuted (static_cast<bool> (micMuted));
    }

    auto gain = numberProperty (payload, "localMonitorGain", audio.getLocalMonitorGain());

    if (const auto* object = payload.getDynamicObject())
    {
        const auto localMonitor = object->getProperty ("localMonitor");
        if (localMonitor.isBool())
            gain = static_cast<bool> (localMonitor) ? 1.0 : 0.0;
    }

    if (gain < 0.0 || gain > 1.0)
        return makeResponse (false, "localMonitorGain must be between 0.0 and 1.0.");

    audio.setLocalMonitorGain (static_cast<float> (gain));
    return makeResponse (true);
}

juce::var CompanionEngine::handleMetronomeSet (const juce::var& payload)
{
    const auto* object = payload.getDynamicObject();
    if (object == nullptr)
        return makeResponse (false, "metronome.set requires an enabled boolean and/or a gain value.");

    const auto enabledValue = object->getProperty ("enabled");
    const auto hasEnabled = ! enabledValue.isVoid() && ! enabledValue.isUndefined();
    if (hasEnabled && ! enabledValue.isBool())
        return makeResponse (false, "metronome enabled must be a boolean.");

    const auto hasGain = object->hasProperty ("gain");
    const auto gain = hasGain ? finiteNumberProperty (*object, "gain")
                              : std::optional<double> {};
    if (hasGain && (! gain.has_value() || *gain < 0.0 || *gain > 1.0))
        return makeResponse (false, "metronome gain must be a finite value between 0.0 and 1.0.");

    if (! hasEnabled && ! hasGain)
        return makeResponse (false, "metronome.set requires an enabled boolean and/or a gain value.");

    if (hasEnabled && static_cast<bool> (enabledValue) && ! hasAuthoritativeMetronomeClock())
    {
        // Do not retain an offline enable request for a later room either:
        // joining must be an intentional fresh choice on the room clock.
        metronomeEnabled = false;
        syncMetronomeClock();
        return makeResponse (false,
                             "Join a room and wait for its authoritative BPM/BPI clock before enabling the metronome.");
    }

    if (hasEnabled)
        metronomeEnabled = static_cast<bool> (enabledValue);

    if (gain.has_value())
    {
        audio.setMetronomeGain (static_cast<float> (*gain));
        saveMetronomeGainPreference();
    }

    // A disconnect may occur between WebView events. Never preserve an
    // audible intent through it, even if the slider is the only payload.
    if (! hasAuthoritativeMetronomeClock())
        metronomeEnabled = false;

    syncMetronomeClock();
    return makeResponse (true);
}

juce::var CompanionEngine::handleChatSend (const juce::var& payload)
{
    const auto message = stringProperty (payload, "message").trim();

    if (message.isEmpty())
        return makeResponse (false, "A chat message cannot be empty.");

    if (message.length() > 512)
        return makeResponse (false, "Chat messages are limited to 512 characters.");

#if NINJAM_HAS_AOO
    if (sonobusClient != nullptr && sonobusClient->isActive())
    {
        // SonoBus peers don't echo chat back, so log our own line here.
        sonobusClient->sendChat (message);
        SonobusClient::ChatMessage echo;
        echo.sender = sonobusUsername.isEmpty() ? juce::String ("you") : sonobusUsername;
        echo.text = message;
        appendSonobusChat (echo);

        auto result = makeObject();
        objectFor (result).setProperty ("queued", true);
        objectFor (result).setProperty ("transported", true);
        objectFor (result).setProperty ("detail", "Sent to the Sonobus group.");
        return makeResponse (true, {}, result);
    }
#endif

#if NINJAM_HAS_NINJAM_PROTOCOL
    if (ninjamClient != nullptr && ninjamClient->isActive())
    {
        ninjamClient->sendChat (message);
        NinjamClient::ChatMessage echo;
        echo.sender = ninjamUsername.isEmpty() ? juce::String ("you") : ninjamUsername;
        echo.text = message;
        appendNinjamChat (echo);

        auto result = makeObject();
        objectFor (result).setProperty ("queued", true);
        objectFor (result).setProperty ("transported", true);
        objectFor (result).setProperty ("detail", "Sent over the NINJAM session.");
        return makeResponse (true, {}, result);
    }
#endif

#if NINJAM_HAS_JAMULUS
    if (jamulusClient != nullptr && jamulusClient->isActive())
    {
        // No local echo: the Jamulus server sends every chat line back to
        // all clients, the sender included (with its timestamp).
        jamulusClient->sendChat (message);

        auto result = makeObject();
        objectFor (result).setProperty ("queued", true);
        objectFor (result).setProperty ("transported", true);
        objectFor (result).setProperty ("detail", "Sent over the Jamulus session.");
        return makeResponse (true, {}, result);
    }
#endif

    lastChatPreview = message.substring (0, 120);

    auto result = makeObject();
    objectFor (result).setProperty ("queued", true);
    objectFor (result).setProperty ("transported", false);
    objectFor (result).setProperty ("detail", "Chat is retained locally until the signalling transport is implemented.");
    return makeResponse (true, {}, result);
}

juce::var CompanionEngine::handlePreviewOverlayBounds (const juce::var& payload)
{
    const auto* object = payload.getDynamicObject();
    if (object == nullptr || ! object->getProperty ("visible").isBool())
        return makeResponse (false, "preview.overlayBounds requires a boolean visible value.");

    NativeGpuPreviewOverlayBounds bounds;
    bounds.visible = static_cast<bool> (object->getProperty ("visible"));
    if (bounds.visible)
    {
        const auto x = finiteNumberProperty (*object, "x");
        const auto y = finiteNumberProperty (*object, "y");
        const auto width = finiteNumberProperty (*object, "width");
        const auto height = finiteNumberProperty (*object, "height");
        const auto deviceScale = finiteNumberProperty (*object, "deviceScale");
        if (! x.has_value() || ! y.has_value() || ! width.has_value() || ! height.has_value()
            || ! deviceScale.has_value())
        {
            return makeResponse (
                false,
                "preview.overlayBounds requires finite x, y, width, height, and deviceScale values when visible.");
        }

        bounds.x = *x;
        bounds.y = *y;
        bounds.width = *width;
        bounds.height = *height;
        bounds.deviceScale = *deviceScale;
    }

    if (! setNativeGpuPreviewOverlayBounds (bounds))
        return makeResponse (false, "preview.overlayBounds geometry is outside the native preview limits.");

    return makeResponse (true);
}

#if NINJAM_HAS_OPUS_CODEC

juce::var CompanionEngine::handleVideoStart (const juce::var& payload)
{
    clearCameraCaptureFailure();
    clearLocalCameraPreview();
    clearNativeGpuPreview();

    const auto realtimeRoom = roomMode == network::NativeSignalingTransport::RoomMode::realtime;
    if (! roomClock.isValid() && (! realtimeRoom || ! transport.getStatus().joined))
    {
        constexpr auto message = "The local BPM/BPI clock is invalid, so camera capture cannot start.";
        setCameraCaptureFailure (message);
        return makeResponse (false, message);
    }

    if (cameraBridge != nullptr && cameraBridge->isRunning())
        return makeResponse (true);

    video::MediaFoundationVideoCaptureSettings requested;
    const auto symbolicLink = stringProperty (payload, "cameraSymbolicLink").trim();
    const auto alternateCameraId = stringProperty (payload, "cameraId").trim();
    const auto selectedCamera = symbolicLink.isNotEmpty() ? symbolicLink : alternateCameraId;
    if (selectedCamera.isNotEmpty())
        requested.cameraSymbolicLink = std::wstring (selectedCamera.toWideCharPointer());

    const auto setUnsigned = [&payload] (const char* property,
                                         std::uint32_t fallback) -> std::uint32_t
    {
        const auto value = numberProperty (payload, property, static_cast<double> (fallback));
        if (! std::isfinite (value) || value <= 0.0
            || std::floor (value) != value
            || value > static_cast<double> (std::numeric_limits<std::uint32_t>::max()))
            return fallback;
        return static_cast<std::uint32_t> (value);
    };

    requested.width = setUnsigned ("width", requested.width);
    requested.height = setUnsigned ("height", requested.height);
    requested.frameRate = setUnsigned ("frameRate", requested.frameRate);
    requested.targetBitrateBitsPerSecond = setUnsigned ("bitrateBps",
                                                         requested.targetBitrateBitsPerSecond);

    requested.codec = effectiveCaptureCodec();

    if (! requested.isValid())
    {
        const juce::String message = juce::CharPointer_UTF8 ("Camera settings must be a supported even resolution, 1–120 fps, and a bounded H.264 bitrate.");
        setCameraCaptureFailure (message);
        return makeResponse (false, message);
    }

    const auto expectedFrames = realtimeRoom ? 0.0
                                             : std::ceil (roomClock.intervalDurationSeconds()
                                                          * static_cast<double> (requested.frameRate));
    if (! realtimeRoom && (! std::isfinite (expectedFrames)
        || expectedFrames > static_cast<double> (kMaximumNativeVideoPresentationFrames)))
    {
        constexpr auto message = "That camera frame rate and BPM/BPI interval would exceed the 240-frame native presentation limit. Lower the frame rate or shorten the interval.";
        setCameraCaptureFailure (message);
        return makeResponse (false, message);
    }

    // Change the media requirements as one controlled room-clock generation:
    // when camera is enabled we require a paired video interval so a released
    // take cannot silently drift from its image. The user invoked this action,
    // so Windows is now allowed to request actual camera permission.
    stopMediaWorker();
    cameraCaptureEnabled = true;
    cameraCaptureSettings = requested;

    if (! transport.getStatus().joined)
    {
        juce::String error;
        if (! startCameraPreflight (requested, &error))
        {
            cameraCaptureEnabled = false;
            const auto failure = error.isNotEmpty()
                ? error
                : "The Media Foundation camera worker could not start.";
            setCameraCaptureFailure (failure);
            return makeResponse (false, failure);
        }

        saveCameraPreference (requested);

        auto result = makeObject();
        auto& object = objectFor (result);
        object.setProperty ("requested", true);
        object.setProperty ("width", static_cast<int> (requested.width));
        object.setProperty ("height", static_cast<int> (requested.height));
        object.setProperty ("frameRate", static_cast<int> (requested.frameRate));
        object.setProperty (
            "detail",
            "Opening the selected camera for native preflight. It is independent of the audio route and will be rebuilt on the room's authoritative BPM/BPI clock when you join.");
        return makeResponse (true, {}, result);
    }

    if (! startMediaWorker())
    {
        cameraCaptureEnabled = false;
        (void) startMediaWorker();
        constexpr auto message = "The interval worker could not enter synchronized camera mode.";
        setCameraCaptureFailure (message);
        return makeResponse (false, message);
    }

    juce::String error;
    if (! (realtimeRoom ? startRealtimeCameraBridge (requested, &error)
                        : startCameraBridge (requested, &error)))
    {
        stopMediaWorker();
        cameraCaptureEnabled = false;
        (void) startMediaWorker();
        const auto failure = error.isNotEmpty()
            ? error
            : "The Media Foundation camera worker could not start.";
        setCameraCaptureFailure (failure);
        return makeResponse (false, failure);
    }

    saveCameraPreference (requested);

    auto result = makeObject();
    auto& object = objectFor (result);
    object.setProperty ("requested", true);
    object.setProperty ("width", static_cast<int> (requested.width));
    object.setProperty ("height", static_cast<int> (requested.height));
    object.setProperty ("frameRate", static_cast<int> (requested.frameRate));
    object.setProperty ("detail", realtimeRoom
        ? "Opening the selected camera on its dedicated worker for direct RTP H.264 delivery."
        : "Opening the selected camera on its dedicated worker. The first complete H.264 interval will be forced to a future BPM/BPI boundary.");
    return makeResponse (true, {}, result);
}

juce::var CompanionEngine::handleVideoStop()
{
    const auto wasEnabled = cameraCaptureEnabled || cameraBridge != nullptr;
    stopMediaWorker();
    cameraCaptureEnabled = false;
    clearCameraCaptureFailure();

    if (transport.getStatus().joined)
        (void) startMediaWorker();

    auto result = makeObject();
    objectFor (result).setProperty ("stopped", wasEnabled);
    objectFor (result).setProperty ("detail", "Camera capture stopped; interval audio remains in audio-only mode.");
    return makeResponse (true, {}, result);
}

juce::var CompanionEngine::handleVideoDeviceList()
{
    refreshCameraHardwareCatalog();
    if (cameraHardwareError.isNotEmpty())
        return makeResponse (false, cameraHardwareError);

    auto payload = makeObject();
    objectFor (payload).setProperty ("devices", cameraHardwareCatalog);
    return makeResponse (true, {}, payload);
}

juce::var CompanionEngine::handleVideoCapabilities (const juce::var& payload)
{
    const auto selectedCamera = stringProperty (payload, "cameraSymbolicLink").trim();
    if (selectedCamera.isEmpty())
        return makeResponse (false, "Choose a camera before querying its supported video formats.");

    // A capability probe briefly activates the selected Media Foundation
    // source, so never race it against the interval capture worker. The UI
    // mirrors this with an explicit Stop to change state.
    if (cameraCaptureEnabled || (cameraBridge != nullptr && cameraBridge->isRunning()))
        return makeResponse (false, "Stop camera capture before changing its resolution or frame rate.");

    std::vector<video::MediaFoundationCameraMode> modes;
    const auto result = video::CameraIntervalBridge::enumerateCameraModes (
        std::wstring (selectedCamera.toWideCharPointer()), modes);
    if (! result)
    {
        const auto failure = juce::String::fromUTF8 (
            result.detail.empty() ? video::describeMediaFoundationVideoError (result.error)
                                  : result.detail.c_str());
        return makeResponse (false, failure);
    }

    juce::Array<juce::var> values;
    values.ensureStorageAllocated (static_cast<int> (modes.size()));
    for (const auto& mode : modes)
    {
        auto item = makeObject();
        auto& object = objectFor (item);
        object.setProperty ("width", static_cast<int> (mode.width));
        object.setProperty ("height", static_cast<int> (mode.height));
        object.setProperty ("frameRate", static_cast<int> (mode.frameRate));
        values.add (item);
    }

    auto response = makeObject();
    auto& responseObject = objectFor (response);
    responseObject.setProperty ("cameraSymbolicLink", selectedCamera);
    responseObject.setProperty ("modes", juce::var { values });
    responseObject.setProperty ("detail",
                                "Native Media Foundation modes verified against JamJar's NV12 capture path.");
    return makeResponse (true, {}, response);
}

#endif // NINJAM_HAS_OPUS_CODEC

void CompanionEngine::pollTransportEvents()
{
    for (const auto& event : transport.drainEvents())
        handleTransportEvent (event);
}

void CompanionEngine::updateServerClockOffset (const juce::DynamicObject& message)
{
    // Keep every RoomIntervalClock in the signalling server's time domain.
    // Converting the shared epoch to an independently estimated local epoch
    // on each peer makes an exact manifest-boundary check fail by a few ms.
    // The frozen offset is instead applied only when asking "what time is it
    // now?", leaving serialized room epochs and boundaries byte-identical.
    if (hasServerClockOffset.load (std::memory_order_acquire))
        return;

    const auto serverNowMs = positiveIntegerProperty (message, "serverNowMs");
    if (! serverNowMs.has_value())
        return;

    const auto localNowMs = wallClockNowMilliseconds();
    if (*serverNowMs > static_cast<std::int64_t> (std::numeric_limits<std::int64_t>::max() / 1'000)
        || localNowMs > static_cast<std::int64_t> (std::numeric_limits<std::int64_t>::max() / 1'000))
        return;

    // The receive-time estimate is deliberately frozen while a room is
    // active: refining it mid-session would move capture/planned-output time
    // beneath already-configured codec state.
    serverClockOffsetMicros.store ((*serverNowMs - localNowMs) * 1'000,
                                   std::memory_order_release);
    hasServerClockOffset.store (true, std::memory_order_release);
}

std::optional<RoomIntervalClock> CompanionEngine::parseRoomClock (
    const juce::DynamicObject& timing) const
{
    const auto firstInterval = unsignedIntegerProperty (timing, "firstIntervalId");
    const auto epochMs = positiveIntegerProperty (timing, "epochMs");
    const auto bpm = finiteNumberProperty (timing, "bpm");
    const auto bpi = unsignedIntegerProperty (timing, "bpi");
    const auto revision = unsignedIntegerProperty (timing, "revision");
    if (! firstInterval.has_value() || ! epochMs.has_value() || ! bpm.has_value()
        || ! bpi.has_value() || ! revision.has_value()
        || *epochMs > static_cast<std::int64_t> (std::numeric_limits<std::int64_t>::max() / 1'000)
        || *bpi > std::numeric_limits<std::uint32_t>::max())
    {
        return std::nullopt;
    }

    const auto serverEpochMicros = *epochMs * 1'000;

    RoomIntervalClock clock;
    clock.firstIntervalId = *firstInterval;
    clock.roomEpochMicros = serverEpochMicros;
    clock.bpm = *bpm;
    clock.beatsPerInterval = static_cast<std::uint32_t> (*bpi);
    clock.revision = *revision;
    return clock.isValid() ? std::optional<RoomIntervalClock> { clock } : std::nullopt;
}

bool CompanionEngine::applyTimingMessage (const juce::DynamicObject& message,
                                          bool includesPendingTiming)
{
    const auto timingValue = message.getProperty ("timing");
    const auto* timingObject = timingValue.getDynamicObject();
    if (timingObject == nullptr)
    {
        lastNetworkError = "The signalling service sent a room update without timing.";
        return false;
    }

    const auto parsedCurrent = parseRoomClock (*timingObject);
    if (! parsedCurrent.has_value())
    {
        lastNetworkError = "The signalling service sent invalid BPM/BPI timing.";
        return false;
    }

    if (! isNativeIntervalDurationSupported (*parsedCurrent))
    {
        lastNetworkError = "The room's BPM/BPI interval exceeds this companion's 12-second native playout limit.";
        lastNetworkDetail = "Native media stopped before an oversized interval could reach the ASIO playout FIFO.";
#if NINJAM_HAS_OPUS_CODEC
        stopMediaWorker();
#endif
        return false;
    }

    // NINJAM-style interval rooms: the server shares BPM/BPI (and their
    // revision) only. Every client runs its own interval timeline, so a
    // joining musician counts in and starts on their own beat 1 instead of
    // dropping into the middle of somebody else's interval. Peers' takes are
    // re-stamped onto our own future intervals by the media worker.
    if (! hasAuthoritativeRoomClock)
    {
        auto local = *parsedCurrent;
        local.firstIntervalId = 0;
        local.roomEpochMicros = roomNowMicros() + kLocalIntervalCountInMicros;
        roomClock = local;
        pendingTimingChange.reset();
    }
    else if (parsedCurrent->revision > roomClock.revision
             && (! pendingTimingChange.has_value()
                 || pendingTimingChange->clock.revision < parsedCurrent->revision))
    {
        // Missed the scheduled notice: move to the new tempo at our own next
        // boundary.
        scheduleLocalTimingChange (*parsedCurrent);
    }

    if (! includesPendingTiming)
        return true;

    // No server-side pending revision does not cancel a local one: the server
    // may already have applied it while our own boundary is still ahead.
    const auto pendingValue = message.getProperty ("pendingTiming");
    if (pendingValue.isVoid() || pendingValue.isUndefined())
        return true;

    const auto* pendingObject = pendingValue.getDynamicObject();
    const auto parsedPending = pendingObject != nullptr ? parseRoomClock (*pendingObject)
                                                        : std::optional<RoomIntervalClock> {};
    if (! parsedPending.has_value())
    {
        lastNetworkError = "The signalling service sent an invalid pending timing revision.";
        return false;
    }

    if (parsedPending->revision <= roomClock.revision
        || (pendingTimingChange.has_value()
            && parsedPending->revision <= pendingTimingChange->clock.revision))
        return true;

    if (! isNativeIntervalDurationSupported (*parsedPending))
    {
        lastNetworkError = "The queued BPM/BPI revision exceeds this companion's 12-second native playout limit.";
        lastNetworkDetail = "Native media stopped before an oversized future interval could reach the ASIO playout FIFO.";
#if NINJAM_HAS_OPUS_CODEC
        stopMediaWorker();
#endif
        return false;
    }

    scheduleLocalTimingChange (*parsedPending);
    return true;
}

void CompanionEngine::scheduleLocalTimingChange (const RoomIntervalClock& serverClock)
{
    // Apply at this client's own next boundary, or the one after when the
    // next is too close for the media/camera workers to reconfigure.
    const auto now = roomNowMicros();
    auto effective = currentIntervalId() + 1u;
    if (roomClock.intervalStartMicros (effective) - now < kMinimumLocalTimingLeadMicros)
        ++effective;
    if (pendingTimingChange.has_value())
        effective = std::max (effective, pendingTimingChange->effectiveFromInterval + 1u);

    auto next = serverClock;
    next.firstIntervalId = effective;
    next.roomEpochMicros = roomClock.intervalStartMicros (effective);
    pendingTimingChange = ScheduledRoomTimingChange { next, effective };
}

bool CompanionEngine::applyRoomSnapshot (const juce::DynamicObject& room)
{
    const auto receivedRoomId = room.getProperty ("roomId").toString();
    if (! isValidRoomId (receivedRoomId))
    {
        lastNetworkError = "The signalling service sent an invalid room ID.";
        return false;
    }

    const auto receivedHostPeerId = room.getProperty ("hostPeerId").toString();
    if (! isNetworkIdentifier (receivedHostPeerId))
    {
        lastNetworkError = "The signalling service sent an invalid host peer ID.";
        return false;
    }

    const auto receivedMode = room.getProperty ("mode").toString().trim().toLowerCase();
    const auto receivedRoomMode = receivedMode == "interval"
        ? network::NativeSignalingTransport::RoomMode::interval
        : receivedMode == "realtime"
            ? network::NativeSignalingTransport::RoomMode::realtime
            : static_cast<network::NativeSignalingTransport::RoomMode> (255);
    if (receivedRoomMode != roomMode)
    {
        lastNetworkError = "The signalling service returned a room with a different transport mode.";
        return false;
    }

    if (receivedRoomMode == network::NativeSignalingTransport::RoomMode::interval)
    {
        if (! applyTimingMessage (room, true))
            return false;
    }
    else
    {
        roomClock = {};
        pendingTimingChange.reset();
        hasServerClockOffset.store (false, std::memory_order_release);
        serverClockOffsetMicros.store (0, std::memory_order_release);
        metronomeEnabled = false;
    }

    std::vector<RoomPeer> receivedPeers;
    const auto peersValue = room.getProperty ("peers");
    const auto* peers = peersValue.getArray();
    if (peers == nullptr)
    {
        lastNetworkError = "The signalling service sent an invalid room peer list.";
        return false;
    }

    for (const auto& peerValue : *peers)
    {
        const auto* peer = peerValue.getDynamicObject();
        if (peer == nullptr)
            continue;

        const auto id = peer->getProperty ("peerId").toString();
        if (! isNetworkIdentifier (id))
            continue;

        const auto reportedName = peer->getProperty ("displayName").toString();
        const auto reportedCountry = peer->getProperty ("country").toString().trim().toUpperCase();
        const auto reportedInstrument = peer->getProperty ("instrument").toString().trim();
        const auto existing = std::find_if (receivedPeers.begin(), receivedPeers.end(),
                                            [&id] (const RoomPeer& candidate)
                                            {
                                                return candidate.id == id;
                                            });
        const auto acceptedName = isValidDisplayName (reportedName) ? reportedName.trim() : id;
        const auto acceptedCountry = reportedCountry.length() == 2 ? reportedCountry : juce::String {};
        const auto acceptedInstrument = reportedInstrument.length() <= 48 ? reportedInstrument : juce::String {};
        if (existing == receivedPeers.end())
            receivedPeers.push_back ({ id, acceptedName, acceptedCountry, acceptedInstrument });
        else
        {
            existing->displayName = acceptedName;
            existing->country = acceptedCountry;
            existing->instrument = acceptedInstrument;
        }
    }

    roomId = receivedRoomId;
    hostPeerId = receivedHostPeerId;
    roomPeers = std::move (receivedPeers);
    roomJoinRequested = true;

    const auto receivedKind = room.getProperty ("kind").toString().trim().toLowerCase();
    if (receivedKind == "jam" || receivedKind == "hangout")
        roomKind = receivedKind;
    roomHangout = room.getProperty ("hangout");
    // All room identity, peer, and timing fields above have passed native
    // validation. This is the sole transition that makes the shared clock
    // eligible to drive an audible metronome.
    hasAuthoritativeRoomClock = receivedRoomMode == network::NativeSignalingTransport::RoomMode::interval;
    syncMetronomeClock();
    return true;
}

void CompanionEngine::upsertRoomPeer (const juce::String& id, const juce::String& name,
                                      const juce::String& country, const juce::String& instrument)
{
    if (! isNetworkIdentifier (id))
        return;

    const auto acceptedName = isValidDisplayName (name) ? name.trim() : id;
    const auto acceptedCountry = country.trim().toUpperCase();
    const auto acceptedInstrument = instrument.trim();
    const auto existing = std::find_if (roomPeers.begin(), roomPeers.end(),
                                        [&id] (const RoomPeer& candidate)
                                        {
                                            return candidate.id == id;
                                        });
    if (existing == roomPeers.end())
        roomPeers.push_back ({ id, acceptedName,
                               acceptedCountry.length() == 2 ? acceptedCountry : juce::String {},
                               acceptedInstrument.length() <= 48 ? acceptedInstrument : juce::String {} });
    else
    {
        existing->displayName = acceptedName;
        existing->country = acceptedCountry.length() == 2 ? acceptedCountry : juce::String {};
        existing->instrument = acceptedInstrument.length() <= 48 ? acceptedInstrument : juce::String {};
    }
}

void CompanionEngine::removeRoomPeer (const juce::String& id)
{
    roomPeers.erase (std::remove_if (roomPeers.begin(), roomPeers.end(),
                                     [&id] (const RoomPeer& candidate)
                                     {
                                         return candidate.id == id;
                                     }),
                     roomPeers.end());
#if NINJAM_HAS_OPUS_CODEC
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        remotePeerIntervalMeters.erase (id.toStdString());
    }
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        intervalVideoPresenters.erase (id.toStdString());
        if (focusIntervalPeerId == id.toStdString())
            focusIntervalPeerId.clear();
    }
    realtimeVideoPresenter.removePeer (id.toStdString());
    {
        const std::lock_guard lock { realtimeVideoMailboxMutex };
        realtimeVideoMailboxes.erase (id.toStdString());
    }
#endif
}

void CompanionEngine::applyHangoutEventPayload (const std::string& json)
{
    juce::var parsed;
    const juce::DynamicObject* message = nullptr;
    if (! parseJsonObject (json, parsed, message))
        return;

    if (! message->getProperty ("hangout").isVoid()
        && ! message->getProperty ("hangout").isUndefined())
    {
        roomHangout = message->getProperty ("hangout");
        return;
    }

    const auto playback = message->getProperty ("playback");
    if (! playback.isVoid() && ! playback.isUndefined()
        && roomHangout.getDynamicObject() != nullptr)
    {
        roomHangout.getDynamicObject()->setProperty ("playback", playback);
    }
}

void CompanionEngine::handleTransportEvent (const network::NativeSignalingTransport::Event& event)
{
    using EventKind = network::NativeSignalingTransport::EventKind;

    juce::var parsed;
    const juce::DynamicObject* message = nullptr;
    const auto parsePayload = [&] ()
    {
        if (message != nullptr)
            return true;

        if (! parseJsonObject (event.payloadJson, parsed, message))
        {
            lastNetworkError = "The native transport received malformed signalling JSON.";
            return false;
        }

        return true;
    };

    switch (event.kind)
    {
        case EventKind::signalingOpened:
            lastNetworkError.clear();
            lastNetworkDetail = juce::CharPointer_UTF8 ("Native signalling connected; joining the room…");
            return;

        case EventKind::signalingClosed:
#if NINJAM_HAS_OPUS_CODEC
            stopMediaWorker();
#endif
            roomJoinRequested = false;
            hasAuthoritativeRoomClock = false;
            metronomeEnabled = false;
            syncMetronomeClock();
            lastNetworkDetail = "Native signalling closed.";
            return;

        case EventKind::signalingError:
        case EventKind::serverError:
            lastNetworkError = juce::String::fromUTF8 (event.detail.c_str());
            lastNetworkDetail = "The room connection needs attention.";
            return;

        case EventKind::roomWelcome:
        case EventKind::roomState:
        {
            if (event.kind == EventKind::roomState && event.detail == "left")
            {
                hasAuthoritativeRoomClock = false;
                metronomeEnabled = false;
                roomJoinRequested = false;
                syncMetronomeClock();
                lastNetworkDetail = "The signalling service left the room.";
                return;
            }

            if (! parsePayload())
                return;

            updateServerClockOffset (*message);
            const auto roomValue = message->getProperty ("room");
            const auto* room = roomValue.getDynamicObject();
            if (room == nullptr || ! applyRoomSnapshot (*room))
                return;

#if NINJAM_HAS_OPUS_CODEC
            if (! ensureJoinedRoomMedia())
                return;
            schedulePendingMediaTiming();
#endif

            lastNetworkError.clear();
            lastNetworkDetail = "Room BPM/BPI received; this client's interval clock is running.";
            return;
        }

        case EventKind::timingScheduled:
        {
            if (! parsePayload())
                return;

            updateServerClockOffset (*message);
            if (! applyTimingMessage (*message, true))
                return;

#if NINJAM_HAS_OPUS_CODEC
            schedulePendingMediaTiming();
#endif

            lastNetworkError.clear();
            lastNetworkDetail = "A future BPM/BPI revision is queued at a shared boundary.";
            return;
        }

        case EventKind::timingApplied:
        {
            if (! parsePayload())
                return;

            updateServerClockOffset (*message);
            if (! applyTimingMessage (*message, false))
                return;

            // The server's boundary is not ours: the local revision (if any)
            // stays queued until this client's own boundary.
#if NINJAM_HAS_OPUS_CODEC
            schedulePendingMediaTiming();
#endif
#if NINJAM_HAS_OPUS_CODEC
            // The matching schedule event normally arrives first. Do not
            // trust merely having queued that command: the worker validates
            // it on its own thread, so inspect the actual active revision at
            // the authoritative boundary. If it did not advance, recreate
            // independent codec state on the current clock rather than
            // continuing to encode against stale BPM/BPI.
            if (mediaWorker == nullptr)
            {
                if (! startMediaWorker())
                    return;

                // A timing revision may be the first event after a selected
                // audio route became usable. Replace any local-only camera
                // preflight with the real room-clock bridge before this new
                // worker can publish interval media.
                if (cameraCaptureEnabled && (cameraBridge == nullptr || cameraPreflightActive))
                {
                    const auto resumeCameraSettings = cameraCaptureSettings;
                    if (cameraPreflightActive)
                    {
                        stopCameraBridge();
                        cameraCaptureEnabled = true;
                        cameraCaptureSettings = resumeCameraSettings;
                    }

                    juce::String cameraError;
                    if (! startCameraBridge (resumeCameraSettings, &cameraError))
                    {
                        stopMediaWorker();
                        cameraCaptureEnabled = false;
                        (void) startMediaWorker();
                        const auto failure = cameraError.isNotEmpty()
                            ? cameraError
                            : "The native camera worker could not resume on the room clock.";
                        setCameraCaptureFailure (failure);
                        lastNetworkError = failure;
                        lastNetworkDetail = "Camera preflight ended; audio-only room media was restored.";
                        return;
                    }
                }
            }
            else if (mediaWorker->getStatus().activeTimingRevision != roomClock.revision)
            {
                const auto resumeCamera = cameraCaptureEnabled;
                const auto resumeCameraSettings = cameraCaptureSettings;
                stopMediaWorker();
                cameraCaptureEnabled = resumeCamera;
                cameraCaptureSettings = resumeCameraSettings;

                if (! startMediaWorker())
                {
                    // Keep the explicitly selected camera available as local
                    // preflight if the new room media configuration cannot
                    // start (for example while an audio route is reconfiguring).
                    if (resumeCamera)
                    {
                        juce::String cameraError;
                        if (! startCameraPreflight (resumeCameraSettings, &cameraError))
                        {
                            cameraCaptureEnabled = false;
                            const auto failure = cameraError.isNotEmpty()
                                ? cameraError
                                : "The native camera worker could not start for preflight.";
                            setCameraCaptureFailure (failure);
                            lastNetworkError = failure;
                        }
                    }
                    return;
                }

                if (resumeCamera)
                {
                    juce::String cameraError;
                    if (! startCameraBridge (resumeCameraSettings, &cameraError))
                    {
                        stopMediaWorker();
                        cameraCaptureEnabled = false;
                        (void) startMediaWorker();
                        const auto failure = cameraError.isNotEmpty()
                            ? cameraError
                            : "The native camera worker could not resume after the BPM/BPI change.";
                        setCameraCaptureFailure (failure);
                        lastNetworkError = failure;
                        lastNetworkDetail = "Camera capture stopped; audio-only room media was restored.";
                        return;
                    }
                }
            }
#endif
            lastNetworkError.clear();
            lastNetworkDetail = "The queued BPM/BPI revision is active.";
            return;
        }

        case EventKind::hangoutChanged:
        case EventKind::playbackChanged:
        {
            applyHangoutEventPayload (event.payloadJson);
            // A webcam stream toggled mid-room must start the owner's camera
            // without waiting for the next join or timing event.
            if (hangoutWebcamStreamOwnedBySelf())
                (void) ensureJoinedRoomMedia();
            lastNetworkDetail = "Hangout stream state updated.";
            return;
        }

        case EventKind::peerJoined:
        {
            const auto joinedPeerId = juce::String::fromUTF8 (event.peerId.c_str());
            juce::String joinedDisplayName;
            juce::String joinedCountry;
            juce::String joinedInstrument;
            if (parsePayload())
            {
                if (const auto* peer = message->getProperty ("peer").getDynamicObject())
                {
                    // The event's peer ID was validated by the native transport.
                    // Do not let a mismatched payload rename a different roster entry.
                    if (peer->getProperty ("peerId").toString() == joinedPeerId)
                    {
                        joinedDisplayName = peer->getProperty ("displayName").toString();
                        joinedCountry = peer->getProperty ("country").toString();
                        joinedInstrument = peer->getProperty ("instrument").toString();
                    }
                }
            }
            upsertRoomPeer (joinedPeerId, joinedDisplayName, joinedCountry, joinedInstrument);
            lastNetworkDetail = "A peer joined; native WebRTC negotiation started.";
            return;
        }

        case EventKind::peerLeft:
            removeRoomPeer (juce::String::fromUTF8 (event.peerId.c_str()));
            lastNetworkDetail = "A peer left the room.";
            return;

        case EventKind::hostChanged:
        {
            if (! parsePayload())
                return;

            const auto updatedHost = message->getProperty ("hostPeerId").toString();
            if (isNetworkIdentifier (updatedHost))
                hostPeerId = updatedHost;
            return;
        }

        case EventKind::peerConnectionState:
            lastNetworkDetail = "Peer " + juce::String::fromUTF8 (event.peerId.c_str())
                              + " WebRTC state: " + juce::String::fromUTF8 (event.detail.c_str());
            return;

        case EventKind::dataChannelOpened:
            lastNetworkDetail = "Direct interval DataChannel open with "
                              + juce::String::fromUTF8 (event.peerId.c_str()) + ".";
            return;

        case EventKind::dataChannelClosed:
            lastNetworkDetail = "A direct interval DataChannel closed.";
            return;

        case EventKind::intervalData:
            // Bytes remain in the bounded native event queue. The codec
            // worker takes ownership here; the WebView never sees media bytes
            // or a peer socket surface.
#if NINJAM_HAS_OPUS_CODEC
            if (mediaWorker != nullptr)
            {
                std::string reason;
                if (! mediaWorker->submitInboundWire (event.peerId, event.binary, &reason))
                {
                    lastNetworkError = juce::String::fromUTF8 (reason.c_str());
                    lastNetworkDetail = "A bounded interval packet was rejected before decode.";
                    return;
                }
            }
#endif
            lastNetworkDetail = "Received a bounded interval transport packet for the native media worker.";
            return;

        case EventKind::realtimeAudio:
#if NINJAM_HAS_OPUS_CODEC
            if (realtimeMediaWorker != nullptr)
            {
                std::string reason;
                if (! realtimeMediaWorker->submitInboundOpus (event.peerId, event.binary,
                                                              event.mediaTimestampMicros, &reason)
                    && ! reason.empty())
                {
                    lastNetworkError = juce::String::fromUTF8 (reason.c_str());
                    lastNetworkDetail = "A direct realtime Opus packet was rejected before decode.";
                    return;
                }
            }
#endif
            lastNetworkDetail = "Received direct realtime Opus audio.";
            return;

        case EventKind::realtimeVideo:
        {
#if NINJAM_HAS_OPUS_CODEC
            realtimeVideoFramesReceived.fetch_add (1, std::memory_order_relaxed);
            if (event.mediaKeyFrame)
                realtimeVideoKeyframeEvents.fetch_add (1, std::memory_order_relaxed);
            const auto format = realtimeVideoFormats.find (event.peerId);
            if (format != realtimeVideoFormats.end())
            {
                queueRealtimeVideoAccessUnitForWebCodecs (
                    event.peerId, event.binary, event.mediaTimestampMicros,
                    event.mediaKeyFrame, format->second.width, format->second.height,
                    format->second.frameRate);
                std::string reason;
                if (! realtimeVideoPresenter.submit (event.peerId, event.binary,
                                                      format->second.width, format->second.height,
                                                      format->second.frameRate,
                                                      event.mediaTimestampMicros, event.mediaKeyFrame,
                                                      &reason)
                    && event.mediaKeyFrame && ! reason.empty())
                {
                    realtimeVideoSubmitFailures.fetch_add (1, std::memory_order_relaxed);
                    lastNetworkError = juce::String::fromUTF8 (reason.c_str());
                }
            }
            else if (event.mediaKeyFrame && ! event.binary.empty()
                     && event.binary.size() <= transport::kMaxVideoEncodedBytes)
            {
                // The control DataChannel is reliable and RTP is independent,
                // so a keyframe can beat its format metadata to us. One
                // bounded keyframe is enough to initialise the decoder after
                // the format message arrives; newer IDRs replace older ones.
                pendingRealtimeVideoKeyframes[event.peerId] = {
                    event.binary,
                    event.mediaTimestampMicros,
                };
            }
#endif
            lastNetworkDetail = "Received direct realtime H.264 video.";
            return;
        }

        case EventKind::realtimeTrackOpened:
            lastNetworkDetail = "Direct realtime RTP tracks opened with "
                              + juce::String::fromUTF8 (event.peerId.c_str()) + ".";
            return;

        case EventKind::peerControl:
        {
            if (parsePayload() && message->getProperty ("type").toString() == "realtime-video-format")
            {
                const auto width = positiveIntegerProperty (*message, "width");
                const auto height = positiveIntegerProperty (*message, "height");
                const auto frameRate = positiveIntegerProperty (*message, "frameRate");
                if (width.has_value() && height.has_value() && frameRate.has_value()
                    && *width >= 16 && *height >= 16 && *width <= 7'680 && *height <= 7'680
                    && (*width & 1u) == 0 && (*height & 1u) == 0 && *frameRate <= 120)
                {
#if NINJAM_HAS_OPUS_CODEC
                    realtimeVideoFormats[event.peerId] = {
                        static_cast<std::uint32_t> (*width),
                        static_cast<std::uint32_t> (*height),
                        static_cast<std::uint32_t> (*frameRate),
                    };
                    realtimeVideoFormatMessages.fetch_add (1, std::memory_order_relaxed);
                    if (const auto pending = pendingRealtimeVideoKeyframes.find (event.peerId);
                        pending != pendingRealtimeVideoKeyframes.end())
                    {
                        queueRealtimeVideoAccessUnitForWebCodecs (
                            event.peerId, pending->second.bytes,
                            pending->second.timestampMicros, true,
                            static_cast<std::uint32_t> (*width),
                            static_cast<std::uint32_t> (*height),
                            static_cast<std::uint32_t> (*frameRate));
                        std::string reason;
                        if (! realtimeVideoPresenter.submit (
                                event.peerId, pending->second.bytes,
                                static_cast<std::uint32_t> (*width),
                                static_cast<std::uint32_t> (*height),
                                static_cast<std::uint32_t> (*frameRate),
                                pending->second.timestampMicros, true, &reason)
                            && ! reason.empty())
                        {
                            realtimeVideoSubmitFailures.fetch_add (1, std::memory_order_relaxed);
                            lastNetworkError = juce::String::fromUTF8 (reason.c_str());
                        }
                        pendingRealtimeVideoKeyframes.erase (pending);
                    }
#endif
                    lastNetworkDetail = "Received direct realtime H.264 format metadata.";
                    return;
                }
            }
            if (event.detail.empty())
                return;
            lastNetworkDetail = juce::String::fromUTF8 (event.detail.c_str());
            return;
        }

        case EventKind::relayAccepted:
        case EventKind::diagnostic:
            if (event.detail.empty())
                return;
            lastNetworkDetail = juce::String::fromUTF8 (event.detail.c_str());
            return;
    }
}

juce::var CompanionEngine::makeResponse (bool ok,
                                         const juce::String& error,
                                         const juce::var& payload)
{
    auto response = makeObject();
    auto& object = objectFor (response);
    object.setProperty ("ok", ok);

    if (error.isNotEmpty())
        object.setProperty ("error", error);

    if (! payload.isVoid())
        object.setProperty ("payload", payload);

    object.setProperty ("state", getState());
    return response;
}

juce::String CompanionEngine::stringProperty (const juce::var& value, const char* name)
{
    if (const auto* object = value.getDynamicObject())
        return object->getProperty (name).toString();

    return {};
}

double CompanionEngine::numberProperty (const juce::var& value, const char* name, double fallback)
{
    if (const auto* object = value.getDynamicObject())
    {
        const auto property = object->getProperty (name);

        if (property.isInt() || property.isInt64() || property.isDouble())
            return static_cast<double> (property);
    }

    return fallback;
}

bool CompanionEngine::isValidRoomId (const juce::String& value)
{
    return isNetworkIdentifier (value);
}

std::int64_t CompanionEngine::roomNowMicros() const noexcept
{
    const auto localNow = wallClockNowMicros();
    if (! hasServerClockOffset.load (std::memory_order_acquire))
        return localNow;

    const auto offset = serverClockOffsetMicros.load (std::memory_order_acquire);
    if (offset > 0 && localNow > std::numeric_limits<std::int64_t>::max() - offset)
        return std::numeric_limits<std::int64_t>::max();
    if (offset < 0 && localNow < std::numeric_limits<std::int64_t>::min() - offset)
        return std::numeric_limits<std::int64_t>::min();
    return localNow + offset;
}

std::uint64_t CompanionEngine::currentIntervalId() const noexcept
{
    return roomClock.intervalIdAtMicros (roomNowMicros());
}

bool CompanionEngine::hasAuthoritativeMetronomeClock() const noexcept
{
    // NINJAM carries its own interval clock; it is authoritative for the
    // metronome while a session is live even though the WebRTC transport
    // was never joined.
    if (ninjamClient != nullptr && ninjamClient->isActive())
    {
        const auto clock = ninjamClient->getClockInfo();
        return clock.valid && clock.bpm > 0 && clock.bpi > 0;
    }

    // A valid provisional clock exists before and during join negotiation to
    // support UI preparation. It must never be treated as musical authority.
    return transport.getStatus().joined && hasAuthoritativeRoomClock && roomClock.isValid();
}

void CompanionEngine::syncMetronomeClock()
{
    if (ninjamClient != nullptr && ninjamClient->isActive())
    {
        syncNinjamMetronomeClock();
        return;
    }

    if (! hasAuthoritativeMetronomeClock())
    {
        // Make the transition to silence immediate on leave/disconnect, but
        // avoid needlessly replacing the callback snapshot every UI poll when
        // it is already disabled.
        if (appliedMetronomeClock.has_value() || audio.getMetronomeStatus().enabled)
            audio.configureMetronome (false, 120.0, 16, 0, roomNowMicros());
        appliedMetronomeClock.reset();
        return;
    }

    const auto& clock = roomClock;
    const auto alreadyApplied = appliedMetronomeClock.has_value()
                             && appliedMetronomeClock->enabled == metronomeEnabled
                             && sameRoomClock (appliedMetronomeClock->clock, clock);
    if (alreadyApplied)
        return;

    audio.configureMetronome (metronomeEnabled,
                              clock.bpm,
                              clock.beatsPerInterval,
                              clock.roomEpochMicros,
                              roomNowMicros());
    appliedMetronomeClock = AppliedMetronomeClock { metronomeEnabled, clock };
}

void CompanionEngine::syncNinjamMetronomeClock()
{
    // NINJAM only stays in time when you play to the very sample clock your
    // intervals are cut on (the reference client renders its metronome in
    // the same loop that captures). A wall-clock reconstruction drifts by
    // up to a block plus UI-poll jitter, so the click is rendered by
    // NinjamClient itself and AudioEngine's metronome stays silent here.
    const auto clock = ninjamClient->getClockInfo();
    const bool valid = clock.valid && clock.bpm > 0 && clock.bpi > 0;
    if (appliedMetronomeClock.has_value() || audio.getMetronomeStatus().enabled)
        audio.configureMetronome (false, 120.0, 16, 0, roomNowMicros());
    appliedMetronomeClock.reset();
    ninjamMetronomeEpochMicros = 0;
    ninjamMetronomeBpm = valid ? clock.bpm : 0;
    ninjamMetronomeBpi = valid ? clock.bpi : 0;
    ninjamClient->setMetronome (valid && metronomeEnabled,
                                audio.getMetronomeStatus().gain);
}

void CompanionEngine::applyDueTimingChange()
{
    if (pendingTimingChange.has_value()
        && roomNowMicros() >= pendingTimingChange->clock.roomEpochMicros)
    {
        roomClock = pendingTimingChange->clock;
        pendingTimingChange.reset();
    }
}

#if NINJAM_HAS_OPUS_CODEC

bool CompanionEngine::startMediaWorker()
{
    if (roomMode == network::NativeSignalingTransport::RoomMode::realtime)
        return startRealtimeMediaWorker();

    if (mediaWorker != nullptr)
        return true;

    if (! roomClock.isValid())
    {
        lastNetworkError = "The room clock is invalid, so media cannot start.";
        return false;
    }

    if (! isNativeIntervalDurationSupported (roomClock))
    {
        lastNetworkError = "The room interval is longer than this companion's 12-second native playout limit.";
        lastNetworkDetail = "Choose BPM and BPI whose interval is no longer than 12 seconds before starting media.";
        return false;
    }

    const auto audioStatus = audio.getStatus();
    if (! audioStatus.running
        || std::abs (audioStatus.sampleRate - static_cast<double> (kIntervalAudioSampleRate)) >= 0.5)
    {
        lastNetworkError = "Select an audio device running at 48 kHz before starting interval media.";
        lastNetworkDetail = "Native Opus interval media requires a 48 kHz ASIO/device clock.";
        return false;
    }

    auto worker = std::make_unique<media::IntervalMediaWorker>();
    media::IntervalMediaWorkerSettings settings;
    settings.audioEngine = &audio;
    settings.initialClock = roomClock;
    settings.captureChannels = 2;
    settings.opusBitrateBps = 96'000;

    // Camera activation is always explicit. Video expectation is learned per
    // remote peer/interval from its manifests, rather than treating a local
    // camera toggle as a reason to mute audio-only musicians.
    settings.enableVideoCapture = cameraCaptureEnabled;
    settings.playoutRequirements.requireAudio = true;
    settings.playoutRequirements.requireVideo = false;
    // Per-peer clocks: each take is mapped onto our own next interval that
    // leaves time to prepare it, so there is no fixed N+2 delay.
    settings.perPeerIntervalClocks = true;
    settings.playoutDelayIntervals = 0;
    settings.playoutPreparationLookaheadMicros = 4'000'000;
    settings.roomNowMicros = [this] { return roomNowMicros(); };
    settings.monotonicNowMicros = [] { return monotonicNowMicros(); };

    settings.callbacks.sendIntervalWire = [this] (std::span<const std::uint8_t> wire,
                                                   std::string* reason)
    {
        // It is normal for a just-created room to have no direct peer yet.
        // Treat that as a deliberate no-op; the next completed interval is
        // independently decodable and will be sent after a DataChannel opens.
        if (transport.getStatus().peerConnectionCount == 0)
            return true;

        const auto sent = transport.sendIntervalToAll (wire, reason);
        return sent != 0;
    };

    settings.callbacks.onRemoteAudio = [this] (media::RemoteAudioPlayout&& plan)
    {
        queueRemoteAudioPlan (std::move (plan));
    };

    // The media worker is the sole decode caller. Its presenter publishes an
    // immutable JPEG snapshot that the WebView can retrieve only through the
    // host's fixed custom-resource path.
    settings.callbacks.onRemoteVideo = [this] (media::RemoteVideoPlayout&& playout)
    {
        const auto peerId = playout.peerId;
        video::RemoteVideoPresenter* presenter = nullptr;
        {
            const std::lock_guard lock { intervalVideoPresentersMutex };
            auto& slot = intervalVideoPresenters[peerId];
            if (slot == nullptr)
                slot = std::make_unique<video::RemoteVideoPresenter>();
            presenter = slot.get();
            focusIntervalPeerId = peerId;
        }
        std::string reason;
        (void) presenter->submit (std::move (playout), &reason);
    };
    settings.callbacks.onPlayoutIssue = [] (const playout::AvPlayoutIssue&) {};
    settings.callbacks.onDiagnostic = [] (std::string_view) {};

    std::string reason;
    if (! worker->configure (std::move (settings), &reason)
        || ! worker->start (&reason))
    {
        lastNetworkError = juce::String::fromUTF8 (reason.c_str());
        lastNetworkDetail = "The native interval media worker could not start.";
        return false;
    }

    mediaWorkerScheduledRevision = roomClock.revision;
    lastQueuedRemoteAudioBoundaryMicros = 0;
    mediaWorker = std::move (worker);
    schedulePendingMediaTiming();
    lastNetworkDetail = "Native Opus interval capture, direct DataChannel delivery, and delayed ASIO playout are active.";
    return true;
}

bool CompanionEngine::startRealtimeMediaWorker()
{
    if (realtimeMediaWorker != nullptr)
        return true;

    const auto audioStatus = audio.getStatus();
    if (! audioStatus.running
        || std::abs (audioStatus.sampleRate - static_cast<double> (opusIntervalSampleRate)) >= 0.5)
    {
        lastNetworkError = "Select an audio device running at 48 kHz before starting realtime media.";
        lastNetworkDetail = "Native realtime Opus uses the same fixed 48 kHz ASIO/device clock.";
        return false;
    }

    auto worker = std::make_unique<media::RealtimeMediaWorker>();
    media::RealtimeMediaWorkerSettings settings;
    settings.audioEngine = &audio;
    settings.captureChannels = 2;
    settings.opusBitrateBps = 96'000;
    settings.callbacks.sendOpusPacket = [this] (std::span<const std::uint8_t> packet,
                                                const std::int64_t timestampMicros,
                                                std::string* reason)
    {
        // The capture timeline remains active when alone in a room, but no
        // bytes are retained or routed until a direct SRTP track is open.
        if (transport.getStatus().peerConnectionCount == 0)
            return true;

        return transport.sendRealtimeAudioToAll (packet, timestampMicros, reason) != 0;
    };
    settings.peerMixGains = [this] { return peerMixGains(); };
    settings.peerMixPans = [this] { return peerMixPans(); };

    std::string reason;
    if (! worker->configure (std::move (settings), &reason) || ! worker->start (&reason))
    {
        lastNetworkError = juce::String::fromUTF8 (reason.c_str());
        lastNetworkDetail = "The native realtime Opus worker could not start.";
        return false;
    }

    realtimeMediaWorker = std::move (worker);
    lastNetworkDetail = "Native realtime Opus capture and direct SRTP delivery are active.";
    return true;
}

bool CompanionEngine::ensureJoinedRoomMedia()
{
    if (roomMode == network::NativeSignalingTransport::RoomMode::realtime)
    {
        if (! startRealtimeMediaWorker())
            return false;

        // A hangout room's webcam stream republishes the owner's camera over
        // this same realtime path. Enable capture once the server marks the
        // stream live instead of requiring a manual camera.start; a running
        // bridge is left alone and the user can still stop capture manually.
        if (! cameraCaptureEnabled && hangoutWebcamStreamOwnedBySelf())
            cameraCaptureEnabled = true;

        // A camera can be started before a room exists for native preview.
        // Once this room is realtime, replace that local-only bridge with the
        // direct H.264/RTP bridge exactly once. Do not restart a bridge that
        // is already publishing direct media on later presence events.
        if (! cameraCaptureEnabled || (cameraBridge != nullptr && ! cameraPreflightActive))
            return true;

        const auto resumeCameraSettings = cameraCaptureSettings;
        if (cameraBridge != nullptr)
        {
            stopCameraBridge();
            cameraCaptureEnabled = true;
            cameraCaptureSettings = resumeCameraSettings;
        }

        juce::String cameraError;
        if (startRealtimeCameraBridge (resumeCameraSettings, &cameraError))
            return true;

        // Losing camera setup must not also lose direct audio. Recreate the
        // audio worker after stopMediaWorker's safe camera-thread join.
        stopMediaWorker();
        cameraCaptureEnabled = false;
        (void) startRealtimeMediaWorker();
        const auto failure = cameraError.isNotEmpty()
            ? cameraError
            : "The native camera worker could not begin direct realtime capture.";
        setCameraCaptureFailure (failure);
        lastNetworkError = failure;
        lastNetworkDetail = "Camera preflight ended; direct audio-only media was restored.";
        return false;
    }

    if (mediaWorker != nullptr)
    {
        schedulePendingMediaTiming();
        return true;
    }

    if (! startMediaWorker())
    {
        // A room can be accepted before its native 48 kHz route is selected.
        // Keep an explicitly requested camera available for local preflight in
        // that state, but do not publish media until the audio worker starts.
        if (cameraCaptureEnabled && cameraBridge == nullptr)
        {
            juce::String cameraError;
            if (! startCameraPreflight (cameraCaptureSettings, &cameraError))
            {
                cameraCaptureEnabled = false;
                const auto failure = cameraError.isNotEmpty()
                    ? cameraError
                    : "The native camera worker could not start for preflight.";
                setCameraCaptureFailure (failure);
                lastNetworkError = failure;
            }
        }
        return false;
    }

    // A user may have started camera preflight before joining, or while an
    // earlier audio-device selection prevented the room worker from starting.
    // Reopen that exact device only after the authoritative room epoch and
    // media worker are both active; never reuse pre-room access units.
    if (! cameraCaptureEnabled || (cameraBridge != nullptr && ! cameraPreflightActive))
        return true;

    const auto resumeCameraSettings = cameraCaptureSettings;
    if (cameraPreflightActive)
    {
        stopCameraBridge();
        cameraCaptureEnabled = true;
        cameraCaptureSettings = resumeCameraSettings;
    }

    juce::String cameraError;
    if (startCameraBridge (resumeCameraSettings, &cameraError))
        return true;

    // Camera failure must not leave interval audio silent. Fall back to a
    // fresh audio-only worker, mirroring the normal room-welcome recovery.
    stopMediaWorker();
    cameraCaptureEnabled = false;
    (void) startMediaWorker();
    const auto failure = cameraError.isNotEmpty()
        ? cameraError
        : "The native camera worker could not resume on the room clock.";
    setCameraCaptureFailure (failure);
    lastNetworkError = failure;
    lastNetworkDetail = "Camera preflight ended; audio-only room media was restored.";
    return false;
}

void CompanionEngine::stopMediaWorker()
{
    // A camera thread may call into IntervalMediaWorker. Join it first so the
    // callback can never observe a destroyed media-worker pointer.
    stopCameraBridge();

    if (mediaWorker != nullptr)
        mediaWorker->stop();

    if (realtimeMediaWorker != nullptr)
        realtimeMediaWorker->stop();

    mediaWorker.reset();
    realtimeMediaWorker.reset();
    mediaWorkerScheduledRevision = 0;
    lastQueuedRemoteAudioBoundaryMicros = 0;
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        remotePeerIntervalMeters.clear();
    }
    {
        const std::lock_guard lock { intervalVideoPresentersMutex };
        intervalVideoPresenters.clear();
        focusIntervalPeerId.clear();
    }
    realtimeVideoPresenter.clear();
    {
        const std::lock_guard lock { realtimeVideoMailboxMutex };
        realtimeVideoMailboxes.clear();
    }
    realtimeVideoMailboxSequence = 0;
    realtimeVideoFormats.clear();
    pendingRealtimeVideoKeyframes.clear();
    lastRealtimeVideoFormatAnnouncementMicros.store (0, std::memory_order_release);
    audio.clearRemotePlayout();
}

transport::CodecKind CompanionEngine::effectiveCaptureCodec() const noexcept
{
    // Interval takes encode with libvpx/VP8 when this build has it; realtime
    // rooms stay on the Media Foundation H.264 MFT because the direct
    // RTP/WebCodecs receiver only decodes H.264.
    return roomMode == network::NativeSignalingTransport::RoomMode::realtime
               || ! vp8IntervalCodecAvailable()
        ? transport::CodecKind::h264
        : transport::CodecKind::vp8;
}

bool CompanionEngine::hangoutWebcamStreamOwnedBySelf() const
{
    if (roomKind != "hangout")
        return false;

    const auto* hangout = roomHangout.getDynamicObject();
    if (hangout == nullptr
        || hangout->getProperty ("streamMode").toString() != "webcam")
        return false;

    const auto active = hangout->getProperty ("streamActive");
    if (! active.isBool() || ! static_cast<bool> (active))
        return false;

    return hangout->getProperty ("ownerPeerId").toString() == peerId;
}

bool CompanionEngine::startCameraPreflight (
    const video::MediaFoundationVideoCaptureSettings& requestedSettings,
    juce::String* error)
{
    // This is a genuine native capture/encode path, not a WebView preview.
    // Before a room exists its complete H.264 access units are deliberately
    // discarded, allowing the musician to grant Windows access and validate
    // the selected device without an audio route or peer transport.
    // Use an independent, bounded local interval clock here. A previously
    // visited room may have a deliberately long BPM/BPI interval, which must
    // never make a hardware preflight unavailable before the next room joins.
    RoomIntervalClock preflightClock;
    preflightClock.roomEpochMicros = roomNowMicros();
    preflightClock.bpm = 120.0;
    preflightClock.beatsPerInterval = 16;
    preflightClock.revision = 1;

    auto bridge = std::make_unique<video::CameraIntervalBridge>();
    video::CameraIntervalBridgeSettings settings;
    auto captureSettings = requestedSettings;
    captureSettings.codec = effectiveCaptureCodec();
    settings.capture = captureSettings;
    settings.initialClock = preflightClock;
    settings.roomNowMicros = [this] { return roomNowMicros(); };
    settings.callbacks.submitAccessUnit = [] (media::H264CaptureAccessUnit&&,
                                              std::string*)
    {
        return true;
    };
    settings.callbacks.submitPreview = [this] (video::MediaFoundationJpegPreviewFrame&& preview)
    {
        publishLocalCameraPreview (std::move (preview));
    };
    if (nativeGpuPreviewAvailable.load (std::memory_order_acquire))
    {
        settings.callbacks.submitGpuPreview = [this] (video::MediaFoundationNv12PreviewFrame&& preview)
        {
            publishNativeGpuPreview (std::move (preview));
        };
    }
    settings.callbacks.onDiagnostic = [] (std::string_view) {};

    std::string reason;
    if (! bridge->start (std::move (settings), &reason))
    {
        if (error != nullptr)
            *error = juce::String::fromUTF8 (reason.c_str());
        return false;
    }

    cameraBridge = std::move (bridge);
    cameraPreflightActive = true;
    cameraBridgeScheduledRevision = preflightClock.revision;
    return true;
}

bool CompanionEngine::startCameraBridge (
    const video::MediaFoundationVideoCaptureSettings& requestedSettings,
    juce::String* error)
{
    if (mediaWorker == nullptr || ! mediaWorker->isRunning())
    {
        if (error != nullptr)
            *error = "The interval media worker is not running.";
        return false;
    }

    auto bridge = std::make_unique<video::CameraIntervalBridge>();
    video::CameraIntervalBridgeSettings settings;
    auto captureSettings = requestedSettings;
    captureSettings.codec = effectiveCaptureCodec();
    settings.capture = captureSettings;
    settings.initialClock = roomClock;
    settings.roomNowMicros = [this] { return roomNowMicros(); };
    settings.callbacks.submitAccessUnit = [this] (media::H264CaptureAccessUnit&& accessUnit,
                                                  std::string* reason)
    {
        if (mediaWorker == nullptr)
        {
            if (reason != nullptr)
                *reason = "The interval media worker is no longer available.";
            return false;
        }

        return mediaWorker->submitH264AccessUnit (std::move (accessUnit), reason);
    };
    settings.callbacks.submitPreview = [this] (video::MediaFoundationJpegPreviewFrame&& preview)
    {
        publishLocalCameraPreview (std::move (preview));
    };
    if (nativeGpuPreviewAvailable.load (std::memory_order_acquire))
    {
        settings.callbacks.submitGpuPreview = [this] (video::MediaFoundationNv12PreviewFrame&& preview)
        {
            publishNativeGpuPreview (std::move (preview));
        };
    }
    settings.callbacks.onDiagnostic = [] (std::string_view) {};

    std::string reason;
    if (! bridge->start (std::move (settings), &reason))
    {
        if (error != nullptr)
            *error = juce::String::fromUTF8 (reason.c_str());
        return false;
    }

    cameraBridge = std::move (bridge);
    cameraPreflightActive = false;
    cameraBridgeScheduledRevision = roomClock.revision;
    schedulePendingMediaTiming();
    return true;
}

bool CompanionEngine::startRealtimeCameraBridge (
    const video::MediaFoundationVideoCaptureSettings& requestedSettings,
    juce::String* error)
{
    if (realtimeMediaWorker == nullptr || ! realtimeMediaWorker->getStatus().running)
    {
        if (error != nullptr)
            *error = "The realtime audio worker is not running.";
        return false;
    }

    // CameraIntervalBridge also owns the proven Media Foundation encoder and
    // bounded native preview route. A short synthetic clock only anchors its
    // local timestamp mapping; realtimePassthrough disables every boundary
    // gate and BPM/BPI keyframe rule.
    RoomIntervalClock localClock;
    localClock.roomEpochMicros = roomNowMicros();
    localClock.bpm = 120.0;
    localClock.beatsPerInterval = 16;
    localClock.revision = 1;

    auto bridge = std::make_unique<video::CameraIntervalBridge>();
    video::CameraIntervalBridgeSettings settings;
    auto captureSettings = requestedSettings;
    captureSettings.codec = effectiveCaptureCodec();
    settings.capture = captureSettings;
    settings.initialClock = localClock;
    settings.realtimePassthrough = true;
    settings.roomNowMicros = [this] { return roomNowMicros(); };
    settings.callbacks.submitAccessUnit = [this] (media::H264CaptureAccessUnit&& accessUnit,
                                                  std::string* reason)
    {
        if (transport.getStatus().peerConnectionCount == 0)
            return true;
        announceRealtimeVideoFormat (accessUnit);

        // Media Foundation commonly exposes SPS/PPS in the output-type
        // sequence header rather than repeating them in every IDR. A direct
        // RTP peer can join after capture starts, so prefix the normalised
        // Annex-B config on independently decodable AUs. This is native media
        // data on the RTP track—not control JSON or a WebView payload.
        std::vector<std::uint8_t> selfDescribingKeyframe;
        std::span<const std::uint8_t> outboundBytes { accessUnit.bytes };
        if (accessUnit.randomAccess && ! accessUnit.codecConfig.empty()
            && accessUnit.codecConfig.size()
                   <= transport::kMaxVideoEncodedBytes - accessUnit.bytes.size())
        {
            selfDescribingKeyframe.reserve (accessUnit.codecConfig.size() + accessUnit.bytes.size());
            selfDescribingKeyframe.insert (selfDescribingKeyframe.end(), accessUnit.codecConfig.begin(),
                                            accessUnit.codecConfig.end());
            selfDescribingKeyframe.insert (selfDescribingKeyframe.end(), accessUnit.bytes.begin(),
                                            accessUnit.bytes.end());
            outboundBytes = selfDescribingKeyframe;
        }

        const auto sent = transport.sendRealtimeVideoToAll (outboundBytes,
                                                            accessUnit.captureRoomPtsMicros,
                                                            accessUnit.randomAccess,
                                                            reason);
        if (sent != 0)
            realtimeVideoAccessUnitsSent.fetch_add (1, std::memory_order_relaxed);
        else
            realtimeVideoSendFailures.fetch_add (1, std::memory_order_relaxed);
        return sent != 0;
    };
    settings.callbacks.submitPreview = [this] (video::MediaFoundationJpegPreviewFrame&& preview)
    {
        publishLocalCameraPreview (std::move (preview));
    };
    if (nativeGpuPreviewAvailable.load (std::memory_order_acquire))
    {
        settings.callbacks.submitGpuPreview = [this] (video::MediaFoundationNv12PreviewFrame&& preview)
        {
            publishNativeGpuPreview (std::move (preview));
        };
    }
    settings.callbacks.onDiagnostic = [] (std::string_view) {};

    std::string reason;
    if (! bridge->start (std::move (settings), &reason))
    {
        if (error != nullptr)
            *error = juce::String::fromUTF8 (reason.c_str());
        return false;
    }

    cameraBridge = std::move (bridge);
    cameraPreflightActive = false;
    cameraBridgeScheduledRevision = 0;
    return true;
}

void CompanionEngine::announceRealtimeVideoFormat (const media::H264CaptureAccessUnit& accessUnit)
{
    if (accessUnit.width < 16 || accessUnit.height < 16 || accessUnit.frameRate == 0
        || ! accessUnit.randomAccess)
        return;

    // Format metadata is a small direct-control message, never a media
    // payload. Repeating it only on IDRs means a newly connected peer can
    // initialize its native decoder before the next independently decodable
    // H.264 access unit without a signalling-server dependency.
    const auto timestamp = accessUnit.captureRoomPtsMicros;
    auto last = lastRealtimeVideoFormatAnnouncementMicros.load (std::memory_order_acquire);
    if (last != 0 && timestamp > last && timestamp - last < 500'000)
        return;
    if (! lastRealtimeVideoFormatAnnouncementMicros.compare_exchange_strong (
            last, timestamp, std::memory_order_acq_rel, std::memory_order_acquire))
        return;

    auto message = makeObject();
    auto& object = objectFor (message);
    object.setProperty ("type", "realtime-video-format");
    object.setProperty ("width", static_cast<int> (accessUnit.width));
    object.setProperty ("height", static_cast<int> (accessUnit.height));
    object.setProperty ("frameRate", static_cast<int> (accessUnit.frameRate));
    std::string reason;
    (void) transport.sendPeerControlToAll (juce::JSON::toString (message, true).toStdString(), &reason);
}

void CompanionEngine::stopCameraBridge()
{
    if (cameraBridge != nullptr)
        cameraBridge->stop();

    cameraBridge.reset();
    clearLocalCameraPreview();
    clearNativeGpuPreview();
    cameraCaptureEnabled = false;
    cameraPreflightActive = false;
    cameraBridgeScheduledRevision = 0;
}

void CompanionEngine::publishLocalCameraPreview (video::MediaFoundationJpegPreviewFrame&& preview)
{
    // The resource callback makes a second bounded copy for WebView2. Reject
    // malformed/oversized camera output before it reaches the shared handoff;
    // this runs on the camera worker and must remain observational only.
    constexpr std::size_t maximumJpegBytes = 1U * 1024U * 1024U;
    constexpr std::uint32_t maximumWidth = 640;
    constexpr std::uint32_t maximumHeight = 360;

    const auto jpegLooksComplete = preview.jpegBytes.size() >= 4
        && preview.jpegBytes[0] == 0xff && preview.jpegBytes[1] == 0xd8
        && preview.jpegBytes[preview.jpegBytes.size() - 2] == 0xff
        && preview.jpegBytes.back() == 0xd9;
    if (! jpegLooksComplete || preview.jpegBytes.size() > maximumJpegBytes
        || preview.width == 0 || preview.height == 0
        || preview.width > maximumWidth || preview.height > maximumHeight)
        return;

    auto snapshot = std::make_shared<LocalCameraPreviewSnapshot>();
    snapshot->generation = nextLocalCameraPreviewGeneration.fetch_add (1, std::memory_order_relaxed) + 1;
    snapshot->captureTimestamp100ns = preview.captureTimestamp100ns;
    snapshot->width = preview.width;
    snapshot->height = preview.height;
    snapshot->jpeg = std::move (preview.jpegBytes);

    std::shared_ptr<const LocalCameraPreviewSnapshot> immutableSnapshot = std::move (snapshot);
    const std::lock_guard lock { localCameraPreviewMutex };
    localCameraPreviewSnapshots.push_back (std::move (immutableSnapshot));
    while (localCameraPreviewSnapshots.size() > maximumLocalCameraPreviewSnapshots)
        localCameraPreviewSnapshots.pop_front();
}

void CompanionEngine::clearLocalCameraPreview()
{
    const std::lock_guard lock { localCameraPreviewMutex };
    localCameraPreviewSnapshots.clear();
}

void CompanionEngine::clearCameraCaptureFailure()
{
    cameraCaptureError.clear();
    cameraCaptureDetail.clear();
}

void CompanionEngine::setCameraCaptureFailure (const juce::String& error,
                                                const juce::String& detail)
{
    cameraCaptureError = error.trim();
    if (cameraCaptureError.isEmpty())
        cameraCaptureError = "Camera capture stopped unexpectedly.";

    cameraCaptureDetail = detail.trim();
    if (cameraCaptureDetail.isEmpty())
        cameraCaptureDetail = cameraCaptureError;
}

void CompanionEngine::schedulePendingMediaTiming()
{
    if (! pendingTimingChange.has_value())
        return;

    if (mediaWorker != nullptr
        && pendingTimingChange->clock.revision > mediaWorkerScheduledRevision)
    {
        std::string reason;
        if (! mediaWorker->scheduleTimingChange (*pendingTimingChange, &reason))
        {
            lastNetworkError = juce::String::fromUTF8 (reason.c_str());
            lastNetworkDetail = "The media worker rejected a future BPM/BPI revision.";
            return;
        }

        mediaWorkerScheduledRevision = pendingTimingChange->clock.revision;
    }

    if (cameraBridge != nullptr
        && pendingTimingChange->clock.revision > cameraBridgeScheduledRevision)
    {
        std::string cameraReason;
        if (! cameraBridge->scheduleTimingChange (*pendingTimingChange, &cameraReason))
        {
            lastNetworkError = juce::String::fromUTF8 (cameraReason.c_str());
            lastNetworkDetail = "The camera worker rejected a future BPM/BPI revision.";
        }
        else
        {
            cameraBridgeScheduledRevision = pendingTimingChange->clock.revision;
        }
    }
}

void CompanionEngine::queueRemoteAudioPlan (media::RemoteAudioPlayout&& plan)
{
    // This callback is made only by IntervalMediaWorker's one worker thread.
    // stopMediaWorker() joins that thread before resetting this state, so no
    // mutex is required around the plan-order marker.
    if (plan.sources.empty() || plan.playoutBoundaryRoomMicros <= 0
        || plan.playoutBoundaryRoomMicros <= lastQueuedRemoteAudioBoundaryMicros)
        return;

    const auto audioStatus = audio.getStatus();
    if (! audioStatus.running
        || std::abs (audioStatus.sampleRate - static_cast<double> (kIntervalAudioSampleRate)) >= 0.5)
    {
        audio.clearRemotePlayout();
        return;
    }

    const auto frames = static_cast<std::size_t> (plan.sources.front().metadata.audioSampleCount);
    if (frames == 0 || frames > static_cast<std::size_t> (std::numeric_limits<int>::max()))
        return;

    for (const auto& source : plan.sources)
    {
        if ((source.channels != 1 && source.channels != 2)
            || source.metadata.audioSampleRate != kIntervalAudioSampleRate
            || source.metadata.audioSampleCount != frames
            || source.interleavedPcm.size() != frames * source.channels)
            return;
    }

    // Mix before crossing the native FIFO boundary. A common divisor keeps a
    // room with several peers from summing into immediate digital clipping;
    // individual peer gain/solo controls can be layered on this worker-side
    // mix later without changing the audio callback.
    std::vector<float> left (frames, 0.0f);
    std::vector<float> right (frames, 0.0f);
    struct IntervalPeak
    {
        std::string peerId;
        float peak = 0.0f;
        RemotePeerIntervalMeter::Envelope envelope;
    };
    std::vector<IntervalPeak> sourcePeaks;
    sourcePeaks.reserve (plan.sources.size());
    const auto mixGains = peerMixGains();
    const auto mixPans = peerMixPans();
    const auto gain = 1.0f / static_cast<float> (plan.sources.size());
    for (const auto& source : plan.sources)
    {
        const auto sourceGain = ninjam::peerMixGainFor (mixGains, source.peerId);
        const auto effectiveGain = gain * sourceGain;
        const auto panIterator = mixPans.find (source.peerId);
        float panLeft = 1.0f, panRight = 1.0f;
        ninjam::panToBalanceGains (panIterator != mixPans.end() ? panIterator->second : 0.0f,
                                   panLeft, panRight);
        auto peak = 0.0f;
        RemotePeerIntervalMeter::Envelope envelope;
        envelope.boundaryRoomMicros = plan.playoutBoundaryRoomMicros;
        envelope.durationMicros = static_cast<std::int64_t> (frames) * 1'000'000
                                / static_cast<std::int64_t> (kIntervalAudioSampleRate);
        envelope.peaks.assign ((frames + kPeerMeterWindowFrames - 1) / kPeerMeterWindowFrames, 0.0f);
        for (std::size_t frame = 0; frame < frames; ++frame)
        {
            const auto sourceOffset = frame * source.channels;
            const auto leftSample = source.interleavedPcm[sourceOffset];
            const auto rightSample = source.interleavedPcm[source.channels == 1 ? sourceOffset
                                                                                  : sourceOffset + 1];
            peak = juce::jmax (peak, std::abs (leftSample));
            peak = juce::jmax (peak, std::abs (rightSample));
            left[frame] += leftSample * effectiveGain * panLeft;
            right[frame] += rightSample * effectiveGain * panRight;
            auto& window = envelope.peaks[frame / kPeerMeterWindowFrames];
            window = juce::jmax (window, juce::jmax (std::abs (leftSample), std::abs (rightSample)) * sourceGain);
        }
        sourcePeaks.push_back ({ source.peerId, peak, std::move (envelope) });
    }

    const auto now = roomNowMicros();
    const auto microsUntilBoundary = plan.playoutBoundaryRoomMicros - now;
    if (microsUntilBoundary < 0)
        return;

    const auto desiredSamples = static_cast<long double> (microsUntilBoundary)
                              * static_cast<long double> (kIntervalAudioSampleRate)
                              / 1'000'000.0L;
    if (desiredSamples > static_cast<long double> (std::numeric_limits<int>::max()))
        return;

    const auto targetQueuedSamples = static_cast<int> (std::llround (desiredSamples));
    const auto alreadyQueuedSamples = juce::jmax (0, audioStatus.queuedRemotePlayoutSamples);
    // The worker observes the SPSC output ring between ASIO callbacks. The
    // ready count can therefore be ahead of the room-clock target by one or
    // two device blocks even when consecutive interval plans are perfectly
    // ordered. Dropping the entire next take in that normal race produced the
    // audible every-other-interval failure. Preserve continuity for that
    // bounded amount; only reject a material overlap, which would really
    // mean an out-of-order plan cannot fit in the sequential FIFO.
    const auto handoffToleranceSamples = juce::jmax (
        960, 2 * juce::jmax (1, audioStatus.blockSize)); // at least 20 ms at 48 kHz
    if (alreadyQueuedSamples > targetQueuedSamples
        && alreadyQueuedSamples - targetQueuedSamples > handoffToleranceSamples)
    {
        // A plan arriving out of order cannot be inserted into a sequential
        // FIFO without moving an already-scheduled interval. Drop it rather
        // than presenting it at the wrong musical boundary.
        return;
    }

    const auto silenceSamples = juce::jmax (0, targetQueuedSamples - alreadyQueuedSamples);
    if (silenceSamples > 0)
    {
        const auto writtenSilence = audio.queueRemotePlayoutSilence (silenceSamples);
        if (writtenSilence.samplesQueued != silenceSamples)
        {
            audio.clearRemotePlayout();
            return;
        }
    }

    const std::array<const float*, 2> planar { left.data(), right.data() };
    const auto writtenAudio = audio.queueRemotePlayout (planar.data(), 2,
                                                         static_cast<int> (frames));
    if (writtenAudio.samplesQueued != static_cast<int> (frames))
    {
        audio.clearRemotePlayout();
        return;
    }

    lastQueuedRemoteAudioBoundaryMicros = plan.playoutBoundaryRoomMicros;
    {
        const std::lock_guard lock { remotePeerIntervalMetersMutex };
        for (const auto& source : sourcePeaks)
        {
            if (source.peerId.empty())
                continue;

            auto& meter = remotePeerIntervalMeters[source.peerId];
            meter.peak = source.peak;
            meter.envelopes.push_back (source.envelope);
            while (meter.envelopes.size() > 3)
                meter.envelopes.pop_front();
            ++meter.releasedIntervals;
            meter.lastIntervalId = plan.intervalId;
        }
    }
}

#endif // NINJAM_HAS_OPUS_CODEC

} // namespace ninjam
