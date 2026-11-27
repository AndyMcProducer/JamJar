// FFmpeg (libav*) implementation of the camera capture + H.264 decode API
// declared in MediaFoundationVideo.h. The class and struct names are
// historical: this backend is platform-neutral and replaces the Windows
// Media Foundation path wherever it is compiled in. CMake selects this file
// instead of MediaFoundationVideo.cpp when FFmpeg libraries are available.
//
// GPU acceleration is used where the local driver stack exposes it:
//   encode: h264_nvenc / h264_amf / h264_qsv / h264_videotoolbox /
//           h264_vaapi / h264_mf, then libopenh264 (BSD) as software fallback.
//   decode: AV_HWDEVICE hwaccel (D3D11VA/CUDA/VAAPI/VideoToolbox) with a
//           software h264 decoder fallback.
// VP8 interval capture keeps using libvpx through Vp8IntervalCodec exactly
// like the Media Foundation backend did.

#include "MediaFoundationVideo.h"
#include "Vp8IntervalCodec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <memory>
#include <span>
#include <vector>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <objbase.h>
#endif

#if !defined(_WIN32)
 #include <codecvt>
 #include <locale>
#endif

namespace ninjam::video
{

namespace
{

constexpr std::uint32_t kMinimumDimension = 16;
constexpr std::uint32_t kMaximumDimension = 7'680;
constexpr std::uint32_t kMinimumFrameRate = 1;
constexpr std::uint32_t kMaximumFrameRate = 120;
constexpr std::uint32_t kMinimumBitrate = 64'000;
constexpr std::uint32_t kMaximumBitrate = 50'000'000;
constexpr std::size_t kMinimumEncodedAccessUnitBytes = 4 * 1024;
constexpr std::uint32_t kMinimumPreviewFrameRate = 1;
constexpr std::uint32_t kMaximumPreviewFrameRate = 20;
constexpr std::uint32_t kMinimumPreviewDimension = 16;
constexpr std::uint32_t kMaximumPreviewDimension = 1'920;
constexpr std::uint32_t kMinimumPreviewJpegQuality = 1;
constexpr std::uint32_t kMaximumPreviewJpegQuality = 100;
constexpr std::size_t kMinimumPreviewJpegBytes = 1 * 1024;
constexpr std::size_t kMaximumPreviewJpegBytes = 4 * 1024 * 1024;
constexpr std::size_t kMaximumPreviewRgbBytes = 16 * 1024 * 1024;
constexpr std::uint32_t kMaximumNativePreviewFrameRate = 30;
constexpr std::size_t kMinimumNativePreviewFrameBytes = 4 * 1024;
constexpr std::size_t kMaximumNativePreviewFrameBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaximumDecoderOutputBuffersPerInput = 32;
constexpr std::size_t kMaximumDecoderIntervalDrainOutputs = 2048;
constexpr std::size_t kMaximumEncoderOutputPacketsPerInput = 32;
constexpr std::size_t kMaximumCameraReadAttempts = 64;

[[nodiscard]] bool validDimensions (std::uint32_t width, std::uint32_t height) noexcept
{
    return width >= kMinimumDimension && height >= kMinimumDimension
        && width <= kMaximumDimension && height <= kMaximumDimension
        && (width % 2u) == 0 && (height % 2u) == 0;
}

[[nodiscard]] std::uint32_t safeDurationMicros (std::int64_t duration100ns,
                                                 std::uint32_t fallbackFrameRate) noexcept
{
    constexpr std::int64_t ticksPerMicrosecond = 10;
    constexpr std::int64_t ticksPerSecond = 10'000'000;

    if (duration100ns <= 0 && fallbackFrameRate != 0)
        duration100ns = ticksPerSecond / static_cast<std::int64_t> (fallbackFrameRate);

    if (duration100ns <= 0)
        return 1;

    const auto micros = (duration100ns + ticksPerMicrosecond - 1) / ticksPerMicrosecond;
    return micros > static_cast<std::int64_t> (std::numeric_limits<std::uint32_t>::max())
        ? std::numeric_limits<std::uint32_t>::max()
        : static_cast<std::uint32_t> (std::max<std::int64_t> (1, micros));
}

[[nodiscard]] MediaFoundationVideoResult makeFailure (MediaFoundationVideoError error,
                                                       std::int32_t nativeError,
                                                       std::string detail)
{
    MediaFoundationVideoResult result;
    result.error = error;
    result.nativeError = nativeError;
    result.detail = std::move (detail);
    return result;
}

[[nodiscard]] MediaFoundationVideoResult makeFfmpegFailure (MediaFoundationVideoError error,
                                                             int avError,
                                                             std::string detail)
{
    char message[AV_ERROR_MAX_STRING_SIZE] {};
    if (avError < 0)
        av_strerror (avError, message, sizeof (message));

    if (detail.empty() && message[0] != '\0')
        detail = message;
    else if (! detail.empty() && message[0] != '\0')
        detail += " (" + std::string { message } + ")";

    return makeFailure (error, avError, detail);
}

[[nodiscard]] MediaFoundationVideoResult makeSuccess()
{
    return {};
}

[[nodiscard]] std::string ffmpegErrorText (int avError)
{
    char message[AV_ERROR_MAX_STRING_SIZE] {};
    if (avError < 0)
        av_strerror (avError, message, sizeof (message));
    return message;
}

// ---------------------------------------------------------------------------
// String conversion helpers. Device identifiers stay UTF-8 inside FFmpeg;
// the public API keeps the historical std::wstring fields.
// ---------------------------------------------------------------------------

[[nodiscard]] std::wstring utf8ToWide (const std::string& text)
{
    if (text.empty())
        return {};

#if defined(_WIN32)
    const int length = MultiByteToWideChar (CP_UTF8, 0, text.data(),
                                            static_cast<int> (text.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide (static_cast<std::size_t> (length), L'\0');
    MultiByteToWideChar (CP_UTF8, 0, text.data(), static_cast<int> (text.size()),
                         wide.data(), length);
    return wide;
#else
    try
    {
        std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
        return converter.from_bytes (text);
    }
    catch (...)
    {
        std::wstring wide;
        wide.reserve (text.size());
        for (const char ch : text)
            wide.push_back (static_cast<wchar_t> (static_cast<unsigned char> (ch)));
        return wide;
    }
#endif
}

[[nodiscard]] std::string wideToUtf8 (const std::wstring& text)
{
    if (text.empty())
        return {};

#if defined(_WIN32)
    const int length = WideCharToMultiByte (CP_UTF8, 0, text.data(),
                                            static_cast<int> (text.size()), nullptr, 0,
                                            nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string utf8 (static_cast<std::size_t> (length), '\0');
    WideCharToMultiByte (CP_UTF8, 0, text.data(), static_cast<int> (text.size()),
                         utf8.data(), length, nullptr, nullptr);
    return utf8;
#else
    try
    {
        std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
        return converter.to_bytes (text);
    }
    catch (...)
    {
        std::string utf8;
        utf8.reserve (text.size());
        for (const wchar_t ch : text)
            utf8.push_back (static_cast<char> (ch & 0x7f));
        return utf8;
    }
#endif
}

// ---------------------------------------------------------------------------
// H.264 Annex-B / length-prefixed helpers. These mirror the normalisation the
// Media Foundation backend performed so cross-peer payloads keep a single
// framing contract regardless of which backend produced them.
// ---------------------------------------------------------------------------

[[nodiscard]] bool startsWithStartCode (std::span<const std::uint8_t> bytes,
                                         std::size_t offset,
                                         std::size_t& startCodeBytes) noexcept
{
    if (offset + 3 > bytes.size() || bytes[offset] != 0 || bytes[offset + 1] != 0)
        return false;

    if (bytes[offset + 2] == 1)
    {
        startCodeBytes = 3;
        return true;
    }

    if (offset + 4 <= bytes.size() && bytes[offset + 2] == 0 && bytes[offset + 3] == 1)
    {
        startCodeBytes = 4;
        return true;
    }

    return false;
}

[[nodiscard]] bool appendAnnexBNal (std::vector<std::uint8_t>& destination,
                                    std::span<const std::uint8_t> nal)
{
    constexpr std::array<std::uint8_t, 4> startCode { 0, 0, 0, 1 };
    if (nal.empty() || destination.size() > transport::kMaximumVideoCodecConfigBytes
        || startCode.size() > transport::kMaximumVideoCodecConfigBytes - destination.size()
        || nal.size() > transport::kMaximumVideoCodecConfigBytes - destination.size()
            - startCode.size())
        return false;

    destination.insert (destination.end(), startCode.begin(), startCode.end());
    destination.insert (destination.end(), nal.begin(), nal.end());
    return destination.size() <= transport::kMaximumVideoCodecConfigBytes;
}

[[nodiscard]] bool convertLengthPrefixedAccessUnitToAnnexB (
    std::span<const std::uint8_t> input,
    const std::size_t lengthBytes,
    std::vector<std::uint8_t>& output)
{
    if (lengthBytes == 0 || lengthBytes > 4 || input.empty())
        return false;

    std::vector<std::uint8_t> converted;
    converted.reserve (input.size() + input.size() / std::max<std::size_t> (1, lengthBytes));
    std::size_t offset = 0;
    while (offset < input.size())
    {
        if (input.size() - offset < lengthBytes)
            return false;

        std::size_t nalBytes = 0;
        for (std::size_t byte = 0; byte < lengthBytes; ++byte)
            nalBytes = (nalBytes << 8u) | input[offset + byte];
        offset += lengthBytes;
        if (nalBytes == 0 || nalBytes > input.size() - offset)
            return false;

        constexpr std::array<std::uint8_t, 4> startCode { 0, 0, 0, 1 };
        if (converted.size() > std::numeric_limits<std::size_t>::max() - startCode.size() - nalBytes)
            return false;
        converted.insert (converted.end(), startCode.begin(), startCode.end());
        converted.insert (converted.end(), input.begin() + static_cast<std::ptrdiff_t> (offset),
                          input.begin() + static_cast<std::ptrdiff_t> (offset + nalBytes));
        offset += nalBytes;
    }

    if (converted.empty())
        return false;
    output = std::move (converted);
    return true;
}

[[nodiscard]] bool looksLikeAnnexBAccessUnit (
    std::span<const std::uint8_t> bytes) noexcept
{
    std::size_t firstStartCodeBytes = 0;
    if (! startsWithStartCode (bytes, 0, firstStartCodeBytes)
        || firstStartCodeBytes >= bytes.size())
        return false;

    std::size_t offset = firstStartCodeBytes;
    while (offset < bytes.size())
    {
        std::size_t next = offset;
        while (next < bytes.size())
        {
            std::size_t nextStartCodeBytes = 0;
            if (startsWithStartCode (bytes, next, nextStartCodeBytes))
                break;
            ++next;
        }
        if (next == offset)
            return false;
        if (next == bytes.size())
            return true;

        std::size_t nextStartCodeBytes = 0;
        if (! startsWithStartCode (bytes, next, nextStartCodeBytes))
            return false;
        offset = next + nextStartCodeBytes;
    }

    return false;
}

[[nodiscard]] bool normaliseH264AccessUnitToAnnexB (
    std::vector<std::uint8_t>& bytes,
    const std::uint8_t advertisedLengthPrefixBytes)
{
    if (advertisedLengthPrefixBytes != 0)
    {
        std::vector<std::uint8_t> converted;
        if (convertLengthPrefixedAccessUnitToAnnexB (bytes, advertisedLengthPrefixBytes,
                                                     converted))
        {
            bytes = std::move (converted);
            return true;
        }

        return looksLikeAnnexBAccessUnit (bytes);
    }

    if (looksLikeAnnexBAccessUnit (bytes))
        return true;

    for (const auto lengthBytes : { std::size_t { 4 }, std::size_t { 3 },
                                    std::size_t { 2 }, std::size_t { 1 } })
    {
        std::vector<std::uint8_t> converted;
        if (convertLengthPrefixedAccessUnitToAnnexB (bytes, lengthBytes, converted))
        {
            bytes = std::move (converted);
            return true;
        }
    }

    return false;
}

[[nodiscard]] std::vector<std::uint8_t> normaliseH264CodecConfig (
    std::span<const std::uint8_t> config)
{
    // AVCDecoderConfigurationRecord (ISO/IEC 14496-15) -> Annex-B SPS/PPS.
    if (config.size() < 7 || config[0] != 1)
        return { config.begin(), config.end() };

    std::size_t offset = 5;
    const auto sequenceParameterSetCount = static_cast<std::size_t> (config[offset] & 0x1fu);
    ++offset;
    std::vector<std::uint8_t> result;
    for (std::size_t index = 0; index < sequenceParameterSetCount; ++index)
    {
        if (config.size() - offset < 2)
            return { config.begin(), config.end() };
        const auto bytes = static_cast<std::size_t> (config[offset] << 8u | config[offset + 1]);
        offset += 2;
        if (bytes == 0 || bytes > config.size() - offset
            || ! appendAnnexBNal (result, config.subspan (offset, bytes)))
            return { config.begin(), config.end() };
        offset += bytes;
    }

    if (offset >= config.size())
        return { config.begin(), config.end() };
    const auto pictureParameterSetCount = static_cast<std::size_t> (config[offset]);
    ++offset;
    for (std::size_t index = 0; index < pictureParameterSetCount; ++index)
    {
        if (config.size() - offset < 2)
            return { config.begin(), config.end() };
        const auto bytes = static_cast<std::size_t> (config[offset] << 8u | config[offset + 1]);
        offset += 2;
        if (bytes == 0 || bytes > config.size() - offset
            || ! appendAnnexBNal (result, config.subspan (offset, bytes)))
            return { config.begin(), config.end() };
        offset += bytes;
    }

    return result.empty() ? std::vector<std::uint8_t> { config.begin(), config.end() }
                          : result;
}

[[nodiscard]] std::uint8_t h264NalLengthPrefixBytes (
    std::span<const std::uint8_t> config) noexcept
{
    if (config.size() < 5 || config[0] != 1)
        return 0;

    return static_cast<std::uint8_t> ((config[4] & 0x03u) + 1u);
}

[[nodiscard]] bool extractAnnexBParameterSetsInto (
    std::span<const std::uint8_t> bytes,
    std::vector<std::uint8_t>& result)
{
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        std::size_t startCodeBytes = 0;
        if (! startsWithStartCode (bytes, index, startCodeBytes))
            continue;

        const auto nalOffset = index + startCodeBytes;
        if (nalOffset >= bytes.size())
            break;

        const auto nalType = bytes[nalOffset] & 0x1fu;
        std::size_t next = nalOffset;
        while (next < bytes.size())
        {
            std::size_t nextStartCodeBytes = 0;
            if (startsWithStartCode (bytes, next, nextStartCodeBytes))
                break;
            ++next;
        }

        if (nalType == 7u || nalType == 8u)
        {
            if (! appendAnnexBNal (result, bytes.subspan (nalOffset, next - nalOffset)))
                return false;
        }

        if (next <= index)
            break;
        index = next == 0 ? next : next - 1;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Small AVFrame/AVPacket helpers
// ---------------------------------------------------------------------------

struct AvFrameDeleter
{
    void operator() (AVFrame* frame) const noexcept { av_frame_free (&frame); }
};
struct AvPacketDeleter
{
    void operator() (AVPacket* packet) const noexcept { av_packet_free (&packet); }
};
struct AvCodecContextDeleter
{
    void operator() (AVCodecContext* context) const noexcept { avcodec_free_context (&context); }
};
struct AvFormatContextDeleter
{
    void operator() (AVFormatContext* context) const noexcept
    {
        // avformat_close_input releases the context and everything it owns.
        if (context != nullptr)
            avformat_close_input (&context);
    }
};
struct AvBufferRefDeleter
{
    void operator() (AVBufferRef* buffer) const noexcept { av_buffer_unref (&buffer); }
};
struct AvHwDeviceDeleter
{
    void operator() (AVBufferRef* device) const noexcept { av_buffer_unref (&device); }
};
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using AvCodecContextPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using AvFormatContextPtr = std::unique_ptr<AVFormatContext, AvFormatContextDeleter>;
using AvBufferRefPtr = std::unique_ptr<AVBufferRef, AvBufferRefDeleter>;
using AvHwDevicePtr = std::unique_ptr<AVBufferRef, AvHwDeviceDeleter>;

[[nodiscard]] AvFramePtr makeAvFrame()
{
    AVFrame* frame = av_frame_alloc();
    return AvFramePtr (frame);
}

[[nodiscard]] AvPacketPtr makeAvPacket()
{
    AVPacket* packet = av_packet_alloc();
    return AvPacketPtr (packet);
}

// ---------------------------------------------------------------------------
// Device enumeration
// ---------------------------------------------------------------------------

struct CameraDeviceInfo
{
    std::string deviceName;       // FFmpeg device token (dshow name, avfoundation UID, /dev/videoN)
    std::string friendlyName;     // human readable
};

[[nodiscard]] const char* cameraInputFormatName() noexcept;

void ensureAvDeviceRegistered()
{
    static std::once_flag registered;
    std::call_once (registered, [] { avdevice_register_all(); });
}

// DirectShow-backed avdevice calls (enumeration, open, read, close) require
// COM on the calling thread. Worker threads that never touched COM get one
// MTA initialisation for their whole lifetime; RPC_E_CHANGED_MODE still
// leaves usable COM services when the thread already lives in an STA.
void ensureThreadCom()
{
#if defined(_WIN32)
    static thread_local const bool comReady = []
    {
        const HRESULT hr = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
        return hr == S_OK || hr == S_FALSE || hr == RPC_E_CHANGED_MODE;
    }();
    (void) comReady;
#else
    // No-op on platforms whose avdevice backends do not need COM.
#endif
}

[[nodiscard]] MediaFoundationVideoResult enumerateFfmpegCameraDevices (
    std::vector<CameraDeviceInfo>& devices)
{
    devices.clear();
    ensureAvDeviceRegistered();
    ensureThreadCom();

    const auto* const inputFormat = av_find_input_format (cameraInputFormatName());
    AVDeviceInfoList* rawList = nullptr;
    const int result = avdevice_list_input_sources (inputFormat, nullptr, nullptr,
                                                    &rawList);
    if (result < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                                  result, "avdevice_list_input_sources failed");

    struct DeviceListGuard
    {
        AVDeviceInfoList* list = nullptr;
        ~DeviceListGuard() { avdevice_free_list_devices (&list); }
    } guard { rawList };

    if (rawList == nullptr)
        return makeSuccess();

    for (int index = 0; index < rawList->nb_devices; ++index)
    {
        const auto* const info = rawList->devices[index];
        if (info == nullptr || info->device_name == nullptr)
            continue;

        // Keep only devices that can provide a video stream.
        bool providesVideo = info->media_types == nullptr;
        for (int media = 0; media < info->nb_media_types; ++media)
        {
            if (info->media_types[media] == AVMEDIA_TYPE_VIDEO)
            {
                providesVideo = true;
                break;
            }
        }
        if (! providesVideo)
            continue;

        CameraDeviceInfo device;
        device.deviceName = info->device_name;
        device.friendlyName = info->device_description != nullptr
            ? info->device_description
            : info->device_name;
        devices.push_back (std::move (device));
    }

    return makeSuccess();
}

[[nodiscard]] const char* cameraInputFormatName() noexcept
{
#if defined(_WIN32)
    return "dshow";
#elif defined(__APPLE__)
    return "avfoundation";
#else
    return "v4l2";
#endif
}

[[nodiscard]] std::string cameraInputUrl (const std::string& deviceName)
{
#if defined(_WIN32)
    // dshow takes "video=<name>"; device_name from avdevice is already the
    // capture name, but tolerate a pre-prefixed value.
    if (deviceName.rfind ("video=", 0) == 0)
        return deviceName;
    return "video=" + deviceName;
#else
    return deviceName;
#endif
}

// Opens the camera briefly to negotiate a mode. Returns the actual
// codecpar-reported geometry, which may differ from what was requested.
struct CameraProbe
{
    AvFormatContextPtr format;
    int videoStreamIndex = -1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    AVRational frameRate { 0, 0 };
    AVPixelFormat pixelFormat = AV_PIX_FMT_NONE;
    AVCodecID codecId = AV_CODEC_ID_NONE;
};

[[nodiscard]] MediaFoundationVideoResult probeCamera (
    const std::string& deviceName,
    std::uint32_t requestedWidth,
    std::uint32_t requestedHeight,
    std::uint32_t requestedFrameRate,
    CameraProbe& probe)
{
    probe = CameraProbe {};

    AVFormatContext* rawFormat = nullptr;
    ensureAvDeviceRegistered();
    ensureThreadCom();
    const auto* const inputFormat = av_find_input_format (cameraInputFormatName());
    const std::string url = cameraInputUrl (deviceName);

    // DirectShow's IAMStreamConfig only accepts media types the sensor
    // actually lists, so an unsupported requested mode fails the whole open.
    // Try the full request, then relax the frame rate, then the size — the
    // pipeline scales to the requested geometry regardless.
    int result = AVERROR (EINVAL);
    for (int attempt = 0; attempt < 3 && result < 0; ++attempt)
    {
        const bool withSize = attempt < 2;
        const bool withRate = attempt == 0;

        AVDictionary* options = nullptr;
        char sizeOption[64];
        char rateOption[64];
        if (withSize && requestedWidth != 0 && requestedHeight != 0)
        {
            std::snprintf (sizeOption, sizeof (sizeOption), "%ux%u",
                           requestedWidth, requestedHeight);
            av_dict_set (&options, "video_size", sizeOption, 0);
        }
        if (withRate && requestedFrameRate != 0)
        {
            std::snprintf (rateOption, sizeof (rateOption), "%u", requestedFrameRate);
            av_dict_set (&options, "framerate", rateOption, 0);
        }
        // Low-latency capture: do not let demuxer buffering delay frames.
        av_dict_set (&options, "fflags", "nobuffer", 0);

        result = avformat_open_input (&rawFormat, url.c_str(), inputFormat, &options);
        av_dict_free (&options);
    }
    if (result < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::cameraActivationFailed,
                                  result, "could not open camera device '" + deviceName + "'");

    probe.format = AvFormatContextPtr (rawFormat);
    result = avformat_find_stream_info (rawFormat, nullptr);
    if (result < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::sourceFormatFailed,
                                  result, "avformat_find_stream_info failed");

    for (unsigned int index = 0; index < rawFormat->nb_streams; ++index)
    {
        const auto* const stream = rawFormat->streams[index];
        if (stream == nullptr || stream->codecpar == nullptr)
            continue;
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
            continue;

        probe.videoStreamIndex = static_cast<int> (index);
        probe.width = static_cast<std::uint32_t> (stream->codecpar->width);
        probe.height = static_cast<std::uint32_t> (stream->codecpar->height);
        probe.pixelFormat = static_cast<AVPixelFormat> (stream->codecpar->format);
        probe.codecId = stream->codecpar->codec_id;

        AVRational rate = stream->avg_frame_rate;
        if (rate.num <= 0 || rate.den <= 0)
            rate = stream->r_frame_rate;
        probe.frameRate = rate;
        break;
    }

    if (probe.videoStreamIndex < 0)
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                            "camera exposed no video stream");

    return makeSuccess();
}

} // namespace

// ---------------------------------------------------------------------------
// H.264 decoder (hardware hwaccel where available, software fallback)
// ---------------------------------------------------------------------------
// The Impl structs and the class member definitions below must live at
// ninjam::video scope: nested-class definitions and member definitions are
// not permitted inside an anonymous namespace.

struct MediaFoundationH264Decoder::Impl
{
    AvCodecContextPtr codec;
    AVCodecContext* rawCodec = nullptr; // non-owning alias for callbacks
    AvPacketPtr packet;
    AvFramePtr frame;
    AvFramePtr downloadedFrame;
    SwsContext* sws = nullptr;
    int swsSourceW = 0;
    int swsSourceH = 0;
    AVPixelFormat swsSourceFormat = AV_PIX_FMT_NONE;
    AvHwDevicePtr hwDevice;
    enum AVPixelFormat hwPixelFormat = AV_PIX_FMT_NONE;
    bool hwDecodeActive = false;

    MediaFoundationH264DecoderSettings settings;
    std::vector<std::uint8_t> codecConfig;   // Annex-B SPS/PPS for extradata
    std::uint8_t advertisedNalLengthPrefixBytes = 0;
    std::thread::id ownerThread;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    int outputStride = 0;
    bool intervalFinished = false;
    bool configured = false;

    [[nodiscard]] bool isOwnerThread() const noexcept
    {
        return ownerThread == std::this_thread::get_id();
    }

    void clear() noexcept
    {
        if (codec != nullptr)
        {
            // Drain is unnecessary: avcodec_free_context flushes internally.
        }
        codec.reset();
        rawCodec = nullptr;
        packet.reset();
        frame.reset();
        downloadedFrame.reset();
        if (sws != nullptr)
        {
            sws_freeContext (sws);
            sws = nullptr;
        }
        swsSourceW = 0;
        swsSourceH = 0;
        swsSourceFormat = AV_PIX_FMT_NONE;
        hwDevice.reset();
        hwPixelFormat = AV_PIX_FMT_NONE;
        hwDecodeActive = false;
        codecConfig.clear();
        advertisedNalLengthPrefixBytes = 0;
        outputWidth = 0;
        outputHeight = 0;
        outputStride = 0;
        intervalFinished = false;
        configured = false;
        ownerThread = {};
    }
};

namespace
{

// FFmpeg get_format callback: prefer the hardware pixel format negotiated for
// the active AVHWDeviceContext; fall through to the first software format the
// decoder offers so a failed hwaccel still decodes correctly.
[[nodiscard]] enum AVPixelFormat decoderGetFormat (AVCodecContext* context,
                                                    const enum AVPixelFormat* formats)
{
    auto* impl = static_cast<MediaFoundationH264Decoder::Impl*> (context->opaque);
    if (impl != nullptr && impl->hwDevice != nullptr && impl->hwPixelFormat != AV_PIX_FMT_NONE)
    {
        for (int index = 0; formats[index] != AV_PIX_FMT_NONE; ++index)
        {
            if (formats[index] == impl->hwPixelFormat)
                return formats[index];
        }
    }

    return formats[0];
}

[[nodiscard]] AVHWDeviceType preferredDecoderHwType() noexcept
{
#if defined(_WIN32)
    return AV_HWDEVICE_TYPE_D3D11VA;
#elif defined(__APPLE__)
    return AV_HWDEVICE_TYPE_VIDEOTOOLBOX;
#else
    return AV_HWDEVICE_TYPE_VAAPI;
#endif
}

[[nodiscard]] enum AVPixelFormat hwPixelFormatForDevice (AVHWDeviceType type) noexcept
{
    switch (type)
    {
        case AV_HWDEVICE_TYPE_CUDA:        return AV_PIX_FMT_CUDA;
        case AV_HWDEVICE_TYPE_D3D11VA:     return AV_PIX_FMT_D3D11;
        case AV_HWDEVICE_TYPE_DXVA2:       return AV_PIX_FMT_DXVA2_VLD;
        case AV_HWDEVICE_TYPE_VAAPI:       return AV_PIX_FMT_VAAPI;
        case AV_HWDEVICE_TYPE_VIDEOTOOLBOX:return AV_PIX_FMT_VIDEOTOOLBOX;
        default:                           return AV_PIX_FMT_NONE;
    }
}

[[nodiscard]] bool createHwDecoderDevice (MediaFoundationH264Decoder::Impl& impl,
                                          AVHWDeviceType type)
{
    AVBufferRef* device = nullptr;
    const int result = av_hwdevice_ctx_create (&device, type, nullptr, nullptr, 0);
    if (result < 0 || device == nullptr)
        return false;

    impl.hwDevice = AvHwDevicePtr (device);
    impl.hwPixelFormat = hwPixelFormatForDevice (type);
    return impl.hwPixelFormat != AV_PIX_FMT_NONE;
}

[[nodiscard]] MediaFoundationVideoResult openH264Decoder (
    MediaFoundationH264Decoder::Impl& impl,
    std::span<const std::uint8_t> annexbCodecConfig)
{
    const AVCodec* decoder = avcodec_find_decoder (AV_CODEC_ID_H264);
    if (decoder == nullptr)
        return makeFailure (MediaFoundationVideoError::h264DecoderUnavailable, 0,
                            "libavcodec has no H.264 decoder");

    AvCodecContextPtr context { avcodec_alloc_context3 (decoder) };
    if (context == nullptr)
        return makeFailure (MediaFoundationVideoError::h264DecoderUnavailable, 0,
                            "could not allocate the H.264 decoder context");

    // Extradata: Annex-B SPS/PPS sequence header, capped like the MF path.
    if (! annexbCodecConfig.empty())
    {
        context->extradata = static_cast<uint8_t*> (
            av_mallocz (annexbCodecConfig.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (context->extradata == nullptr)
            return makeFailure (MediaFoundationVideoError::h264DecoderConfigurationFailed,
                                0, "could not allocate decoder extradata");
        std::memcpy (context->extradata, annexbCodecConfig.data(), annexbCodecConfig.size());
        context->extradata_size = static_cast<int> (annexbCodecConfig.size());
    }

    AVHWDeviceType hwTypes[] = {
#if defined(_WIN32)
        AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA, AV_HWDEVICE_TYPE_DXVA2,
#elif defined(__APPLE__)
        AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
#else
        AV_HWDEVICE_TYPE_VAAPI, AV_HWDEVICE_TYPE_CUDA,
#endif
    };

    // Open the software decoder first: avcodec_get_hw_frames_parameters is a
    // post-open call, and the decoder negotiates the hw format per frame via
    // get_format once hw_frames_ctx/hw_device_ctx are attached below.
    const int openResult = avcodec_open2 (context.get(), decoder, nullptr);
    if (openResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::h264DecoderConfigurationFailed,
                                  openResult, "avcodec_open2 failed for H.264 decoder");

    // Try hardware decode: attach a device + frames pool after open. If the
    // driver cannot provide either, the context simply stays software.
    for (const auto type : hwTypes)
    {
        if (! createHwDecoderDevice (impl, type))
            continue;

        AVBufferRef* framesRef = nullptr;
        const int paramsResult = avcodec_get_hw_frames_parameters (
            context.get(), impl.hwDevice.get(), impl.hwPixelFormat, &framesRef);
        if (paramsResult < 0 || framesRef == nullptr)
        {
            impl.hwDevice.reset();
            impl.hwPixelFormat = AV_PIX_FMT_NONE;
            continue;
        }

        auto* framesContext = reinterpret_cast<AVHWFramesContext*> (framesRef->data);
        framesContext->format = impl.hwPixelFormat;
        framesContext->sw_format = AV_PIX_FMT_NV12;
        if (framesContext->width <= 0)
            framesContext->width = static_cast<int> (impl.settings.width);
        if (framesContext->height <= 0)
            framesContext->height = static_cast<int> (impl.settings.height);
        if (av_hwframe_ctx_init (framesRef) < 0)
        {
            av_buffer_unref (&framesRef);
            impl.hwDevice.reset();
            impl.hwPixelFormat = AV_PIX_FMT_NONE;
            continue;
        }

        context->hw_frames_ctx = framesRef;
        context->hw_device_ctx = av_buffer_ref (impl.hwDevice.get());
        context->opaque = &impl;
        context->get_format = decoderGetFormat;
        impl.hwDecodeActive = true;
        break;
    }

    impl.codecConfig.assign (annexbCodecConfig.begin(), annexbCodecConfig.end());
    impl.rawCodec = context.get();
    impl.codec = std::move (context);
    impl.packet = makeAvPacket();
    impl.frame = makeAvFrame();
    impl.downloadedFrame = makeAvFrame();
    impl.outputWidth = impl.settings.width;
    impl.outputHeight = impl.settings.height;
    impl.outputStride = static_cast<int> (impl.settings.width);
    impl.configured = true;
    return makeSuccess();
}

// Converts one decoded AVFrame into zero or more NV12 DecodedNv12VideoFrame
// entries appended to `completedFrames`.
[[nodiscard]] MediaFoundationVideoResult convertDecodedFrame (
    MediaFoundationH264Decoder::Impl& impl,
    AVFrame* source,
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    if (source == nullptr)
        return makeSuccess();

    AVFrame* swFrame = source;
    if (impl.hwDecodeActive
        && (source->format == static_cast<int> (impl.hwPixelFormat)
            || source->hw_frames_ctx != nullptr))
    {
        av_frame_unref (impl.downloadedFrame.get());
        const int transfer = av_hwframe_transfer_data (impl.downloadedFrame.get(),
                                                        source, 0);
        if (transfer < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::decoderOutputFailed,
                                      transfer, "hardware frame download failed");
        swFrame = impl.downloadedFrame.get();
    }

    if (swFrame == nullptr || swFrame->width <= 0 || swFrame->height <= 0
        || ! validDimensions (static_cast<std::uint32_t> (swFrame->width),
                              static_cast<std::uint32_t> (swFrame->height)))
        return makeFailure (MediaFoundationVideoError::decoderOutputFailed, 0,
                            "decoder produced an invalid frame geometry");

    const auto width = static_cast<std::uint32_t> (swFrame->width);
    const auto height = static_cast<std::uint32_t> (swFrame->height);
    const std::size_t nv12Bytes = static_cast<std::size_t> (width) * height * 3u / 2u;
    if (nv12Bytes > impl.settings.maxDecodedFrameBytes)
        return makeFailure (MediaFoundationVideoError::decoderOutputFailed, 0,
                            "decoded NV12 frame exceeds the configured byte bound");

    std::vector<std::uint8_t> packed;
    std::int32_t outStride = 0;

    const auto sourceFormat = static_cast<AVPixelFormat> (swFrame->format);
    if (sourceFormat == AV_PIX_FMT_NV12 && swFrame->linesize[0] >= static_cast<int> (width)
        && swFrame->linesize[1] >= static_cast<int> (width))
    {
        // Already NV12: copy tightly packed rows honouring source strides.
        packed.resize (nv12Bytes);
        const auto lumaBytes = static_cast<std::size_t> (width) * height;
        for (std::uint32_t y = 0; y < height; ++y)
        {
            const auto* row = swFrame->data[0]
                + static_cast<std::ptrdiff_t> (y) * swFrame->linesize[0];
            std::memcpy (packed.data() + static_cast<std::size_t> (y) * width,
                         row, width);
        }
        for (std::uint32_t y = 0; y < height / 2u; ++y)
        {
            const auto* row = swFrame->data[1]
                + static_cast<std::ptrdiff_t> (y) * swFrame->linesize[1];
            std::memcpy (packed.data() + lumaBytes + static_cast<std::size_t> (y) * width,
                         row, width);
        }
        outStride = static_cast<std::int32_t> (width);
    }
    else
    {
        // Generic path: swscale anything (yuv420p, yuvj420p, nv16, ...) to
        // tightly packed NV12.
        const int dstW = static_cast<int> (width);
        const int dstH = static_cast<int> (height);
        if (impl.sws == nullptr
            || impl.swsSourceW != swFrame->width || impl.swsSourceH != swFrame->height
            || impl.swsSourceFormat != sourceFormat)
        {
            if (impl.sws != nullptr)
                sws_freeContext (impl.sws);
            impl.sws = sws_getContext (swFrame->width, swFrame->height, sourceFormat,
                                       dstW, dstH, AV_PIX_FMT_NV12,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (impl.sws == nullptr)
                return makeFailure (MediaFoundationVideoError::decoderOutputFailed, 0,
                                    "could not create the NV12 conversion context");
            impl.swsSourceW = swFrame->width;
            impl.swsSourceH = swFrame->height;
            impl.swsSourceFormat = sourceFormat;
        }

        packed.resize (nv12Bytes);
        const int dstLinesizes[4] = { dstW, dstW, 0, 0 };
        uint8_t* dstData[4] = {
            packed.data(),
            packed.data() + static_cast<std::size_t> (width) * height,
            nullptr, nullptr
        };

        const int converted = sws_scale (impl.sws,
                                         swFrame->data, swFrame->linesize,
                                         0, swFrame->height,
                                         dstData, dstLinesizes);
        if (converted <= 0)
            return makeFailure (MediaFoundationVideoError::decoderOutputFailed, 0,
                                "NV12 conversion produced no scanlines");
        outStride = dstW;
    }

    DecodedNv12VideoFrame frame;
    // Timestamps: packets were fed with pts in microseconds (tb 1/1e6); the
    // decoder reports best_effort_timestamp in the same units. 100 ns units
    // are micros * 10, matching the MF backend's sample-time convention.
    frame.timestamp100ns = swFrame->best_effort_timestamp != AV_NOPTS_VALUE
        ? swFrame->best_effort_timestamp * 10
        : 0;
    const auto duration100ns = swFrame->duration != AV_NOPTS_VALUE
        ? swFrame->duration * 10
        : 0;
    frame.durationMicros = safeDurationMicros (duration100ns, impl.settings.frameRate);
    frame.width = width;
    frame.height = height;
    frame.stride = outStride;
    frame.nv12 = std::move (packed);
    completedFrames.push_back (std::move (frame));
    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult drainDecoderFrames (
    MediaFoundationH264Decoder::Impl& impl,
    std::vector<DecodedNv12VideoFrame>& completedFrames,
    std::size_t maxFrames)
{
    for (std::size_t index = 0; index < maxFrames; ++index)
    {
        av_frame_unref (impl.frame.get());
        const int receive = avcodec_receive_frame (impl.rawCodec, impl.frame.get());
        if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
            return makeSuccess();
        if (receive < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::decoderOutputFailed,
                                      receive, "avcodec_receive_frame failed");

        const auto convertResult = convertDecodedFrame (impl, impl.frame.get(),
                                                        completedFrames);
        if (! convertResult)
            return convertResult;
        av_frame_unref (impl.frame.get());
    }

    return makeFailure (MediaFoundationVideoError::decoderOutputFailed, 0,
                        "H.264 decoder emitted too many frames for one input access unit");
}

} // namespace

MediaFoundationH264Decoder::MediaFoundationH264Decoder()
    : impl (std::make_unique<Impl>())
{
}

MediaFoundationH264Decoder::~MediaFoundationH264Decoder()
{
    reset();
}

MediaFoundationVideoResult MediaFoundationH264Decoder::configure (
    const MediaFoundationH264DecoderSettings& settings,
    std::span<const std::uint8_t> codecConfig)
{
    if (! settings.isValid() || codecConfig.empty()
        || codecConfig.size() > transport::kMaximumVideoCodecConfigBytes)
        return makeFailure (MediaFoundationVideoError::invalidSettings, 0,
                            "decoder settings or H.264 codec configuration are invalid");

    if (impl == nullptr)
        impl = std::make_unique<Impl>();
    impl->clear();
    impl->settings = settings;
    impl->ownerThread = std::this_thread::get_id();
    impl->advertisedNalLengthPrefixBytes = h264NalLengthPrefixBytes (codecConfig);

    // codecConfig is "AVCDecoderConfigurationRecord or Annex-B SPS/PPS".
    // Normalise to Annex-B parameter sets for the decoder extradata.
    auto annexbConfig = normaliseH264CodecConfig (codecConfig);
    if (annexbConfig.empty())
        annexbConfig.assign (codecConfig.begin(), codecConfig.end());

    return openH264Decoder (*impl, annexbConfig);
}

void MediaFoundationH264Decoder::reset() noexcept
{
    if (impl != nullptr)
        impl->clear();
}

MediaFoundationVideoResult MediaFoundationH264Decoder::decode (
    const transport::VideoAccessUnitView& accessUnit,
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    if (impl == nullptr || ! impl->configured || impl->rawCodec == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, 0,
                            "decode was called before configure");
    if (! impl->isOwnerThread())
        return makeFailure (MediaFoundationVideoError::wrongThread, 0,
                            "decoder transforms must stay on their owner worker thread");
    if (impl->intervalFinished)
        return makeFailure (MediaFoundationVideoError::decoderInputFailed, 0,
                            "decode was called after the H.264 interval was finished");
    if (accessUnit.bytes.empty() || accessUnit.bytes.data() == nullptr
        || accessUnit.bytes.size() > transport::kMaxVideoEncodedBytes
        || accessUnit.durationMicros == 0 || accessUnit.ptsDeltaMicros < 0
        || accessUnit.ptsDeltaMicros > std::numeric_limits<std::int64_t>::max() / 10)
        return makeFailure (MediaFoundationVideoError::invalidAccessUnit, 0,
                            "received H.264 access unit is invalid");

    // Normalise the access unit to Annex-B before it reaches the decoder.
    std::vector<std::uint8_t> annexb (accessUnit.bytes.begin(), accessUnit.bytes.end());
    if (! normaliseH264AccessUnitToAnnexB (annexb, impl->advertisedNalLengthPrefixBytes))
        return makeFailure (MediaFoundationVideoError::invalidAccessUnit, 0,
                            "H.264 access unit could not be normalised to Annex-B");

    if (annexb.size() > static_cast<std::size_t> (std::numeric_limits<int>::max()))
        return makeFailure (MediaFoundationVideoError::invalidAccessUnit, 0,
                            "H.264 access unit is too large for a single packet");

    const int packetResult = av_new_packet (impl->packet.get(),
                                            static_cast<int> (annexb.size()));
    if (packetResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::decoderInputFailed,
                                  packetResult, "could not allocate decoder input packet");
    std::memcpy (impl->packet->data, annexb.data(), annexb.size());

    // pts/duration in microseconds; output timestamps convert back to 100 ns.
    impl->packet->pts = accessUnit.ptsDeltaMicros;
    impl->packet->dts = accessUnit.ptsDeltaMicros;
    impl->packet->duration = static_cast<int64_t> (accessUnit.durationMicros);
    impl->packet->time_base = AVRational { 1, 1'000'000 };
    impl->packet->flags = 0;

    int sendResult = avcodec_send_packet (impl->rawCodec, impl->packet.get());
    av_packet_unref (impl->packet.get());
    if (sendResult == AVERROR(EAGAIN))
    {
        // Decoder input FIFO is full: drain whatever it already produced,
        // then retry by re-sending the same access unit.
        const auto drainResult = drainDecoderFrames (*impl, completedFrames,
                                                      kMaximumDecoderOutputBuffersPerInput);
        if (! drainResult)
            return drainResult;

        const int retryPacket = av_new_packet (impl->packet.get(),
                                               static_cast<int> (annexb.size()));
        if (retryPacket < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::decoderInputFailed,
                                      retryPacket, "could not allocate decoder retry packet");
        std::memcpy (impl->packet->data, annexb.data(), annexb.size());
        impl->packet->pts = accessUnit.ptsDeltaMicros;
        impl->packet->dts = accessUnit.ptsDeltaMicros;
        impl->packet->duration = static_cast<int64_t> (accessUnit.durationMicros);
        impl->packet->time_base = AVRational { 1, 1'000'000 };
        sendResult = avcodec_send_packet (impl->rawCodec, impl->packet.get());
        av_packet_unref (impl->packet.get());
    }
    if (sendResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::decoderInputFailed,
                                  sendResult, "avcodec_send_packet failed");

    return drainDecoderFrames (*impl, completedFrames, kMaximumDecoderOutputBuffersPerInput);
}

MediaFoundationVideoResult MediaFoundationH264Decoder::finish (
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    if (impl == nullptr || ! impl->configured || impl->rawCodec == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, 0,
                            "finish was called before configure");
    if (! impl->isOwnerThread())
        return makeFailure (MediaFoundationVideoError::wrongThread, 0,
                            "decoder transforms must stay on their owner worker thread");
    if (impl->intervalFinished)
        return makeSuccess();

    // Flush the decoder's reorder delay exactly like the MF EOS+drain pair.
    const int flushResult = avcodec_send_packet (impl->rawCodec, nullptr);
    if (flushResult < 0 && flushResult != AVERROR_EOF)
        return makeFfmpegFailure (MediaFoundationVideoError::decoderOutputFailed,
                                  flushResult, "H.264 decoder rejected the flush packet");

    for (std::size_t index = 0; index < kMaximumDecoderIntervalDrainOutputs; ++index)
    {
        av_frame_unref (impl->frame.get());
        const int receive = avcodec_receive_frame (impl->rawCodec, impl->frame.get());
        if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
            break;
        if (receive < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::decoderOutputFailed,
                                      receive, "avcodec_receive_frame failed during finish");

        const auto convertResult = convertDecodedFrame (*impl, impl->frame.get(),
                                                        completedFrames);
        if (! convertResult)
            return convertResult;
        av_frame_unref (impl->frame.get());
    }

    impl->intervalFinished = true;
    return makeSuccess();
}

bool MediaFoundationH264Decoder::isConfigured() const noexcept
{
    return impl != nullptr && impl->configured;
}

// ---------------------------------------------------------------------------
// Camera capture + H.264/VP8 encode
// ---------------------------------------------------------------------------

struct MediaFoundationH264Capture::Impl
{
    CameraProbe probe;
    AvCodecContextPtr cameraDecoder;
    AVCodecContext* rawCameraDecoder = nullptr;
    SwsContext* sws = nullptr;
    AVPixelFormat swsSourceFormat = AV_PIX_FMT_NONE;
    int swsSourceWidth = 0;
    int swsSourceHeight = 0;
    SwsContext* previewSws = nullptr;
    int previewSwsSourceWidth = 0;
    int previewSwsSourceHeight = 0;
    AvFramePtr cameraFrame;
    std::vector<std::uint8_t> nv12Buffer;
    AVBufferRef* nv12BufferRef = nullptr;
    AvFramePtr encodeFrame;
    AvPacketPtr cameraPacket;
    AvPacketPtr encoderPacket;
    AvPacketPtr jpegPacket;

    // Selected H.264 encoder (hardware or libopenh264).
    AvCodecContextPtr encoder;
    AVCodecContext* rawEncoder = nullptr;
    const AVCodec* encoderCodec = nullptr;
    std::string encoderName;
    AVPixelFormat encoderPixelFormat = AV_PIX_FMT_NV12;
    bool encoderGlobalHeader = false;
    // Non-NV12 encoder inputs (e.g. libopenh264's planar YUV420P) are produced
    // from nv12Buffer through this context into encoderBuffer.
    SwsContext* encoderSws = nullptr;
    AVPixelFormat encoderSwsFormat = AV_PIX_FMT_NONE;
    std::vector<std::uint8_t> encoderBuffer;
    AVBufferRef* encoderBufferRef = nullptr;

    // Optional MJPEG preview encoder (native FFmpeg mjpeg, no extra deps).
    AvCodecContextPtr jpegEncoder;
    AVCodecContext* rawJpegEncoder = nullptr;
    AvFramePtr jpegFrame;
    AVPixelFormat jpegPixelFormat = AV_PIX_FMT_YUVJ420P;

    MediaFoundationVideoCaptureSettings settings;
    std::vector<std::uint8_t> codecConfig;
    std::vector<CapturedH264AccessUnit> pendingAccessUnits;
    std::uint64_t nextFrameIndex = 0;
    std::thread::id ownerThread;

    std::atomic<bool> running { false };
    std::atomic<bool> keyframeRequested { false };
    std::atomic<bool> keyframeRequestSupported { false };
    std::atomic<H264EncoderKind> encoderKind { H264EncoderKind::none };
    std::atomic<bool> usingSynchronousEncoder { false };
    std::atomic<std::uint32_t> width { 0 };
    std::atomic<std::uint32_t> height { 0 };
    std::atomic<std::uint32_t> frameRate { 0 };
    std::atomic<std::uint64_t> capturedSourceSamples { 0 };
    std::atomic<std::uint64_t> emittedAccessUnits { 0 };
    std::atomic<std::uint64_t> droppedAccessUnits { 0 };
    std::atomic<std::uint64_t> forcedKeyframeRequests { 0 };
    std::atomic<std::uint64_t> rejectedKeyframeRequests { 0 };
    std::atomic<std::uint64_t> emittedPreviewFrames { 0 };
    std::atomic<std::uint64_t> droppedPreviewFrames { 0 };
    std::atomic<std::uint64_t> emittedNativePreviewFrames { 0 };
    std::atomic<std::uint64_t> droppedNativePreviewFrames { 0 };
    std::atomic<std::int32_t> lastNativeError { 0 };
    std::uint32_t previewCadenceSourceRate = 0;
    std::uint32_t previewCadenceTargetRate = 0;
    std::uint32_t previewCadenceAccumulator = 0;
    std::uint32_t nativePreviewCadenceSourceRate = 0;
    std::uint32_t nativePreviewCadenceTargetRate = 0;
    std::uint32_t nativePreviewCadenceAccumulator = 0;
    std::uint64_t nextNativePreviewGeneration = 0;

    Vp8IntervalEncoder vp8Encoder;
    std::vector<std::uint8_t> vp8Packet;
    std::vector<std::uint8_t> vp8Y;
    std::vector<std::uint8_t> vp8U;
    std::vector<std::uint8_t> vp8V;
    std::uint32_t vp8FrameIndex = 0;
    bool vp8Active = false;

    [[nodiscard]] bool isOwnerThread() const noexcept
    {
        return ownerThread == std::this_thread::get_id();
    }

    void clear() noexcept
    {
        if (encoder != nullptr)
        {
            // Best-effort flush so buffered frames are not silently lost on
            // stop; errors are irrelevant during teardown.
            (void) avcodec_send_frame (rawEncoder, nullptr);
            AVPacket* drain = av_packet_alloc();
            if (drain != nullptr)
            {
                while (avcodec_receive_packet (rawEncoder, drain) >= 0)
                    av_packet_unref (drain);
                av_packet_free (&drain);
            }
        }

        if (nv12BufferRef != nullptr)
        {
            av_buffer_unref (&nv12BufferRef);
            nv12BufferRef = nullptr;
        }
        nv12Buffer.clear();

        if (encoderBufferRef != nullptr)
        {
            av_buffer_unref (&encoderBufferRef);
            encoderBufferRef = nullptr;
        }
        encoderBuffer.clear();
        if (encoderSws != nullptr)
        {
            sws_freeContext (encoderSws);
            encoderSws = nullptr;
        }
        encoderSwsFormat = AV_PIX_FMT_NONE;

        encoder.reset();
        rawEncoder = nullptr;
        encoderCodec = nullptr;
        encoderName.clear();
        encoderPixelFormat = AV_PIX_FMT_NV12;
        encoderGlobalHeader = false;
        jpegEncoder.reset();
        rawJpegEncoder = nullptr;
        jpegFrame.reset();
        jpegPacket.reset();
        cameraDecoder.reset();
        rawCameraDecoder = nullptr;
        cameraPacket.reset();
        encoderPacket.reset();
        encodeFrame.reset();
        cameraFrame.reset();
        if (sws != nullptr)
        {
            sws_freeContext (sws);
            sws = nullptr;
        }
        if (previewSws != nullptr)
        {
            sws_freeContext (previewSws);
            previewSws = nullptr;
        }
        previewSwsSourceWidth = 0;
        previewSwsSourceHeight = 0;
        swsSourceFormat = AV_PIX_FMT_NONE;
        swsSourceWidth = 0;
        swsSourceHeight = 0;
        probe = CameraProbe {};
        codecConfig.clear();
        pendingAccessUnits.clear();
        nextFrameIndex = 0;
        keyframeRequested.store (false, std::memory_order_relaxed);
        keyframeRequestSupported.store (false, std::memory_order_relaxed);
        encoderKind.store (H264EncoderKind::none, std::memory_order_relaxed);
        usingSynchronousEncoder.store (false, std::memory_order_relaxed);
        vp8Encoder.close();
        vp8Packet.clear();
        vp8Y.clear();
        vp8U.clear();
        vp8V.clear();
        vp8FrameIndex = 0;
        vp8Active = false;
        running.store (false, std::memory_order_release);
        width.store (0, std::memory_order_relaxed);
        height.store (0, std::memory_order_relaxed);
        frameRate.store (0, std::memory_order_relaxed);
        previewCadenceSourceRate = 0;
        previewCadenceTargetRate = 0;
        previewCadenceAccumulator = 0;
        nativePreviewCadenceSourceRate = 0;
        nativePreviewCadenceTargetRate = 0;
        nativePreviewCadenceAccumulator = 0;
        nextNativePreviewGeneration = 0;
        ownerThread = {};
    }
};

namespace
{

// The whole pipeline (camera sws, previews, VP8) produces NV12, so an
// encoder is only usable when it accepts NV12 input directly.
[[nodiscard]] bool encoderAcceptsPixelFormat (const AVCodec* codec,
                                              AVPixelFormat format) noexcept
{
    if (codec == nullptr)
        return false;
    if (codec->pix_fmts == nullptr)
        return true; // no list advertised: assume it accepts what we feed
    for (int index = 0; codec->pix_fmts[index] != AV_PIX_FMT_NONE; ++index)
    {
        if (codec->pix_fmts[index] == format)
            return true;
    }
    return false;
}

[[nodiscard]] bool isHardwareEncoderName (const char* name) noexcept
{
    if (name == nullptr)
        return false;
    const std::string_view view { name };
    return view.find ("nvenc") != std::string_view::npos
        || view.find ("amf") != std::string_view::npos
        || view.find ("qsv") != std::string_view::npos
        || view.find ("videotoolbox") != std::string_view::npos
        || view.find ("vaapi") != std::string_view::npos
        || view.find ("_mf") != std::string_view::npos
        || view.find ("d3d11va") != std::string_view::npos;
}

// Ordered H.264 encoder candidates. Hardware first (GPU encode where the
// driver stack supports it), libopenh264 last as the BSD-licensed software
// fallback. libx264 is deliberately absent: it is GPL.
[[nodiscard]] std::vector<const char*> h264EncoderCandidates() noexcept
{
    std::vector<const char*> candidates;
#if defined(_WIN32)
    candidates = { "h264_nvenc", "h264_amf", "h264_qsv", "h264_mf" };
#elif defined(__APPLE__)
    candidates = { "h264_videotoolbox", "h264_nvenc", "h264_amf" };
#else
    // vaapi encode requires a hardware frame upload path this backend does not
    // implement yet; nvenc/amf still cover discrete GPUs on Linux.
    candidates = { "h264_nvenc", "h264_amf", "h264_qsv" };
#endif
    candidates.push_back ("libopenh264");
    return candidates;
}

[[nodiscard]] MediaFoundationVideoResult tryOpenH264Encoder (
    MediaFoundationH264Capture::Impl& impl,
    const char* encoderName)
{
    const AVCodec* codec = avcodec_find_encoder_by_name (encoderName);
    if (codec == nullptr)
        return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable,
                            0, std::string { "encoder not compiled: " } + encoderName);

    AvCodecContextPtr context { avcodec_alloc_context3 (codec) };
    if (context == nullptr)
        return makeFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed,
                            0, "could not allocate encoder context");

    // Prefer NV12 (the pipeline's native format); otherwise take the first
    // supported planar 4:2:0 format and convert through sws at encode time.
    // This is what makes libopenh264 usable: it rejects NV12 but accepts
    // yuv420p/yuvj420p.
    static constexpr AVPixelFormat kPreferredEncoderFormats[] = {
        AV_PIX_FMT_NV12, AV_PIX_FMT_YUV420P, AV_PIX_FMT_YUVJ420P
    };
    AVPixelFormat chosenFormat = AV_PIX_FMT_NONE;
    for (const auto candidateFormat : kPreferredEncoderFormats)
    {
        if (encoderAcceptsPixelFormat (codec, candidateFormat))
        {
            chosenFormat = candidateFormat;
            break;
        }
    }
    if (chosenFormat == AV_PIX_FMT_NONE)
        return makeFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed,
                            0, "encoder does not accept a supported pixel format");

    impl.encoderPixelFormat = chosenFormat;

    context->width = static_cast<int> (impl.settings.width);
    context->height = static_cast<int> (impl.settings.height);
    context->pix_fmt = chosenFormat;
    context->time_base = AVRational { 1, 1'000'000 }; // microseconds
    context->framerate = AVRational { static_cast<int> (impl.settings.frameRate), 1 };
    context->bit_rate = static_cast<int64_t> (impl.settings.targetBitrateBitsPerSecond);
    context->gop_size = static_cast<int> (std::max<std::uint32_t> (1, impl.settings.frameRate));
    context->max_b_frames = 0; // low latency: no reorder delay on the wire
    context->thread_count = 1; // capture worker already serialises frames

    // Best-effort option tuning; encoders ignore options they do not know.
    if (context->priv_data != nullptr)
    {
        (void) av_opt_set_int (context->priv_data, "forced-idr", 1, 0);
        (void) av_opt_set (context->priv_data, "preset", "veryfast", 0);
        (void) av_opt_set (context->priv_data, "tune", "zerolatency", 0);
    }

    const int openResult = avcodec_open2 (context.get(), codec, nullptr);
    if (openResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed,
                                  openResult,
                                  std::string { "avcodec_open2 failed for " } + encoderName);

    impl.encoderName = encoderName;
    impl.encoderCodec = codec;
    impl.rawEncoder = context.get();
    impl.encoder = std::move (context);
    impl.encoderPacket = makeAvPacket();
    impl.encoderGlobalHeader = impl.rawEncoder->extradata != nullptr
        && impl.rawEncoder->extradata_size > 0;

    // codecConfig: Annex-B SPS/PPS. Prefer the encoder's extradata (avcC ->
    // annexb); otherwise extract parameter sets from the first IDR later.
    impl.codecConfig.clear();
    if (impl.rawEncoder->extradata != nullptr && impl.rawEncoder->extradata_size > 0)
    {
        const auto normalised = normaliseH264CodecConfig (
            std::span<const std::uint8_t> (impl.rawEncoder->extradata,
                                           static_cast<std::size_t> (impl.rawEncoder->extradata_size)));
        impl.codecConfig = normalised;
    }

    impl.encoderKind.store (isHardwareEncoderName (encoderName)
                                ? H264EncoderKind::hardware
                                : H264EncoderKind::software,
                            std::memory_order_relaxed);
    impl.usingSynchronousEncoder.store (
        impl.encoderKind.load (std::memory_order_relaxed) == H264EncoderKind::software,
        std::memory_order_relaxed);
    impl.keyframeRequestSupported.store (true, std::memory_order_relaxed);
    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult createPreferredH264Encoder (
    MediaFoundationH264Capture::Impl& impl)
{
    MediaFoundationVideoResult lastFailure;
    for (const char* candidate : h264EncoderCandidates())
    {
        const auto result = tryOpenH264Encoder (impl, candidate);
        if (result)
            return makeSuccess();
        lastFailure = result;
    }

    if (! lastFailure.detail.empty())
        return lastFailure;
    return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable, 0,
                        "no H.264 encoder candidate could be opened");
}

// Lazily opens the camera stream's own decoder (rawvideo passthrough or e.g.
// MJPEG) so every device format lands on an AVFrame we can swscale.
[[nodiscard]] MediaFoundationVideoResult ensureCameraDecoder (
    MediaFoundationH264Capture::Impl& impl)
{
    if (impl.cameraDecoder != nullptr)
        return makeSuccess();

    const AVCodecID codecId = impl.probe.codecId;
    const AVCodec* codec = avcodec_find_decoder (codecId);
    if (codec == nullptr)
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                            "no libavcodec decoder for camera codec id "
                                + std::to_string (static_cast<int> (codecId)));

    AvCodecContextPtr context { avcodec_alloc_context3 (codec) };
    if (context == nullptr)
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                            "could not allocate the camera decoder context");

    const int paramsResult = avcodec_parameters_to_context (
        context.get(), impl.probe.format->streams[impl.probe.videoStreamIndex]->codecpar);
    if (paramsResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::sourceFormatFailed,
                                  paramsResult, "could not copy camera codec parameters");

    const int openResult = avcodec_open2 (context.get(), codec, nullptr);
    if (openResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::sourceFormatFailed,
                                  openResult, "camera decoder failed to open");

    impl.rawCameraDecoder = context.get();
    impl.cameraDecoder = std::move (context);
    impl.cameraPacket = makeAvPacket();
    impl.cameraFrame = makeAvFrame();
    return makeSuccess();
}

// Reads packets until one decodes into an AVFrame, returning it in
// impl.cameraFrame. Returns false-ish success with frame==nullptr when the
// camera produced no frame for this call.
[[nodiscard]] MediaFoundationVideoResult readCameraFrame (
    MediaFoundationH264Capture::Impl& impl,
    bool& gotFrame)
{
    gotFrame = false;
    ensureThreadCom();

    const auto decoderReady = ensureCameraDecoder (impl);
    if (! decoderReady)
        return decoderReady;

    for (std::size_t attempt = 0; attempt < kMaximumCameraReadAttempts; ++attempt)
    {
        const int readResult = av_read_frame (impl.probe.format.get(),
                                              impl.cameraPacket.get());
        if (readResult < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::captureReadFailed,
                                      readResult, "av_read_frame failed");

        if (impl.cameraPacket->stream_index != impl.probe.videoStreamIndex)
        {
            av_packet_unref (impl.cameraPacket.get());
            continue;
        }

        int sendResult = avcodec_send_packet (impl.rawCameraDecoder,
                                              impl.cameraPacket.get());
        if (sendResult == AVERROR(EAGAIN))
        {
            // Decoder input FIFO full: pull one buffered frame out first.
            av_frame_unref (impl.cameraFrame.get());
            const int drained = avcodec_receive_frame (impl.rawCameraDecoder,
                                                       impl.cameraFrame.get());
            av_packet_unref (impl.cameraPacket.get());
            if (drained >= 0)
            {
                gotFrame = true;
                return makeSuccess();
            }
            continue;
        }
        av_packet_unref (impl.cameraPacket.get());
        if (sendResult < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::captureReadFailed,
                                      sendResult, "camera decoder rejected a packet");

        av_frame_unref (impl.cameraFrame.get());
        const int receiveResult = avcodec_receive_frame (impl.rawCameraDecoder,
                                                         impl.cameraFrame.get());
        if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
            continue; // decoder buffered; try the next camera packet
        if (receiveResult < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::captureReadFailed,
                                      receiveResult, "camera decoder produced no frame");

        gotFrame = true;
        return makeSuccess();
    }

    return makeFailure (MediaFoundationVideoError::captureReadFailed, 0,
                        "camera produced no decodable frame within the read bound");
}

// Scales the decoded camera frame to NV12 at the negotiated capture size.
// Returns a pointer to tightly packed NV12 plus its linesize in `outStride`.
[[nodiscard]] MediaFoundationVideoResult scaleCameraFrameToNv12 (
    MediaFoundationH264Capture::Impl& impl,
    const AVFrame* source,
    std::uint8_t*& outData,
    int& outStride)
{
    const auto width = static_cast<int> (impl.settings.width);
    const auto height = static_cast<int> (impl.settings.height);
    const auto sourceFormat = static_cast<AVPixelFormat> (source->format);

    if (impl.sws == nullptr
        || impl.swsSourceFormat != sourceFormat
        || impl.swsSourceWidth != source->width
        || impl.swsSourceHeight != source->height)
    {
        if (impl.sws != nullptr)
            sws_freeContext (impl.sws);
        impl.sws = sws_getContext (source->width, source->height, sourceFormat,
                                   width, height, AV_PIX_FMT_NV12,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (impl.sws == nullptr)
            return makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                                "could not create the camera NV12 conversion context");
        impl.swsSourceFormat = sourceFormat;
        impl.swsSourceWidth = source->width;
        impl.swsSourceHeight = source->height;
    }

    const std::size_t lumaBytes = static_cast<std::size_t> (width) * height;
    const std::size_t totalBytes = lumaBytes + lumaBytes / 2u;
    if (impl.nv12Buffer.size() < totalBytes)
        impl.nv12Buffer.resize (totalBytes);

    // NV12 plane layout for sws: Y plane then interleaved UV plane.
    const int dstLinesizes[4] = { width, width, 0, 0 };
    uint8_t* dstData[4] = {
        impl.nv12Buffer.data(),
        impl.nv12Buffer.data() + lumaBytes,
        nullptr, nullptr
    };

    const int converted = sws_scale (impl.sws,
                                     source->data, source->linesize,
                                     0, source->height,
                                     dstData, dstLinesizes);
    if (converted <= 0)
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                            "camera frame NV12 conversion produced no scanlines");

    outData = impl.nv12Buffer.data();
    outStride = width;
    return makeSuccess();
}

// Timestamp helpers: camera frames carry best_effort_timestamp in the stream
// timebase; convert to the 100 ns units the access-unit contract uses.
[[nodiscard]] std::int64_t cameraFrameTimestamp100ns (
    MediaFoundationH264Capture::Impl& impl,
    const AVFrame* frame)
{
    const auto& stream = impl.probe.format->streams[impl.probe.videoStreamIndex];
    AVRational tb = stream->time_base;
    if (tb.num <= 0 || tb.den <= 0)
        tb = AVRational { 1, 1'000'000 };

    if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
    {
        const auto micros = av_rescale_q (frame->best_effort_timestamp, tb,
                                          AVRational { 1, 1'000'000 });
        return micros * 10;
    }

    // No usable timestamp: synthesise from the configured frame rate.
    const auto frameIndex = impl.nextFrameIndex;
    const auto micros = static_cast<std::int64_t> (
        frameIndex * 1'000'000 / std::max<std::uint32_t> (1, impl.frameRate.load (
            std::memory_order_relaxed)));
    return micros * 10;
}

[[nodiscard]] std::uint32_t cameraFrameDurationMicros (
    MediaFoundationH264Capture::Impl& impl,
    const AVFrame* frame)
{
    if (frame != nullptr && frame->duration > 0)
    {
        const auto& stream = impl.probe.format->streams[impl.probe.videoStreamIndex];
        AVRational tb = stream->time_base;
        if (tb.num > 0 && tb.den > 0)
        {
            const auto micros = av_rescale_q (frame->duration, tb,
                                              AVRational { 1, 1'000'000 });
            if (micros > 0)
                return static_cast<std::uint32_t> (std::min<std::int64_t> (
                    micros, std::numeric_limits<std::uint32_t>::max()));
        }
    }

    const auto rate = std::max<std::uint32_t> (1, impl.frameRate.load (
        std::memory_order_relaxed));
    return static_cast<std::uint32_t> (1'000'000 / rate);
}

// Extracts Annex-B SPS/PPS from an access unit when the encoder did not
// provide usable extradata (common for Annex-B-output encoders).
void ensureCodecConfigFromAccessUnit (MediaFoundationH264Capture::Impl& impl,
                                      const std::vector<std::uint8_t>& annexbBytes)
{
    if (! impl.codecConfig.empty())
        return;

    std::vector<std::uint8_t> parameterSets;
    if (! extractAnnexBParameterSetsInto (annexbBytes, parameterSets))
        return;
    if (! parameterSets.empty()
        && parameterSets.size() <= transport::kMaximumVideoCodecConfigBytes)
        impl.codecConfig = std::move (parameterSets);
}

// Drains pending encoder packets into access units. `timestamp100ns` and
// `durationMicros` describe the frame most recently submitted; with B-frame
// reorder disabled, encoder output order matches input order.
[[nodiscard]] MediaFoundationVideoResult drainH264Encoder (
    MediaFoundationH264Capture::Impl& impl,
    std::vector<CapturedH264AccessUnit>& output,
    std::size_t maxPackets = kMaximumEncoderOutputPacketsPerInput)
{
    for (std::size_t index = 0; index < maxPackets; ++index)
    {
        const int receive = avcodec_receive_packet (impl.rawEncoder,
                                                    impl.encoderPacket.get());
        if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
            return makeSuccess();
        if (receive < 0)
            return makeFfmpegFailure (MediaFoundationVideoError::encoderOutputFailed,
                                      receive, "avcodec_receive_packet failed");

        const auto* const packet = impl.encoderPacket.get();
        if (packet->size <= 0 || packet->data == nullptr)
        {
            av_packet_unref (impl.encoderPacket.get());
            continue;
        }

        std::vector<std::uint8_t> bytes (packet->data,
                                         packet->data + packet->size);
        // Encoder packets may be Annex-B or AVCC; the normaliser probes both.
        if (! normaliseH264AccessUnitToAnnexB (bytes, 0))
        {
            impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
            av_packet_unref (impl.encoderPacket.get());
            continue;
        }

        const bool randomAccess = (packet->flags & AV_PKT_FLAG_KEY) != 0;
        ensureCodecConfigFromAccessUnit (impl, bytes);

        CapturedH264AccessUnit accessUnit;
        accessUnit.captureTimestamp100ns = packet->pts != AV_NOPTS_VALUE
            ? packet->pts * 10
            : 0;
        accessUnit.durationMicros = packet->duration > 0
            ? static_cast<std::uint32_t> (std::min<int64_t> (
                  packet->duration, std::numeric_limits<std::uint32_t>::max()))
            : cameraFrameDurationMicros (impl, impl.cameraFrame.get());
        accessUnit.randomAccess = randomAccess;
        accessUnit.codec = transport::CodecKind::h264;
        accessUnit.bytes = std::move (bytes);
        if (randomAccess && ! impl.codecConfig.empty())
            accessUnit.codecConfig = impl.codecConfig;
        accessUnit.width = impl.settings.width;
        accessUnit.height = impl.settings.height;
        accessUnit.frameRate = impl.settings.frameRate;

        if (accessUnit.bytes.size() > impl.settings.maxEncodedAccessUnitBytes)
        {
            impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        }
        else
        {
            output.push_back (std::move (accessUnit));
            impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        }

        av_packet_unref (impl.encoderPacket.get());
    }

    if (output.size() >= maxPackets)
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "H.264 encoder emitted too many packets for one input frame");

    return makeSuccess();
}

// Sends one NV12 frame to the H.264 encoder and drains whatever it emits.
// The encoder is only ever opened with AV_PIX_FMT_NV12 input.
[[nodiscard]] MediaFoundationVideoResult encodeH264Frame (
    MediaFoundationH264Capture::Impl& impl,
    std::int64_t timestamp100ns,
    std::uint32_t durationMicros,
    bool forceKeyframe,
    std::vector<CapturedH264AccessUnit>& output)
{
    const auto width = static_cast<int> (impl.settings.width);
    const auto height = static_cast<int> (impl.settings.height);
    const std::size_t lumaBytes = static_cast<std::size_t> (width) * height;
    const std::size_t totalBytes = lumaBytes + lumaBytes / 2u;

    // Encoder input is NV12 when the codec accepts it; planar 4:2:0 formats
    // (e.g. libopenh264's yuv420p) are produced from nv12Buffer via sws.
    const bool planarInput = impl.encoderPixelFormat != AV_PIX_FMT_NV12;
    AVBufferRef* inputBuffer = nullptr;
    if (! planarInput)
    {
        // Wrap the NV12 buffer once; nv12Buffer is sized to exactly totalBytes
        // in start() and never reallocates afterwards, so the AVBufferRef stays
        // valid.
        if (impl.nv12BufferRef == nullptr)
        {
            if (impl.nv12Buffer.size() < totalBytes)
                impl.nv12Buffer.resize (totalBytes);
            impl.nv12BufferRef = av_buffer_create (
                impl.nv12Buffer.data(), static_cast<int> (totalBytes),
                [] (void*, uint8_t*) {}, nullptr, 0);
            if (impl.nv12BufferRef == nullptr)
                return makeFailure (MediaFoundationVideoError::encoderInputFailed, 0,
                                    "could not wrap the NV12 encoder input buffer");
        }
        inputBuffer = impl.nv12BufferRef;
    }
    else
    {
        if (impl.encoderSws == nullptr
            || impl.encoderSwsFormat != impl.encoderPixelFormat)
        {
            if (impl.encoderSws != nullptr)
            {
                sws_freeContext (impl.encoderSws);
                impl.encoderSws = nullptr;
            }
            impl.encoderSws = sws_getContext (
                width, height, AV_PIX_FMT_NV12, width, height,
                impl.encoderPixelFormat, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (impl.encoderSws == nullptr)
                return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                    0, "could not create the encoder pixel-format converter");
            impl.encoderSwsFormat = impl.encoderPixelFormat;
        }

        if (impl.encoderBufferRef == nullptr)
        {
            if (impl.encoderBuffer.size() < totalBytes)
                impl.encoderBuffer.resize (totalBytes);
            impl.encoderBufferRef = av_buffer_create (
                impl.encoderBuffer.data(), static_cast<int> (totalBytes),
                [] (void*, uint8_t*) {}, nullptr, 0);
            if (impl.encoderBufferRef == nullptr)
                return makeFailure (MediaFoundationVideoError::encoderInputFailed, 0,
                                    "could not wrap the encoder input buffer");
        }

        const uint8_t* srcData[4] = { impl.nv12Buffer.data(),
                                      impl.nv12Buffer.data() + lumaBytes,
                                      nullptr, nullptr };
        int srcStride[4] = { width, width, 0, 0 };
        uint8_t* dstData[4] = { impl.encoderBuffer.data(),
                                impl.encoderBuffer.data() + lumaBytes,
                                impl.encoderBuffer.data() + lumaBytes + lumaBytes / 4u,
                                nullptr };
        int dstStride[4] = { width, width / 2, width / 2, 0 };
        sws_scale (impl.encoderSws, srcData, srcStride, 0, height,
                   dstData, dstStride);
        inputBuffer = impl.encoderBufferRef;
    }

    if (impl.encodeFrame == nullptr)
        impl.encodeFrame = makeAvFrame();
    // Release the previous buffer reference before re-pointing the frame.
    av_frame_unref (impl.encodeFrame.get());
    impl.encodeFrame->buf[0] = av_buffer_ref (inputBuffer);
    if (! planarInput)
    {
        impl.encodeFrame->data[0] = impl.nv12Buffer.data();
        impl.encodeFrame->data[1] = impl.nv12Buffer.data() + lumaBytes;
        impl.encodeFrame->linesize[0] = width;
        impl.encodeFrame->linesize[1] = width; // NV12 interleaved UV: width bytes/row
    }
    else
    {
        impl.encodeFrame->data[0] = impl.encoderBuffer.data();
        impl.encodeFrame->data[1] = impl.encoderBuffer.data() + lumaBytes;
        impl.encodeFrame->data[2] = impl.encoderBuffer.data() + lumaBytes + lumaBytes / 4u;
        impl.encodeFrame->linesize[0] = width;
        impl.encodeFrame->linesize[1] = width / 2;
        impl.encodeFrame->linesize[2] = width / 2;
    }
    impl.encodeFrame->width = width;
    impl.encodeFrame->height = height;
    impl.encodeFrame->format = impl.encoderPixelFormat;
    impl.encodeFrame->pts = timestamp100ns / 10; // microseconds
    impl.encodeFrame->duration = durationMicros;
    impl.encodeFrame->time_base = AVRational { 1, 1'000'000 };
    impl.encodeFrame->pict_type = forceKeyframe ? AV_PICTURE_TYPE_I
                                              : AV_PICTURE_TYPE_NONE;
    if (forceKeyframe)
        impl.encodeFrame->flags |= AV_FRAME_FLAG_KEY;

    int sendResult = avcodec_send_frame (impl.rawEncoder, impl.encodeFrame.get());
    if (sendResult == AVERROR(EAGAIN))
    {
        // Encoder FIFO full: drain first, then retry once.
        const auto preDrain = drainH264Encoder (impl, output,
                                                kMaximumEncoderOutputPacketsPerInput);
        if (! preDrain)
            return preDrain;
        sendResult = avcodec_send_frame (impl.rawEncoder, impl.encodeFrame.get());
    }
    if (sendResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::encoderInputFailed,
                                  sendResult, "avcodec_send_frame failed");

    return drainH264Encoder (impl, output, kMaximumEncoderOutputPacketsPerInput);
}

// NV12 -> tight I420 planes for the libvpx VP8 path.
[[nodiscard]] MediaFoundationVideoResult encodeVp8Frame (
    MediaFoundationH264Capture::Impl& impl,
    std::uint8_t* nv12Data,
    int nv12Stride,
    std::int64_t timestamp100ns,
    std::uint32_t durationMicros,
    bool forceKeyframe,
    MediaFoundationCaptureReadResult& output)
{
    const auto width = impl.settings.width;
    const auto height = impl.settings.height;
    if (width < 16 || height < 16 || (width % 2u) != 0 || (height % 2u) != 0)
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            0, "VP8 capture negotiated an unsupported frame geometry");

