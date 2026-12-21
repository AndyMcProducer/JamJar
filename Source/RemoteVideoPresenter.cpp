#include "RemoteVideoPresenter.h"
#include "Vp8IntervalCodec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <utility>
#include <vector>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <wincodec.h>
 #include <wrl/client.h>
#elif defined(__APPLE__)
 #include "AppleJpeg.h"
#endif

namespace ninjam::video
{
namespace
{

constexpr std::uint32_t kMinimumPresentationDimension = 16;
constexpr std::uint32_t kMaximumPresentationDimension = 7'680;
constexpr std::size_t kMinimumSnapshotBytes = 1'024;

[[nodiscard]] bool setReason (std::string* reason, std::string detail)
{
    if (reason != nullptr)
        *reason = std::move (detail);
    return false;
}

[[nodiscard]] bool checkedMultiply (const std::size_t left,
                                    const std::size_t right,
                                    std::size_t& result) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left)
        return false;

    result = left * right;
    return true;
}

[[nodiscard]] bool checkedAdd (const std::size_t left,
                                const std::size_t right,
                                std::size_t& result) noexcept
{
    if (left > std::numeric_limits<std::size_t>::max() - right)
        return false;

    result = left + right;
    return true;
}

[[nodiscard]] bool startsWithAnnexBStartCode (std::span<const std::uint8_t> bytes,
                                                const std::size_t offset,
                                                std::size_t& startCodeBytes) noexcept
{
    startCodeBytes = 0;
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

// NJVU permits a keyframe that carries Annex-B SPS/PPS rather than a separate
// AVCDecoderConfigurationRecord. MediaFoundationH264Decoder requires the
// configuration as its own span, so recover just those parameter-set NALs.
[[nodiscard]] std::vector<std::uint8_t> extractAnnexBParameterSets (
    const std::span<const std::uint8_t> accessUnit)
{
    std::vector<std::uint8_t> parameterSets;

    for (std::size_t position = 0; position < accessUnit.size();)
    {
        std::size_t startCodeBytes = 0;
        if (! startsWithAnnexBStartCode (accessUnit, position, startCodeBytes))
        {
            ++position;
            continue;
        }

        const auto nalOffset = position + startCodeBytes;
        if (nalOffset >= accessUnit.size())
            break;

        auto next = nalOffset;
        while (next < accessUnit.size())
        {
            std::size_t nextStartCodeBytes = 0;
            if (startsWithAnnexBStartCode (accessUnit, next, nextStartCodeBytes))
                break;
            ++next;
        }

        const auto nalType = static_cast<std::uint8_t> (accessUnit[nalOffset] & 0x1fu);
        if (nalType == 7u || nalType == 8u)
            parameterSets.insert (parameterSets.end(),
                                  accessUnit.begin() + static_cast<std::ptrdiff_t> (position),
                                  accessUnit.begin() + static_cast<std::ptrdiff_t> (next));

        if (next <= position)
            break;
        position = next;
    }

    return parameterSets;
}

// Scratch I420 planes owned by one VP8 interval decode so libvpx output is
// copied into caller storage exactly like the Media Foundation NV12 path.
struct Vp8IntervalDecodeScratch
{
    std::vector<std::uint8_t> y;
    std::vector<std::uint8_t> u;
    std::vector<std::uint8_t> v;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

// Decodes one VP8 access unit into a single NV12 presentation frame. VP8 is
// error-resilient with no B-frame reorder, so every AU yields exactly one
// image and there is no finish()/drain step.
[[nodiscard]] bool decodeVp8IntervalAccessUnit (
    Vp8IntervalDecoder& decoder,
    const transport::VideoAccessUnitView& accessUnit,
    const std::uint32_t width,
    const std::uint32_t height,
    Vp8IntervalDecodeScratch& scratch,
    std::vector<DecodedNv12VideoFrame>& completedFrames,
    std::string& detail)
{
    if (scratch.width != width || scratch.height != height)
    {
        scratch.y.assign (static_cast<std::size_t> (width) * height, 0);
        scratch.u.assign (static_cast<std::size_t> (width) * height / 4u, 0);
        scratch.v.assign (static_cast<std::size_t> (width) * height / 4u, 0);
        scratch.width = width;
        scratch.height = height;
    }

    Vp8DecodedFrame decoded;
    decoded.width = width;
    decoded.height = height;
    decoded.y = scratch.y.data();
    decoded.u = scratch.u.data();
    decoded.v = scratch.v.data();
    decoded.strideY = static_cast<int> (width);
    decoded.strideU = static_cast<int> (width / 2u);
    decoded.strideV = static_cast<int> (width / 2u);

    const auto status = decoder.decode (accessUnit.bytes, decoded);
    if (! status)
    {
        detail = status.message;
        return false;
    }

    DecodedNv12VideoFrame frame;
    frame.timestamp100ns = static_cast<std::int64_t> (accessUnit.ptsDeltaMicros) * 10;
    frame.durationMicros = accessUnit.durationMicros;
    frame.width = width;
    frame.height = height;
    frame.stride = static_cast<std::int32_t> (width);

    const auto lumaBytes = static_cast<std::size_t> (width) * height;
    const auto chromaHeight = height / 2u;
    const auto chromaWidth = width / 2u;
    frame.nv12.resize (lumaBytes + static_cast<std::size_t> (width) * chromaHeight);
    for (std::uint32_t y = 0; y < height; ++y)
        std::memcpy (frame.nv12.data() + static_cast<std::size_t> (y) * width,
                     scratch.y.data() + static_cast<std::size_t> (y) * width, width);

    auto* const nv12Chroma = frame.nv12.data() + lumaBytes;
    for (std::uint32_t y = 0; y < chromaHeight; ++y)
    {
        const auto* const uRow = scratch.u.data() + static_cast<std::size_t> (y) * chromaWidth;
        const auto* const vRow = scratch.v.data() + static_cast<std::size_t> (y) * chromaWidth;
        auto* const destination = nv12Chroma + static_cast<std::size_t> (y) * width;
        for (std::uint32_t x = 0; x < chromaWidth; ++x)
        {
            destination[x * 2u] = uRow[x];
            destination[x * 2u + 1u] = vRow[x];
        }
    }

    completedFrames.push_back (std::move (frame));
    return true;
}

[[nodiscard]] bool validDecodedFrameLayout (const DecodedNv12VideoFrame& frame,
                                             std::size_t& absoluteStride,
                                             std::size_t& requiredBytes) noexcept
{
    absoluteStride = 0;
    requiredBytes = 0;

    if (frame.width < kMinimumPresentationDimension || frame.height < kMinimumPresentationDimension
        || frame.width > kMaximumPresentationDimension
        || frame.height > kMaximumPresentationDimension
        || (frame.width % 2u) != 0 || (frame.height % 2u) != 0)
        return false;

    const auto stride64 = frame.stride == 0
        ? static_cast<std::int64_t> (frame.width)
        : static_cast<std::int64_t> (frame.stride);
    if (stride64 == std::numeric_limits<std::int32_t>::min())
        return false;

    absoluteStride = static_cast<std::size_t> (stride64 < 0 ? -stride64 : stride64);
    if (absoluteStride < frame.width)
        return false;

    std::size_t lumaBytes = 0;
    std::size_t chromaBytes = 0;
    if (! checkedMultiply (absoluteStride, frame.height, lumaBytes)
        || ! checkedMultiply (absoluteStride, frame.height / 2u, chromaBytes)
        || ! checkedAdd (lumaBytes, chromaBytes, requiredBytes))
        return false;

    return frame.nv12.size() >= requiredBytes;
}

[[nodiscard]] bool choosePresentationDimensions (const std::uint32_t sourceWidth,
                                                   const std::uint32_t sourceHeight,
                                                   const RemoteVideoPresenterSettings& settings,
                                                   std::uint32_t& outputWidth,
                                                   std::uint32_t& outputHeight) noexcept
{
    outputWidth = sourceWidth;
    outputHeight = sourceHeight;
    if (sourceWidth <= settings.maxPresentationWidth
        && sourceHeight <= settings.maxPresentationHeight)
        return true;

    const auto widthRatio = static_cast<double> (settings.maxPresentationWidth)
                          / static_cast<double> (sourceWidth);
    const auto heightRatio = static_cast<double> (settings.maxPresentationHeight)
                           / static_cast<double> (sourceHeight);
    const auto scale = std::min (widthRatio, heightRatio);
    if (scale <= 0.0)
        return false;

    const auto scaledWidth = static_cast<std::uint64_t> (sourceWidth * scale);
    const auto scaledHeight = static_cast<std::uint64_t> (sourceHeight * scale);
    if (scaledWidth == 0 || scaledHeight == 0
        || scaledWidth > settings.maxPresentationWidth
        || scaledHeight > settings.maxPresentationHeight)
        return false;

    outputWidth = static_cast<std::uint32_t> (scaledWidth);
    outputHeight = static_cast<std::uint32_t> (scaledHeight);
    return true;
}

[[nodiscard]] std::uint8_t clampByte (const int value) noexcept
{
    return static_cast<std::uint8_t> (std::clamp (value, 0, 255));
}

// The MFT is configured for NV12, whose YUV samples conventionally use the
// studio/limited range. Conversion happens here rather than asking WIC to
// accept NV12, because WIC's NV12 converter availability varies by Windows
// edition while 24bpp BGR JPEG encoding is consistently available.
[[nodiscard]] bool convertNv12ToBgr (const DecodedNv12VideoFrame& frame,
                                      const RemoteVideoPresenterSettings& settings,
                                      std::vector<std::uint8_t>& bgr,
                                      std::uint32_t& outputWidth,
                                      std::uint32_t& outputHeight)
{
    std::size_t absoluteStride = 0;
    std::size_t requiredBytes = 0;
    if (! validDecodedFrameLayout (frame, absoluteStride, requiredBytes)
        || ! choosePresentationDimensions (frame.width, frame.height, settings,
                                           outputWidth, outputHeight))
        return false;

    std::size_t pixelCount = 0;
    std::size_t bgrBytes = 0;
    if (! checkedMultiply (outputWidth, outputHeight, pixelCount)
        || ! checkedMultiply (pixelCount, std::size_t { 3 }, bgrBytes)
        || bgrBytes > settings.maxRgbBytes)
        return false;

    bgr.resize (bgrBytes);

    const auto* const lumaPlane = frame.nv12.data();
    const auto* const chromaPlane = frame.nv12.data() + absoluteStride * frame.height;
    const bool negativeStride = frame.stride < 0;

    const auto lumaRow = [&] (const std::uint32_t sourceY) noexcept
    {
        const auto physicalY = negativeStride ? frame.height - 1u - sourceY : sourceY;
        return lumaPlane + static_cast<std::size_t> (physicalY) * absoluteStride;
    };
    const auto chromaRow = [&] (const std::uint32_t sourceY) noexcept
    {
        const auto chromaHeight = frame.height / 2u;
        const auto logicalY = sourceY / 2u;
        const auto physicalY = negativeStride ? chromaHeight - 1u - logicalY : logicalY;
        return chromaPlane + static_cast<std::size_t> (physicalY) * absoluteStride;
    };

    for (std::uint32_t y = 0; y < outputHeight; ++y)
    {
        const auto sourceY = static_cast<std::uint32_t> (
            (static_cast<std::uint64_t> (y) * frame.height) / outputHeight);
        const auto* const yRow = lumaRow (sourceY);
        const auto* const uvRow = chromaRow (sourceY);

        for (std::uint32_t x = 0; x < outputWidth; ++x)
        {
            const auto sourceX = static_cast<std::uint32_t> (
                (static_cast<std::uint64_t> (x) * frame.width) / outputWidth);
            const auto uvX = sourceX & ~std::uint32_t { 1 };

            const auto c = static_cast<int> (yRow[sourceX]) - 16;
            const auto d = static_cast<int> (uvRow[uvX]) - 128;
            const auto e = static_cast<int> (uvRow[uvX + 1u]) - 128;
            const auto r = (298 * std::max (c, 0) + 409 * e + 128) >> 8;
            const auto g = (298 * std::max (c, 0) - 100 * d - 208 * e + 128) >> 8;
            const auto b = (298 * std::max (c, 0) + 516 * d + 128) >> 8;

            const auto outputOffset = (static_cast<std::size_t> (y) * outputWidth + x) * 3u;
            bgr[outputOffset] = clampByte (b);
            bgr[outputOffset + 1u] = clampByte (g);
            bgr[outputOffset + 2u] = clampByte (r);
        }
    }

    return true;
}

#if defined(_WIN32)

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::string hresultDetail (const char* operation, const HRESULT result)
{
    return std::string { operation } + " failed (HRESULT "
         + std::to_string (static_cast<std::int32_t> (result)) + ").";
}

[[nodiscard]] bool encodeBgrJpegWithWic (const std::vector<std::uint8_t>& bgr,
                                          const std::uint32_t width,
                                          const std::uint32_t height,
                                          const RemoteVideoPresenterSettings& settings,
                                          std::vector<std::uint8_t>& jpeg,
                                          RemoteVideoPresenterError& error,
                                          std::string& detail)
{
    error = RemoteVideoPresenterError::none;
    detail.clear();
    jpeg.clear();

    std::size_t expectedBytes = 0;
    if (width == 0 || height == 0
        || ! checkedMultiply (static_cast<std::size_t> (width), height, expectedBytes)
        || ! checkedMultiply (expectedBytes, std::size_t { 3 }, expectedBytes)
        || expectedBytes != bgr.size()
        || expectedBytes > static_cast<std::size_t> (std::numeric_limits<UINT>::max()))
    {
        error = RemoteVideoPresenterError::decodedFrameInvalid;
        detail = "The converted BGR frame has an invalid size.";
        return false;
    }

    ComPtr<IWICImagingFactory> factory;
    auto result = CoCreateInstance (CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS (&factory));
    if (FAILED (result) || factory == nullptr)
    {
        error = RemoteVideoPresenterError::wicUnavailable;
        detail = hresultDetail ("Could not create the Windows Imaging Component factory", result);
        return false;
    }

    ComPtr<IStream> stream;
    result = CreateStreamOnHGlobal (nullptr, TRUE, &stream);
    if (FAILED (result) || stream == nullptr)
    {
        error = RemoteVideoPresenterError::wicUnavailable;
        detail = hresultDetail ("Could not create the JPEG memory stream", result);
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    result = factory->CreateEncoder (GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (FAILED (result) || encoder == nullptr)
    {
        error = RemoteVideoPresenterError::wicUnavailable;
        detail = hresultDetail ("Could not create the WIC JPEG encoder", result);
        return false;
    }

    if (FAILED (result = encoder->Initialize (stream.Get(), WICBitmapEncoderNoCache)))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not initialise the WIC JPEG encoder", result);
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    if (FAILED (result = encoder->CreateNewFrame (&frame, &options)) || frame == nullptr)
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not create a WIC JPEG frame", result);
        return false;
    }

    if (options != nullptr)
    {
        VARIANT quality {};
        quality.vt = VT_R4;
        quality.fltVal = static_cast<float> (settings.jpegQuality) / 100.0f;
        PROPBAG2 qualityProperty {};
        qualityProperty.pstrName = const_cast<LPOLESTR> (L"ImageQuality");
        // Some in-box JPEG encoders do not expose ImageQuality. Its absence is
        // harmless; encoding remains bounded by dimensions and output size.
        (void) options->Write (1, &qualityProperty, &quality);
    }

    if (FAILED (result = frame->Initialize (options.Get())))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not initialise the WIC JPEG frame", result);
        return false;
    }

    if (FAILED (result = frame->SetSize (width, height)))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not set the WIC JPEG frame dimensions", result);
        return false;
    }

    auto pixelFormat = GUID_WICPixelFormat24bppBGR;
    if (FAILED (result = frame->SetPixelFormat (&pixelFormat))
        || ! IsEqualGUID (pixelFormat, GUID_WICPixelFormat24bppBGR))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("The WIC JPEG encoder rejected 24bpp BGR input", result);
        return false;
    }

    const auto stride = static_cast<UINT> (static_cast<std::size_t> (width) * 3u);
    if (FAILED (result = frame->WritePixels (height, stride,
                                             static_cast<UINT> (bgr.size()),
                                             const_cast<BYTE*> (bgr.data()))))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not write the WIC JPEG pixels", result);
        return false;
    }

    if (FAILED (result = frame->Commit()) || FAILED (result = encoder->Commit()))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not finish the WIC JPEG image", result);
        return false;
    }

    STATSTG stat {};
    if (FAILED (result = stream->Stat (&stat, STATFLAG_NONAME)))
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not measure the WIC JPEG stream", result);
        return false;
    }

    const auto encodedBytes = stat.cbSize.QuadPart;
    if (encodedBytes == 0 || encodedBytes > settings.maxSnapshotBytes
        || encodedBytes > std::numeric_limits<std::size_t>::max())
    {
        error = RemoteVideoPresenterError::snapshotTooLarge;
        detail = "The encoded JPEG exceeds the configured snapshot limit.";
        return false;
    }

    HGLOBAL memory = nullptr;
    if (FAILED (result = GetHGlobalFromStream (stream.Get(), &memory)) || memory == nullptr)
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = hresultDetail ("Could not access the WIC JPEG memory stream", result);
        return false;
    }

    const auto* const bytes = static_cast<const std::uint8_t*> (GlobalLock (memory));
    if (bytes == nullptr)
    {
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = "Could not lock the WIC JPEG memory stream.";
        return false;
    }

    try
    {
        jpeg.assign (bytes, bytes + static_cast<std::size_t> (encodedBytes));
    }
    catch (...)
    {
        GlobalUnlock (memory);
        throw;
    }
    GlobalUnlock (memory);
    return true;
}

