#include "MediaFoundationVideo.h"
#include "Vp8IntervalCodec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <string_view>
#include <thread>
#include <utility>

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 #include <codecapi.h>
 #include <icodecapi.h>
 #include <mfapi.h>
 #include <mferror.h>
 #include <mfidl.h>
 #include <mfreadwrite.h>
 #include <mftransform.h>
 #include <wincodec.h>
 #include <wrl/client.h>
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
// Preview JPEG conversion happens synchronously on the source/H.264 worker.
// Keep this below 30 fps: a 20 fps preview is smoother than the old 15 fps
// feedback without asking the capture path to encode a second full-rate feed.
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
constexpr std::size_t kMaximumEncoderOutputBuffersPerInput = 32;
constexpr std::size_t kMaximumDecoderOutputBuffersPerInput = 32;
// finish() flushes every frame the transform still holds for the interval.
// A decoder may legitimately retain more than the per-input cap (B-frame
// reorder delay plus driver buffering), so the interval drain is bounded by
// the largest possible take instead: 12 s at 120 fps.
constexpr std::size_t kMaximumDecoderIntervalDrainOutputs = 2048;
// Hardware encoder MFTs are event-driven. Keep their event pump bounded and
// local to the dedicated capture worker so a broken driver cannot accumulate
// unbounded input credits or turn a missed event into a busy loop.
constexpr std::size_t kMaximumAsyncEncoderEventsPerPump = 64;
constexpr std::size_t kMaximumAsyncEncoderInputCredits = 16;
constexpr auto kHardwareEncoderInitialInputTimeout = std::chrono::milliseconds { 2'000 };
constexpr auto kHardwareEncoderInputTimeout = std::chrono::milliseconds { 750 };
constexpr auto kHardwareEncoderEventPollDelay = std::chrono::milliseconds { 1 };

[[nodiscard]] bool validDimensions (std::uint32_t width, std::uint32_t height) noexcept
{
    // NV12 requires even dimensions and H.264 encoders generally require more
    // than one macroblock in each direction.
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

#if defined(_WIN32)

using Microsoft::WRL::ComPtr;

[[nodiscard]] MediaFoundationVideoResult makeFailure (MediaFoundationVideoError error,
                                                       HRESULT nativeError,
                                                       std::string detail)
{
    MediaFoundationVideoResult result;
    result.error = error;
    result.nativeError = static_cast<std::int32_t> (nativeError);
    result.detail = std::move (detail);
    return result;
}

[[nodiscard]] MediaFoundationVideoResult makeSuccess()
{
    return {};
}

struct MediaFoundationRuntime final
{
    HRESULT startupError = E_FAIL;
    bool ownsComInitialisation = false;
    bool mediaFoundationStarted = false;

    [[nodiscard]] HRESULT start()
    {
        const auto comResult = CoInitializeEx (nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED (comResult))
            ownsComInitialisation = true;
        else if (comResult != RPC_E_CHANGED_MODE)
            return startupError = comResult;

        startupError = MFStartup (MF_VERSION, MFSTARTUP_FULL);
        mediaFoundationStarted = SUCCEEDED (startupError);
        return startupError;
    }

    ~MediaFoundationRuntime()
    {
        if (mediaFoundationStarted)
            MFShutdown();

        if (ownsComInitialisation)
            CoUninitialize();
    }
};

struct ActivationArray final
{
    IMFActivate** entries = nullptr;
    UINT32 count = 0;

    ~ActivationArray()
    {
        if (entries != nullptr)
        {
            for (UINT32 index = 0; index < count; ++index)
                if (entries[index] != nullptr)
                    entries[index]->Release();

            CoTaskMemFree (entries);
        }
    }

    ActivationArray() = default;
    ActivationArray(const ActivationArray&) = delete;
    ActivationArray& operator= (const ActivationArray&) = delete;
};

[[nodiscard]] HRESULT enumerateVideoCaptureActivations (ActivationArray& activations)
{
    ComPtr<IMFAttributes> attributes;
    auto result = MFCreateAttributes (&attributes, 1);
    if (FAILED (result))
        return result;

    result = attributes->SetGUID (MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                                  MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED (result))
        return result;

    return MFEnumDeviceSources (attributes.Get(), &activations.entries, &activations.count);
}

[[nodiscard]] bool getActivationString (IMFActivate& activation,
                                         REFGUID key,
                                         std::wstring& value)
{
    wchar_t* allocated = nullptr;
    UINT32 length = 0;
    const auto result = activation.GetAllocatedString (key, &allocated, &length);
    if (FAILED (result) || allocated == nullptr)
        return false;

    value.assign (allocated, length);
    CoTaskMemFree (allocated);
    return true;
}

[[nodiscard]] HRESULT makeVideoType (GUID subtype,
                                      std::uint32_t width,
                                      std::uint32_t height,
                                      std::uint32_t frameRate,
                                      ComPtr<IMFMediaType>& type,
                                      std::uint32_t bitrate = 0)
{
    auto result = MFCreateMediaType (&type);
    if (FAILED (result))
        return result;

    if (FAILED (result = type->SetGUID (MF_MT_MAJOR_TYPE, MFMediaType_Video))
        || FAILED (result = type->SetGUID (MF_MT_SUBTYPE, subtype))
        || FAILED (result = MFSetAttributeSize (type.Get(), MF_MT_FRAME_SIZE, width, height))
        || FAILED (result = MFSetAttributeRatio (type.Get(), MF_MT_FRAME_RATE, frameRate, 1))
        || FAILED (result = MFSetAttributeRatio (type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1))
        || FAILED (result = type->SetUINT32 (MF_MT_INTERLACE_MODE,
                                             MFVideoInterlace_Progressive)))
        return result;

    if (bitrate != 0)
        result = type->SetUINT32 (MF_MT_AVG_BITRATE, bitrate);

    return result;
}

// Read the format as advertised by Media Foundation without silently clamping
// it. Capability discovery uses this to avoid turning (for example) an
// unsupported 240 fps source mode into a fictional 120 fps choice.
[[nodiscard]] HRESULT readNativeVideoFormat (IMFMediaType& type,
                                              std::uint32_t& width,
                                              std::uint32_t& height,
                                              std::uint32_t& frameRate) noexcept
{
    auto result = MFGetAttributeSize (&type, MF_MT_FRAME_SIZE, &width, &height);
    if (FAILED (result))
        return result;

    UINT32 numerator = 0;
    UINT32 denominator = 0;
    result = MFGetAttributeRatio (&type, MF_MT_FRAME_RATE, &numerator, &denominator);
    if (FAILED (result) || numerator == 0 || denominator == 0)
    {
        frameRate = 0;
        return result;
    }

    const auto roundedFrameRate = (static_cast<std::uint64_t> (numerator)
                                   + denominator / 2u) / denominator;
    if (roundedFrameRate == 0
        || roundedFrameRate > static_cast<std::uint64_t> (std::numeric_limits<std::uint32_t>::max()))
    {
        frameRate = 0;
        return MF_E_INVALIDMEDIATYPE;
    }

    frameRate = static_cast<std::uint32_t> (roundedFrameRate);
    return S_OK;
}

[[nodiscard]] HRESULT readVideoFormat (IMFMediaType& type,
                                        std::uint32_t& width,
                                        std::uint32_t& height,
                                        std::uint32_t& frameRate) noexcept
{
    const auto result = readNativeVideoFormat (type, width, height, frameRate);
    if (FAILED (result))
        return result;

    // Capture was already bounded to 120 fps by its requested settings. Keep
    // the status representation bounded too should a camera report a higher
    // actual source cadence after that request.
    frameRate = std::min (frameRate, kMaximumFrameRate);
    return S_OK;
}

[[nodiscard]] HRESULT copySampleBytes (IMFSample& sample,
                                        std::size_t maxBytes,
                                        std::vector<std::uint8_t>& bytes)
{
    ComPtr<IMFMediaBuffer> buffer;
    auto result = sample.ConvertToContiguousBuffer (&buffer);
    if (FAILED (result))
        return result;

    BYTE* data = nullptr;
    DWORD maximumLength = 0;
    DWORD currentLength = 0;
    result = buffer->Lock (&data, &maximumLength, &currentLength);
    if (FAILED (result))
        return result;

    const auto unlock = [&buffer]() noexcept { buffer->Unlock(); };
    if (data == nullptr || currentLength == 0 || currentLength > maxBytes)
    {
        unlock();
        return currentLength > maxBytes ? MF_E_BUFFERTOOSMALL : E_FAIL;
    }

    bytes.assign (data, data + currentLength);
    unlock();
    return S_OK;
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

[[nodiscard]] bool choosePreviewDimensions (const std::uint32_t sourceWidth,
                                             const std::uint32_t sourceHeight,
                                             const MediaFoundationJpegPreviewSettings& settings,
                                             std::uint32_t& outputWidth,
                                             std::uint32_t& outputHeight) noexcept
{
    outputWidth = sourceWidth;
    outputHeight = sourceHeight;
    if (sourceWidth <= settings.maxWidth && sourceHeight <= settings.maxHeight)
        return true;

    const auto widthRatio = static_cast<double> (settings.maxWidth)
                          / static_cast<double> (sourceWidth);
    const auto heightRatio = static_cast<double> (settings.maxHeight)
                           / static_cast<double> (sourceHeight);
    const auto scale = std::min (widthRatio, heightRatio);
    if (! std::isfinite (scale) || scale <= 0.0)
        return false;

    const auto scaledWidth = static_cast<std::uint64_t> (sourceWidth * scale);
    const auto scaledHeight = static_cast<std::uint64_t> (sourceHeight * scale);
    if (scaledWidth == 0 || scaledHeight == 0 || scaledWidth > settings.maxWidth
        || scaledHeight > settings.maxHeight)
        return false;

    outputWidth = static_cast<std::uint32_t> (scaledWidth);
    outputHeight = static_cast<std::uint32_t> (scaledHeight);
    return true;
}

[[nodiscard]] std::uint8_t clampPreviewByte (const int value) noexcept
{
    return static_cast<std::uint8_t> (std::clamp (value, 0, 255));
}

// The source reader is explicitly negotiated to NV12.  Keep its stride
// instead of assuming width-tight rows: camera drivers may align each luma
// row, and converting as if they did not would produce a scrambled preview.
[[nodiscard]] bool convertNv12PreviewToBgr (
    const std::uint8_t* const nv12,
    const std::size_t nv12Bytes,
    const std::int32_t sourceStride,
    const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight,
    const MediaFoundationJpegPreviewSettings& settings,
    std::vector<std::uint8_t>& bgr,
    std::uint32_t& outputWidth,
    std::uint32_t& outputHeight)
{
    if (nv12 == nullptr || ! validDimensions (sourceWidth, sourceHeight)
        || ! choosePreviewDimensions (sourceWidth, sourceHeight, settings,
                                     outputWidth, outputHeight))
        return false;

    const auto stride64 = sourceStride == 0 ? static_cast<std::int64_t> (sourceWidth)
                                             : static_cast<std::int64_t> (sourceStride);
    if (stride64 == std::numeric_limits<std::int32_t>::min())
        return false;
    const auto absoluteStride = static_cast<std::size_t> (stride64 < 0 ? -stride64 : stride64);
    if (absoluteStride < sourceWidth)
        return false;

    std::size_t lumaBytes = 0;
    std::size_t chromaBytes = 0;
    std::size_t requiredNv12Bytes = 0;
    if (! checkedMultiply (absoluteStride, sourceHeight, lumaBytes)
        || ! checkedMultiply (absoluteStride, sourceHeight / 2u, chromaBytes)
        || lumaBytes > std::numeric_limits<std::size_t>::max() - chromaBytes)
        return false;
    requiredNv12Bytes = lumaBytes + chromaBytes;
    if (requiredNv12Bytes > nv12Bytes)
        return false;

    std::size_t pixelCount = 0;
    std::size_t bgrBytes = 0;
    if (! checkedMultiply (outputWidth, outputHeight, pixelCount)
        || ! checkedMultiply (pixelCount, std::size_t { 3 }, bgrBytes)
        || bgrBytes > kMaximumPreviewRgbBytes)
        return false;

    bgr.resize (bgrBytes);
    const auto* const lumaPlane = nv12;
    const auto* const chromaPlane = nv12 + lumaBytes;
    const bool negativeStride = sourceStride < 0;
    const auto lumaRow = [&] (const std::uint32_t sourceY) noexcept
    {
        const auto physicalY = negativeStride ? sourceHeight - 1u - sourceY : sourceY;
        return lumaPlane + static_cast<std::size_t> (physicalY) * absoluteStride;
    };
    const auto chromaRow = [&] (const std::uint32_t sourceY) noexcept
    {
        const auto chromaHeight = sourceHeight / 2u;
        const auto logicalY = sourceY / 2u;
        const auto physicalY = negativeStride ? chromaHeight - 1u - logicalY : logicalY;
        return chromaPlane + static_cast<std::size_t> (physicalY) * absoluteStride;
    };

    for (std::uint32_t y = 0; y < outputHeight; ++y)
    {
        const auto sourceY = static_cast<std::uint32_t> (
            (static_cast<std::uint64_t> (y) * sourceHeight) / outputHeight);
        const auto* const yRow = lumaRow (sourceY);
        const auto* const uvRow = chromaRow (sourceY);

        for (std::uint32_t x = 0; x < outputWidth; ++x)
        {
            const auto sourceX = static_cast<std::uint32_t> (
                (static_cast<std::uint64_t> (x) * sourceWidth) / outputWidth);
            const auto uvX = sourceX & ~std::uint32_t { 1 };
            const auto c = static_cast<int> (yRow[sourceX]) - 16;
            const auto d = static_cast<int> (uvRow[uvX]) - 128;
            const auto e = static_cast<int> (uvRow[uvX + 1u]) - 128;
            const auto r = (298 * std::max (c, 0) + 409 * e + 128) >> 8;
            const auto g = (298 * std::max (c, 0) - 100 * d - 208 * e + 128) >> 8;
            const auto b = (298 * std::max (c, 0) + 516 * d + 128) >> 8;
            const auto destination = (static_cast<std::size_t> (y) * outputWidth + x) * 3u;
            bgr[destination] = clampPreviewByte (b);
            bgr[destination + 1u] = clampPreviewByte (g);
            bgr[destination + 2u] = clampPreviewByte (r);
        }
    }

    return true;
}

[[nodiscard]] HRESULT encodePreviewBgrJpeg (
    const std::vector<std::uint8_t>& bgr,
    const std::uint32_t width,
    const std::uint32_t height,
    const MediaFoundationJpegPreviewSettings& settings,
    std::vector<std::uint8_t>& jpeg)
{
    std::size_t expectedBytes = 0;
    if (width == 0 || height == 0
        || ! checkedMultiply (static_cast<std::size_t> (width), height, expectedBytes)
        || ! checkedMultiply (expectedBytes, std::size_t { 3 }, expectedBytes)
        || expectedBytes != bgr.size()
        || expectedBytes > static_cast<std::size_t> (std::numeric_limits<UINT>::max()))
        return E_INVALIDARG;

    ComPtr<IWICImagingFactory> factory;
    auto result = CoCreateInstance (CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS (&factory));
    if (FAILED (result) || factory == nullptr)
        return FAILED (result) ? result : E_FAIL;

    ComPtr<IStream> stream;
    result = CreateStreamOnHGlobal (nullptr, TRUE, &stream);
    if (FAILED (result) || stream == nullptr)
        return FAILED (result) ? result : E_FAIL;

    ComPtr<IWICBitmapEncoder> encoder;
    result = factory->CreateEncoder (GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (FAILED (result) || encoder == nullptr)
        return FAILED (result) ? result : E_FAIL;

    if (FAILED (result = encoder->Initialize (stream.Get(), WICBitmapEncoderNoCache)))
        return result;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    if (FAILED (result = encoder->CreateNewFrame (&frame, &options)) || frame == nullptr)
        return FAILED (result) ? result : E_FAIL;

    if (options != nullptr)
    {
        VARIANT quality {};
        quality.vt = VT_R4;
        quality.fltVal = static_cast<float> (settings.jpegQuality) / 100.0f;
        PROPBAG2 qualityProperty {};
        qualityProperty.pstrName = const_cast<LPOLESTR> (L"ImageQuality");
        (void) options->Write (1, &qualityProperty, &quality);
    }

    if (FAILED (result = frame->Initialize (options.Get()))
        || FAILED (result = frame->SetSize (width, height)))
        return result;

    auto pixelFormat = GUID_WICPixelFormat24bppBGR;
    if (FAILED (result = frame->SetPixelFormat (&pixelFormat))
        || ! IsEqualGUID (pixelFormat, GUID_WICPixelFormat24bppBGR))
        return FAILED (result) ? result : E_FAIL;

    const auto stride = static_cast<UINT> (static_cast<std::size_t> (width) * 3u);
    if (FAILED (result = frame->WritePixels (height, stride, static_cast<UINT> (bgr.size()),
                                             const_cast<BYTE*> (bgr.data())))
        || FAILED (result = frame->Commit())
        || FAILED (result = encoder->Commit()))
        return result;

    STATSTG stat {};
    if (FAILED (result = stream->Stat (&stat, STATFLAG_NONAME)))
        return result;
    const auto encodedBytes = stat.cbSize.QuadPart;
    if (encodedBytes == 0 || encodedBytes > settings.maxJpegBytes
        || encodedBytes > std::numeric_limits<std::size_t>::max())
        return MF_E_BUFFERTOOSMALL;

    HGLOBAL memory = nullptr;
    if (FAILED (result = GetHGlobalFromStream (stream.Get(), &memory)) || memory == nullptr)
        return FAILED (result) ? result : E_FAIL;

    const auto* const bytes = static_cast<const std::uint8_t*> (GlobalLock (memory));
    if (bytes == nullptr)
        return E_FAIL;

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
    return S_OK;
}

[[nodiscard]] HRESULT makeJpegPreviewFromSourceSample (
    IMFSample& sample,
    const std::int32_t sourceStride,
    const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight,
    const MediaFoundationJpegPreviewSettings& settings,
    const std::int64_t captureTimestamp100ns,
    MediaFoundationJpegPreviewFrame& preview)
{
    ComPtr<IMFMediaBuffer> buffer;
    auto result = sample.ConvertToContiguousBuffer (&buffer);
    if (FAILED (result) || buffer == nullptr)
        return FAILED (result) ? result : E_FAIL;

    BYTE* data = nullptr;
    DWORD maximumLength = 0;
    DWORD currentLength = 0;
    result = buffer->Lock (&data, &maximumLength, &currentLength);
    if (FAILED (result))
        return result;

    std::vector<std::uint8_t> bgr;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    const auto converted = data != nullptr
        && convertNv12PreviewToBgr (data, currentLength, sourceStride, sourceWidth, sourceHeight,
                                    settings, bgr, outputWidth, outputHeight);
    buffer->Unlock();
    if (! converted)
        return E_FAIL;

    std::vector<std::uint8_t> jpeg;
    if (FAILED (result = encodePreviewBgrJpeg (bgr, outputWidth, outputHeight, settings, jpeg)))
        return result;

    preview.captureTimestamp100ns = captureTimestamp100ns;
    preview.width = outputWidth;
    preview.height = outputHeight;
    preview.jpegBytes = std::move (jpeg);
    return S_OK;
}

// Copy the source-reader NV12 sample into tight rows for the Direct3D preview
// mailbox. The renderer owns the later GPU upload/colour conversion; keeping
// this copy bounded and self-contained means it never retains an IMF sample
// across the capture thread or touches the WebView.
[[nodiscard]] HRESULT makeNativeNv12PreviewFromSourceSample (
    IMFSample& sample,
    const std::int32_t sourceStride,
    const std::uint32_t sourceWidth,
    const std::uint32_t sourceHeight,
    const MediaFoundationNv12PreviewSettings& settings,
    const std::int64_t captureTimestamp100ns,
    const std::uint64_t generation,
    MediaFoundationNv12PreviewFrame& preview)
{
    if (! validDimensions (sourceWidth, sourceHeight))
        return E_INVALIDARG;

    std::size_t lumaBytes = 0;
    std::size_t packedBytes = 0;
    if (! checkedMultiply (sourceWidth, sourceHeight, lumaBytes)
        || lumaBytes > std::numeric_limits<std::size_t>::max() - lumaBytes / 2u)
        return E_INVALIDARG;
    packedBytes = lumaBytes + lumaBytes / 2u;
    if (packedBytes == 0 || packedBytes > settings.maxFrameBytes)
        return MF_E_BUFFERTOOSMALL;

    const auto stride64 = sourceStride == 0 ? static_cast<std::int64_t> (sourceWidth)
                                             : static_cast<std::int64_t> (sourceStride);
    if (stride64 == std::numeric_limits<std::int32_t>::min())
        return E_INVALIDARG;
    const auto absoluteStride = static_cast<std::size_t> (stride64 < 0 ? -stride64 : stride64);
    if (absoluteStride < sourceWidth)
        return E_INVALIDARG;

    std::size_t sourceLumaBytes = 0;
    std::size_t sourceChromaBytes = 0;
    if (! checkedMultiply (absoluteStride, sourceHeight, sourceLumaBytes)
        || ! checkedMultiply (absoluteStride, sourceHeight / 2u, sourceChromaBytes)
        || sourceLumaBytes > std::numeric_limits<std::size_t>::max() - sourceChromaBytes)
        return E_INVALIDARG;
    const auto requiredSourceBytes = sourceLumaBytes + sourceChromaBytes;

    ComPtr<IMFMediaBuffer> buffer;
    auto result = sample.ConvertToContiguousBuffer (&buffer);
    if (FAILED (result) || buffer == nullptr)
        return FAILED (result) ? result : E_FAIL;

    BYTE* data = nullptr;
    DWORD maximumLength = 0;
    DWORD currentLength = 0;
    result = buffer->Lock (&data, &maximumLength, &currentLength);
    if (FAILED (result))
        return result;

    const auto unlock = [&buffer] { buffer->Unlock(); };
    if (data == nullptr || static_cast<std::size_t> (currentLength) < requiredSourceBytes)
    {
        unlock();
        return MF_E_BUFFERTOOSMALL;
    }

    try
    {
        std::vector<std::uint8_t> packed (packedBytes);
        const auto* const lumaPlane = data;
        const auto* const chromaPlane = data + sourceLumaBytes;
        const bool negativeStride = sourceStride < 0;
        for (std::uint32_t y = 0; y < sourceHeight; ++y)
        {
            const auto physicalY = negativeStride ? sourceHeight - 1u - y : y;
            std::memcpy (packed.data() + static_cast<std::size_t> (y) * sourceWidth,
                         lumaPlane + static_cast<std::size_t> (physicalY) * absoluteStride,
                         sourceWidth);
        }

        const auto chromaHeight = sourceHeight / 2u;
        auto* const packedChroma = packed.data() + lumaBytes;
        for (std::uint32_t y = 0; y < chromaHeight; ++y)
        {
            const auto physicalY = negativeStride ? chromaHeight - 1u - y : y;
            std::memcpy (packedChroma + static_cast<std::size_t> (y) * sourceWidth,
                         chromaPlane + static_cast<std::size_t> (physicalY) * absoluteStride,
                         sourceWidth);
        }

        unlock();
        preview.generation = generation;
        preview.captureTimestamp100ns = captureTimestamp100ns;
        preview.width = sourceWidth;
        preview.height = sourceHeight;
        preview.nv12Bytes = std::move (packed);
        return S_OK;
    }
    catch (...)
    {
        unlock();
        throw;
    }
}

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

[[nodiscard]] bool containsIdrNal (std::span<const std::uint8_t> bytes) noexcept
{
    for (std::size_t index = 0; index < bytes.size(); ++index)
    {
        std::size_t startCodeBytes = 0;
        if (! startsWithStartCode (bytes, index, startCodeBytes))
            continue;

        const auto nalOffset = index + startCodeBytes;
        if (nalOffset < bytes.size() && (bytes[nalOffset] & 0x1fu) == 5u)
            return true;
    }

    // Most software MFTs emit Annex-B, but hardware proxies are permitted to
    // expose frame-aligned AVC samples with length-prefixed NAL units. The
    // transport does not carry a Media Foundation framing attribute, so
    // recognise all valid common prefix sizes here before deciding whether a
    // forced boundary output is independently decodable.
    for (const auto lengthBytes : { std::size_t { 4 }, std::size_t { 3 },
                                    std::size_t { 2 }, std::size_t { 1 } })
    {
        std::size_t offset = 0;
        bool parsedNal = false;
        bool valid = true;
        while (offset < bytes.size())
        {
            if (bytes.size() - offset < lengthBytes)
            {
                valid = false;
                break;
            }

            std::size_t nalBytes = 0;
            for (std::size_t byte = 0; byte < lengthBytes; ++byte)
                nalBytes = (nalBytes << 8u) | bytes[offset + byte];
            offset += lengthBytes;

            if (nalBytes == 0 || nalBytes > bytes.size() - offset)
            {
                valid = false;
                break;
            }

            parsedNal = true;
            if ((bytes[offset] & 0x1fu) == 5u)
                return true;
            offset += nalBytes;
        }

        if (valid && parsedNal && offset == bytes.size())
            break;
    }

    return false;
}

[[nodiscard]] std::vector<std::uint8_t> extractAnnexBParameterSets (
    std::span<const std::uint8_t> bytes)
{
    std::vector<std::uint8_t> result;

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
            result.insert (result.end(), bytes.begin() + static_cast<std::ptrdiff_t> (index),
                           bytes.begin() + static_cast<std::ptrdiff_t> (next));

        if (next <= index)
            break;
        index = next == 0 ? next : next - 1;
    }

    return result;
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

// Converts one whole length-prefixed H.264 access unit to Annex-B. It returns
// false unless the prefix size consumes the complete buffer and every NAL is
// non-empty, preventing an accidental reinterpretation of arbitrary encoder
// output as AVC framing.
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

    // A start code at byte zero distinguishes real Annex-B from a random
    // prefix. Later start codes naturally delimit NALs; an empty terminal NAL
    // is rejected so a partially framed driver sample cannot slip through.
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

// Normalise samples before they enter the interval transport. This avoids
// relying on a local Media Foundation attribute such as MF_NALU_LENGTH_SET
// that is not part of JamJar's cross-peer payload. The output media type
// supplies an authoritative AVC prefix size when one exists; only otherwise
// do we use a cautious format probe for compatibility with older MFTs.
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

        // A few transforms advertise AVC configuration but emit Annex-B.
        // Accept only a complete Annex-B access unit in that case; never
        // guess a second length-prefix format after an authoritative type.
        return looksLikeAnnexBAccessUnit (bytes);
    }

    // With no authoritative AVC record, preserve a validated Annex-B stream
    // first. Hardware encoders that use AVC framing normally expose avcC;
    // avoiding a speculative conversion here keeps the longstanding software
    // path safe even for an unusual Annex-B bit pattern.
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
    // AVCDecoderConfigurationRecord (ISO/IEC 14496-15). Convert it to the
    // Annex-B SPS/PPS representation that the existing interval decoder and
    // in-band extraction path already accept.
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
    // AVCDecoderConfigurationRecord byte 4 holds lengthSizeMinusOne in its
    // low two bits. A zero return deliberately means "unknown/Annex-B" so we
    // never guess an AVC format from an arbitrary sequence-header blob.
    if (config.size() < 5 || config[0] != 1)
        return 0;

    return static_cast<std::uint8_t> ((config[4] & 0x03u) + 1u);
}

[[nodiscard]] std::vector<std::uint8_t> extractH264ParameterSets (
    std::span<const std::uint8_t> bytes)
{
    auto result = extractAnnexBParameterSets (bytes);
    if (! result.empty())
        return result;

    for (const auto lengthBytes : { std::size_t { 4 }, std::size_t { 3 },
                                    std::size_t { 2 }, std::size_t { 1 } })
    {
        std::vector<std::uint8_t> annexB;
        if (! convertLengthPrefixedAccessUnitToAnnexB (bytes, lengthBytes, annexB))
            continue;
        result = extractAnnexBParameterSets (annexB);
        if (! result.empty())
            return result;
    }

    return {};
}

[[nodiscard]] HRESULT readCodecConfigFromOutputType (IMFTransform& transform,
                                                      std::vector<std::uint8_t>& codecConfig)
{
    ComPtr<IMFMediaType> outputType;
    auto result = transform.GetOutputCurrentType (0, &outputType);
    if (FAILED (result))
        return result;

    UINT32 byteCount = 0;
    result = outputType->GetBlobSize (MF_MT_MPEG_SEQUENCE_HEADER, &byteCount);
    if (result == MF_E_ATTRIBUTENOTFOUND)
        return S_FALSE;
    if (FAILED (result))
        return result;

    if (byteCount == 0 || byteCount > transport::kMaximumVideoCodecConfigBytes)
        return byteCount == 0 ? S_FALSE : MF_E_BUFFERTOOSMALL;

    codecConfig.resize (byteCount);
    UINT32 copied = 0;
    result = outputType->GetBlob (MF_MT_MPEG_SEQUENCE_HEADER, codecConfig.data(), byteCount, &copied);
    if (FAILED (result) || copied != byteCount)
    {
        codecConfig.clear();
        return FAILED (result) ? result : E_FAIL;
    }

    return S_OK;
}

[[nodiscard]] HRESULT createTransformOutputSample (const MFT_OUTPUT_STREAM_INFO& info,
                                                    std::size_t preferredBytes,
                                                    std::size_t maximumBytes,
                                                    ComPtr<IMFSample>& sample)
{
    auto result = MFCreateSample (&sample);
    if (FAILED (result))
        return result;

    if (maximumBytes == 0 || info.cbSize > maximumBytes)
        return MF_E_BUFFERTOOSMALL;

    const auto bytes = std::max<std::size_t> (info.cbSize,
                                               std::min (preferredBytes, maximumBytes));
    if (bytes > maximumBytes || bytes > static_cast<std::size_t> (std::numeric_limits<DWORD>::max()))
        return MF_E_BUFFERTOOSMALL;

    ComPtr<IMFMediaBuffer> buffer;
    result = MFCreateMemoryBuffer (static_cast<DWORD> (bytes), &buffer);
    if (FAILED (result))
        return result;

    return sample->AddBuffer (buffer.Get());
}

[[nodiscard]] HRESULT makeSampleFromBytes (std::span<const std::uint8_t> bytes,
                                            std::int64_t timestamp100ns,
                                            std::uint32_t durationMicros,
                                            ComPtr<IMFSample>& sample)
{
    if (bytes.empty() || bytes.size() > static_cast<std::size_t> (std::numeric_limits<DWORD>::max()))
        return E_INVALIDARG;

    auto result = MFCreateSample (&sample);
    if (FAILED (result))
        return result;

    ComPtr<IMFMediaBuffer> buffer;
    if (FAILED (result = MFCreateMemoryBuffer (static_cast<DWORD> (bytes.size()), &buffer)))
        return result;

    BYTE* destination = nullptr;
    DWORD maximumLength = 0;
    DWORD currentLength = 0;
    if (FAILED (result = buffer->Lock (&destination, &maximumLength, &currentLength)))
        return result;

    if (destination == nullptr || maximumLength < bytes.size())
    {
        buffer->Unlock();
        return E_FAIL;
    }

    std::copy (bytes.begin(), bytes.end(), destination);
    buffer->Unlock();

    if (FAILED (result = buffer->SetCurrentLength (static_cast<DWORD> (bytes.size())))
        || FAILED (result = sample->AddBuffer (buffer.Get()))
        || FAILED (result = sample->SetSampleTime (timestamp100ns))
        || FAILED (result = sample->SetSampleDuration (
                         static_cast<LONGLONG> (durationMicros) * 10)))
        return result;

    return S_OK;
}

[[nodiscard]] bool configureCodecBitrate (IMFTransform& transform,
                                           std::uint32_t targetBitrate)
{
    ComPtr<ICodecAPI> codecApi;
    if (FAILED (transform.QueryInterface (IID_PPV_ARGS (&codecApi))))
        return false;

    VARIANT bitrate {};
    bitrate.vt = VT_UI4;
    bitrate.ulVal = targetBitrate;
    (void) codecApi->SetValue (&CODECAPI_AVEncCommonMeanBitRate, &bitrate);
    return true;
}

// The Microsoft H.264 MFT does not advertise per-frame keyframe mutability
// until its input and output types are committed. Do not perform this check
// beside the static bitrate setup above: at that point the exact same encoder
// reports the property as unavailable even though SetValue succeeds while
// running. A guarded SetValue probe is stronger than IsModifiable here: the
// latter reports the setting as read-only on some in-box driver paths despite
// accepting a per-frame force-keyframe request before ProcessInput.
[[nodiscard]] bool supportsCodecKeyframeRequest (IMFTransform& transform)
{
    ComPtr<ICodecAPI> codecApi;
    if (FAILED (transform.QueryInterface (IID_PPV_ARGS (&codecApi))))
        return false;

    // `IsSupported` can be another early/driver-specific false negative. The
    // actual request below is the only capability result that matters: an
    // unsupported MFT safely rejects SetValue before any ProcessInput call.
    VARIANT value {};
    value.vt = VT_UI4;
    value.ulVal = 1;
    // S_FALSE is a success-class HRESULT, but for this optional property it
    // means the MFT did not accept a mutable force-keyframe request. Only a
    // real S_OK lets the interval bridge rely on an exact boundary IDR.
    return codecApi->SetValue (&CODECAPI_AVEncVideoForceKeyFrame, &value) == S_OK;
}

[[nodiscard]] HRESULT requestCodecKeyframe (IMFTransform& transform)
{
    ComPtr<ICodecAPI> codecApi;
    auto result = transform.QueryInterface (IID_PPV_ARGS (&codecApi));
    if (FAILED (result))
        return result;

    VARIANT value {};
    value.vt = VT_UI4;
    value.ulVal = 1;
    return codecApi->SetValue (&CODECAPI_AVEncVideoForceKeyFrame, &value);
}

#endif // defined(_WIN32)

} // namespace

#if defined(_WIN32)

struct MediaFoundationH264Decoder::Impl final
{
    std::unique_ptr<MediaFoundationRuntime> runtime;
    ComPtr<IMFTransform> decoder;
    MFT_OUTPUT_STREAM_INFO decoderOutputInfo {};
    MediaFoundationH264DecoderSettings settings;
    std::vector<std::uint8_t> codecConfig;
    std::thread::id ownerThread;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    std::int32_t outputStride = 0;
    bool intervalFinished = false;
    bool configured = false;

    [[nodiscard]] bool isOwnerThread() const noexcept
    {
        return ownerThread == std::this_thread::get_id();
    }

    void clear() noexcept
    {
        if (decoder != nullptr)
        {
            decoder->ProcessMessage (MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            decoder->ProcessMessage (MFT_MESSAGE_COMMAND_FLUSH, 0);
        }

        decoder.Reset();
        codecConfig.clear();
        decoderOutputInfo = {};
        outputWidth = 0;
        outputHeight = 0;
        outputStride = 0;
        intervalFinished = false;
        configured = false;
        ownerThread = {};
        runtime.reset();
    }
};

namespace
{

[[nodiscard]] HRESULT updateDecoderOutputDescription (MediaFoundationH264Decoder::Impl& impl)
{
    if (impl.decoder == nullptr)
        return E_POINTER;

    ComPtr<IMFMediaType> outputType;
    auto result = impl.decoder->GetOutputCurrentType (0, &outputType);
    if (FAILED (result))
        return result;

    GUID subtype {};
    if (FAILED (result = outputType->GetGUID (MF_MT_SUBTYPE, &subtype))
        || subtype != MFVideoFormat_NV12)
        return FAILED (result) ? result : MF_E_INVALIDMEDIATYPE;

    std::uint32_t frameRate = 0;
    if (FAILED (result = readVideoFormat (*outputType.Get(), impl.outputWidth, impl.outputHeight, frameRate))
        || ! validDimensions (impl.outputWidth, impl.outputHeight))
        return FAILED (result) ? result : MF_E_INVALIDMEDIATYPE;

    UINT32 stride = 0;
    if (FAILED (outputType->GetUINT32 (MF_MT_DEFAULT_STRIDE, &stride)) || stride == 0)
        stride = impl.outputWidth;
    impl.outputStride = static_cast<std::int32_t> (stride);

    return impl.decoder->GetOutputStreamInfo (0, &impl.decoderOutputInfo);
}

[[nodiscard]] HRESULT setDecoderOutputType (MediaFoundationH264Decoder::Impl& impl)
{
    ComPtr<IMFMediaType> requestedOutput;
    auto result = makeVideoType (MFVideoFormat_NV12, impl.settings.width, impl.settings.height,
                                 impl.settings.frameRate, requestedOutput);
    if (FAILED (result))
        return result;

    result = impl.decoder->SetOutputType (0, requestedOutput.Get(), 0);
    if (FAILED (result))
    {
        // A decoder may constrain output dimensions/attributes itself. Search
        // its advertised NV12 types rather than pretending the initial
        // requested type is universally accepted.
        result = MF_E_INVALIDMEDIATYPE;
        for (DWORD index = 0;; ++index)
        {
            ComPtr<IMFMediaType> candidate;
            const auto candidateResult = impl.decoder->GetOutputAvailableType (0, index, &candidate);
            if (candidateResult == MF_E_NO_MORE_TYPES)
                break;
            if (FAILED (candidateResult))
            {
                result = candidateResult;
                break;
            }

            GUID subtype {};
            if (FAILED (candidate->GetGUID (MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_NV12)
                continue;

            const auto setResult = impl.decoder->SetOutputType (0, candidate.Get(), 0);
            if (SUCCEEDED (setResult))
            {
                result = S_OK;
                break;
            }
            result = setResult;
        }
    }

    if (FAILED (result))
        return result;
    return updateDecoderOutputDescription (impl);
}

[[nodiscard]] HRESULT configureDecoderTransform (IMFTransform& decoder,
                                                  MediaFoundationH264Decoder::Impl& impl)
{
    ComPtr<IMFMediaType> inputType;
    auto result = makeVideoType (MFVideoFormat_H264, impl.settings.width, impl.settings.height,
                                 impl.settings.frameRate, inputType);
    if (FAILED (result))
        return result;

    if (impl.codecConfig.empty()
        || impl.codecConfig.size() > transport::kMaximumVideoCodecConfigBytes)
        return E_INVALIDARG;

    if (FAILED (result = inputType->SetBlob (MF_MT_MPEG_SEQUENCE_HEADER,
                                              impl.codecConfig.data(),
                                              static_cast<UINT32> (impl.codecConfig.size())))
        || FAILED (result = decoder.SetInputType (0, inputType.Get(), 0)))
        return result;

    impl.decoder = &decoder;
    result = setDecoderOutputType (impl);
    if (FAILED (result))
    {
        impl.decoder.Reset();
        return result;
    }

    decoder.ProcessMessage (MFT_MESSAGE_COMMAND_FLUSH, 0);
    decoder.ProcessMessage (MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    decoder.ProcessMessage (MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    return S_OK;
}

[[nodiscard]] MediaFoundationVideoResult createSynchronousH264Decoder (
    MediaFoundationH264Decoder::Impl& impl)
{
    MFT_REGISTER_TYPE_INFO inputType { MFMediaType_Video, MFVideoFormat_H264 };
    MFT_REGISTER_TYPE_INFO outputType { MFMediaType_Video, MFVideoFormat_NV12 };
    IMFActivate** rawActivations = nullptr;
    UINT32 count = 0;
    const auto enumerationResult = MFTEnumEx (
        MFT_CATEGORY_VIDEO_DECODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &inputType, &outputType, &rawActivations, &count);

    ActivationArray activations;
    activations.entries = rawActivations;
    activations.count = count;
    if (FAILED (enumerationResult) || count == 0)
        return makeFailure (MediaFoundationVideoError::h264DecoderUnavailable,
                            FAILED (enumerationResult) ? enumerationResult : MF_E_TOPO_CODEC_NOT_FOUND,
                            "MFTEnumEx found no synchronous H.264-to-NV12 decoder");

    HRESULT lastFailure = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 index = 0; index < count; ++index)
    {
        if (activations.entries[index] == nullptr)
            continue;

        ComPtr<IMFTransform> candidate;
        auto result = activations.entries[index]->ActivateObject (IID_PPV_ARGS (&candidate));
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        ComPtr<IMFAttributes> attributes;
        UINT32 async = 0;
        if (SUCCEEDED (candidate->GetAttributes (&attributes)) && attributes != nullptr)
            async = MFGetAttributeUINT32 (attributes.Get(), MF_TRANSFORM_ASYNC, 0);
        if (async != 0)
            continue;

        result = configureDecoderTransform (*candidate.Get(), impl);
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        // configureDecoderTransform uses a temporary AddRef into impl.decoder;
        // take the candidate's ownership explicitly and leave only one strong
        // transform reference in the pimpl.
        impl.decoder = std::move (candidate);
        return makeSuccess();
    }

    return makeFailure (MediaFoundationVideoError::h264DecoderConfigurationFailed,
                        lastFailure, "all discovered H.264 decoders rejected the supplied codec configuration");
}

[[nodiscard]] MediaFoundationVideoResult refreshDecoderOutputType (
    MediaFoundationH264Decoder::Impl& impl)
{
    if (impl.decoder == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, E_POINTER, "decoder is not initialised");

    // A stream change commonly occurs once the decoder observes the SPS/PPS.
    // The output type picker is repeated at that exact point, then the next
    // ProcessOutput call can safely allocate using the updated stream info.
    const auto result = setDecoderOutputType (impl);
    return FAILED (result)
        ? makeFailure (MediaFoundationVideoError::decoderOutputFailed, result,
                       "H.264 decoder output format changed and could not be refreshed")
        : makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult drainDecoder (
    MediaFoundationH264Decoder::Impl& impl,
    std::vector<DecodedNv12VideoFrame>& completedFrames,
    std::size_t maxOutputBuffers = kMaximumDecoderOutputBuffersPerInput)
{
    if (impl.decoder == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, E_POINTER, "decoder is not initialised");

    // MFTs may pad the NV12 buffer beyond width*height*3/2 (stride/dimension
    // alignment). cbSize is the transform's own required size and is refreshed
    // whenever the output type changes, so honour it up to a hard sanity cap.
    const auto frameBufferCap = std::min<std::size_t> (
        std::max<std::size_t> (impl.settings.maxDecodedFrameBytes,
                               impl.decoderOutputInfo.cbSize),
        512ULL * 1024ULL * 1024ULL);

    for (std::size_t outputIndex = 0; outputIndex < maxOutputBuffers; ++outputIndex)
    {
        MFT_OUTPUT_DATA_BUFFER output {};
        ComPtr<IMFSample> suppliedSample;
        IMFSample* suppliedRawSample = nullptr;
        if ((impl.decoderOutputInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0)
        {
            const auto allocationResult = createTransformOutputSample (
                impl.decoderOutputInfo, impl.settings.maxDecodedFrameBytes,
                frameBufferCap, suppliedSample);
            if (FAILED (allocationResult))
            {
                char detail[192];
                std::snprintf (detail, sizeof (detail),
                               "could not allocate an NV12 decoder output buffer "
                               "(hr=0x%08lX cbSize=%llu maxBytes=%llu output=%ux%u stride=%d)",
                               static_cast<unsigned long> (allocationResult),
                               static_cast<unsigned long long> (impl.decoderOutputInfo.cbSize),
                               static_cast<unsigned long long> (frameBufferCap),
                               static_cast<unsigned> (impl.outputWidth),
                               static_cast<unsigned> (impl.outputHeight),
                               static_cast<int> (impl.outputStride));
                return makeFailure (MediaFoundationVideoError::decoderOutputFailed,
                                    allocationResult, detail);
            }
            suppliedRawSample = suppliedSample.Get();
            output.pSample = suppliedRawSample;
        }

        DWORD processStatus = 0;
        const auto result = impl.decoder->ProcessOutput (0, 1, &output, &processStatus);
        if (output.pEvents != nullptr)
            output.pEvents->Release();

        if (result == MF_E_TRANSFORM_NEED_MORE_INPUT)
            return makeSuccess();

        if (result == MF_E_TRANSFORM_STREAM_CHANGE
            || output.dwStatus == MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE)
        {
            const auto refreshResult = refreshDecoderOutputType (impl);
            if (! refreshResult)
                return refreshResult;
            continue;
        }

        if (FAILED (result))
            return makeFailure (MediaFoundationVideoError::decoderOutputFailed,
                                result, "H.264 decoder ProcessOutput failed");

        if (output.pSample != nullptr && output.pSample != suppliedRawSample)
            suppliedSample.Attach (output.pSample);

        // NO_SAMPLE means the transform has nothing more to emit right now
        // (common once a drained interval is fully flushed). Continuing to
        // call ProcessOutput without new input just spins until the output
        // cap is hit, so treat it as end-of-output for this pass.
        if (output.dwStatus == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)
            return makeSuccess();

        if (suppliedSample == nullptr)
            continue;

        DecodedNv12VideoFrame frame;
        const auto copyResult = copySampleBytes (*suppliedSample.Get(), frameBufferCap,
                                                 frame.nv12);
        if (FAILED (copyResult))
            return makeFailure (MediaFoundationVideoError::decoderOutputFailed,
                                copyResult, "could not read an NV12 decoder output sample");

        LONGLONG timestamp = 0;
        if (FAILED (suppliedSample->GetSampleTime (&timestamp)))
            timestamp = 0;
        LONGLONG duration = 0;
        if (FAILED (suppliedSample->GetSampleDuration (&duration)))
            duration = 0;

        frame.timestamp100ns = timestamp;
        frame.durationMicros = safeDurationMicros (duration, impl.settings.frameRate);
        frame.width = impl.outputWidth;
        frame.height = impl.outputHeight;
        frame.stride = impl.outputStride;
        completedFrames.push_back (std::move (frame));
    }

    return makeFailure (MediaFoundationVideoError::decoderOutputFailed,
                        E_FAIL, "H.264 decoder emitted too many frames for one input access unit");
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
        return makeFailure (MediaFoundationVideoError::invalidSettings, E_INVALIDARG,
                            "decoder settings or H.264 codec configuration are invalid");

    if (impl == nullptr)
        impl = std::make_unique<Impl>();
    impl->clear();
    impl->settings = settings;
    impl->codecConfig.assign (codecConfig.begin(), codecConfig.end());
    impl->ownerThread = std::this_thread::get_id();
    impl->runtime = std::make_unique<MediaFoundationRuntime>();
    const auto startupResult = impl->runtime->start();
    if (FAILED (startupResult))
    {
        impl->clear();
        return makeFailure (MediaFoundationVideoError::mediaFoundationStartupFailed,
                            startupResult, "MFStartup failed on the decoder worker");
    }

    const auto decoderResult = createSynchronousH264Decoder (*impl);
    if (! decoderResult)
    {
        impl->clear();
        return decoderResult;
    }

    impl->configured = true;
    return makeSuccess();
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
    if (impl == nullptr || ! impl->configured || impl->decoder == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, E_HANDLE,
                            "decode was called before configure");
    if (! impl->isOwnerThread())
        return makeFailure (MediaFoundationVideoError::wrongThread, RPC_E_WRONG_THREAD,
                            "decoder transforms must stay on their owner worker thread");
    if (impl->intervalFinished)
        return makeFailure (MediaFoundationVideoError::decoderInputFailed, MF_E_INVALIDREQUEST,
                            "decode was called after the H.264 interval was finished");
    if (accessUnit.bytes.empty() || accessUnit.bytes.data() == nullptr
        || accessUnit.bytes.size() > transport::kMaxVideoEncodedBytes
        || accessUnit.durationMicros == 0 || accessUnit.ptsDeltaMicros < 0
        || accessUnit.ptsDeltaMicros > std::numeric_limits<std::int64_t>::max() / 10)
        return makeFailure (MediaFoundationVideoError::invalidAccessUnit, E_INVALIDARG,
                            "received H.264 access unit is invalid");

    ComPtr<IMFSample> sample;
    const auto createResult = makeSampleFromBytes (accessUnit.bytes,
                                                    accessUnit.ptsDeltaMicros * 10,
                                                    accessUnit.durationMicros, sample);
    if (FAILED (createResult))
        return makeFailure (MediaFoundationVideoError::decoderInputFailed,
                            createResult, "could not make an H.264 decoder input sample");

    auto processResult = impl->decoder->ProcessInput (0, sample.Get(), 0);
    if (processResult == MF_E_NOTACCEPTING)
    {
        const auto drainResult = drainDecoder (*impl, completedFrames);
        if (! drainResult)
            return drainResult;
        processResult = impl->decoder->ProcessInput (0, sample.Get(), 0);
    }
    if (FAILED (processResult))
        return makeFailure (MediaFoundationVideoError::decoderInputFailed,
                            processResult, "H.264 decoder ProcessInput failed");

    return drainDecoder (*impl, completedFrames);
}

MediaFoundationVideoResult MediaFoundationH264Decoder::finish (
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    if (impl == nullptr || ! impl->configured || impl->decoder == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, E_HANDLE,
                            "finish was called before configure");
    if (! impl->isOwnerThread())
        return makeFailure (MediaFoundationVideoError::wrongThread, RPC_E_WRONG_THREAD,
                            "decoder transforms must stay on their owner worker thread");
    if (impl->intervalFinished)
        return makeSuccess();

    // A synchronous H.264 MFT is allowed to retain reordered output until it
    // receives the end-of-stream/drain pair. Without this, the final B/P
    // frames of an independently decodable NINJAM interval can be lost when
    // the per-interval decoder is immediately destroyed.
    auto result = impl->decoder->ProcessMessage (MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::decoderOutputFailed, result,
                            "H.264 decoder rejected the end-of-stream notification");

    result = impl->decoder->ProcessMessage (MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::decoderOutputFailed, result,
                            "H.264 decoder rejected the interval drain command");

    const auto drainResult = drainDecoder (*impl, completedFrames,
                                           kMaximumDecoderIntervalDrainOutputs);
    if (! drainResult)
        return drainResult;

    impl->intervalFinished = true;
    return makeSuccess();
}

bool MediaFoundationH264Decoder::isConfigured() const noexcept
{
    return impl != nullptr && impl->configured;
}

#else // !defined(_WIN32)

struct MediaFoundationH264Decoder::Impl final {};

MediaFoundationH264Decoder::MediaFoundationH264Decoder()
    : impl (std::make_unique<Impl>())
{
}

MediaFoundationH264Decoder::~MediaFoundationH264Decoder() = default;

MediaFoundationVideoResult MediaFoundationH264Decoder::configure (
    const MediaFoundationH264DecoderSettings&, std::span<const std::uint8_t>)
{
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

void MediaFoundationH264Decoder::reset() noexcept {}

MediaFoundationVideoResult MediaFoundationH264Decoder::decode (
    const transport::VideoAccessUnitView&, std::vector<DecodedNv12VideoFrame>&)
{
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

MediaFoundationVideoResult MediaFoundationH264Decoder::finish (
    std::vector<DecodedNv12VideoFrame>&)
{
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

bool MediaFoundationH264Decoder::isConfigured() const noexcept { return false; }

#endif // defined(_WIN32)

const char* describeMediaFoundationVideoError (MediaFoundationVideoError error) noexcept
{
    switch (error)
    {
        case MediaFoundationVideoError::none:                         return "ok";
        case MediaFoundationVideoError::unsupportedPlatform:          return "Media Foundation video is available on Windows only";
        case MediaFoundationVideoError::invalidSettings:              return "video settings are invalid";
        case MediaFoundationVideoError::alreadyRunning:               return "video capture is already running";
        case MediaFoundationVideoError::notRunning:                   return "video capture is not running";
        case MediaFoundationVideoError::wrongThread:                  return "video transform was called from its non-owner thread";
        case MediaFoundationVideoError::mediaFoundationStartupFailed: return "Media Foundation failed to initialise";
        case MediaFoundationVideoError::deviceEnumerationFailed:      return "camera enumeration failed";
        case MediaFoundationVideoError::requestedDeviceNotFound:      return "requested camera device was not found";
        case MediaFoundationVideoError::cameraActivationFailed:       return "camera activation failed";
        case MediaFoundationVideoError::sourceReaderCreationFailed:   return "camera source reader creation failed";
        case MediaFoundationVideoError::sourceFormatFailed:           return "camera could not provide requested NV12 format";
        case MediaFoundationVideoError::h264EncoderUnavailable:       return "no compatible hardware or software H.264 encoder was found";
        case MediaFoundationVideoError::h264EncoderConfigurationFailed:return "H.264 encoder configuration failed";
        case MediaFoundationVideoError::h264DecoderUnavailable:       return "no compatible synchronous H.264 decoder was found";
        case MediaFoundationVideoError::h264DecoderConfigurationFailed:return "H.264 decoder configuration failed";
        case MediaFoundationVideoError::captureReadFailed:            return "camera sample read failed";
        case MediaFoundationVideoError::encoderInputFailed:           return "H.264 encoder input failed";
        case MediaFoundationVideoError::encoderOutputFailed:          return "H.264 encoder output failed";
        case MediaFoundationVideoError::decoderInputFailed:           return "H.264 decoder input failed";
        case MediaFoundationVideoError::decoderOutputFailed:          return "H.264 decoder output failed";
        case MediaFoundationVideoError::accessUnitTooLarge:           return "encoded H.264 access unit exceeds its configured bound";
        case MediaFoundationVideoError::invalidAccessUnit:            return "H.264 access unit is invalid";
    }

    return "unknown Media Foundation video error";
}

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
    return maxWidth >= kMinimumPreviewDimension
        && maxHeight >= kMinimumPreviewDimension
        && maxWidth <= kMaximumPreviewDimension
        && maxHeight <= kMaximumPreviewDimension
        && maxFrameRate >= kMinimumPreviewFrameRate
        && maxFrameRate <= kMaximumPreviewFrameRate
        && jpegQuality >= kMinimumPreviewJpegQuality
        && jpegQuality <= kMaximumPreviewJpegQuality
        && maxJpegBytes >= kMinimumPreviewJpegBytes
        && maxJpegBytes <= kMaximumPreviewJpegBytes;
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

#if defined(_WIN32)

struct MediaFoundationH264Capture::Impl final
{
    std::unique_ptr<MediaFoundationRuntime> runtime;
    ComPtr<IMFMediaSource> mediaSource;
    ComPtr<IMFSourceReader> sourceReader;
    ComPtr<IMFTransform> encoder;
    // Hardware H.264 MFTs are asynchronous. The existing camera worker
    // remains the only thread which calls ProcessInput/ProcessOutput; this
    // event generator is polled non-blockingly on that worker so driver
    // callbacks never enter the interval or audio threads.
    ComPtr<IMFMediaEventGenerator> asyncEncoderEvents;
    MFT_OUTPUT_STREAM_INFO encoderOutputInfo {};
    MediaFoundationVideoCaptureSettings settings;
    std::int32_t sourceStride = 0;
    // Zero means Annex-B. A non-zero value records the AVC NAL-length field
    // advertised by the encoder's current output type, so cross-peer interval
    // payloads can be normalised rather than depending on an MF-only type
    // attribute at the receiver.
    std::uint8_t outputNalLengthPrefixBytes = 0;
    std::vector<std::uint8_t> codecConfig;
    std::vector<CapturedH264AccessUnit> pendingAccessUnits;
    struct AsyncInputTiming
    {
        LONGLONG timestamp100ns = 0;
        LONGLONG duration100ns = 0;
    };
    std::deque<DWORD> asyncInputStreamCredits;
    std::deque<AsyncInputTiming> asyncPendingInputTimings;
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
    // Owned exclusively by the capture worker. This Bresenham-style state
    // selects an evenly distributed subset of source samples for JPEG
    // preview, including rates such as 20 out of a 30 fps camera.
    std::uint32_t previewCadenceSourceRate = 0;
    std::uint32_t previewCadenceTargetRate = 0;
    std::uint32_t previewCadenceAccumulator = 0;
    std::uint32_t nativePreviewCadenceSourceRate = 0;
    std::uint32_t nativePreviewCadenceTargetRate = 0;
    std::uint32_t nativePreviewCadenceAccumulator = 0;
    std::uint64_t nextNativePreviewGeneration = 0;

    // Interval-only VP8 path (libvpx). When `vp8Active` is set the Media
    // Foundation H.264 MFT members above stay unused: source-reader NV12
    // samples are converted to tight I420 planes and compressed directly.
    // Realtime capture never selects this path.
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

    void clearEncoder() noexcept
    {
        if (encoder != nullptr)
        {
            encoder->ProcessMessage (MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            encoder->ProcessMessage (MFT_MESSAGE_COMMAND_FLUSH, 0);

            // Polling means there is no outstanding BeginGetEvent callback,
            // but a hardware proxy can still own driver resources until it is
            // explicitly shut down. Never let that teardown cross the camera
            // worker's COM apartment boundary.
            if (encoderKind.load (std::memory_order_relaxed) == H264EncoderKind::hardware)
            {
                ComPtr<IMFShutdown> shutdown;
                if (SUCCEEDED (encoder.As (&shutdown)) && shutdown != nullptr)
                    (void) shutdown->Shutdown();
            }
        }

        asyncEncoderEvents.Reset();
        encoder.Reset();
        encoderOutputInfo = {};
        outputNalLengthPrefixBytes = 0;
        codecConfig.clear();
        pendingAccessUnits.clear();
        asyncInputStreamCredits.clear();
        asyncPendingInputTimings.clear();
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
    }

    void clear() noexcept
    {
        clearEncoder();
        sourceReader.Reset();
        if (mediaSource != nullptr)
            mediaSource->Shutdown();
        mediaSource.Reset();
        runtime.reset();
        running.store (false, std::memory_order_release);
        sourceStride = 0;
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

[[nodiscard]] MediaFoundationVideoResult selectAndActivateCamera (
    MediaFoundationH264Capture::Impl& impl)
{
    ActivationArray activations;
    const auto enumerationResult = enumerateVideoCaptureActivations (activations);
    if (FAILED (enumerationResult))
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            enumerationResult, "MFEnumDeviceSources failed");

    if (activations.count == 0)
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound,
                            MF_E_NOT_FOUND, "no video-capture devices are available");

    IMFActivate* selected = nullptr;
    if (impl.settings.cameraSymbolicLink.empty())
    {
        selected = activations.entries[0];
    }
    else
    {
        for (UINT32 index = 0; index < activations.count; ++index)
        {
            std::wstring symbolicLink;
            if (activations.entries[index] != nullptr
                && getActivationString (*activations.entries[index],
                                        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                        symbolicLink)
                && symbolicLink == impl.settings.cameraSymbolicLink)
            {
                selected = activations.entries[index];
                break;
            }
        }
    }

    if (selected == nullptr)
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound,
                            MF_E_NOT_FOUND, "the selected camera is no longer available");

    const auto activationResult = selected->ActivateObject (IID_PPV_ARGS (&impl.mediaSource));
    if (FAILED (activationResult))
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed,
                            activationResult, "camera activation was rejected by Windows or the device");

    ComPtr<IMFAttributes> readerAttributes;
    auto result = MFCreateAttributes (&readerAttributes, 2);
    if (SUCCEEDED (result))
        result = readerAttributes->SetUINT32 (MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                            result, "could not create source-reader attributes");

    result = MFCreateSourceReaderFromMediaSource (impl.mediaSource.Get(), readerAttributes.Get(),
                                                   &impl.sourceReader);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                            result, "MFCreateSourceReaderFromMediaSource failed");

    result = impl.sourceReader->SetStreamSelection (
        static_cast<DWORD> (MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (SUCCEEDED (result))
        result = impl.sourceReader->SetStreamSelection (
            static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                            result, "could not select the camera video stream");

    ComPtr<IMFMediaType> requestedType;
    result = makeVideoType (MFVideoFormat_NV12, impl.settings.width, impl.settings.height,
                            impl.settings.frameRate, requestedType);
    if (SUCCEEDED (result))
        result = impl.sourceReader->SetCurrentMediaType (static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                                          nullptr, requestedType.Get());
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed,
                            result, "camera/source reader could not negotiate NV12 at the requested size/rate");

    ComPtr<IMFMediaType> actualType;
    result = impl.sourceReader->GetCurrentMediaType (
        static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actualType);
    if (FAILED (result))
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed,
                            result, "could not inspect the camera's negotiated media type");

    std::uint32_t actualWidth = 0;
    std::uint32_t actualHeight = 0;
    std::uint32_t actualFrameRate = 0;
    if (FAILED (readVideoFormat (*actualType.Get(), actualWidth, actualHeight, actualFrameRate))
        || ! validDimensions (actualWidth, actualHeight) || actualFrameRate == 0)
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed,
                            MF_E_INVALIDMEDIATYPE, "camera negotiated an unsupported media type");

    impl.width.store (actualWidth, std::memory_order_relaxed);
    impl.height.store (actualHeight, std::memory_order_relaxed);
    impl.frameRate.store (actualFrameRate, std::memory_order_relaxed);
    UINT32 rawStride = 0;
    if (SUCCEEDED (actualType->GetUINT32 (MF_MT_DEFAULT_STRIDE, &rawStride)))
    {
        const auto negotiatedStride = static_cast<std::int32_t> (rawStride);
        const auto absoluteStride = negotiatedStride < 0
            ? -static_cast<std::int64_t> (negotiatedStride)
            : static_cast<std::int64_t> (negotiatedStride);
        if (absoluteStride >= static_cast<std::int64_t> (actualWidth)
            && absoluteStride <= static_cast<std::int64_t> (kMaximumDimension) * 4)
            impl.sourceStride = negotiatedStride;
    }
    if (impl.sourceStride == 0)
        impl.sourceStride = static_cast<std::int32_t> (actualWidth);
    return makeSuccess();
}

[[nodiscard]] HRESULT configureEncoderTransform (IMFTransform& encoder,
                                                  MediaFoundationH264Capture::Impl& impl,
                                                  MFT_OUTPUT_STREAM_INFO& outputInfo,
                                                  std::vector<std::uint8_t>& codecConfig,
                                                  std::uint8_t& nalLengthPrefixBytes,
                                                  bool& supportsKeyframeRequest)
{
    const auto actualWidth = impl.width.load (std::memory_order_relaxed);
    const auto actualHeight = impl.height.load (std::memory_order_relaxed);
    const auto actualFrameRate = impl.frameRate.load (std::memory_order_relaxed);

    ComPtr<IMFMediaType> inputType;
    auto result = makeVideoType (MFVideoFormat_NV12, actualWidth, actualHeight, actualFrameRate,
                                 inputType);
    if (FAILED (result))
        return result;

    ComPtr<IMFMediaType> outputType;
    result = makeVideoType (MFVideoFormat_H264, actualWidth, actualHeight, actualFrameRate,
                            outputType, impl.settings.targetBitrateBitsPerSecond);
    if (FAILED (result))
        return result;

    // The in-box H.264 MFT requires its fully specified compressed output
    // type before it will accept an uncompressed input type.  Setting NV12
    // first happens to work with some third-party MFTs, but Microsoft
    // documents that it returns MF_E_TRANSFORM_TYPE_NOT_SET on the encoder.
    // Supplying the profile also makes the H.264 output type complete rather
    // than relying on a vendor-specific default.
    if (FAILED (result = outputType->SetUINT32 (MF_MT_MPEG2_PROFILE,
                                                eAVEncH264VProfile_Base)))
        return result;

    // ICodecAPI settings such as bitrate/profile are static encoder
    // configuration. Apply them before committing the output type so the
    // Microsoft MFT evaluates one coherent H.264 format.
    const auto codecApiAvailableBeforeTypes = configureCodecBitrate (
        encoder, impl.settings.targetBitrateBitsPerSecond);

    if (FAILED (result = encoder.SetOutputType (0, outputType.Get(), 0))
        || FAILED (result = encoder.SetInputType (0, inputType.Get(), 0))
        || FAILED (result = encoder.GetOutputStreamInfo (0, &outputInfo)))
        return result;

    // Older/vendor MFTs sometimes expose CodecAPI only after their media
    // types are installed. The media type itself still carries the requested
    // bitrate, so retrying the optional property here is safe.
    if (! codecApiAvailableBeforeTypes)
        (void) configureCodecBitrate (encoder, impl.settings.targetBitrateBitsPerSecond);

    // Some MFTs expose no sequence header until their first output. That is
    // normal, and extractAnnexBParameterSets() below covers the in-band case.
    const auto codecConfigResult = readCodecConfigFromOutputType (encoder, codecConfig);
    if (FAILED (codecConfigResult) && codecConfigResult != MF_E_BUFFERTOOSMALL)
        return codecConfigResult;
    if (SUCCEEDED (codecConfigResult) && ! codecConfig.empty())
    {
        nalLengthPrefixBytes = h264NalLengthPrefixBytes (codecConfig);
        codecConfig = normaliseH264CodecConfig (codecConfig);
    }

    encoder.ProcessMessage (MFT_MESSAGE_COMMAND_FLUSH, 0);
    encoder.ProcessMessage (MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    encoder.ProcessMessage (MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    // Probe a real request only once streaming has begun. Its first IDR is
    // harmless (the bridge waits for its own future boundary request), while
    // proving this exact MFT can honour the per-frame request later.
    supportsKeyframeRequest = supportsCodecKeyframeRequest (encoder);
    return S_OK;
}

[[nodiscard]] MediaFoundationVideoResult createSynchronousH264Encoder (
    MediaFoundationH264Capture::Impl& impl)
{
    MFT_REGISTER_TYPE_INFO inputType { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outputType { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** rawActivations = nullptr;
    UINT32 count = 0;
    const auto enumerationResult = MFTEnumEx (
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
        &inputType, &outputType, &rawActivations, &count);

    ActivationArray activations;
    activations.entries = rawActivations;
    activations.count = count;
    if (FAILED (enumerationResult) || count == 0)
        return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable,
                            FAILED (enumerationResult) ? enumerationResult : MF_E_TOPO_CODEC_NOT_FOUND,
                            "MFTEnumEx found no synchronous NV12-to-H.264 encoder");

    HRESULT lastFailure = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 index = 0; index < count; ++index)
    {
        if (activations.entries[index] == nullptr)
            continue;

        ComPtr<IMFTransform> candidate;
        auto result = activations.entries[index]->ActivateObject (IID_PPV_ARGS (&candidate));
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        ComPtr<IMFAttributes> attributes;
        UINT32 async = 0;
        if (SUCCEEDED (candidate->GetAttributes (&attributes)) && attributes != nullptr)
            async = MFGetAttributeUINT32 (attributes.Get(), MF_TRANSFORM_ASYNC, 0);
        if (async != 0)
            continue;

        MFT_OUTPUT_STREAM_INFO outputInfo {};
        std::vector<std::uint8_t> codecConfig;
        std::uint8_t nalLengthPrefixBytes = 0;
        bool supportsKeyframeRequest = false;
        result = configureEncoderTransform (*candidate.Get(), impl, outputInfo, codecConfig,
                                            nalLengthPrefixBytes,
                                            supportsKeyframeRequest);
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        impl.encoder = std::move (candidate);
        impl.encoderOutputInfo = outputInfo;
        impl.outputNalLengthPrefixBytes = nalLengthPrefixBytes;
        impl.codecConfig = std::move (codecConfig);
        impl.keyframeRequestSupported.store (supportsKeyframeRequest, std::memory_order_relaxed);
        impl.encoderKind.store (H264EncoderKind::software, std::memory_order_relaxed);
        impl.usingSynchronousEncoder.store (true, std::memory_order_relaxed);
        return makeSuccess();
    }

    return makeFailure (
        MediaFoundationVideoError::h264EncoderConfigurationFailed,
        lastFailure,
        "all discovered H.264 encoders rejected the requested media type (HRESULT "
            + std::to_string (static_cast<std::int32_t> (lastFailure)) + ")");
}

// Some hardware MFTs do not publish SPS/PPS (or an avcC header) until their
// first encoded frame. Refresh this independently from a format change so the
// first interval IDR can carry complete decoder configuration.
[[nodiscard]] HRESULT refreshEncoderCodecConfig (MediaFoundationH264Capture::Impl& impl)
{
    if (impl.encoder == nullptr)
        return E_POINTER;

    std::vector<std::uint8_t> updatedConfig;
    const auto configResult = readCodecConfigFromOutputType (*impl.encoder.Get(), updatedConfig);
    if (SUCCEEDED (configResult) && ! updatedConfig.empty())
    {
        impl.outputNalLengthPrefixBytes = h264NalLengthPrefixBytes (updatedConfig);
        impl.codecConfig = normaliseH264CodecConfig (updatedConfig);
    }

    return configResult;
}

[[nodiscard]] HRESULT refreshEncoderOutputType (MediaFoundationH264Capture::Impl& impl)
{
    if (impl.encoder == nullptr)
        return E_POINTER;

    ComPtr<IMFMediaType> type;
    auto result = impl.encoder->GetOutputAvailableType (0, 0, &type);
    if (FAILED (result))
        return result;

    result = impl.encoder->SetOutputType (0, type.Get(), 0);
    if (FAILED (result))
        return result;

    if (FAILED (result = impl.encoder->GetOutputStreamInfo (0, &impl.encoderOutputInfo)))
        return result;

    const auto configResult = refreshEncoderCodecConfig (impl);
    if (configResult == MF_E_BUFFERTOOSMALL)
        return E_FAIL;
    return FAILED (configResult) ? configResult : S_OK;
}

struct EncoderOutputReadResult
{
    MediaFoundationVideoResult result;
    // Synchronous MFTs use this to end their normal drain loop. An async MFT
    // may report it for a stale HaveOutput event; that is harmless because it
    // will send a new NeedInput event when it can accept another source frame.
    bool needsMoreInput = false;
};

[[nodiscard]] EncoderOutputReadResult readOneEncoderOutput (
    MediaFoundationH264Capture::Impl& impl,
    const LONGLONG fallbackTimestamp100ns,
    const LONGLONG fallbackDuration100ns)
{
    EncoderOutputReadResult read;
    if (impl.encoder == nullptr)
    {
        read.result = makeFailure (MediaFoundationVideoError::notRunning, E_POINTER,
                                   "encoder is not initialised");
        return read;
    }

    const auto maxBytes = std::min<std::size_t> (impl.settings.maxEncodedAccessUnitBytes,
                                                 transport::kMaxVideoEncodedBytes);
    MFT_OUTPUT_DATA_BUFFER output {};
    ComPtr<IMFSample> suppliedSample;
    IMFSample* suppliedRawSample = nullptr;
    if ((impl.encoderOutputInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0)
    {
        const auto fallbackBytes = std::min<std::size_t> (maxBytes, 2u * 1024u * 1024u);
        const auto allocationResult = createTransformOutputSample (impl.encoderOutputInfo,
                                                                     fallbackBytes, maxBytes,
                                                                     suppliedSample);
        if (FAILED (allocationResult))
        {
            read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                       allocationResult,
                                       "could not allocate an H.264 encoder output buffer");
            return read;
        }
        suppliedRawSample = suppliedSample.Get();
        output.pSample = suppliedRawSample;
    }

    DWORD processStatus = 0;
    const auto processResult = impl.encoder->ProcessOutput (0, 1, &output, &processStatus);
    if (output.pEvents != nullptr)
        output.pEvents->Release();

    if (processResult == MF_E_TRANSFORM_NEED_MORE_INPUT)
    {
        read.needsMoreInput = true;
        return read;
    }

    if (processResult == MF_E_TRANSFORM_STREAM_CHANGE
        || output.dwStatus == MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE)
    {
        const auto refreshResult = refreshEncoderOutputType (impl);
        if (FAILED (refreshResult))
            read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                       refreshResult,
                                       "H.264 encoder output format changed and could not be refreshed");
        return read;
    }

    if (FAILED (processResult))
    {
        read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                   processResult, "H.264 encoder ProcessOutput failed");
        return read;
    }

    if (output.pSample != nullptr && output.pSample != suppliedRawSample)
        suppliedSample.Attach (output.pSample);

    if (suppliedSample == nullptr || output.dwStatus == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)
        return read;

    CapturedH264AccessUnit accessUnit;
    const auto copyResult = copySampleBytes (*suppliedSample.Get(), maxBytes, accessUnit.bytes);
    if (copyResult == MF_E_BUFFERTOOSMALL)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        read.result = makeFailure (MediaFoundationVideoError::accessUnitTooLarge,
                                   copyResult,
                                   "H.264 MFT output exceeded the configured per-frame limit");
        return read;
    }
    if (FAILED (copyResult))
    {
        read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                   copyResult, "could not read H.264 encoder output bytes");
        return read;
    }

    // Hardware MFTs may publish their avcC/SPS/PPS configuration only once a
    // real output sample exists. Re-read the current type before framing this
    // first AU; otherwise a length-prefixed IDR without in-band parameter
    // sets could be sent to an interval decoder with no usable config.
    if (impl.codecConfig.empty())
    {
        const auto configResult = refreshEncoderCodecConfig (impl);
        if (FAILED (configResult))
        {
            read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                       configResult,
                                       "could not read H.264 encoder configuration from its first output");
            return read;
        }
    }

    // The interval payload cannot carry a Media Foundation-only NAL-length
    // attribute. Convert valid AVC length-prefix framing to Annex-B before
    // sending it to peers, preserving the existing decoder contract.
    if (! normaliseH264AccessUnitToAnnexB (accessUnit.bytes,
                                           impl.outputNalLengthPrefixBytes)
        || accessUnit.bytes.empty() || accessUnit.bytes.size() > maxBytes)
    {
        read.result = makeFailure (MediaFoundationVideoError::invalidAccessUnit,
                                   MF_E_INVALIDMEDIATYPE,
                                   "H.264 encoder emitted unsupported access-unit framing");
        return read;
    }

    const auto hardwareEncoder = impl.encoderKind.load (std::memory_order_relaxed)
        == H264EncoderKind::hardware;
    const auto* const hardwareTiming = hardwareEncoder && ! impl.asyncPendingInputTimings.empty()
        ? &impl.asyncPendingInputTimings.front() : nullptr;
    if (hardwareEncoder && hardwareTiming == nullptr)
    {
        read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                   MF_E_INVALID_TIMESTAMP,
                                   "hardware H.264 encoder produced output without a matching input timestamp");
        return read;
    }

    LONGLONG timestamp = 0;
    const auto timestampResult = suppliedSample->GetSampleTime (&timestamp);
    if (hardwareTiming != nullptr)
    {
        // Baseline H.264 (requested at configuration) has no B-frame
        // reordering. A hardware MFT which reports a different PTS is not
        // safe for exact interval-boundary retiming, so stop rather than
        // attaching an older IDR to a newer room boundary.
        if (SUCCEEDED (timestampResult) && timestamp != hardwareTiming->timestamp100ns)
        {
            read.result = makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                       MF_E_INVALID_TIMESTAMP,
                                       "hardware H.264 encoder reordered output timestamps unexpectedly");
            return read;
        }
        if (FAILED (timestampResult))
            timestamp = hardwareTiming->timestamp100ns;
    }
    else if (FAILED (timestampResult))
    {
        timestamp = fallbackTimestamp100ns;
    }

    LONGLONG duration = 0;
    const auto durationResult = suppliedSample->GetSampleDuration (&duration);
    if (hardwareTiming != nullptr && FAILED (durationResult))
        duration = hardwareTiming->duration100ns;
    else if (hardwareTiming == nullptr && FAILED (durationResult))
        duration = fallbackDuration100ns;

    accessUnit.captureTimestamp100ns = timestamp;
    accessUnit.durationMicros = safeDurationMicros (
        duration, impl.frameRate.load (std::memory_order_relaxed));
    accessUnit.width = impl.width.load (std::memory_order_relaxed);
    accessUnit.height = impl.height.load (std::memory_order_relaxed);
    accessUnit.frameRate = impl.frameRate.load (std::memory_order_relaxed);
    const auto containsIdr = containsIdrNal (accessUnit.bytes);
    const auto cleanPoint = MFGetAttributeUINT32 (
        suppliedSample.Get(), MFSampleExtension_CleanPoint, 0) != 0;
    // An H.264 IDR is the strict random-access proof for a hardware interval
    // take. Retain CleanPoint as a compatibility fallback only for the
    // established software MFT path, whose output framing was already
    // accepted before this hardware route existed.
    accessUnit.randomAccess = containsIdr || (! hardwareEncoder && cleanPoint);

    if (impl.codecConfig.empty())
    {
        auto inBandConfig = extractH264ParameterSets (accessUnit.bytes);
        if (! inBandConfig.empty()
            && inBandConfig.size() <= transport::kMaximumVideoCodecConfigBytes)
            impl.codecConfig = std::move (inBandConfig);
    }

    if (accessUnit.randomAccess && ! impl.codecConfig.empty())
        accessUnit.codecConfig = impl.codecConfig;

    if (hardwareTiming != nullptr)
        impl.asyncPendingInputTimings.pop_front();
    impl.pendingAccessUnits.push_back (std::move (accessUnit));
    impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
    return read;
}

[[nodiscard]] MediaFoundationVideoResult drainEncoder (
    MediaFoundationH264Capture::Impl& impl,
    LONGLONG fallbackTimestamp100ns = 0,
    LONGLONG fallbackDuration100ns = 0)
{
    for (std::size_t outputIndex = 0; outputIndex < kMaximumEncoderOutputBuffersPerInput; ++outputIndex)
    {
        auto output = readOneEncoderOutput (impl, fallbackTimestamp100ns, fallbackDuration100ns);
        if (! output.result)
            return output.result;
        if (output.needsMoreInput)
            return makeSuccess();
    }

    return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                        E_FAIL, "H.264 encoder emitted too many outputs for one camera sample");
}

[[nodiscard]] MediaFoundationVideoResult pumpAsyncEncoderEvents (
    MediaFoundationH264Capture::Impl& impl)
{
    if (impl.asyncEncoderEvents == nullptr || impl.encoder == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, E_POINTER,
                            "hardware H.264 encoder event pump is not initialised");

    for (std::size_t eventIndex = 0; eventIndex < kMaximumAsyncEncoderEventsPerPump; ++eventIndex)
    {
        ComPtr<IMFMediaEvent> event;
        const auto eventResult = impl.asyncEncoderEvents->GetEvent (
            MF_EVENT_FLAG_NO_WAIT, &event);
        if (eventResult == MF_E_NO_EVENTS_AVAILABLE)
            return makeSuccess();
        if (FAILED (eventResult) || event == nullptr)
            return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                FAILED (eventResult) ? eventResult : E_FAIL,
                                "hardware H.264 encoder event retrieval failed");

        MediaEventType eventType = MEUnknown;
        const auto typeResult = event->GetType (&eventType);
        HRESULT eventStatus = S_OK;
        const auto statusResult = event->GetStatus (&eventStatus);
        if (FAILED (typeResult) || FAILED (statusResult))
            return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                FAILED (typeResult) ? typeResult : statusResult,
                                "hardware H.264 encoder emitted an unreadable event");

        // An async MFT uses the event status for transform failures. Do not
        // keep a half-configured hardware path alive: the caller will stop
        // rather than silently switch codecs in the middle of an interval.
        if (FAILED (eventStatus))
            return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                eventStatus, "hardware H.264 encoder reported a runtime failure");

        if (eventType == METransformNeedInput)
        {
            UINT32 inputStream = 0;
            const auto streamResult = event->GetUINT32 (MF_EVENT_MFT_INPUT_STREAM_ID,
                                                        &inputStream);
            if (FAILED (streamResult) && streamResult != MF_E_ATTRIBUTENOTFOUND)
                return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                    streamResult,
                                    "hardware H.264 encoder did not identify its requested input stream");
            if (impl.asyncInputStreamCredits.size() >= kMaximumAsyncEncoderInputCredits)
                return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                    E_FAIL,
                                    "hardware H.264 encoder issued too many unconsumed input requests");

            impl.asyncInputStreamCredits.push_back (inputStream);
            continue;
        }

        if (eventType == METransformHaveOutput)
        {
            // Per the asynchronous-MFT contract, ProcessOutput is called only
            // in response to this event. Never speculative-drain a hardware
            // encoder, because that can return E_UNEXPECTED on valid drivers.
            auto output = readOneEncoderOutput (impl, 0, 0);
            if (! output.result)
                return output.result;
            continue;
        }

        if (eventType == MEError)
            return makeFailure (MediaFoundationVideoError::encoderOutputFailed,
                                E_FAIL, "hardware H.264 encoder emitted an error event");

        // METransformDrainComplete and marker events are not used by the
        // live capture loop. They are nevertheless harmless if a driver
        // sends them during a flush/teardown race on the capture worker.
    }

    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult waitForAsyncEncoderInput (
    MediaFoundationH264Capture::Impl& impl,
    const std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        const auto pumpResult = pumpAsyncEncoderEvents (impl);
        if (! pumpResult)
            return pumpResult;

        if (! impl.asyncInputStreamCredits.empty() || ! impl.pendingAccessUnits.empty())
            return makeSuccess();

        if (std::chrono::steady_clock::now() >= deadline)
            return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                MF_E_TRANSFORM_NEED_MORE_INPUT,
                                "hardware H.264 encoder did not request camera input in time");

        // This runs only on the dedicated camera worker and is bounded by the
        // deadline. A one-millisecond pause avoids a busy wait without adding
        // a meaningful delay to a 30 fps camera or its interval keyframe lead.
        std::this_thread::sleep_for (kHardwareEncoderEventPollDelay);
    }
}