    const auto lumaPlaneBytes = static_cast<std::size_t> (width) * height;
    const auto chromaPlaneBytes = lumaPlaneBytes / 4u;
    if (impl.vp8Y.size() != lumaPlaneBytes)
    {
        impl.vp8Y.assign (lumaPlaneBytes, 0);
        impl.vp8U.assign (chromaPlaneBytes, 0);
        impl.vp8V.assign (chromaPlaneBytes, 0);
    }

    const auto absoluteStride = static_cast<std::size_t> (nv12Stride);
    const auto* const lumaPlane = nv12Data;
    const auto* const chromaPlane = nv12Data + lumaPlaneBytes;
    const auto chromaHeight = height / 2u;
    const auto chromaWidth = width / 2u;

    for (std::uint32_t y = 0; y < height; ++y)
        std::memcpy (impl.vp8Y.data() + static_cast<std::size_t> (y) * width,
                     lumaPlane + static_cast<std::size_t> (y) * absoluteStride, width);

    // NV12 interleaved UV -> I420 planar U/V.
    for (std::uint32_t y = 0; y < chromaHeight; ++y)
    {
        const auto* const uvRow = chromaPlane + static_cast<std::size_t> (y) * absoluteStride;
        auto* const uRow = impl.vp8U.data() + static_cast<std::size_t> (y) * chromaWidth;
        auto* const vRow = impl.vp8V.data() + static_cast<std::size_t> (y) * chromaWidth;
        for (std::uint32_t x = 0; x < chromaWidth; ++x)
        {
            uRow[x] = uvRow[static_cast<std::size_t> (x) * 2u];
            vRow[x] = uvRow[static_cast<std::size_t> (x) * 2u + 1u];
        }
    }