#elif defined(__APPLE__)

// macOS has no WIC; ImageIO does the same job. The name is kept so both
// callers stay platform-neutral.
[[nodiscard]] bool encodeBgrJpegWithWic (const std::vector<std::uint8_t>& bgr,
                                          const std::uint32_t width,
                                          const std::uint32_t height,
                                          const RemoteVideoPresenterSettings& settings,
                                          std::vector<std::uint8_t>& jpeg,
                                          RemoteVideoPresenterError& error,
                                          std::string& detail)
{
    error = RemoteVideoPresenterError::none;
    detail.clear();
    jpeg.clear();

    std::size_t expectedBytes = 0;
    if (width == 0 || height == 0
        || ! checkedMultiply (static_cast<std::size_t> (width), height, expectedBytes)
        || ! checkedMultiply (expectedBytes, std::size_t { 3 }, expectedBytes)
        || expectedBytes != bgr.size())
    {
        error = RemoteVideoPresenterError::decodedFrameInvalid;
        detail = "The converted BGR frame has an invalid size.";
        return false;
    }

    if (! encodeJpegWithImageIO (bgr.data(), width, height, static_cast<std::size_t> (width) * 3u,
                                 true, settings.jpegQuality, jpeg)
        || jpeg.empty())
    {
        jpeg.clear();
        error = RemoteVideoPresenterError::jpegEncodingFailed;
        detail = "macOS could not encode the video frame as JPEG.";
        return false;
    }

    if (jpeg.size() > settings.maxSnapshotBytes)
    {
        jpeg.clear();
        error = RemoteVideoPresenterError::snapshotTooLarge;
        detail = "The JPEG video frame is larger than its configured bound.";
        return false;
    }

    return true;
}