[[nodiscard]] MediaFoundationVideoResult createHardwareH264Encoder (
    MediaFoundationH264Capture::Impl& impl)
{
    MFT_REGISTER_TYPE_INFO inputType { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO outputType { MFMediaType_Video, MFVideoFormat_H264 };
    IMFActivate** rawActivations = nullptr;
    UINT32 count = 0;
    const auto enumerationResult = MFTEnumEx (
        MFT_CATEGORY_VIDEO_ENCODER,
        MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
        &inputType, &outputType, &rawActivations, &count);

    ActivationArray activations;
    activations.entries = rawActivations;
    activations.count = count;
    if (FAILED (enumerationResult) || count == 0)
        return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable,
                            FAILED (enumerationResult) ? enumerationResult : MF_E_TOPO_CODEC_NOT_FOUND,
                            "MFTEnumEx found no hardware NV12-to-H.264 encoder");

    HRESULT lastFailure = MF_E_TOPO_CODEC_NOT_FOUND;
    for (UINT32 index = 0; index < count; ++index)
    {
        if (activations.entries[index] == nullptr)
            continue;

        ComPtr<IMFTransform> candidate;
        auto result = activations.entries[index]->ActivateObject (IID_PPV_ARGS (&candidate));
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        ComPtr<IMFAttributes> attributes;
        result = candidate->GetAttributes (&attributes);
        if (FAILED (result) || attributes == nullptr
            || MFGetAttributeUINT32 (attributes.Get(), MF_TRANSFORM_ASYNC, 0) == 0)
        {
            lastFailure = FAILED (result) ? result : MF_E_INVALIDREQUEST;
            continue;
        }

        result = attributes->SetUINT32 (MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        ComPtr<IMFMediaEventGenerator> events;
        result = candidate.As (&events);
        if (FAILED (result) || events == nullptr)
        {
            lastFailure = FAILED (result) ? result : E_NOINTERFACE;
            continue;
        }

        MFT_OUTPUT_STREAM_INFO outputInfo {};
        std::vector<std::uint8_t> codecConfig;
        std::uint8_t nalLengthPrefixBytes = 0;
        bool supportsKeyframeRequest = false;
        result = configureEncoderTransform (*candidate.Get(), impl, outputInfo, codecConfig,
                                            nalLengthPrefixBytes,
                                            supportsKeyframeRequest);
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        // Assign before the readiness/keyframe checks so every failed
        // hardware candidate goes through the same in-apartment flush and
        // shutdown path as normal capture teardown.
        impl.encoder = std::move (candidate);
        impl.asyncEncoderEvents = std::move (events);
        impl.encoderOutputInfo = outputInfo;
        impl.outputNalLengthPrefixBytes = nalLengthPrefixBytes;
        impl.codecConfig = std::move (codecConfig);
        impl.encoderKind.store (H264EncoderKind::hardware, std::memory_order_relaxed);
        impl.usingSynchronousEncoder.store (false, std::memory_order_relaxed);
        impl.keyframeRequestSupported.store (supportsKeyframeRequest,
                                             std::memory_order_relaxed);

        if (! supportsKeyframeRequest)
        {
            lastFailure = E_NOTIMPL;
            impl.clearEncoder();
            continue;
        }

        const auto readiness = waitForAsyncEncoderInput (impl,
                                                           kHardwareEncoderInitialInputTimeout);
        if (! readiness)
        {
            lastFailure = static_cast<HRESULT> (readiness.nativeError);
            impl.clearEncoder();
            continue;
        }

        return makeSuccess();
    }

    return makeFailure (
        MediaFoundationVideoError::h264EncoderConfigurationFailed,
        lastFailure,
        "all discovered hardware H.264 encoders rejected JamJar's interval capture requirements");
}

[[nodiscard]] MediaFoundationVideoResult createPreferredH264Encoder (
    MediaFoundationH264Capture::Impl& impl)
{
    const auto hardwareResult = createHardwareH264Encoder (impl);
    if (hardwareResult)
        return hardwareResult;

    // A hardware candidate can have queued an event or retained driver state
    // even when setup failed. Reset only the encoder portion; the selected
    // source reader stays open so the established synchronous fallback has
    // the identical negotiated camera format.
    impl.clearEncoder();
    const auto softwareResult = createSynchronousH264Encoder (impl);
    if (softwareResult)
        return softwareResult;

    return makeFailure (
        softwareResult.error,
        softwareResult.nativeError,
        "No usable hardware H.264 encoder was available ("
            + hardwareResult.detail + "); the software fallback also failed ("
            + softwareResult.detail + ")");
}

// A D3D-aware MFT can occasionally accept type negotiation but reject the
// first system-memory NV12 sample. Before any hardware input or access unit
// has been accepted, it is safe to replace that failed startup attempt with
// the established software encoder and retry the same camera sample. Once a
// hardware input has been accepted we deliberately never hot-swap: doing so
// could duplicate or mislabel an interval-boundary frame.
[[nodiscard]] MediaFoundationVideoResult fallbackHardwareEncoderBeforeFirstInput (
    MediaFoundationH264Capture::Impl& impl)
{
    if (impl.encoderKind.load (std::memory_order_relaxed) != H264EncoderKind::hardware
        || ! impl.asyncPendingInputTimings.empty() || ! impl.pendingAccessUnits.empty()
        || impl.emittedAccessUnits.load (std::memory_order_relaxed) != 0)
    {
        return makeFailure (MediaFoundationVideoError::encoderInputFailed, E_FAIL,
                            "hardware H.264 fallback is unsafe after interval output has begun");
    }

    impl.clearEncoder();
    return createSynchronousH264Encoder (impl);
}

} // namespace