    Vp8SourceFrame frame;
    frame.pts = impl.vp8FrameIndex++;
    frame.duration = 1;
    frame.forceKeyframe = forceKeyframe;
    frame.y = impl.vp8Y.data();
    frame.u = impl.vp8U.data();
    frame.v = impl.vp8V.data();
    frame.strideY = static_cast<int> (width);
    frame.strideU = static_cast<int> (width / 2u);
    frame.strideV = static_cast<int> (width / 2u);

    Vp8EncodedFrame encoded;
    const auto encodeStatus = impl.vp8Encoder.encode (frame, impl.vp8Packet, encoded);
    if (! encodeStatus)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                            0, encodeStatus.message);
    }

    if (encoded.payload.empty()
        || encoded.payload.size() > impl.settings.maxEncodedAccessUnitBytes)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return makeSuccess();
    }

    CapturedH264AccessUnit accessUnit;
    accessUnit.captureTimestamp100ns = timestamp100ns;
    accessUnit.durationMicros = durationMicros != 0
        ? durationMicros
        : static_cast<std::uint32_t> (std::max<std::int64_t> (1,
              1'000'000 / std::max<std::uint32_t> (impl.settings.frameRate, 1)));
    accessUnit.randomAccess = encoded.keyframe;
    accessUnit.codec = transport::CodecKind::vp8;
    accessUnit.bytes.assign (encoded.payload.begin(), encoded.payload.end());
    if (encoded.keyframe)
        accessUnit.codecConfig.assign (kVp8IntervalCodecConfigTag,
                                       kVp8IntervalCodecConfigTag + kVp8IntervalCodecConfigBytes);
    accessUnit.width = width;
    accessUnit.height = height;
    accessUnit.frameRate = impl.settings.frameRate;

    output.hasAccessUnit = true;
    output.accessUnit = std::move (accessUnit);
    impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
    return makeSuccess();
}