#else

[[nodiscard]] bool encodeBgrJpegWithWic (const std::vector<std::uint8_t>&,
                                          std::uint32_t,
                                          std::uint32_t,
                                          const RemoteVideoPresenterSettings&,
                                          std::vector<std::uint8_t>&,
                                          RemoteVideoPresenterError& error,
                                          std::string& detail)
{
    error = RemoteVideoPresenterError::unsupportedPlatform;
    detail = "Windows Imaging Component is unavailable on this platform.";
    return false;
}

#endif

} // namespace

const char* describeRemoteVideoPresenterError (const RemoteVideoPresenterError error) noexcept
{
    switch (error)
    {
        case RemoteVideoPresenterError::none:                         return "no remote-video presenter error";
        case RemoteVideoPresenterError::invalidSettings:              return "remote-video presenter settings are invalid";
        case RemoteVideoPresenterError::emptyPlayout:                 return "remote video playout has no encoded payload";
        case RemoteVideoPresenterError::manifestConstructionFailed:   return "remote video manifest reconstruction failed";
        case RemoteVideoPresenterError::payloadParseFailed:           return "remote NJVU payload parsing failed";
        case RemoteVideoPresenterError::payloadNotIndependentlyDecodable:
            return "remote video interval is not independently decodable";
        case RemoteVideoPresenterError::codecConfigUnavailable:       return "remote video has no usable H.264 codec configuration";
        case RemoteVideoPresenterError::decoderConfigurationFailed:   return "remote H.264 decoder configuration failed";
        case RemoteVideoPresenterError::decoderFailed:                return "remote H.264 decode failed";
        case RemoteVideoPresenterError::noDecodedFrame:               return "remote H.264 interval produced no decoded frame";
        case RemoteVideoPresenterError::decodedFrameInvalid:          return "decoded NV12 frame is invalid";
        case RemoteVideoPresenterError::imageAllocationFailed:        return "remote JPEG conversion allocation failed";
        case RemoteVideoPresenterError::wicUnavailable:               return "Windows Imaging Component is unavailable";
        case RemoteVideoPresenterError::jpegEncodingFailed:           return "remote JPEG encoding failed";
        case RemoteVideoPresenterError::snapshotTooLarge:             return "remote JPEG snapshot exceeds its bound";
        case RemoteVideoPresenterError::unsupportedPlatform:          return "remote video presentation requires Windows";
        case RemoteVideoPresenterError::unsupportedCodec:             return "remote video interval uses an unsupported codec";
    }

    return "unknown remote-video presenter error";
}