MediaFoundationH264Capture::MediaFoundationH264Capture()
    : impl (std::make_unique<Impl>())
{
}

MediaFoundationH264Capture::~MediaFoundationH264Capture()
{
    stop();
}

namespace
{

// Device discovery is intentionally separate from capture and never calls
// IMFActivate::ActivateObject.  Keep it on a fresh MTA thread nonetheless:
// WebView2/JUCE's message thread is normally an STA, so attempting to switch
// it to COINIT_MULTITHREADED returns RPC_E_CHANGED_MODE.  Some camera
// providers enumerate reliably only from the MTA context used by the actual
// capture worker.
[[nodiscard]] MediaFoundationVideoResult enumerateCameraDevicesOnMtaWorker (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    devices.clear();

    MediaFoundationRuntime runtime;
    const auto startupResult = runtime.start();
    if (FAILED (startupResult))
        return makeFailure (MediaFoundationVideoError::mediaFoundationStartupFailed,
                            startupResult, "MFStartup failed while enumerating cameras");

    ActivationArray activations;
    const auto enumerationResult = enumerateVideoCaptureActivations (activations);
    if (FAILED (enumerationResult))
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            enumerationResult, "MFEnumDeviceSources failed");

    devices.reserve (activations.count);
    for (UINT32 index = 0; index < activations.count; ++index)
    {
        if (activations.entries[index] == nullptr)
            continue;

        MediaFoundationCameraDevice device;
        if (! getActivationString (*activations.entries[index],
                                  MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                  device.symbolicLink))
            continue;
        (void) getActivationString (*activations.entries[index],
                                    MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                    device.friendlyName);
        devices.push_back (std::move (device));
    }