// ---------------------------------------------------------------------------
// JPEG preview via the native FFmpeg mjpeg encoder
// ---------------------------------------------------------------------------

[[nodiscard]] bool jpegPreviewSettingsValid (
    const MediaFoundationJpegPreviewSettings& settings) noexcept
{
    return settings.maxWidth >= kMinimumPreviewDimension
        && settings.maxHeight >= kMinimumPreviewDimension
        && settings.maxWidth <= kMaximumPreviewDimension
        && settings.maxHeight <= kMaximumPreviewDimension
        && settings.maxFrameRate >= kMinimumPreviewFrameRate
        && settings.maxFrameRate <= kMaximumPreviewFrameRate
        && settings.jpegQuality >= kMinimumPreviewJpegQuality
        && settings.jpegQuality <= kMaximumPreviewJpegQuality
        && settings.maxJpegBytes >= kMinimumPreviewJpegBytes
        && settings.maxJpegBytes <= kMaximumPreviewJpegBytes;
}

[[nodiscard]] MediaFoundationVideoResult ensureJpegEncoder (
    MediaFoundationH264Capture::Impl& impl)
{
    if (impl.jpegEncoder != nullptr)
        return makeSuccess();

    const AVCodec* codec = avcodec_find_encoder (AV_CODEC_ID_MJPEG);
    if (codec == nullptr)
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "libavcodec has no MJPEG encoder for camera preview");

    AvCodecContextPtr context { avcodec_alloc_context3 (codec) };
    if (context == nullptr)
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "could not allocate the preview encoder context");

    // Preview geometry: fit inside maxWidth x maxHeight preserving aspect.
    const auto srcW = static_cast<int> (impl.settings.width);
    const auto srcH = static_cast<int> (impl.settings.height);
    const auto maxW = static_cast<int> (impl.settings.localPreview.maxWidth);
    const auto maxH = static_cast<int> (impl.settings.localPreview.maxHeight);
    auto outW = std::min (srcW, maxW);
    auto outH = static_cast<int> (static_cast<std::int64_t> (outW) * srcH / srcW);
    if (outH > maxH)
    {
        outH = maxH;
        outW = static_cast<int> (static_cast<std::int64_t> (outH) * srcW / srcH);
    }
    outW = std::max (outW, 16);
    outH = std::max (outH, 16);

    // MJPEG accepts a small family of YUV formats; pick the first supported.
    static constexpr AVPixelFormat jpegCandidates[] = {
        AV_PIX_FMT_YUVJ420P, AV_PIX_FMT_YUVJ422P, AV_PIX_FMT_YUVJ444P,
        AV_PIX_FMT_YUV420P, AV_PIX_FMT_NV12
    };
    impl.jpegPixelFormat = AV_PIX_FMT_NONE;
    for (const auto candidate : jpegCandidates)
    {
        if (encoderAcceptsPixelFormat (codec, candidate))
        {
            impl.jpegPixelFormat = candidate;
            break;
        }
    }
    if (impl.jpegPixelFormat == AV_PIX_FMT_NONE)
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "MJPEG encoder accepts no usable pixel format");

    context->width = outW;
    context->height = outH;
    context->pix_fmt = impl.jpegPixelFormat;
    context->time_base = AVRational { 1, 1'000'000 };
    context->framerate = AVRational { 1, 1 };
    // jpegQuality is 1..100 (higher = better); qscale runs 2..31 inverted.
    const auto qscale = static_cast<int> (std::clamp<std::int64_t> (
        31 - (static_cast<std::int64_t> (impl.settings.localPreview.jpegQuality) * 29) / 100,
        2, 31));
    context->qmin = qscale;
    context->qmax = qscale;
    if (context->priv_data != nullptr)
        (void) av_opt_set_int (context->priv_data, "q", qscale, 0);

    const int openResult = avcodec_open2 (context.get(), codec, nullptr);
    if (openResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::encoderOutputFailed,
                                  openResult, "MJPEG preview encoder failed to open");

    impl.rawJpegEncoder = context.get();
    impl.jpegEncoder = std::move (context);
    impl.jpegFrame = makeAvFrame();
    impl.jpegPacket = makeAvPacket();
    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult makeJpegPreviewFromNv12 (
    MediaFoundationH264Capture::Impl& impl,
    const std::uint8_t* nv12Data,
    int nv12Stride,
    std::int64_t captureTimestamp100ns,
    MediaFoundationJpegPreviewFrame& preview)
{
    const auto openResult = ensureJpegEncoder (impl);
    if (! openResult)
        return openResult;

    const auto srcW = static_cast<int> (impl.settings.width);
    const auto srcH = static_cast<int> (impl.settings.height);
    const auto dstW = impl.rawJpegEncoder->width;
    const auto dstH = impl.rawJpegEncoder->height;

    // Convert NV12 -> jpeg pixel format at preview dimensions using the
    // persistent preview sws context.
    if (impl.previewSws == nullptr
        || impl.previewSwsSourceWidth != srcW || impl.previewSwsSourceHeight != srcH)
    {
        if (impl.previewSws != nullptr)
            sws_freeContext (impl.previewSws);
        impl.previewSws = sws_getContext (srcW, srcH, AV_PIX_FMT_NV12,
                                          dstW, dstH, impl.jpegPixelFormat,
                                          SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (impl.previewSws == nullptr)
            return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                                "could not create the preview conversion context");
        impl.previewSwsSourceWidth = srcW;
        impl.previewSwsSourceHeight = srcH;
    }

    // Give jpegFrame a real AVBufferRef-backed allocation so the encoder can
    // safely reference it; sws writes directly into its planes.
    av_frame_unref (impl.jpegFrame.get());
    impl.jpegFrame->width = dstW;
    impl.jpegFrame->height = dstH;
    impl.jpegFrame->format = static_cast<int> (impl.jpegPixelFormat);
    const int bufferResult = av_frame_get_buffer (impl.jpegFrame.get(), 0);
    if (bufferResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::encoderOutputFailed,
                                  bufferResult, "could not allocate the preview frame");

    const std::size_t lumaBytes = static_cast<std::size_t> (srcW) * srcH;
    const int srcLinesizes[4] = { nv12Stride, nv12Stride, 0, 0 };
    const uint8_t* srcData[4] = { nv12Data, nv12Data + lumaBytes, nullptr, nullptr };

    const int converted = sws_scale (impl.previewSws, srcData, srcLinesizes, 0, srcH,
                                     impl.jpegFrame->data, impl.jpegFrame->linesize);
    if (converted <= 0)
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "preview conversion produced no scanlines");

    impl.jpegFrame->pts = captureTimestamp100ns / 10;
    impl.jpegFrame->time_base = AVRational { 1, 1'000'000 };

    int sendResult = avcodec_send_frame (impl.rawJpegEncoder, impl.jpegFrame.get());
    if (sendResult == AVERROR(EAGAIN))
    {
        // Drain one pending packet, then retry.
        avcodec_receive_packet (impl.rawJpegEncoder, impl.jpegPacket.get());
        av_packet_unref (impl.jpegPacket.get());
        sendResult = avcodec_send_frame (impl.rawJpegEncoder, impl.jpegFrame.get());
    }
    if (sendResult < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::encoderOutputFailed,
                                  sendResult, "preview frame send failed");

    const int receive = avcodec_receive_packet (impl.rawJpegEncoder,
                                                impl.jpegPacket.get());
    if (receive < 0)
        return makeFfmpegFailure (MediaFoundationVideoError::encoderOutputFailed,
                                  receive, "preview encoder produced no packet");

    const auto* const packet = impl.jpegPacket.get();
    if (packet->size <= 0
        || static_cast<std::size_t> (packet->size) > impl.settings.localPreview.maxJpegBytes)
    {
        av_packet_unref (impl.jpegPacket.get());
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0,
                            "preview JPEG exceeded its byte bound");
    }

    preview.captureTimestamp100ns = captureTimestamp100ns;
    preview.width = static_cast<std::uint32_t> (dstW);
    preview.height = static_cast<std::uint32_t> (dstH);
    preview.jpegBytes.assign (packet->data, packet->data + packet->size);
    av_packet_unref (impl.jpegPacket.get());
    return makeSuccess();
}