bool RemoteVideoPresenterSettings::isValid() const noexcept
{
    std::size_t minimumRgbBytes = 0;
    return decoderSettings.isValid()
        && maxPresentationWidth >= kMinimumPresentationDimension
        && maxPresentationHeight >= kMinimumPresentationDimension
        && maxPresentationWidth <= kMaximumPresentationDimension
        && maxPresentationHeight <= kMaximumPresentationDimension
        && maxPresentationFrameRate > 0
        && maxPresentationFrameRate <= 60
        && jpegQuality >= 1 && jpegQuality <= 100
        && checkedMultiply (kMinimumPresentationDimension,
                            kMinimumPresentationDimension * std::size_t { 3 },
                            minimumRgbBytes)
        && maxRgbBytes >= minimumRgbBytes
        && maxSnapshotBytes >= kMinimumSnapshotBytes
        && maxSnapshotBytes <= 16 * 1024 * 1024
        && maxFramesPerPresentation != 0
        && maxFramesPerPresentation <= kMaximumNativeVideoPresentationFrames
        && maxPresentationBytes >= maxSnapshotBytes
        && maxPresentationBytes <= 64 * 1024 * 1024
        && maxRetainedPresentations >= 2
        && maxRetainedPresentations <= 8;
}

RemoteVideoPresenter::RemoteVideoPresenter (RemoteVideoPresenterSettings initialSettings)
    : settings (std::move (initialSettings))
{
}

bool RemoteVideoPresenter::configure (RemoteVideoPresenterSettings newSettings,
                                      std::string* reason)
{
    if (! newSettings.isValid())
    {
        recordFailure (RemoteVideoPresenterError::invalidSettings,
                       "Remote video presenter settings are outside their safety bounds.");
        return setReason (reason, "Remote video presenter settings are outside their safety bounds.");
    }

    settings = std::move (newSettings);
    lastError.store (RemoteVideoPresenterError::none, std::memory_order_release);
    {
        const std::lock_guard lock (detailMutex);
        lastDetail.clear();
    }
    return true;
}