    return makeSuccess();
}

// This probe deliberately mirrors the source-reader setup used by capture.
// Reading only a camera's advertised media types is not sufficient: devices
// may list a compressed or vendor-specific format which the actual NV12
// source-reader path cannot negotiate.  No samples are read or streams
// started here; the selected source is opened only long enough to test modes
// after an explicit UI request.
[[nodiscard]] MediaFoundationVideoResult enumerateCameraModesOnMtaWorker (
    const std::wstring& cameraSymbolicLink,
    std::vector<MediaFoundationCameraMode>& modes)
{
    modes.clear();
    if (cameraSymbolicLink.empty())
        return makeFailure (MediaFoundationVideoError::invalidSettings,
                            E_INVALIDARG, "choose a camera before querying video formats");

    MediaFoundationRuntime runtime;
    const auto startupResult = runtime.start();
    if (FAILED (startupResult))
        return makeFailure (MediaFoundationVideoError::mediaFoundationStartupFailed,
                            startupResult, "MFStartup failed while querying camera formats");

    ActivationArray activations;
    const auto enumerationResult = enumerateVideoCaptureActivations (activations);
    if (FAILED (enumerationResult))
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            enumerationResult, "MFEnumDeviceSources failed while querying camera formats");

    IMFActivate* selected = nullptr;
    for (UINT32 index = 0; index < activations.count; ++index)
    {
        std::wstring symbolicLink;
        if (activations.entries[index] != nullptr
            && getActivationString (*activations.entries[index],
                                    MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                    symbolicLink)
            && symbolicLink == cameraSymbolicLink)
        {
            selected = activations.entries[index];
            break;
        }
    }

    if (selected == nullptr)
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound,
                            MF_E_NOT_FOUND, "the selected camera is no longer available");

    ComPtr<IMFMediaSource> mediaSource;
    const auto activationResult = selected->ActivateObject (IID_PPV_ARGS (&mediaSource));
    if (FAILED (activationResult))
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed,
                            activationResult,
                            "camera activation was rejected while querying its video formats");

    ComPtr<IMFSourceReader> sourceReader;
    const auto finish = [&mediaSource, &sourceReader] (MediaFoundationVideoResult result)
    {
        // SourceReader can retain the media source, so release it first. The
        // source must be shut down before MFShutdown on this MTA worker.
        sourceReader.Reset();
        if (mediaSource != nullptr)
            (void) mediaSource->Shutdown();
        mediaSource.Reset();
        return result;
    };

    ComPtr<IMFAttributes> readerAttributes;
    auto result = MFCreateAttributes (&readerAttributes, 2);
    if (SUCCEEDED (result))
        result = readerAttributes->SetUINT32 (MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (FAILED (result))
        return finish (makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                                    result, "could not create source-reader attributes for camera formats"));

    result = MFCreateSourceReaderFromMediaSource (mediaSource.Get(), readerAttributes.Get(),
                                                   &sourceReader);
    if (FAILED (result))
        return finish (makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                                    result, "MFCreateSourceReaderFromMediaSource failed while querying formats"));

    result = sourceReader->SetStreamSelection (
        static_cast<DWORD> (MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (SUCCEEDED (result))
        result = sourceReader->SetStreamSelection (
            static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    if (FAILED (result))
        return finish (makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed,
                                    result, "could not select the camera video stream while querying formats"));

    // Bound the scan even if a broken driver does not terminate its native
    // media-type list. A normal webcam exposes only a small handful of types.
    constexpr DWORD maximumNativeMediaTypes = 256;
    HRESULT lastFailure = S_OK;
    bool sawNativeMediaType = false;

    for (DWORD index = 0; index < maximumNativeMediaTypes; ++index)
    {
        ComPtr<IMFMediaType> nativeType;
        result = sourceReader->GetNativeMediaType (
            static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), index, &nativeType);
        if (result == MF_E_NO_MORE_TYPES)
            break;
        if (FAILED (result) || nativeType == nullptr)
        {
            lastFailure = FAILED (result) ? result : E_FAIL;
            continue;
        }

        sawNativeMediaType = true;
        MediaFoundationCameraMode candidate;
        if (FAILED (readNativeVideoFormat (*nativeType.Get(), candidate.width, candidate.height,
                                           candidate.frameRate))
            || ! candidate.isValid())
        {
            continue;
        }

        // Test the exact request that MediaFoundationH264Capture will make.
        // If this fails, the UI must not offer the mode as a selectable
        // JamJar capture format merely because the camera advertises it.
        ComPtr<IMFMediaType> requestedType;
        result = makeVideoType (MFVideoFormat_NV12, candidate.width, candidate.height,
                                candidate.frameRate, requestedType);
        if (SUCCEEDED (result))
        {
            result = sourceReader->SetCurrentMediaType (
                static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr,
                requestedType.Get());
        }
        if (FAILED (result))
        {
            lastFailure = result;
            continue;
        }

        ComPtr<IMFMediaType> actualType;
        result = sourceReader->GetCurrentMediaType (
            static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), &actualType);
        MediaFoundationCameraMode actual;
        if (FAILED (result) || actualType == nullptr
            || FAILED (readNativeVideoFormat (*actualType.Get(), actual.width, actual.height,
                                               actual.frameRate))
            || ! actual.isValid())
        {
            lastFailure = FAILED (result) ? result : MF_E_INVALIDMEDIATYPE;
            continue;
        }

        modes.push_back (actual);
    }

    std::sort (modes.begin(), modes.end(), [] (const MediaFoundationCameraMode& left,
                                                const MediaFoundationCameraMode& right)
    {
        const auto leftPixels = static_cast<std::uint64_t> (left.width) * left.height;
        const auto rightPixels = static_cast<std::uint64_t> (right.width) * right.height;
        if (leftPixels != rightPixels)
            return leftPixels > rightPixels;
        if (left.width != right.width)
            return left.width > right.width;
        if (left.height != right.height)
            return left.height > right.height;
        return left.frameRate > right.frameRate;
    });
    modes.erase (std::unique (modes.begin(), modes.end(), [] (const MediaFoundationCameraMode& left,
                                                               const MediaFoundationCameraMode& right)
    {
        return left.width == right.width && left.height == right.height
            && left.frameRate == right.frameRate;
    }), modes.end());

    if (modes.empty())
    {
        const auto nativeError = FAILED (lastFailure) ? lastFailure : MF_E_INVALIDMEDIATYPE;
        const auto detail = sawNativeMediaType
            ? "the selected camera exposed no NV12 formats compatible with JamJar interval capture"
            : "the selected camera reported no native video media types";
        return finish (makeFailure (MediaFoundationVideoError::sourceFormatFailed,
                                    nativeError, detail));
    }

    return finish (makeSuccess());
}

} // namespace

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraDevices (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    devices.clear();

    // The caller is usually the JUCE message thread.  Do not borrow its COM
    // apartment: this short-lived worker starts as MTA and pairs MFStartup /
    // MFShutdown and CoInitializeEx / CoUninitialize on that same thread.
    std::vector<MediaFoundationCameraDevice> enumerated;
    MediaFoundationVideoResult result;

    try
    {
        std::thread worker ([&]
        {
            try
            {
                result = enumerateCameraDevicesOnMtaWorker (enumerated);
            }
            catch (const std::exception& exception)
            {
                result = makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                                      E_FAIL,
                                      std::string { "camera enumeration worker threw: " }
                                          + exception.what());
            }
            catch (...)
            {
                result = makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                                      E_FAIL,
                                      "camera enumeration worker threw an unknown exception");
            }
        });
        worker.join();
    }
    catch (const std::exception& exception)
    {
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            E_FAIL,
                            std::string { "could not start camera enumeration worker: " }
                                + exception.what());
    }
    catch (...)
    {
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            E_FAIL,
                            "could not start camera enumeration worker");
    }

    devices = std::move (enumerated);
    return result;
}

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraModes (
    const std::wstring& cameraSymbolicLink,
    std::vector<MediaFoundationCameraMode>& modes)
{
    modes.clear();
    if (cameraSymbolicLink.empty())
        return makeFailure (MediaFoundationVideoError::invalidSettings,
                            E_INVALIDARG, "choose a camera before querying video formats");

    // As with device discovery, run this synchronous, short-lived capability
    // probe on its own MTA. It pairs COM/MF start-up and device shutdown on
    // the same thread and never captures a sample.
    std::vector<MediaFoundationCameraMode> enumerated;
    MediaFoundationVideoResult result;
    const auto selectedCamera = cameraSymbolicLink;

    try
    {
        std::thread worker ([&]
        {
            try
            {
                result = enumerateCameraModesOnMtaWorker (selectedCamera, enumerated);
            }
            catch (const std::exception& exception)
            {
                result = makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                                      E_FAIL,
                                      std::string { "camera format query worker threw: " }
                                          + exception.what());
            }
            catch (...)
            {
                result = makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                                      E_FAIL,
                                      "camera format query worker threw an unknown exception");
            }
        });
        worker.join();
    }
    catch (const std::exception& exception)
    {
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            E_FAIL,
                            std::string { "could not start camera format query worker: " }
                                + exception.what());
    }
    catch (...)
    {
        return makeFailure (MediaFoundationVideoError::deviceEnumerationFailed,
                            E_FAIL, "could not start camera format query worker");
    }

    modes = std::move (enumerated);
    return result;
}