// ---------------------------------------------------------------------------
// Public capture API
// ---------------------------------------------------------------------------

} // namespace

MediaFoundationH264Capture::MediaFoundationH264Capture()
    : impl (std::make_unique<Impl>())
{
}

MediaFoundationH264Capture::~MediaFoundationH264Capture()
{
    stop();
}

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraDevices (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    devices.clear();

    std::vector<CameraDeviceInfo> found;
    const auto result = enumerateFfmpegCameraDevices (found);
    if (! result)
        return result;

    for (const auto& device : found)
    {
        MediaFoundationCameraDevice out;
        out.symbolicLink = utf8ToWide (device.deviceName);
        out.friendlyName = utf8ToWide (device.friendlyName);
        devices.push_back (std::move (out));
    }

    return makeSuccess();
}

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraModes (
    const std::wstring& cameraSymbolicLink,
    std::vector<MediaFoundationCameraMode>& modes)
{
    modes.clear();

    std::vector<CameraDeviceInfo> devices;
    const auto deviceResult = enumerateFfmpegCameraDevices (devices);
    if (! deviceResult)
        return deviceResult;
    if (devices.empty())
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                            "no video-capture devices are available");

    const auto wantedName = wideToUtf8 (cameraSymbolicLink);
    std::string deviceName = devices.front().deviceName;
    for (const auto& device : devices)
    {
        if (device.deviceName == wantedName)
        {
            deviceName = device.deviceName;
            break;
        }
    }

    // FFmpeg exposes no portable mode-capability list, so probe a bounded set
    // of common modes and keep the geometry each open actually negotiated.
    // This is an explicit UI query and each probe briefly opens the device.
    struct Candidate { std::uint32_t w, h, fps; };
    const std::array<Candidate, 8> candidates {{
        { 640, 480, 30 }, { 640, 480, 15 }, { 1'280, 720, 30 }, { 1'280, 720, 15 },
        { 1'920, 1'080, 30 }, { 1'920, 1'080, 15 }, { 320, 240, 30 }, { 424, 240, 30 }
    }};

    std::vector<MediaFoundationCameraMode> verified;
    auto recordProbe = [&verified] (const CameraProbe& probe)
    {
        if (probe.videoStreamIndex < 0 || probe.width == 0 || probe.height == 0)
            return;
        MediaFoundationCameraMode mode;
        mode.width = probe.width;
        mode.height = probe.height;
        if (probe.frameRate.num > 0 && probe.frameRate.den > 0)
            mode.frameRate = static_cast<std::uint32_t> (std::lround (
                static_cast<double> (probe.frameRate.num) / probe.frameRate.den));
        if (! mode.isValid())
            return;
        for (const auto& existing : verified)
        {
            if (existing.width == mode.width && existing.height == mode.height
                && existing.frameRate == mode.frameRate)
                return;
        }
        verified.push_back (mode);
    };

    // First probe: unconstrained open gives the device's default negotiation.
    {
        CameraProbe probe;
        if (probeCamera (deviceName, 0, 0, 0, probe))
            recordProbe (probe);
    }

    for (const auto& candidate : candidates)
    {
        if (verified.size() >= 8)
            break;
        CameraProbe probe;
        if (probeCamera (deviceName, candidate.w, candidate.h, candidate.fps, probe))
            recordProbe (probe);
    }

    modes = std::move (verified);
    return makeSuccess();
}