bool RemoteVideoPresenter::submit (media::RemoteVideoPlayout&& playout,
                                   std::string* reason) noexcept
{
    try
    {
        ++submittedIntervals;

        if (! settings.isValid())
        {
            const auto detail = std::string { "Remote video presenter settings are outside their safety bounds." };
            recordFailure (RemoteVideoPresenterError::invalidSettings, detail);
            return setReason (reason, detail);
        }

        if (playout.peerId.empty() || playout.encodedIntervalPayload.empty())
        {
            const auto detail = std::string { "The remote video playout has no peer identity or NJVU payload." };
            recordFailure (RemoteVideoPresenterError::emptyPlayout, detail);
            return setReason (reason, detail);
        }

        transport::IntervalStreamManifest manifest;
        std::string parseDetail;
        if (! transport::makeIntervalStreamManifest (playout.metadata,
                                                      transport::StreamKind::video,
                                                      playout.codec,
                                                      playout.encodedIntervalPayload.size(),
                                                      transport::kMaxFragmentPayloadBytes,
                                                      manifest, &parseDetail))
        {
            const auto detail = parseDetail.empty()
                ? std::string { "Could not reconstruct a bounded H.264 interval manifest." }
                : parseDetail;
            recordFailure (RemoteVideoPresenterError::manifestConstructionFailed, detail);
            return setReason (reason, detail);
        }

        transport::VideoIntervalPayloadView payload;
        if (! transport::parseVideoIntervalPayload (playout.encodedIntervalPayload, manifest,
                                                     payload, &parseDetail))
        {
            const auto detail = parseDetail.empty()
                ? std::string { "The remote NJVU payload could not be parsed." }
                : parseDetail;
            recordFailure (RemoteVideoPresenterError::payloadParseFailed, detail);
            return setReason (reason, detail);
        }
        ++parsedIntervals;

        if (! payload.independentlyDecodable)
        {
            const auto detail = std::string { "A delayed interval presenter requires an independently decodable H.264 interval." };
            recordFailure (RemoteVideoPresenterError::payloadNotIndependentlyDecodable, detail);
            return setReason (reason, detail);
        }

        const auto intervalCodec = playout.codec;
        if (intervalCodec != transport::CodecKind::h264
            && intervalCodec != transport::CodecKind::vp8)
        {
            const auto detail = std::string { "The remote video interval uses a codec this presenter cannot decode." };
            recordFailure (RemoteVideoPresenterError::unsupportedCodec, detail);
            return setReason (reason, detail);
        }
        const bool isVp8Interval = intervalCodec == transport::CodecKind::vp8;

        std::vector<std::uint8_t> recoveredCodecConfig;
        auto codecConfig = payload.codecConfig;
        if (! isVp8Interval && codecConfig.empty())
        {
            transport::VideoAccessUnitView firstAccessUnit;
            if (! transport::videoAccessUnitAt (payload, 0, firstAccessUnit))
            {
                const auto detail = std::string { "The first remote H.264 access unit could not be recovered." };
                recordFailure (RemoteVideoPresenterError::payloadParseFailed, detail);
                return setReason (reason, detail);
            }

            recoveredCodecConfig = extractAnnexBParameterSets (firstAccessUnit.bytes);
            codecConfig = std::span<const std::uint8_t> { recoveredCodecConfig };
        }

        if (! isVp8Interval && codecConfig.empty())
        {
            const auto detail = std::string { "The independently decodable H.264 interval did not expose SPS/PPS codec configuration." };
            recordFailure (RemoteVideoPresenterError::codecConfigUnavailable, detail);
            return setReason (reason, detail);
        }

        // Keeping this decoder local is intentional: every sender interval is
        // independently decodable and includes codec configuration, so no MFT
        // is retained across a stop/start of IntervalMediaWorker or across a
        // peer reconnect. The decoder, COM apartment, and MFT all therefore
        // live and die on this one media-worker invocation.
        MediaFoundationH264Decoder decoder;
        Vp8IntervalDecoder vp8Decoder;
        Vp8IntervalDecodeScratch vp8Scratch;
        constexpr std::uint64_t maximumDecodedNv12Bytes = 64ULL * 1024ULL * 1024ULL;
        const auto decodedBytes = static_cast<std::uint64_t> (playout.metadata.videoWidth)
                                * static_cast<std::uint64_t> (playout.metadata.videoHeight) * 3ULL / 2ULL;
        if (decodedBytes > maximumDecodedNv12Bytes)
        {
            const auto detail = std::string { "The remote video format exceeds the bounded 64 MiB NV12 decoder limit." };
            recordFailure (RemoteVideoPresenterError::decodedFrameInvalid, detail);
            return setReason (reason, detail);
        }

        if (isVp8Interval)
        {
            if (! vp8IntervalCodecAvailable())
            {
                const auto detail = std::string { "This build has no libvpx; VP8 interval video cannot be decoded." };
                recordFailure (RemoteVideoPresenterError::unsupportedCodec, detail);
                return setReason (reason, detail);
            }

            const auto vp8Status = vp8Decoder.configure();
            if (! vp8Status)
            {
                recordFailure (RemoteVideoPresenterError::decoderConfigurationFailed,
                               vp8Status.message);
                return setReason (reason, vp8Status.message);
            }
        }
        else
        {
            auto decoderSettings = settings.decoderSettings;
            decoderSettings.width = playout.metadata.videoWidth;
            decoderSettings.height = playout.metadata.videoHeight;
            decoderSettings.frameRate = playout.metadata.videoFrameRate;
            if (decodedBytes > decoderSettings.maxDecodedFrameBytes)
                decoderSettings.maxDecodedFrameBytes = static_cast<std::size_t> (decodedBytes);
            const auto configureResult = decoder.configure (decoderSettings, codecConfig);
            if (! configureResult)
            {
                const auto detail = configureResult.detail.empty()
                    ? std::string { describeMediaFoundationVideoError (configureResult.error) }
                    : configureResult.detail;
                recordFailure (RemoteVideoPresenterError::decoderConfigurationFailed, detail);
                return setReason (reason, detail);
            }
        }

        auto snapshot = std::make_shared<RemoteVideoSnapshot>();
        snapshot->peerId = std::move (playout.peerId);
        snapshot->metadata = playout.metadata;
        snapshot->playoutBoundaryRoomMicros = playout.playoutBoundaryRoomMicros;

        const auto maximumFrameOffset = playout.metadata.videoCaptureEndRoomPtsMicros
                                      - playout.metadata.videoCaptureStartRoomPtsMicros;
        std::size_t presentationBytes = 0;
        RemoteVideoPresenterError presentationError = RemoteVideoPresenterError::none;
        std::string presentationDetail;
        const auto appendDecodedFrame = [&] (DecodedNv12VideoFrame&& decodedFrame) -> bool
        {
            if (decodedFrame.timestamp100ns < 0
                || decodedFrame.timestamp100ns / 10 > maximumFrameOffset)
            {
                presentationError = RemoteVideoPresenterError::decodedFrameInvalid;
                presentationDetail = "A decoded video frame has a PTS outside its interval.";
                return false;
            }

            const auto frameOffsetMicros = decodedFrame.timestamp100ns / 10;
            const auto frameDurationMicros = decodedFrame.durationMicros != 0
                ? decodedFrame.durationMicros
                : std::max (std::uint32_t { 1 },
                            std::uint32_t { 1'000'000 } / playout.metadata.videoFrameRate);
            const auto extendLastFrameTo = [&] ()
            {
                if (snapshot->frames.empty())
                    return;

                auto& previous = snapshot->frames.back();
                const auto end = frameOffsetMicros + static_cast<std::int64_t> (frameDurationMicros);
                const auto previousOffset = previous.presentationOffsetMicros;
                if (end > previousOffset)
                {
                    const auto span = static_cast<std::uint64_t> (end - previousOffset);
                    previous.presentationDurationMicros = static_cast<std::uint32_t> (
                        std::min<std::uint64_t> (span, std::numeric_limits<std::uint32_t>::max()));
                }
            };

            // The encoded video still has every native camera frame. This
            // receiver-side display decimation keeps the interval preview
            // feasible at a 30 fps/720p capture rate and preserves timeline
            // duration by extending the preceding JPEG frame.
            const auto minimumPresentationSpacing = std::max<std::int64_t> (
                1, 1'000'000 / static_cast<std::int64_t> (settings.maxPresentationFrameRate));
            if (! snapshot->frames.empty()
                && frameOffsetMicros < snapshot->frames.back().presentationOffsetMicros
                                        + minimumPresentationSpacing)
            {
                extendLastFrameTo();
                return true;
            }

            if (snapshot->frames.size() >= settings.maxFramesPerPresentation)
            {
                extendLastFrameTo();
                return true;
            }

            std::vector<std::uint8_t> bgr;
            std::uint32_t outputWidth = 0;
            std::uint32_t outputHeight = 0;
            if (! convertNv12ToBgr (decodedFrame, settings, bgr, outputWidth, outputHeight))
            {
                presentationError = RemoteVideoPresenterError::decodedFrameInvalid;
                presentationDetail = "The decoded NV12 frame does not fit the presentation safety bounds.";
                return false;
            }

            std::vector<std::uint8_t> jpeg;
            RemoteVideoPresenterError jpegError = RemoteVideoPresenterError::none;
            std::string jpegDetail;
            if (! encodeBgrJpegWithWic (bgr, outputWidth, outputHeight, settings, jpeg,
                                        jpegError, jpegDetail))
            {
                presentationError = jpegError;
                presentationDetail = std::move (jpegDetail);
                return false;
            }

            std::size_t nextPresentationBytes = 0;
            if (! checkedAdd (presentationBytes, jpeg.size(), nextPresentationBytes)
                || nextPresentationBytes > settings.maxPresentationBytes)
            {
                // Keep a valid earlier sequence visible through its original
                // musical duration rather than rejecting the whole interval
                // after a late high-detail JPEG crosses the UI budget.
                if (! snapshot->frames.empty())
                {
                    extendLastFrameTo();
                    return true;
                }
                presentationError = RemoteVideoPresenterError::snapshotTooLarge;
                presentationDetail = "The first remote JPEG frame exceeds the bounded presentation budget.";
                return false;
            }

            RemoteVideoFrame frame;
            frame.jpegBytes = std::move (jpeg);
            frame.presentationOffsetMicros = frameOffsetMicros;
            frame.presentationDurationMicros = frameDurationMicros;
            frame.width = outputWidth;
            frame.height = outputHeight;
            snapshot->frames.push_back (std::move (frame));
            presentationBytes = nextPresentationBytes;
            if (snapshot->width == 0 || snapshot->height == 0)
            {
                snapshot->width = outputWidth;
                snapshot->height = outputHeight;
            }
            return true;
        };

        for (std::uint32_t index = 0; index < payload.accessUnitCount; ++index)
        {
            transport::VideoAccessUnitView accessUnit;
            if (! transport::videoAccessUnitAt (payload, index, accessUnit))
            {
                const auto detail = std::string { "The validated remote H.264 access-unit table could not be indexed." };
                recordFailure (RemoteVideoPresenterError::payloadParseFailed, detail);
                return setReason (reason, detail);
            }

            std::vector<DecodedNv12VideoFrame> completedFrames;
            bool decodeOk = true;
            std::string decodeDetail;
            if (isVp8Interval)
            {
                decodeOk = decodeVp8IntervalAccessUnit (vp8Decoder, accessUnit,
                                                        playout.metadata.videoWidth,
                                                        playout.metadata.videoHeight,
                                                        vp8Scratch, completedFrames,
                                                        decodeDetail);
            }
            else
            {
                const auto decodeResult = decoder.decode (accessUnit, completedFrames);
                if (! decodeResult)
                {
                    decodeOk = false;
                    decodeDetail = decodeResult.detail.empty()
                        ? std::string { describeMediaFoundationVideoError (decodeResult.error) }
                        : decodeResult.detail;
                }
            }
            if (! decodeOk)
            {
                auto detail = std::move (decodeDetail);
                detail += " [access unit " + std::to_string (index) + " of "
                        + std::to_string (payload.accessUnitCount) + "]";
                recordFailure (RemoteVideoPresenterError::decoderFailed, detail);
                return setReason (reason, detail);
            }

            decodedFrames.fetch_add (completedFrames.size(), std::memory_order_relaxed);
            for (auto& frame : completedFrames)
            {
                if (! appendDecodedFrame (std::move (frame)))
                {
                    if (presentationError == RemoteVideoPresenterError::snapshotTooLarge)
                        ++oversizedSnapshots;
                    recordFailure (presentationError, presentationDetail);
                    return setReason (reason, presentationDetail);
                }
            }
        }

        // A decoder is intentionally local to this independently decodable
        // interval. Explicitly drain it before destroying it so B/reordered
        // terminal frames are retained in the same presentation rather than
        // disappearing at the interval boundary. VP8 is error-resilient with
        // no frame reorder, so every access unit already produced its image.
        if (! isVp8Interval)
        {
        std::vector<DecodedNv12VideoFrame> finalFrames;
        const auto finishResult = decoder.finish (finalFrames);
        if (! finishResult)
        {
            const auto detail = finishResult.detail.empty()
                ? std::string { describeMediaFoundationVideoError (finishResult.error) }
                : finishResult.detail;
            recordFailure (RemoteVideoPresenterError::decoderFailed, detail);
            return setReason (reason, detail);
        }

        decodedFrames.fetch_add (finalFrames.size(), std::memory_order_relaxed);
        for (auto& frame : finalFrames)
        {
            if (! appendDecodedFrame (std::move (frame)))
            {
                if (presentationError == RemoteVideoPresenterError::snapshotTooLarge)
                    ++oversizedSnapshots;
                recordFailure (presentationError, presentationDetail);
                return setReason (reason, presentationDetail);
            }
        }
        }

        if (snapshot->frames.empty())
        {
            const auto detail = std::string { "The H.264 decoder accepted the interval but did not emit an NV12 frame." };
            recordFailure (RemoteVideoPresenterError::noDecodedFrame, detail);
            return setReason (reason, detail);
        }

        std::stable_sort (snapshot->frames.begin(), snapshot->frames.end(),
                          [] (const RemoteVideoFrame& left, const RemoteVideoFrame& right)
                          {
                              return left.presentationOffsetMicros < right.presentationOffsetMicros;
                          });
        snapshot->sequence = publishedSnapshots.load (std::memory_order_relaxed) + 1;

        {
            const std::lock_guard lock (snapshotMutex);
            snapshots.push_back (snapshot);
            while (snapshots.size() > settings.maxRetainedPresentations)
                snapshots.pop_front();
        }
        recordSuccess (*snapshot);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        const auto detail = std::string { "Remote video presentation ran out of bounded conversion memory." };
        recordFailure (RemoteVideoPresenterError::imageAllocationFailed, detail);
        return setReason (reason, detail);
    }
    catch (const std::exception& exception)
    {
        const auto detail = std::string { "Remote video presentation failed: " } + exception.what();
        recordFailure (RemoteVideoPresenterError::decoderFailed, detail);
        return setReason (reason, detail);
    }
    catch (...)
    {
        const auto detail = std::string { "Remote video presentation failed with an unknown exception." };
        recordFailure (RemoteVideoPresenterError::decoderFailed, detail);
        return setReason (reason, detail);
    }
}

