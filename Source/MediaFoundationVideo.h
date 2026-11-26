#pragma once

#include "AvIntervalPayload.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ninjam::video
{

// This file deliberately keeps the camera and H.264 work on a dedicated
// non-real-time worker. It never opens a camera merely because the companion
// starts or the device list is queried: MediaFoundationH264Capture::start()
// is the only operation which activates a camera.
//
// Camera timestamps are Media Foundation's 100 ns device/media timeline, not
// room time. The interval worker must establish a capture-to-room clock
// mapping, request a keyframe ahead of a room boundary, and label that first
// keyframe with the interval boundary before passing it to
// VideoIntervalEncodePipeline. This prevents an unrelated camera clock from
// silently becoming the room authority.

enum class MediaFoundationVideoError : std::uint8_t
{
    none,
    unsupportedPlatform,
    invalidSettings,
    alreadyRunning,
    notRunning,
    wrongThread,
    mediaFoundationStartupFailed,
    deviceEnumerationFailed,
    requestedDeviceNotFound,
    cameraActivationFailed,
    sourceReaderCreationFailed,
    sourceFormatFailed,
    h264EncoderUnavailable,
    h264EncoderConfigurationFailed,
    h264DecoderUnavailable,
    h264DecoderConfigurationFailed,
    captureReadFailed,
    encoderInputFailed,
    encoderOutputFailed,
    decoderInputFailed,
    decoderOutputFailed,
    accessUnitTooLarge,
    invalidAccessUnit,
};

[[nodiscard]] const char* describeMediaFoundationVideoError (
    MediaFoundationVideoError error) noexcept;

struct MediaFoundationVideoResult
{
    MediaFoundationVideoError error = MediaFoundationVideoError::none;
    // The HRESULT is preserved as an integer for the UI/log bridge without
    // leaking Windows SDK types through this portable-facing header.
    std::int32_t nativeError = 0;
    std::string detail;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == MediaFoundationVideoError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
};

struct MediaFoundationCameraDevice
{
    // The symbolic link is stable enough to persist as a user-selected camera
    // identifier. It is a Windows device path, so retain it as UTF-16 rather
    // than lossy-converting it for the WebView boundary.
    std::wstring symbolicLink;
    std::wstring friendlyName;
};

// A mode verified against the selected camera's Media Foundation source-reader
// path. It remains descriptive: final capture still asks the source reader to
// negotiate NV12 and reports the actual result.
struct MediaFoundationCameraMode
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;

    [[nodiscard]] bool isValid() const noexcept
    {
        // Retain only formats within the native interval capture and
        // presentation pipeline's established bounds.
        return width >= 16 && height >= 16
            && width <= 7'680 && height <= 7'680
            && (width % 2u) == 0 && (height % 2u) == 0
            && frameRate >= 1 && frameRate <= 120;
    }
};

// A small, native-only JPEG preview is deliberately produced from the NV12
// source sample, before it enters the H.264 encoder.  This lets the companion
// prove that Windows has opened the selected camera during an offline
// preflight, without giving the embedded page a MediaStream or camera
// permission.  It is optional and bounded independently from interval video.
struct MediaFoundationJpegPreviewSettings
{
    bool enabled = false;
    std::uint32_t maxWidth = 640;
    std::uint32_t maxHeight = 360;
    // This is deliberately capped below a 30 fps capture rate so the native
    // JPEG feedback route stays observational. 20 fps is noticeably smoother
    // for framing and movement without turning preview encoding into a second
    // full-rate video pipeline.
    std::uint32_t maxFrameRate = 20;
    std::uint32_t jpegQuality = 78; // Windows Imaging Component scale: 1..100.
    std::size_t maxJpegBytes = 1 * 1024 * 1024;

    [[nodiscard]] bool isValid() const noexcept;
};

// The bytes are owned by native code until a bounded resource provider makes
// a copy for WebView2.  The browser never receives a camera object, raw NV12,
// an H.264 access unit, or a filesystem path.
struct MediaFoundationJpegPreviewFrame
{
    std::int64_t captureTimestamp100ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> jpegBytes;
};

// A native-only packed NV12 snapshot for the optional Direct3D preview
// surface. Unlike MediaFoundationJpegPreviewFrame, these bytes are never
// exposed to WebView2 or a browser resource route. `nv12Bytes` is tightly
// packed: the Y plane is width * height bytes followed by the interleaved UV
// plane, with a row pitch of exactly width for both planes.
struct MediaFoundationNv12PreviewFrame
{
    std::uint64_t generation = 0;
    std::int64_t captureTimestamp100ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> nv12Bytes;
};