MediaFoundationVideoResult MediaFoundationH264Capture::start (
    const MediaFoundationVideoCaptureSettings& settings)
{
    if (! settings.isValid())
        return makeFailure (MediaFoundationVideoError::invalidSettings, 0,
                            "width/height, frame rate, bitrate, or access-unit bound is invalid");
    if (impl == nullptr)
        impl = std::make_unique<Impl>();
    if (impl->running.load (std::memory_order_acquire))
        return makeFailure (MediaFoundationVideoError::alreadyRunning, 0,
                            "capture is already active");

    impl->settings = settings;
    impl->ownerThread = std::this_thread::get_id();

    // Resolve the requested camera device.
    std::vector<CameraDeviceInfo> devices;
    const auto deviceResult = enumerateFfmpegCameraDevices (devices);
    if (! deviceResult)
    {
        impl->lastNativeError.store (deviceResult.nativeError, std::memory_order_relaxed);
        impl->clear();
        return deviceResult;
    }
    if (devices.empty())
    {
        impl->clear();
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                            "no video-capture devices are available");
    }

    const auto wantedName = wideToUtf8 (settings.cameraSymbolicLink);
    std::string deviceName = devices.front().deviceName;
    if (! wantedName.empty())
    {
        bool found = false;
        for (const auto& device : devices)
        {
            if (device.deviceName == wantedName)
            {
                deviceName = device.deviceName;
                found = true;
                break;
            }
        }
        if (! found)
        {
            impl->clear();
            return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                                "requested camera device was not found");
        }
    }

    const auto probeResult = probeCamera (deviceName, settings.width, settings.height,
                                          settings.frameRate, impl->probe);
    if (! probeResult)
    {
        impl->lastNativeError.store (probeResult.nativeError, std::memory_order_relaxed);
        impl->clear();
        return probeResult;
    }

    // The pipeline always scales to the requested settings geometry, so the
    // status/AU dimensions are the settings values, not the probe's.
    impl->width.store (settings.width, std::memory_order_relaxed);
    impl->height.store (settings.height, std::memory_order_relaxed);
    impl->frameRate.store (settings.frameRate, std::memory_order_relaxed);

    // Pre-size the encoder input buffer so its AVBufferRef never sees a
    // reallocating vector.
    {
        const std::size_t luma = static_cast<std::size_t> (settings.width)
            * settings.height;
        impl->nv12Buffer.resize (luma + luma / 2u);
    }

    // VP8 interval path (libvpx) — identical contract to the MF backend.
    if (settings.codec == transport::CodecKind::vp8)
    {
        if (! vp8IntervalCodecAvailable())
        {
            impl->clear();
            return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable,
                                0, "this build has no libvpx; interval VP8 capture is unavailable");
        }

        Vp8IntervalCodecSettings vp8Settings;
        vp8Settings.width = impl->width.load (std::memory_order_relaxed);
        vp8Settings.height = impl->height.load (std::memory_order_relaxed);
        vp8Settings.frameRate = settings.frameRate;
        vp8Settings.bitrateBps = static_cast<int> (settings.targetBitrateBitsPerSecond);
        const auto vp8Status = impl->vp8Encoder.configure (vp8Settings);
        if (! vp8Status)
        {
            impl->clear();
            return makeFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed,
                                0, vp8Status.message);
        }

        impl->vp8Active = true;
        impl->vp8FrameIndex = 0;
        impl->encoderKind.store (H264EncoderKind::vp8, std::memory_order_relaxed);
        impl->keyframeRequestSupported.store (true, std::memory_order_relaxed);
    }
    else
    {
        const auto encoderResult = createPreferredH264Encoder (*impl);
        if (! encoderResult)
        {
            impl->lastNativeError.store (encoderResult.nativeError, std::memory_order_relaxed);
            impl->clear();
            return encoderResult;
        }
    }

    impl->capturedSourceSamples.store (0, std::memory_order_relaxed);
    impl->emittedAccessUnits.store (0, std::memory_order_relaxed);
    impl->droppedAccessUnits.store (0, std::memory_order_relaxed);
    impl->forcedKeyframeRequests.store (0, std::memory_order_relaxed);
    impl->rejectedKeyframeRequests.store (0, std::memory_order_relaxed);
    impl->emittedPreviewFrames.store (0, std::memory_order_relaxed);
    impl->droppedPreviewFrames.store (0, std::memory_order_relaxed);
    impl->emittedNativePreviewFrames.store (0, std::memory_order_relaxed);
    impl->droppedNativePreviewFrames.store (0, std::memory_order_relaxed);
    impl->lastNativeError.store (0, std::memory_order_relaxed);
    impl->running.store (true, std::memory_order_release);
    return makeSuccess();
}