std::shared_ptr<const RemoteVideoSnapshot> RemoteVideoPresenter::getLatestSnapshot() const
{
    const std::lock_guard lock (snapshotMutex);
    return snapshots.empty() ? std::shared_ptr<const RemoteVideoSnapshot> {} : snapshots.back();
}

std::shared_ptr<const RemoteVideoSnapshot> RemoteVideoPresenter::getSnapshot (
    const std::uint64_t sequence) const
{
    if (sequence == 0)
        return {};

    const std::lock_guard lock (snapshotMutex);
    for (auto iterator = snapshots.rbegin(); iterator != snapshots.rend(); ++iterator)
        if (*iterator != nullptr && (*iterator)->sequence == sequence)
            return *iterator;
    return {};
}

RemoteVideoPresenterStatus RemoteVideoPresenter::getStatus() const
{
    RemoteVideoPresenterStatus status;
    status.hasSnapshot = hasSnapshot.load (std::memory_order_acquire);
    status.submittedIntervals = submittedIntervals.load (std::memory_order_relaxed);
    status.parsedIntervals = parsedIntervals.load (std::memory_order_relaxed);
    status.decodedFrames = decodedFrames.load (std::memory_order_relaxed);
    status.publishedSnapshots = publishedSnapshots.load (std::memory_order_relaxed);
    status.rejectedIntervals = rejectedIntervals.load (std::memory_order_relaxed);
    status.oversizedSnapshots = oversizedSnapshots.load (std::memory_order_relaxed);
    status.latestIntervalId = latestIntervalId.load (std::memory_order_relaxed);
    status.latestTimingRevision = latestTimingRevision.load (std::memory_order_relaxed);
    status.lastError = lastError.load (std::memory_order_acquire);
    {
        const std::lock_guard lock (detailMutex);
        status.detail = lastDetail;
    }
    return status;
}