// The D3D11 renderer owns the presentation work. The capture worker only
// makes a bounded, best-effort packed copy into the latest-frame mailbox.
// This avoids an unbounded producer queue or a graphics call on the camera
// worker. The default admits up to 1440p (about 5.3 MiB) but intentionally
// leaves 4K on the JPEG fallback path until a zero-copy source-reader route
// is implemented.
struct MediaFoundationNv12PreviewSettings
{
    bool enabled = false;
    std::uint32_t maxFrameRate = 30;
    std::size_t maxFrameBytes = 8 * 1024 * 1024;

    [[nodiscard]] bool isValid() const noexcept;
};

struct MediaFoundationVideoCaptureSettings
{
    // Empty chooses the system's first enumerated video-capture device only
    // after the user has explicitly requested capture start.
    std::wstring cameraSymbolicLink;
    std::uint32_t width = 1'280;
    std::uint32_t height = 720;
    std::uint32_t frameRate = 15;
    std::uint32_t targetBitrateBitsPerSecond = 1'500'000;
    std::size_t maxEncodedAccessUnitBytes = 4 * 1024 * 1024;
    // Interval capture may select VP8 (libvpx) instead of the Media
    // Foundation H.264 MFT. Realtime capture always stays on H.264 because
    // the direct RTP/WebCodecs receiver path only decodes that stream.
    transport::CodecKind codec = transport::CodecKind::h264;
    MediaFoundationJpegPreviewSettings localPreview;
    MediaFoundationNv12PreviewSettings nativePreview;

    [[nodiscard]] bool isValid() const noexcept;
};

// The capture path tries a Windows hardware H.264 MFT first. Hardware MFTs
// are asynchronous, so a value of `hardware` means the event-driven encoder
// pump has been configured and also proved it can accept boundary keyframe
// requests. `software` is the established synchronous Media Foundation
// fallback. The enum stays platform-neutral for UI/status consumers.
enum class H264EncoderKind : std::uint8_t
{
    none,
    hardware,
    software,
    // Interval-only libvpx/VP8 path. The enum name is historical; `vp8`
    // means no Media Foundation transform is involved at all.
    vp8,
};

struct MediaFoundationVideoCaptureStatus
{
    bool running = false;
    bool keyframeRequestSupported = false;
    H264EncoderKind encoderKind = H264EncoderKind::none;
    // Retained for existing callers. It is true exactly when encoderKind is
    // software; hardware MFTs always use the asynchronous event pump.
    bool usingSynchronousEncoder = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;
    std::uint64_t capturedSourceSamples = 0;
    std::uint64_t emittedAccessUnits = 0;
    std::uint64_t droppedAccessUnits = 0;
    std::uint64_t forcedKeyframeRequests = 0;
    std::uint64_t rejectedKeyframeRequests = 0;
    std::uint64_t emittedPreviewFrames = 0;
    std::uint64_t droppedPreviewFrames = 0;
    std::uint64_t emittedNativePreviewFrames = 0;
    std::uint64_t droppedNativePreviewFrames = 0;
    std::int32_t lastNativeError = 0;
};

// A complete encoded H.264 access unit. `bytes` retains the MFT output form
// (normally Annex-B on the in-box encoder). `codecConfig` is an
// AVCDecoderConfigurationRecord or Annex-B SPS/PPS block and is attached to
// every random-access frame when known, allowing the interval pipeline to make
// an independently decodable NJVU interval without relying on an earlier one.
struct CapturedH264AccessUnit
{
    std::int64_t captureTimestamp100ns = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    // Identifies the elementary stream inside `bytes`. VP8 interval capture
    // reuses this struct; the name is historical.
    transport::CodecKind codec = transport::CodecKind::h264;
    std::vector<std::uint8_t> bytes;
    std::vector<std::uint8_t> codecConfig;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;
};

struct MediaFoundationCaptureReadResult
{
    MediaFoundationVideoResult result;
    bool hasAccessUnit = false;
    CapturedH264AccessUnit accessUnit;
    // A preview can accompany an access unit, or arrive while the encoder is
    // still buffering one. It is intentionally optional: a JPEG conversion
    // failure must never stop native capture or interval encoding.
    bool hasPreviewFrame = false;
    MediaFoundationJpegPreviewFrame previewFrame;
    // The native D3D preview has a separate, bounded raw-NV12 handoff. It is
    // never sent to the WebView and can coexist with a delayed encoder AU.
    bool hasNativePreviewFrame = false;
    MediaFoundationNv12PreviewFrame nativePreviewFrame;
};