void MediaFoundationH264Capture::stop() noexcept
{
    if (impl != nullptr)
        impl->clear();
}

MediaFoundationCaptureReadResult MediaFoundationH264Capture::readNext()
{
    MediaFoundationCaptureReadResult result;
    if (impl == nullptr || ! impl->running.load (std::memory_order_acquire))
    {
        result.result = makeFailure (MediaFoundationVideoError::notRunning, 0,
                                     "readNext was called while capture is stopped");
        return result;
    }
    if (! impl->isOwnerThread())
    {
        result.result = makeFailure (MediaFoundationVideoError::wrongThread, 0,
                                     "capture transforms must stay on their owner worker thread");
        return result;
    }

    if (! impl->pendingAccessUnits.empty())
    {
        result.hasAccessUnit = true;
        result.accessUnit = std::move (impl->pendingAccessUnits.front());
        impl->pendingAccessUnits.erase (impl->pendingAccessUnits.begin());
        return result;
    }

    bool gotFrame = false;
    const auto frameResult = readCameraFrame (*impl, gotFrame);
    if (! frameResult)
    {
        impl->lastNativeError.store (frameResult.nativeError, std::memory_order_relaxed);
        result.result = frameResult;
        return result;
    }
    if (! gotFrame)
        return result;

    impl->capturedSourceSamples.fetch_add (1, std::memory_order_relaxed);
    const auto* const cameraFrame = impl->cameraFrame.get();
    const auto timestamp100ns = cameraFrameTimestamp100ns (*impl, cameraFrame);
    const auto durationMicros = cameraFrameDurationMicros (*impl, cameraFrame);

    std::uint8_t* nv12Data = nullptr;
    int nv12Stride = 0;
    const auto scaleResult = scaleCameraFrameToNv12 (*impl, cameraFrame,
                                                     nv12Data, nv12Stride);
    if (! scaleResult)
    {
        impl->lastNativeError.store (scaleResult.nativeError, std::memory_order_relaxed);
        result.result = scaleResult;
        return result;
    }
    ++impl->nextFrameIndex;

    // --- Previews (best-effort; never fail the capture read) ---
    const auto sourceFrameRate = impl->frameRate.load (std::memory_order_relaxed);
    const auto shouldAdvancePreviewCadence = [&] (const std::uint32_t targetRate,
                                                   std::uint32_t& storedSourceRate,
                                                   std::uint32_t& storedTargetRate,
                                                   std::uint32_t& accumulator) noexcept
    {
        if (targetRate == 0 || sourceFrameRate == 0)
            return false;
        if (storedSourceRate != sourceFrameRate || storedTargetRate != targetRate)
        {
            storedSourceRate = sourceFrameRate;
            storedTargetRate = targetRate;
            accumulator = sourceFrameRate - 1u;
        }
        const auto nextPhase = static_cast<std::uint64_t> (accumulator) + targetRate;
        if (nextPhase < sourceFrameRate)
        {
            accumulator = static_cast<std::uint32_t> (nextPhase);
            return false;
        }
        accumulator = static_cast<std::uint32_t> (nextPhase - sourceFrameRate);
        return true;
    };

    const auto& nativePreviewSettings = impl->settings.nativePreview;
    const auto nativePreviewTargetRate = nativePreviewSettings.enabled && sourceFrameRate != 0
        ? std::min (nativePreviewSettings.maxFrameRate, sourceFrameRate)
        : 0u;
    if (shouldAdvancePreviewCadence (nativePreviewTargetRate,
                                     impl->nativePreviewCadenceSourceRate,
                                     impl->nativePreviewCadenceTargetRate,
                                     impl->nativePreviewCadenceAccumulator))
    {
        try
        {
            MediaFoundationNv12PreviewFrame preview;
            const auto width = impl->width.load (std::memory_order_relaxed);
            const auto height = impl->height.load (std::memory_order_relaxed);
            const std::size_t lumaBytes = static_cast<std::size_t> (width) * height;
            const std::size_t totalBytes = lumaBytes + lumaBytes / 2u;
            if (totalBytes <= nativePreviewSettings.maxFrameBytes)
            {
                preview.generation = ++impl->nextNativePreviewGeneration;
                preview.captureTimestamp100ns = timestamp100ns;
                preview.width = width;
                preview.height = height;
                preview.nv12Bytes.assign (impl->nv12Buffer.begin(),
                                          impl->nv12Buffer.begin()
                                              + static_cast<std::ptrdiff_t> (totalBytes));
                result.hasNativePreviewFrame = true;
                result.nativePreviewFrame = std::move (preview);
                impl->emittedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
            }
            else
            {
                impl->droppedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
            }
        }
        catch (...)
        {
            impl->droppedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
        }
    }

    const auto& previewSettings = impl->settings.localPreview;
    const auto previewTargetRate = previewSettings.enabled && sourceFrameRate != 0
        ? std::min (previewSettings.maxFrameRate, sourceFrameRate)
        : 0u;
    if (shouldAdvancePreviewCadence (previewTargetRate,
                                     impl->previewCadenceSourceRate,
                                     impl->previewCadenceTargetRate,
                                     impl->previewCadenceAccumulator))
    {
        try
        {
            MediaFoundationJpegPreviewFrame preview;
            const auto previewResult = makeJpegPreviewFromNv12 (*impl, nv12Data, nv12Stride,
                                                              timestamp100ns, preview);
            if (previewResult && ! preview.jpegBytes.empty())
            {
                result.hasPreviewFrame = true;
                result.previewFrame = std::move (preview);
                impl->emittedPreviewFrames.fetch_add (1, std::memory_order_relaxed);
            }
            else
            {
                impl->droppedPreviewFrames.fetch_add (1, std::memory_order_relaxed);
            }
        }
        catch (...)
        {
            impl->droppedPreviewFrames.fetch_add (1, std::memory_order_relaxed);
        }
    }

    // --- Encode ---
    const auto requestedKeyframeForInput = impl->keyframeRequested.exchange (
        false, std::memory_order_acq_rel);

    if (impl->vp8Active)
    {
        if (requestedKeyframeForInput)
        {
            impl->vp8Encoder.requestKeyframe();
            impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
        }

        const auto vp8Result = encodeVp8Frame (*impl, nv12Data, nv12Stride,
                                               timestamp100ns, durationMicros,
                                               requestedKeyframeForInput, result);
        if (! vp8Result)
        {
            impl->lastNativeError.store (vp8Result.nativeError, std::memory_order_relaxed);
            result.result = vp8Result;
        }
        return result;
    }

    if (requestedKeyframeForInput)
    {
        // FFmpeg has no per-codec SetValue probe; the frame-level IDR request
        // is applied at send time. Count it optimistically — the pipeline
        // validates real random-access output before trusting a boundary.
        impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
    }

    std::vector<CapturedH264AccessUnit> produced;
    const auto encodeResult = encodeH264Frame (*impl,
                                               timestamp100ns, durationMicros,
                                               requestedKeyframeForInput, produced);
    if (! encodeResult)
    {
        impl->lastNativeError.store (encodeResult.nativeError, std::memory_order_relaxed);
        result.result = encodeResult;
        return result;
    }

    impl->pendingAccessUnits.insert (impl->pendingAccessUnits.end(),
                                     std::make_move_iterator (produced.begin()),
                                     std::make_move_iterator (produced.end()));

    if (! impl->pendingAccessUnits.empty())
    {
        result.hasAccessUnit = true;
        result.accessUnit = std::move (impl->pendingAccessUnits.front());
        impl->pendingAccessUnits.erase (impl->pendingAccessUnits.begin());
    }

    return result;
}