void RemoteVideoPresenter::clearSnapshot()
{
    {
        const std::lock_guard lock (snapshotMutex);
        snapshots.clear();
    }
    hasSnapshot.store (false, std::memory_order_release);
}

void RemoteVideoPresenter::recordFailure (const RemoteVideoPresenterError error,
                                          std::string detail) noexcept
{
    ++rejectedIntervals;
    lastError.store (error, std::memory_order_release);
    try
    {
        const std::lock_guard lock (detailMutex);
        lastDetail = std::move (detail);
    }
    catch (...)
    {
        // An allocation failure while reporting an existing presentation
        // failure must not bring down IntervalMediaWorker.
    }
}

void RemoteVideoPresenter::recordSuccess (const RemoteVideoSnapshot& snapshot) noexcept
{
    publishedSnapshots.fetch_add (1, std::memory_order_relaxed);
    latestIntervalId.store (snapshot.metadata.intervalId, std::memory_order_relaxed);
    latestTimingRevision.store (snapshot.metadata.timingRevision, std::memory_order_relaxed);
    hasSnapshot.store (true, std::memory_order_release);
    lastError.store (RemoteVideoPresenterError::none, std::memory_order_release);
    try
    {
        const std::lock_guard lock (detailMutex);
        lastDetail = "Published synchronized remote JPEG-frame interval presentation.";
    }
    catch (...)
    {
    }
}

struct RealtimeVideoPresenter::DecoderState
{
    MediaFoundationH264Decoder decoder;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t frameRate = 0;
    bool configured = false;
    std::int64_t lastPtsMicros = -1;
};

RealtimeVideoPresenter::RealtimeVideoPresenter()
{
    workerThread = std::thread ([this] { workerLoop(); });
}

RealtimeVideoPresenter::~RealtimeVideoPresenter()
{
    {
        const std::lock_guard lock (queueMutex);
        stopping = true;
    }
    queueCv.notify_all();
    if (workerThread.joinable())
        workerThread.join();
}

bool RealtimeVideoPresenter::submit (std::string peerId,
                                     const std::span<const std::uint8_t> accessUnit,
                                     const std::uint32_t width,
                                     const std::uint32_t height,
                                     const std::uint32_t frameRate,
                                     const std::int64_t timestampMicros,
                                     const bool keyFrame,
                                     std::string* reason)
{
    if (peerId.empty() || peerId.size() > 64 || accessUnit.empty()
        || accessUnit.size() > transport::kMaxVideoEncodedBytes
        || width < kMinimumPresentationDimension || height < kMinimumPresentationDimension
        || (width & 1u) != 0 || (height & 1u) != 0 || frameRate == 0 || frameRate > 120
        || timestampMicros < 0)
    {
        return setReason (reason, "Realtime H.264 frame metadata is invalid.");
    }

    WorkItem item;
    item.accessUnit.peerId = std::move (peerId);
    item.accessUnit.bytes.assign (accessUnit.begin(), accessUnit.end());
    item.accessUnit.width = width;
    item.accessUnit.height = height;
    item.accessUnit.frameRate = frameRate;
    item.accessUnit.timestampMicros = timestampMicros;
    item.accessUnit.keyFrame = keyFrame;

    submittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
    if (! enqueueWorkItem (std::move (item)))
        return setReason (reason, "Realtime video decode worker is stopped.");
    return true;
}

bool RealtimeVideoPresenter::enqueueWorkItem (WorkItem&& item)
{
    // Decode runs slower than the inbound frame rate under load, so the queue
    // must stay bounded. When it fills, evict the oldest queued delta frame:
    // keyframes are never evicted in favour of newer work, and shedding load
    // is always better than growing latency without bound.
    constexpr std::size_t kMaxQueuedWorkItems = 16;

    const std::lock_guard lock (queueMutex);
    if (stopping)
        return false;

    if (queue.size() >= kMaxQueuedWorkItems)
    {
        const auto drop = std::find_if (queue.begin(), queue.end(),
            [] (const WorkItem& queued)
            {
                return queued.kind == WorkItemKind::accessUnit
                    && ! queued.accessUnit.keyFrame;
            });
        if (drop != queue.end())
            queue.erase (drop);
        else if (item.kind == WorkItemKind::accessUnit && ! item.accessUnit.keyFrame)
            return true; // saturated with keyframes/control work; shed this delta
        else if (! queue.empty())
            queue.pop_front();
    }

    queue.push_back (std::move (item));
    queueCv.notify_one();
    return true;
}

void RealtimeVideoPresenter::workerLoop() noexcept
{
    for (;;)
    {
        WorkItem item;
        {
            std::unique_lock lock (queueMutex);
            queueCv.wait (lock, [this] { return stopping || ! queue.empty(); });
            if (stopping)
                return;
            item = std::move (queue.front());
            queue.pop_front();
        }

        if (item.kind == WorkItemKind::clearAll)
        {
            const std::lock_guard lock (mutex);
            decoders.clear();
            latestSnapshots.clear();
            latestSnapshot.reset();
            nextGeneration = 0;
            continue;
        }
        if (item.kind == WorkItemKind::removePeer)
        {
            const std::lock_guard lock (mutex);
            decoders.erase (item.peerId);
            latestSnapshots.erase (item.peerId);
            if (latestSnapshot != nullptr && latestSnapshot->peerId == item.peerId)
                latestSnapshot.reset();
            continue;
        }

        processAccessUnit (item.accessUnit);
    }
}