// Converts one source-reader NV12 sample into tight I420 planes and compresses
// it with libvpx. This is the interval-only codec path; the Media Foundation
// H.264 MFT remains the realtime encoder because the direct RTP/WebCodecs
// receiver only decodes H.264.
[[nodiscard]] MediaFoundationVideoResult encodeVp8SourceSample (
    MediaFoundationH264Capture::Impl& impl,
    IMFSample& sourceSample,
    const LONGLONG sourceTimestamp100ns,
    const LONGLONG sourceDuration100ns,
    const bool forceKeyframe,
    MediaFoundationCaptureReadResult& output)
{
    const auto width = impl.width.load (std::memory_order_relaxed);
    const auto height = impl.height.load (std::memory_order_relaxed);
    const auto frameRate = impl.frameRate.load (std::memory_order_relaxed);
    if (width < 16 || height < 16 || (width % 2u) != 0 || (height % 2u) != 0)
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            E_FAIL, "VP8 capture negotiated an unsupported frame geometry");

    ComPtr<IMFMediaBuffer> buffer;
    auto comResult = sourceSample.ConvertToContiguousBuffer (&buffer);
    if (FAILED (comResult) || buffer == nullptr)
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            comResult, "VP8 capture could not access the camera sample buffer");

    BYTE* data = nullptr;
    DWORD maximumLength = 0;
    DWORD currentLength = 0;
    comResult = buffer->Lock (&data, &maximumLength, &currentLength);
    if (FAILED (comResult))
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            comResult, "VP8 capture could not lock the camera sample buffer");

    const auto unlock = [&buffer] { buffer->Unlock(); };
    const auto stride64 = impl.sourceStride == 0 ? static_cast<std::int64_t> (width)
                                                 : static_cast<std::int64_t> (impl.sourceStride);
    if (stride64 == std::numeric_limits<std::int32_t>::min())
    {
        unlock();
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            E_FAIL, "VP8 capture received an invalid source stride");
    }

    const auto absoluteStride = static_cast<std::size_t> (stride64 < 0 ? -stride64 : stride64);
    if (absoluteStride < width)
    {
        unlock();
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            E_FAIL, "VP8 capture source stride is smaller than the frame width");
    }

    std::size_t sourceLumaBytes = 0;
    std::size_t sourceChromaBytes = 0;
    if (! checkedMultiply (absoluteStride, height, sourceLumaBytes)
        || ! checkedMultiply (absoluteStride, height / 2u, sourceChromaBytes)
        || sourceLumaBytes > std::numeric_limits<std::size_t>::max() - sourceChromaBytes)
    {
        unlock();
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            E_FAIL, "VP8 capture frame size overflowed the transport bound");
    }

    const auto* const lumaPlane = data;
    const auto* const chromaPlane = data == nullptr ? nullptr : data + sourceLumaBytes;
    if (data == nullptr || static_cast<std::size_t> (currentLength) < sourceLumaBytes + sourceChromaBytes)
    {
        unlock();
        return makeFailure (MediaFoundationVideoError::encoderInputFailed,
                            MF_E_BUFFERTOOSMALL, "VP8 capture camera sample is shorter than NV12 requires");
    }

    try
    {
        const auto lumaPlaneBytes = static_cast<std::size_t> (width) * height;
        const auto chromaPlaneBytes = lumaPlaneBytes / 4u;
        if (impl.vp8Y.size() != lumaPlaneBytes)
        {
            impl.vp8Y.assign (lumaPlaneBytes, 0);
            impl.vp8U.assign (chromaPlaneBytes, 0);
            impl.vp8V.assign (chromaPlaneBytes, 0);
        }

        const bool negativeStride = stride64 < 0;
        const auto chromaHeight = height / 2u;
        const auto chromaWidth = width / 2u;
        for (std::uint32_t y = 0; y < height; ++y)
        {
            const auto physicalY = negativeStride ? height - 1u - y : y;
            std::memcpy (impl.vp8Y.data() + static_cast<std::size_t> (y) * width,
                         lumaPlane + static_cast<std::size_t> (physicalY) * absoluteStride,
                         width);
        }

        // NV12 stores interleaved UV pairs; I420 wants the planes separated.
        for (std::uint32_t y = 0; y < chromaHeight; ++y)
        {
            const auto physicalY = negativeStride ? chromaHeight - 1u - y : y;
            const auto* const uvRow = chromaPlane + static_cast<std::size_t> (physicalY) * absoluteStride;
            auto* const uRow = impl.vp8U.data() + static_cast<std::size_t> (y) * chromaWidth;
            auto* const vRow = impl.vp8V.data() + static_cast<std::size_t> (y) * chromaWidth;
            for (std::uint32_t x = 0; x < chromaWidth; ++x)
            {
                uRow[x] = uvRow[static_cast<std::size_t> (x) * 2u];
                vRow[x] = uvRow[static_cast<std::size_t> (x) * 2u + 1u];
            }
        }
    }
    catch (...)
    {
        unlock();
        throw;
    }
    unlock();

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
                            E_FAIL, encodeStatus.message);
    }

    if (encoded.payload.empty()
        || encoded.payload.size() > impl.settings.maxEncodedAccessUnitBytes)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return makeSuccess();
    }

    CapturedH264AccessUnit accessUnit;
    accessUnit.captureTimestamp100ns = sourceTimestamp100ns;
    accessUnit.durationMicros = sourceDuration100ns > 0
        ? static_cast<std::uint32_t> (std::min<LONGLONG> (
              sourceDuration100ns / 10, std::numeric_limits<std::uint32_t>::max()))
        : static_cast<std::uint32_t> (std::max<std::int64_t> (1,
              1'000'000 / std::max<std::uint32_t> (frameRate, 1)));
    accessUnit.randomAccess = encoded.keyframe;
    accessUnit.codec = transport::CodecKind::vp8;
    accessUnit.bytes.assign (encoded.payload.begin(), encoded.payload.end());
    if (encoded.keyframe)
    {
        // VP8 has no decoder configuration record; the interval payload's
        // codecConfig slot carries this marker so the independently
        // decodable invariant stays uniform across video codecs.
        accessUnit.codecConfig.assign (kVp8IntervalCodecConfigTag,
                                       kVp8IntervalCodecConfigTag + kVp8IntervalCodecConfigBytes);
    }
    accessUnit.width = width;
    accessUnit.height = height;
    accessUnit.frameRate = frameRate;

    output.hasAccessUnit = true;
    output.accessUnit = std::move (accessUnit);
    impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
    return makeSuccess();
}