void MediaFoundationH264Capture::requestKeyFrame() noexcept
{
    if (impl != nullptr && impl->running.load (std::memory_order_acquire))
        impl->keyframeRequested.store (true, std::memory_order_release);
}

MediaFoundationVideoCaptureStatus MediaFoundationH264Capture::getStatus() const noexcept
{
    MediaFoundationVideoCaptureStatus status;
    if (impl == nullptr)
        return status;

    status.running = impl->running.load (std::memory_order_acquire);
    status.keyframeRequestSupported = impl->keyframeRequestSupported.load (
        std::memory_order_relaxed);
    status.encoderKind = impl->encoderKind.load (std::memory_order_relaxed);
    status.usingSynchronousEncoder = impl->usingSynchronousEncoder.load (
        std::memory_order_relaxed);
    status.width = impl->width.load (std::memory_order_relaxed);
    status.height = impl->height.load (std::memory_order_relaxed);
    status.frameRate = impl->frameRate.load (std::memory_order_relaxed);
    status.capturedSourceSamples = impl->capturedSourceSamples.load (
        std::memory_order_relaxed);
    status.emittedAccessUnits = impl->emittedAccessUnits.load (std::memory_order_relaxed);
    status.droppedAccessUnits = impl->droppedAccessUnits.load (std::memory_order_relaxed);
    status.forcedKeyframeRequests = impl->forcedKeyframeRequests.load (
        std::memory_order_relaxed);
    status.rejectedKeyframeRequests = impl->rejectedKeyframeRequests.load (
        std::memory_order_relaxed);
    status.emittedPreviewFrames = impl->emittedPreviewFrames.load (
        std::memory_order_relaxed);
    status.droppedPreviewFrames = impl->droppedPreviewFrames.load (
        std::memory_order_relaxed);
    status.emittedNativePreviewFrames = impl->emittedNativePreviewFrames.load (
        std::memory_order_relaxed);
    status.droppedNativePreviewFrames = impl->droppedNativePreviewFrames.load (
        std::memory_order_relaxed);
    status.lastNativeError = impl->lastNativeError.load (std::memory_order_relaxed);
    return status;
}

bool MediaFoundationH264Capture::isRunning() const noexcept
{
    return impl != nullptr && impl->running.load (std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// Settings validation + error descriptions (platform-neutral, shared contract)
// ---------------------------------------------------------------------------

bool MediaFoundationVideoCaptureSettings::isValid() const noexcept
{
    return validDimensions (width, height)
        && frameRate >= kMinimumFrameRate && frameRate <= kMaximumFrameRate
        && targetBitrateBitsPerSecond >= kMinimumBitrate
        && targetBitrateBitsPerSecond <= kMaximumBitrate
        && maxEncodedAccessUnitBytes >= kMinimumEncodedAccessUnitBytes
        && maxEncodedAccessUnitBytes <= transport::kMaxVideoEncodedBytes
        && localPreview.isValid()
        && nativePreview.isValid();
}

bool MediaFoundationJpegPreviewSettings::isValid() const noexcept
{
    return jpegPreviewSettingsValid (*this);
}

bool MediaFoundationNv12PreviewSettings::isValid() const noexcept
{
    return maxFrameRate >= kMinimumPreviewFrameRate
        && maxFrameRate <= kMaximumNativePreviewFrameRate
        && maxFrameBytes >= kMinimumNativePreviewFrameBytes
        && maxFrameBytes <= kMaximumNativePreviewFrameBytes;
}

bool MediaFoundationH264DecoderSettings::isValid() const noexcept
{
    return validDimensions (width, height)
        && frameRate >= kMinimumFrameRate && frameRate <= kMaximumFrameRate
        && maxDecodedFrameBytes >= static_cast<std::size_t> (width) * height * 3u / 2u
        && maxDecodedFrameBytes <= 64u * 1024u * 1024u;
}

const char* describeMediaFoundationVideoError (MediaFoundationVideoError error) noexcept
{
    switch (error)
    {
        case MediaFoundationVideoError::none:                         return "ok";
        case MediaFoundationVideoError::unsupportedPlatform:          return "camera video backend is unavailable on this platform";
        case MediaFoundationVideoError::invalidSettings:              return "video settings are invalid";
        case MediaFoundationVideoError::alreadyRunning:               return "video capture is already running";
        case MediaFoundationVideoError::notRunning:                   return "video capture is not running";
        case MediaFoundationVideoError::wrongThread:                  return "video transform was called from its non-owner thread";
        case MediaFoundationVideoError::mediaFoundationStartupFailed: return "camera media backend failed to initialise";
        case MediaFoundationVideoError::deviceEnumerationFailed:      return "camera enumeration failed";
        case MediaFoundationVideoError::requestedDeviceNotFound:      return "requested camera device was not found";
        case MediaFoundationVideoError::cameraActivationFailed:       return "camera activation failed";
        case MediaFoundationVideoError::sourceReaderCreationFailed:   return "camera source reader creation failed";
        case MediaFoundationVideoError::sourceFormatFailed:           return "camera could not provide the requested video format";
        case MediaFoundationVideoError::h264EncoderUnavailable:       return "no compatible hardware or software H.264 encoder was found";
        case MediaFoundationVideoError::h264EncoderConfigurationFailed:return "H.264 encoder configuration failed";
        case MediaFoundationVideoError::h264DecoderUnavailable:       return "no compatible H.264 decoder was found";
        case MediaFoundationVideoError::h264DecoderConfigurationFailed:return "H.264 decoder configuration failed";
        case MediaFoundationVideoError::captureReadFailed:            return "camera sample read failed";
        case MediaFoundationVideoError::encoderInputFailed:           return "H.264 encoder input failed";
        case MediaFoundationVideoError::encoderOutputFailed:          return "H.264 encoder output failed";
        case MediaFoundationVideoError::decoderInputFailed:           return "H.264 decoder input failed";
        case MediaFoundationVideoError::decoderOutputFailed:          return "H.264 decoder output failed";
        case MediaFoundationVideoError::accessUnitTooLarge:           return "encoded H.264 access unit exceeds its configured bound";
        case MediaFoundationVideoError::invalidAccessUnit:            return "H.264 access unit is invalid";
    }

    return "unknown camera video error";
}

} // namespace ninjam::video