void RealtimeVideoPresenter::processAccessUnit (const PendingAccessUnit& item)
{
    const std::string& peerId = item.peerId;
    const std::span<const std::uint8_t> accessUnit (item.bytes.data(), item.bytes.size());

    try
    {
        // The decoder map is owned exclusively by this worker thread; control
        // items are processed here too, so no lock is needed for `decoders`.
        // Snapshot maps are shared with the getters and stay under `mutex`.
        auto& state = decoders[peerId];
        if (state == nullptr)
            state = std::make_unique<DecoderState>();

        const auto fail = [this] (std::string detail)
        {
            submitFailures.fetch_add (1, std::memory_order_relaxed);
            const std::lock_guard lock (mutex);
            lastFailureDetail = std::move (detail);
        };
        const auto needsConfiguration = ! state->configured || state->width != item.width
                                     || state->height != item.height || state->frameRate != item.frameRate;
        if (needsConfiguration)
        {
            // Until an IDR carries SPS/PPS, decoding would be speculative and
            // could poison the persistent native MFT state. Wait for that
            // self-describing first frame instead.
            if (! item.keyFrame)
            {
                fail ("Waiting for a realtime H.264 keyframe with SPS/PPS.");
                return;
            }

            const auto codecConfig = extractAnnexBParameterSets (accessUnit);
            if (codecConfig.empty())
            {
                fail ("Realtime H.264 keyframe did not include SPS/PPS configuration.");
                return;
            }

            MediaFoundationH264DecoderSettings decoderSettings;
            decoderSettings.width = item.width;
            decoderSettings.height = item.height;
            decoderSettings.frameRate = item.frameRate;
            const auto decodedBytes = static_cast<std::uint64_t> (item.width)
                                    * static_cast<std::uint64_t> (item.height) * 3ULL / 2ULL;
            if (decodedBytes == 0 || decodedBytes > 64ULL * 1024ULL * 1024ULL)
            {
                fail ("Realtime H.264 dimensions exceed the native decoder limit.");
                return;
            }
            decoderSettings.maxDecodedFrameBytes = static_cast<std::size_t> (decodedBytes);

            const auto configured = state->decoder.configure (decoderSettings, codecConfig);
            if (! configured)
            {
                fail (configured.detail.empty()
                          ? std::string { "Could not configure the realtime H.264 decoder." }
                          : configured.detail);
                return;
            }
            state->width = item.width;
            state->height = item.height;
            state->frameRate = item.frameRate;
            state->configured = true;
        }

        // The MF decoder needs monotonically increasing sample timestamps to
        // release reordered output; interval takes carry a real PTS in their
        // manifest, so feed the RTP media timestamp through the same way.
        auto ptsMicros = item.timestampMicros;
        if (ptsMicros < state->lastPtsMicros)
            ptsMicros = state->lastPtsMicros;
        state->lastPtsMicros = ptsMicros;

        transport::VideoAccessUnitView frame;
        frame.ptsDeltaMicros = ptsMicros;
        frame.durationMicros = std::max (std::uint32_t { 1 }, 1'000'000u / item.frameRate);
        frame.randomAccess = item.keyFrame;
        frame.bytes = accessUnit;
        std::vector<DecodedNv12VideoFrame> decodedFrames;
        const auto decoded = state->decoder.decode (frame, decodedFrames);
        if (! decoded)
        {
            state->configured = false;
            fail (decoded.detail.empty()
                      ? std::string { "Realtime H.264 decoder rejected an access unit." }
                      : decoded.detail);
            return;
        }

        this->decodedOutputFrames.fetch_add (decodedFrames.size(), std::memory_order_relaxed);
        for (auto& decodedFrame : decodedFrames)
        {
            std::vector<std::uint8_t> bgr;
            std::uint32_t outputWidth = 0;
            std::uint32_t outputHeight = 0;
            if (! convertNv12ToBgr (decodedFrame, settings, bgr, outputWidth, outputHeight))
            {
                convertFailures.fetch_add (1, std::memory_order_relaxed);
                continue;
            }

            std::vector<std::uint8_t> jpeg;
            RemoteVideoPresenterError jpegError = RemoteVideoPresenterError::none;
            std::string jpegDetail;
            if (! encodeBgrJpegWithWic (bgr, outputWidth, outputHeight, settings, jpeg,
                                        jpegError, jpegDetail))
            {
                fail (jpegDetail.empty()
                          ? std::string { "Could not encode the realtime video preview." }
                          : jpegDetail);
                return;
            }

            auto snapshot = std::make_shared<RealtimeVideoSnapshot>();
            snapshot->peerId = peerId;
            snapshot->generation = ++nextGeneration;
            snapshot->timestampMicros = item.timestampMicros;
            snapshot->width = outputWidth;
            snapshot->height = outputHeight;
            snapshot->jpegBytes = std::move (jpeg);
            {
                const std::lock_guard lock (mutex);
                latestSnapshots[peerId] = snapshot;
                latestSnapshot = std::move (snapshot);
            }
            publishedSnapshots.fetch_add (1, std::memory_order_relaxed);
        }
    }
    catch (const std::exception& exception)
    {
        submitFailures.fetch_add (1, std::memory_order_relaxed);
        const std::lock_guard lock (mutex);
        lastFailureDetail = std::string { "Realtime video presentation failed: " } + exception.what();
    }
    catch (...)
    {
        submitFailures.fetch_add (1, std::memory_order_relaxed);
        const std::lock_guard lock (mutex);
        lastFailureDetail = "Realtime video presentation failed.";
    }
}

std::shared_ptr<const RealtimeVideoSnapshot> RealtimeVideoPresenter::getLatestSnapshot() const
{
    const std::lock_guard lock (mutex);
    return latestSnapshot;
}

std::shared_ptr<const RealtimeVideoSnapshot> RealtimeVideoPresenter::getLatestSnapshot (
    const std::string& peerId) const
{
    const std::lock_guard lock (mutex);
    const auto found = latestSnapshots.find (peerId);
    return found == latestSnapshots.end() ? nullptr : found->second;
}

std::vector<std::shared_ptr<const RealtimeVideoSnapshot>>
RealtimeVideoPresenter::getLatestSnapshots() const
{
    const std::lock_guard lock (mutex);
    std::vector<std::shared_ptr<const RealtimeVideoSnapshot>> result;
    result.reserve (latestSnapshots.size());
    for (const auto& entry : latestSnapshots)
        result.push_back (entry.second);
    return result;
}

void RealtimeVideoPresenter::removePeer (const std::string& peerId)
{
    WorkItem item;
    item.kind = WorkItemKind::removePeer;
    item.peerId = peerId;
    enqueueWorkItem (std::move (item));
}

void RealtimeVideoPresenter::clear()
{
    WorkItem item;
    item.kind = WorkItemKind::clearAll;
    enqueueWorkItem (std::move (item));
}

} // namespace ninjam::video