MediaFoundationVideoResult MediaFoundationH264Capture::start (
    const MediaFoundationVideoCaptureSettings& settings)
{
    if (! settings.isValid())
        return makeFailure (MediaFoundationVideoError::invalidSettings,
                            E_INVALIDARG, "width/height, frame rate, bitrate, or access-unit bound is invalid");
    if (impl == nullptr)
        impl = std::make_unique<Impl>();
    if (impl->running.load (std::memory_order_acquire))
        return makeFailure (MediaFoundationVideoError::alreadyRunning, S_FALSE, "capture is already active");

    impl->settings = settings;
    impl->ownerThread = std::this_thread::get_id();
    impl->runtime = std::make_unique<MediaFoundationRuntime>();
    const auto startupResult = impl->runtime->start();
    if (FAILED (startupResult))
    {
        impl->clear();
        return makeFailure (MediaFoundationVideoError::mediaFoundationStartupFailed,
                            startupResult, "MFStartup failed on the capture worker");
    }

    if (const auto selection = selectAndActivateCamera (*impl); ! selection)
    {
        impl->lastNativeError.store (selection.nativeError, std::memory_order_relaxed);
        impl->clear();
        return selection;
    }

    // Interval capture may select libvpx/VP8 instead of the Media Foundation
    // H.264 MFT. Realtime capture never sets CodecKind::vp8 because the direct
    // RTP/WebCodecs receiver only decodes H.264.
    if (settings.codec == transport::CodecKind::vp8)
    {
        if (! vp8IntervalCodecAvailable())
        {
            impl->clear();
            return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable,
                                E_NOTIMPL,
                                "this build has no libvpx; interval VP8 capture is unavailable");
        }

        Vp8IntervalCodecSettings vp8Settings;
        vp8Settings.width = settings.width;
        vp8Settings.height = settings.height;
        vp8Settings.frameRate = settings.frameRate;
        vp8Settings.bitrateBps = static_cast<int> (settings.targetBitrateBitsPerSecond);
        const auto vp8Status = impl->vp8Encoder.configure (vp8Settings);
        if (! vp8Status)
        {
            impl->clear();
            return makeFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed,
                                E_FAIL, vp8Status.message);
        }

        impl->vp8Active = true;
        impl->vp8FrameIndex = 0;
        impl->encoderKind.store (H264EncoderKind::vp8, std::memory_order_relaxed);
        impl->keyframeRequestSupported.store (true, std::memory_order_relaxed);
    }
    // Hardware H.264 is preferred when the driver exposes an asynchronous MFT
    // that can honour forced interval-boundary keyframes. The established
    // software MFT remains the deterministic fallback for every unsupported
    // GPU, driver, format, or keyframe-capability probe.
    else if (const auto encoderResult = createPreferredH264Encoder (*impl); ! encoderResult)
    {
        impl->lastNativeError.store (encoderResult.nativeError, std::memory_order_relaxed);
        impl->clear();
        return encoderResult;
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
    impl->lastNativeError.store (S_OK, std::memory_order_relaxed);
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
        result.result = makeFailure (MediaFoundationVideoError::notRunning, E_HANDLE,
                                     "readNext was called while capture is stopped");
        return result;
    }
    if (! impl->isOwnerThread())
    {
        result.result = makeFailure (MediaFoundationVideoError::wrongThread, RPC_E_WRONG_THREAD,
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

    auto encoderKind = impl->encoderKind.load (std::memory_order_relaxed);
    if (encoderKind == H264EncoderKind::hardware)
    {
        // The hardware MFT, rather than the source reader, controls when the
        // next NV12 sample may be submitted. Wait only on the dedicated
        // capture worker, consume a real METransformNeedInput credit, and
        // return any already-completed output before reading another camera
        // frame. This prevents an unbounded camera-sample queue.
        const auto readiness = waitForAsyncEncoderInput (*impl, kHardwareEncoderInputTimeout);
        if (! readiness)
        {
            impl->lastNativeError.store (readiness.nativeError, std::memory_order_relaxed);
            result.result = readiness;
            return result;
        }

        if (! impl->pendingAccessUnits.empty())
        {
            result.hasAccessUnit = true;
            result.accessUnit = std::move (impl->pendingAccessUnits.front());
            impl->pendingAccessUnits.erase (impl->pendingAccessUnits.begin());
            return result;
        }

        if (impl->asyncInputStreamCredits.empty())
        {
            result.result = makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                         MF_E_TRANSFORM_NEED_MORE_INPUT,
                                         "hardware H.264 encoder has no usable input request");
            return result;
        }
    }

    DWORD actualStream = 0;
    DWORD streamFlags = 0;
    LONGLONG timestamp = 0;
    ComPtr<IMFSample> sourceSample;
    const auto readResult = impl->sourceReader->ReadSample (
        static_cast<DWORD> (MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &actualStream, &streamFlags,
        &timestamp, &sourceSample);
    if (FAILED (readResult))
    {
        impl->lastNativeError.store (readResult, std::memory_order_relaxed);
        result.result = makeFailure (MediaFoundationVideoError::captureReadFailed,
                                     readResult, "camera source reader ReadSample failed");
        return result;
    }

    if ((streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0)
    {
        result.result = makeFailure (MediaFoundationVideoError::captureReadFailed,
                                     MF_E_END_OF_STREAM, "camera reached end of stream");
        return result;
    }

    if ((streamFlags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0)
    {
        result.result = makeFailure (MediaFoundationVideoError::sourceFormatFailed,
                                     MF_E_TRANSFORM_STREAM_CHANGE,
                                     "camera changed its media type; restart capture to reconfigure H.264 safely");
        return result;
    }

    if (sourceSample == nullptr)
        return result;

    impl->capturedSourceSamples.fetch_add (1, std::memory_order_relaxed);
    LONGLONG sourceTimestamp = timestamp;
    (void) sourceSample->GetSampleTime (&sourceTimestamp);
    LONGLONG sourceDuration = 0;
    (void) sourceSample->GetSampleDuration (&sourceDuration);

    // Preview handoffs are intentionally best-effort and happen before the
    // sample enters the H.264 MFT. A bad source layout, WIC failure, or memory
    // pressure may omit a preview, but must never make the real capture read
    // fail or disturb the encoded interval stream.
    const auto sourceFrameRate = impl->frameRate.load (std::memory_order_relaxed);
    const auto shouldAdvancePreviewCadence = [&] (const std::uint32_t targetRate,
                                                   std::uint32_t& storedSourceRate,
                                                   std::uint32_t& storedTargetRate,
                                                   std::uint32_t& accumulator) noexcept
    {
        if (targetRate == 0 || sourceFrameRate == 0)
            return false;

        // A simple "every Nth sample" divider cannot represent 20 fps from
        // a 30 fps source. Maintain an integer phase instead. Starting one
        // unit below the source rate makes the first preview immediate, then
        // produces ceil (N * target / source) previews after N source frames.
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
            const auto previewResult = makeNativeNv12PreviewFromSourceSample (
                *sourceSample.Get(), impl->sourceStride,
                impl->width.load (std::memory_order_relaxed),
                impl->height.load (std::memory_order_relaxed), nativePreviewSettings,
                sourceTimestamp, ++impl->nextNativePreviewGeneration, preview);
            if (previewResult == S_OK && ! preview.nv12Bytes.empty())
            {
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
            const auto previewResult = makeJpegPreviewFromSourceSample (
                *sourceSample.Get(), impl->sourceStride,
                impl->width.load (std::memory_order_relaxed),
                impl->height.load (std::memory_order_relaxed), previewSettings,
                sourceTimestamp, preview);
            if (previewResult == S_OK && ! preview.jpegBytes.empty())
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

    const auto requestedKeyframeForInput = impl->keyframeRequested.exchange (
        false, std::memory_order_acq_rel);
    if (impl->vp8Active)
    {
        if (requestedKeyframeForInput)
        {
            impl->vp8Encoder.requestKeyframe();
            impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
        }

        const auto vp8Result = encodeVp8SourceSample (*impl, *sourceSample.Get(),
                                                     sourceTimestamp, sourceDuration,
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
        const auto forceResult = requestCodecKeyframe (*impl->encoder.Get());
        // Do not count S_FALSE as a request the encoder will honour. It is a
        // success-class HRESULT at the ABI level but not a valid boundary-IDR
        // acknowledgement for this interval protocol.
        if (forceResult == S_OK)
            impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
        else
            impl->rejectedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
    }

    if (encoderKind == H264EncoderKind::hardware)
    {
        if (impl->asyncPendingInputTimings.size() >= kMaximumAsyncEncoderInputCredits)
        {
            result.result = makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                         E_FAIL,
                                         "hardware H.264 encoder has too many in-flight camera timestamps");
            return result;
        }

        const auto inputStream = impl->asyncInputStreamCredits.front();
        const auto processResult = impl->encoder->ProcessInput (inputStream, sourceSample.Get(), 0);
        if (FAILED (processResult))
        {
            // System-memory input rejection is a common hardware-MFT startup
            // failure (for example, a driver that wants a D3D surface). No
            // input/output has been committed yet, so retry this exact source
            // sample using the proven software path rather than making the
            // user restart their camera merely to reach the fallback.
            const auto fallbackResult = fallbackHardwareEncoderBeforeFirstInput (*impl);
            if (! fallbackResult)
            {
                impl->lastNativeError.store (processResult, std::memory_order_relaxed);
                result.result = makeFailure (
                    MediaFoundationVideoError::encoderInputFailed,
                    processResult,
                    "hardware H.264 encoder rejected its first camera sample and the software fallback failed: "
                        + fallbackResult.detail);
                return result;
            }

            encoderKind = H264EncoderKind::software;
            if (requestedKeyframeForInput)
            {
                const auto forceResult = requestCodecKeyframe (*impl->encoder.Get());
                if (forceResult == S_OK)
                    impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
                else
                    impl->rejectedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
            }
        }

        if (encoderKind == H264EncoderKind::hardware)
        {
            impl->asyncInputStreamCredits.pop_front();
            impl->asyncPendingInputTimings.push_back ({ sourceTimestamp, sourceDuration });
            const auto eventResult = pumpAsyncEncoderEvents (*impl);
            if (! eventResult)
            {
                impl->lastNativeError.store (eventResult.nativeError, std::memory_order_relaxed);
                result.result = eventResult;
                return result;
            }

            if (! impl->pendingAccessUnits.empty())
            {
                result.hasAccessUnit = true;
                result.accessUnit = std::move (impl->pendingAccessUnits.front());
                impl->pendingAccessUnits.erase (impl->pendingAccessUnits.begin());
            }
            return result;
        }
    }

    auto processResult = impl->encoder->ProcessInput (0, sourceSample.Get(), 0);
    if (processResult == MF_E_NOTACCEPTING)
    {
        const auto drainResult = drainEncoder (*impl, sourceTimestamp, sourceDuration);
        if (! drainResult)
        {
            impl->lastNativeError.store (drainResult.nativeError, std::memory_order_relaxed);
            result.result = drainResult;
            return result;
        }
        processResult = impl->encoder->ProcessInput (0, sourceSample.Get(), 0);
    }
    if (FAILED (processResult))
    {
        impl->lastNativeError.store (processResult, std::memory_order_relaxed);
        result.result = makeFailure (MediaFoundationVideoError::encoderInputFailed,
                                     processResult, "H.264 encoder ProcessInput failed");
        return result;
    }

    const auto drainResult = drainEncoder (*impl, sourceTimestamp, sourceDuration);
    if (! drainResult)
    {
        impl->lastNativeError.store (drainResult.nativeError, std::memory_order_relaxed);
        result.result = drainResult;
        return result;
    }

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
    status.keyframeRequestSupported = impl->keyframeRequestSupported.load (std::memory_order_relaxed);
    status.encoderKind = impl->encoderKind.load (std::memory_order_relaxed);
    status.usingSynchronousEncoder = impl->usingSynchronousEncoder.load (std::memory_order_relaxed);
    status.width = impl->width.load (std::memory_order_relaxed);
    status.height = impl->height.load (std::memory_order_relaxed);
    status.frameRate = impl->frameRate.load (std::memory_order_relaxed);
    status.capturedSourceSamples = impl->capturedSourceSamples.load (std::memory_order_relaxed);
    status.emittedAccessUnits = impl->emittedAccessUnits.load (std::memory_order_relaxed);
    status.droppedAccessUnits = impl->droppedAccessUnits.load (std::memory_order_relaxed);
    status.forcedKeyframeRequests = impl->forcedKeyframeRequests.load (std::memory_order_relaxed);
    status.rejectedKeyframeRequests = impl->rejectedKeyframeRequests.load (std::memory_order_relaxed);
    status.emittedPreviewFrames = impl->emittedPreviewFrames.load (std::memory_order_relaxed);
    status.droppedPreviewFrames = impl->droppedPreviewFrames.load (std::memory_order_relaxed);
    status.emittedNativePreviewFrames = impl->emittedNativePreviewFrames.load (std::memory_order_relaxed);
    status.droppedNativePreviewFrames = impl->droppedNativePreviewFrames.load (std::memory_order_relaxed);
    status.lastNativeError = impl->lastNativeError.load (std::memory_order_relaxed);
    return status;
}

bool MediaFoundationH264Capture::isRunning() const noexcept
{
    return impl != nullptr && impl->running.load (std::memory_order_acquire);
}

#else // !defined(_WIN32)

struct MediaFoundationH264Capture::Impl final
{
    std::atomic<bool> running { false };
};

MediaFoundationH264Capture::MediaFoundationH264Capture()
    : impl (std::make_unique<Impl>())
{
}

MediaFoundationH264Capture::~MediaFoundationH264Capture() = default;

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraDevices (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    devices.clear();
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraModes (
    const std::wstring&,
    std::vector<MediaFoundationCameraMode>& modes)
{
    modes.clear();
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

MediaFoundationVideoResult MediaFoundationH264Capture::start (
    const MediaFoundationVideoCaptureSettings&)
{
    return { MediaFoundationVideoError::unsupportedPlatform, 0, "Windows Media Foundation is unavailable" };
}

void MediaFoundationH264Capture::stop() noexcept {}

MediaFoundationCaptureReadResult MediaFoundationH264Capture::readNext()
{
    return { { MediaFoundationVideoError::unsupportedPlatform, 0,
               "Windows Media Foundation is unavailable" }, false, {} };
}

void MediaFoundationH264Capture::requestKeyFrame() noexcept {}

MediaFoundationVideoCaptureStatus MediaFoundationH264Capture::getStatus() const noexcept { return {}; }
bool MediaFoundationH264Capture::isRunning() const noexcept { return false; }

#endif // defined(_WIN32)

} // namespace ninjam::video