// Threading contract:
// - enumerateCameraDevices() is independent and does not activate a camera.
// - enumerateCameraModes() briefly activates a user-selected camera on an MTA
//   worker to inspect/test its media types, then immediately shuts it down.
//   It must only be called in response to an explicit UI request.
// - start(), readNext(), and stop() run on one dedicated capture worker.
// - requestKeyFrame() is thread-safe and may be called by the interval clock
//   thread. The request applies to the next encoder input sample; callers must
//   issue it slightly before a room interval boundary.
//
// Startup first attempts an asynchronous hardware H.264 MFT, using a bounded
// NeedInput/HaveOutput pump on this same dedicated capture worker. It accepts
// that path only after format and boundary-keyframe checks succeed; the
// established synchronous software MFT is the automatic fallback. The bridge
// still validates real random-access output before assigning an interval
// boundary, so hardware latency never becomes a room-clock authority.
class MediaFoundationH264Capture final
{
public:
    // Public only so the translation unit's Media Foundation helper routines
    // can name the incomplete pimpl type; callers cannot construct or inspect
    // it because its definition remains private to MediaFoundationVideo.cpp.
    struct Impl;

    MediaFoundationH264Capture();
    ~MediaFoundationH264Capture();

    MediaFoundationH264Capture(const MediaFoundationH264Capture&) = delete;
    MediaFoundationH264Capture& operator= (const MediaFoundationH264Capture&) = delete;

    [[nodiscard]] static MediaFoundationVideoResult enumerateCameraDevices (
        std::vector<MediaFoundationCameraDevice>& devices);

    [[nodiscard]] static MediaFoundationVideoResult enumerateCameraModes (
        const std::wstring& cameraSymbolicLink,
        std::vector<MediaFoundationCameraMode>& modes);

    [[nodiscard]] MediaFoundationVideoResult start (
        const MediaFoundationVideoCaptureSettings& settings = {});
    void stop() noexcept;

    // This is a blocking source-reader operation and must never be called from
    // JUCE's audio callback or the WebView/UI thread. A successful result with
    // hasAccessUnit=false simply means the encoder is buffering a frame.
    [[nodiscard]] MediaFoundationCaptureReadResult readNext();

    void requestKeyFrame() noexcept;
    [[nodiscard]] MediaFoundationVideoCaptureStatus getStatus() const noexcept;
    [[nodiscard]] bool isRunning() const noexcept;

private:
    std::unique_ptr<Impl> impl;
};

struct MediaFoundationH264DecoderSettings
{
    std::uint32_t width = 1'280;
    std::uint32_t height = 720;
    std::uint32_t frameRate = 15;
    std::size_t maxDecodedFrameBytes = 8 * 1024 * 1024;

    [[nodiscard]] bool isValid() const noexcept;
};

// Raw NV12 output from the native decoder. This is deliberately not pushed
// into a WebView directly: the presentation layer is responsible for
// conversion/upload on its own graphics/UI path. PTS remains relative to the
// interval caller's input timeline in 100 ns units.
struct DecodedNv12VideoFrame
{
    std::int64_t timestamp100ns = 0;
    std::uint32_t durationMicros = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    // Bytes per luma row. It can exceed width when the decoder's output has
    // alignment padding, so a presenter must not assume tightly packed rows.
    std::int32_t stride = 0;
    std::vector<std::uint8_t> nv12;
};

// A decoder consumes the owned bytes from a received NJVU access unit after
// IntervalReceivePipeline has authenticated/reassembled it. Call configure()
// when the interval's codecConfig changes, then decode() in access-unit order.
// Like capture, all transform operations are confined to one video worker.
class MediaFoundationH264Decoder final
{
public:
    struct Impl;

    MediaFoundationH264Decoder();
    ~MediaFoundationH264Decoder();

    MediaFoundationH264Decoder(const MediaFoundationH264Decoder&) = delete;
    MediaFoundationH264Decoder& operator= (const MediaFoundationH264Decoder&) = delete;

    [[nodiscard]] MediaFoundationVideoResult configure (
        const MediaFoundationH264DecoderSettings& settings,
        std::span<const std::uint8_t> codecConfig);
    void reset() noexcept;

    [[nodiscard]] MediaFoundationVideoResult decode (
        const transport::VideoAccessUnitView& accessUnit,
        std::vector<DecodedNv12VideoFrame>& completedFrames);

    // Completes one independently decodable interval. Some H.264 transforms
    // retain reordered/B frames until they are told that no more input will
    // arrive, so callers must finish() after the final access unit before
    // publishing an interval presentation. Like decode(), this is confined to
    // the transform's owner worker thread and appends every final frame it
    // can drain to `completedFrames`.
    [[nodiscard]] MediaFoundationVideoResult finish (
        std::vector<DecodedNv12VideoFrame>& completedFrames);

    [[nodiscard]] bool isConfigured() const noexcept;

private:
    std::unique_ptr<Impl> impl;
};

} // namespace ninjam::video
