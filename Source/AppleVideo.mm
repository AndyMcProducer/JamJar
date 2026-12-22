// Native macOS camera and H.264 backend for the MediaFoundationVideo.h
// contract. The camera comes from AVFoundation, H.264 encode and decode from
// VideoToolbox (hardware where the Mac has it, Apple's software codec
// otherwise), and the interval VP8 path keeps using libvpx through
// Vp8IntervalCodec exactly as the other backends do. Nothing here needs FFmpeg.
//
// Everything that touches the camera stays on the capture worker thread, as
// the header's threading contract requires. AVFoundation delivers frames on
// its own serial queue; they are handed over through a small bounded queue
// that readNext() waits on.

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>

#include "MediaFoundationVideo.h"
#include "AppleJpeg.h"
#include "Vp8IntervalCodec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if __has_feature(objc_arc)
 #define JJ_RELEASE(object) do { (object) = nil; } while (0)
 #define JJ_AUTORELEASE(object) (object)
 #define JJ_RETAIN(object) (object)
#else
 #define JJ_RELEASE(object) do { [(object) release]; (object) = nil; } while (0)
 #define JJ_AUTORELEASE(object) [(object) autorelease]
 #define JJ_RETAIN(object) [(object) retain]
#endif

static_assert (sizeof (wchar_t) == 4, "macOS wchar_t is expected to be UTF-32");

namespace ninjam::video::appledetail
{

struct CapturedFrame
{
    CVPixelBufferRef buffer = nullptr; // one retain owned by the holder
    CMTime pts = kCMTimeInvalid;
    CMTime duration = kCMTimeInvalid;
};

// AVFoundation's callback queue pushes, the capture worker pops. At most two
// frames wait; an older one is dropped so the worker always sees fresh video.
class FrameQueue final
{
public:
    ~FrameQueue() { close(); }

    void push (CMSampleBufferRef sample)
    {
        if (sample == nullptr)
            return;
        CVImageBufferRef image = CMSampleBufferGetImageBuffer (sample);
        if (image == nullptr)
            return;

        std::lock_guard<std::mutex> lock (mutex);
        if (closed)
            return;
        if (frames.size() >= kMaximumQueuedFrames)
        {
            CVPixelBufferRelease (frames.front().buffer);
            frames.pop_front();
            ++dropped;
        }

        CapturedFrame frame;
        frame.buffer = CVPixelBufferRetain (image);
        frame.pts = CMSampleBufferGetPresentationTimeStamp (sample);
        frame.duration = CMSampleBufferGetDuration (sample);
        frames.push_back (frame);
        ready.notify_one();
    }

    [[nodiscard]] bool pop (CapturedFrame& frame, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock (mutex);
        if (! ready.wait_for (lock, timeout, [this] { return closed || ! frames.empty(); }))
            return false;
        if (frames.empty())
            return false;
        frame = frames.front();
        frames.pop_front();
        return true;
    }

    void close() noexcept
    {
        std::lock_guard<std::mutex> lock (mutex);
        closed = true;
        for (auto& frame : frames)
            CVPixelBufferRelease (frame.buffer);
        frames.clear();
        ready.notify_all();
    }

private:
    static constexpr std::size_t kMaximumQueuedFrames = 2;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<CapturedFrame> frames;
    bool closed = false;
    std::uint64_t dropped = 0;
};

} // namespace ninjam::video::appledetail

@interface JamJarAppleCameraDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
{
@public
    std::shared_ptr<ninjam::video::appledetail::FrameQueue> frameQueue;
}
@end

@implementation JamJarAppleCameraDelegate
- (void) captureOutput: (AVCaptureOutput*) output
 didOutputSampleBuffer: (CMSampleBufferRef) sampleBuffer
        fromConnection: (AVCaptureConnection*) connection
{
    (void) output;
    (void) connection;
    if (frameQueue != nullptr)
        frameQueue->push (sampleBuffer);
}
@end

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

[[nodiscard]] MediaFoundationVideoResult makeSuccess()
{
    return {};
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

// ---------------------------------------------------------------------------
// Small Apple helpers
// ---------------------------------------------------------------------------

[[nodiscard]] std::wstring toWide (NSString* text)
{
    if (text == nil)
        return {};
    NSData* data = [text dataUsingEncoding: NSUTF32LittleEndianStringEncoding];
    if (data == nil || data.length == 0)
        return {};
    std::wstring wide (data.length / sizeof (wchar_t), L'\0');
    std::memcpy (wide.data(), data.bytes, wide.size() * sizeof (wchar_t));
    return wide;
}

[[nodiscard]] NSString* toNSString (const std::wstring& text)
{
    NSString* string = [[NSString alloc] initWithBytes: text.data()
                                                length: text.size() * sizeof (wchar_t)
                                              encoding: NSUTF32LittleEndianStringEncoding];
    return JJ_AUTORELEASE (string);
}

[[nodiscard]] std::string toUtf8 (NSString* text)
{
    if (text == nil)
        return {};
    const char* utf8 = text.UTF8String;
    return utf8 != nullptr ? std::string { utf8 } : std::string {};
}

[[nodiscard]] bool cmTimeTo100ns (CMTime time, std::int64_t& ticks) noexcept
{
    if (! CMTIME_IS_NUMERIC (time))
        return false;
    ticks = CMTimeConvertScale (time, 10'000'000, kCMTimeRoundingMethod_Default).value;
    return true;
}

[[nodiscard]] std::uint32_t frameDurationMicros (CMTime duration, std::uint32_t frameRate) noexcept
{
    std::int64_t ticks = 0;
    if (cmTimeTo100ns (duration, ticks) && ticks > 0)
        return safeDurationMicros (ticks, frameRate);
    return safeDurationMicros (0, frameRate);
}

void setIntProperty (VTSessionRef session, CFStringRef key, std::int64_t value)
{
    CFNumberRef number = CFNumberCreate (kCFAllocatorDefault, kCFNumberSInt64Type, &value);
    if (number != nullptr)
    {
        (void) VTSessionSetProperty (session, key, number);
        CFRelease (number);
    }
}

void setDoubleProperty (VTSessionRef session, CFStringRef key, double value)
{
    CFNumberRef number = CFNumberCreate (kCFAllocatorDefault, kCFNumberDoubleType, &value);
    if (number != nullptr)
    {
        (void) VTSessionSetProperty (session, key, number);
        CFRelease (number);
    }
}

// Splits an Annex-B stream into its NAL units (start codes removed).
[[nodiscard]] std::vector<std::span<const std::uint8_t>> splitAnnexBNals (
    std::span<const std::uint8_t> bytes)
{
    std::vector<std::span<const std::uint8_t>> nals;
    std::size_t index = 0;
    std::size_t startCodeBytes = 0;
    while (index < bytes.size() && ! startsWithStartCode (bytes, index, startCodeBytes))
        ++index;

    while (index < bytes.size())
    {
        const auto nalStart = index + startCodeBytes;
        auto next = nalStart;
        std::size_t nextStartCodeBytes = 0;
        while (next < bytes.size() && ! startsWithStartCode (bytes, next, nextStartCodeBytes))
            ++next;
        if (next > nalStart)
            nals.push_back (bytes.subspan (nalStart, next - nalStart));
        index = next;
        startCodeBytes = nextStartCodeBytes;
    }

    return nals;
}

void appendLengthPrefixedNal (std::vector<std::uint8_t>& destination,
                              std::span<const std::uint8_t> nal)
{
    const auto size = static_cast<std::uint32_t> (nal.size());
    destination.push_back (static_cast<std::uint8_t> (size >> 24u));
    destination.push_back (static_cast<std::uint8_t> (size >> 16u));
    destination.push_back (static_cast<std::uint8_t> (size >> 8u));
    destination.push_back (static_cast<std::uint8_t> (size));
    destination.insert (destination.end(), nal.begin(), nal.end());
}

// ---------------------------------------------------------------------------
// Cameras
// ---------------------------------------------------------------------------

[[nodiscard]] NSArray<AVCaptureDevice*>* discoverCameras()
{
    NSMutableArray<AVCaptureDeviceType>* types =
        [NSMutableArray arrayWithObject: AVCaptureDeviceTypeBuiltInWideAngleCamera];
    if (@available (macOS 14.0, *))
    {
        [types addObject: AVCaptureDeviceTypeExternal];
    }
    else
    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        [types addObject: AVCaptureDeviceTypeExternalUnknown];
#pragma clang diagnostic pop
    }

    if (@available (macOS 14.0, *))
    {
        // An iPhone used as a webcam. macOS can refuse this device type when
        // the app has not opted in, so fall back to the basic list.
        @try
        {
            NSMutableArray<AVCaptureDeviceType>* withContinuity = [types mutableCopy];
            [withContinuity addObject: AVCaptureDeviceTypeContinuityCamera];
            AVCaptureDeviceDiscoverySession* discovery =
                [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes: withContinuity
                                                                       mediaType: AVMediaTypeVideo
                                                                        position: AVCaptureDevicePositionUnspecified];
            JJ_RELEASE (withContinuity);
            if (discovery != nil)
                return discovery.devices;
        }
        @catch (NSException*)
        {
        }
    }

    AVCaptureDeviceDiscoverySession* discovery =
        [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes: types
                                                               mediaType: AVMediaTypeVideo
                                                                position: AVCaptureDevicePositionUnspecified];
    return discovery != nil ? discovery.devices : @[];
}

// The saved camera id is the AVFoundation uniqueID. A name is accepted too,
// so a choice carried over from another machine can still match.
[[nodiscard]] AVCaptureDevice* findCamera (const std::wstring& wanted)
{
    NSArray<AVCaptureDevice*>* devices = discoverCameras();
    if (devices.count == 0)
        return nil;
    if (wanted.empty())
        return devices.firstObject;

    NSString* wantedString = toNSString (wanted);
    for (AVCaptureDevice* device in devices)
        if ([device.uniqueID isEqualToString: wantedString])
            return device;
    for (AVCaptureDevice* device in devices)
        if ([device.localizedName isEqualToString: wantedString])
            return device;
    return nil;
}

[[nodiscard]] bool formatSupportsFrameRate (AVCaptureDeviceFormat* format, double frameRate)
{
    for (AVFrameRateRange* range in format.videoSupportedFrameRateRanges)
        if (frameRate >= range.minFrameRate - 0.01 && frameRate <= range.maxFrameRate + 0.01)
            return true;
    return false;
}

[[nodiscard]] double formatMaxFrameRate (AVCaptureDeviceFormat* format)
{
    double maximum = 0.0;
    for (AVFrameRateRange* range in format.videoSupportedFrameRateRanges)
        maximum = std::max (maximum, range.maxFrameRate);
    return maximum;
}

// Picks the smallest camera format that covers the requested size at the
// requested rate, preferring the same shape so scaling does not stretch it.
[[nodiscard]] AVCaptureDeviceFormat* chooseCameraFormat (AVCaptureDevice* device,
                                                         std::uint32_t width,
                                                         std::uint32_t height,
                                                         std::uint32_t frameRate)
{
    AVCaptureDeviceFormat* best = nil;
    std::array<std::int64_t, 4> bestScore {};
    for (AVCaptureDeviceFormat* format in device.formats)
    {
        const auto dimensions = CMVideoFormatDescriptionGetDimensions (format.formatDescription);
        if (dimensions.width <= 0 || dimensions.height <= 0)
            continue;

        const auto formatWidth = static_cast<std::int64_t> (dimensions.width);
        const auto formatHeight = static_cast<std::int64_t> (dimensions.height);
        const bool covers = formatWidth >= width && formatHeight >= height;
        const auto shapeError = std::llabs (formatWidth * height - formatHeight * width);
        const bool sameShape = shapeError * 50 <= formatWidth * height; // within 2 %
        const auto area = formatWidth * formatHeight;
        const std::array<std::int64_t, 4> score {
            formatSupportsFrameRate (format, frameRate) ? 0 : 1,
            covers ? 0 : 1,
            sameShape ? 0 : 1,
            covers ? area : -area,
        };
        if (best == nil || score < bestScore)
        {
            best = format;
            bestScore = score;
        }
    }

    return best;
}

struct PermissionState
{
    std::mutex mutex;
    std::condition_variable answered;
    bool done = false;
    bool granted = false;
};

// The app that owns this process: JamJar itself, or the DAW hosting the
// plugin. macOS grants camera access to that app, not to the plugin.
[[nodiscard]] std::string hostAppName()
{
    NSBundle* bundle = NSBundle.mainBundle;
    for (NSString* key in @[ @"CFBundleDisplayName", @"CFBundleName" ])
    {
        id name = [bundle objectForInfoDictionaryKey: key];
        if ([name isKindOfClass: NSString.class] && [(NSString*) name length] > 0)
            return toUtf8 ((NSString*) name);
    }
    return "JamJar";
}

[[nodiscard]] MediaFoundationVideoResult ensureCameraPermission()
{
    const auto appName = hostAppName();
    const auto deniedText = "macOS is not letting " + appName + " use the camera. Turn on "
                          + appName + " in System Settings > Privacy & Security > Camera, "
                            "then start the camera again.";

    switch ([AVCaptureDevice authorizationStatusForMediaType: AVMediaTypeVideo])
    {
        case AVAuthorizationStatusAuthorized:
            return makeSuccess();
        case AVAuthorizationStatusDenied:
        case AVAuthorizationStatusRestricted:
            return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0, deniedText);
        case AVAuthorizationStatusNotDetermined:
        default:
            break;
    }

    // macOS ends a process that asks for the camera without saying why in its
    // Info.plist. JamJar's own app says why; a DAW hosting the plugin may not,
    // and asking would then take the whole DAW down with the session in it.
    id usage = [NSBundle.mainBundle objectForInfoDictionaryKey: @"NSCameraUsageDescription"];
    if (! [usage isKindOfClass: NSString.class] || [(NSString*) usage length] == 0)
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0,
                            appName + " does not let plugins use the camera on macOS. "
                            "Use the JamJar app for video, or a DAW that allows camera access.");

    // This runs on the capture worker, so it can wait for the person to
    // answer macOS's question.
    auto state = std::make_shared<PermissionState>();
    [AVCaptureDevice requestAccessForMediaType: AVMediaTypeVideo
                             completionHandler: ^(BOOL granted)
                             {
                                 std::lock_guard<std::mutex> lock (state->mutex);
                                 state->done = true;
                                 state->granted = granted == YES;
                                 state->answered.notify_all();
                             }];

    std::unique_lock<std::mutex> lock (state->mutex);
    if (! state->answered.wait_for (lock, std::chrono::seconds (60), [&state] { return state->done; }))
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0,
                            "macOS is asking whether JamJar may use the camera. "
                            "Allow it, then start the camera again.");
    if (! state->granted)
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0, deniedText);
    return makeSuccess();
}

} // namespace

// ---------------------------------------------------------------------------
// Decoder
// ---------------------------------------------------------------------------

struct MediaFoundationH264Decoder::Impl
{
    MediaFoundationH264DecoderSettings settings;
    std::thread::id ownerThread;
    CMVideoFormatDescriptionRef format = nullptr;
    VTDecompressionSessionRef session = nullptr;
    std::vector<std::vector<std::uint8_t>> sequenceParameterSets;
    std::vector<std::vector<std::uint8_t>> pictureParameterSets;
    std::uint8_t advertisedNalLengthPrefixBytes = 0;
    bool configured = false;
    bool intervalFinished = false;

    std::mutex outputMutex;
    std::vector<DecodedNv12VideoFrame> outputs;
    std::int32_t outputError = 0;
    std::string outputErrorDetail;

    [[nodiscard]] bool isOwnerThread() const noexcept
    {
        return ownerThread == std::this_thread::get_id();
    }

    void destroySession() noexcept
    {
        if (session != nullptr)
        {
            VTDecompressionSessionWaitForAsynchronousFrames (session);
            VTDecompressionSessionInvalidate (session);
            CFRelease (session);
            session = nullptr;
        }
        if (format != nullptr)
        {
            CFRelease (format);
            format = nullptr;
        }
    }

    void clear() noexcept
    {
        destroySession();
        sequenceParameterSets.clear();
        pictureParameterSets.clear();
        advertisedNalLengthPrefixBytes = 0;
        configured = false;
        intervalFinished = false;
        std::lock_guard<std::mutex> lock (outputMutex);
        outputs.clear();
        outputError = 0;
        outputErrorDetail.clear();
    }
};

namespace
{

void decompressionOutputCallback (void* refcon,
                                  void* /*sourceFrameRefCon*/,
                                  OSStatus status,
                                  VTDecodeInfoFlags flags,
                                  CVImageBufferRef image,
                                  CMTime presentationTime,
                                  CMTime presentationDuration)
{
    auto& impl = *static_cast<MediaFoundationH264Decoder::Impl*> (refcon);
    if (status != noErr)
    {
        std::lock_guard<std::mutex> lock (impl.outputMutex);
        impl.outputError = static_cast<std::int32_t> (status);
        impl.outputErrorDetail = "VideoToolbox could not decode an H.264 frame (OSStatus "
                               + std::to_string (static_cast<std::int32_t> (status)) + ")";
        return;
    }
    if (image == nullptr || (flags & kVTDecodeInfo_FrameDropped) != 0)
        return;

    const auto width = static_cast<std::uint32_t> (CVPixelBufferGetWidth (image));
    const auto height = static_cast<std::uint32_t> (CVPixelBufferGetHeight (image));
    const std::size_t packedBytes = static_cast<std::size_t> (width) * height * 3u / 2u;
    if (! validDimensions (width, height) || CVPixelBufferGetPlaneCount (image) != 2
        || packedBytes > impl.settings.maxDecodedFrameBytes)
    {
        std::lock_guard<std::mutex> lock (impl.outputMutex);
        impl.outputError = -1;
        impl.outputErrorDetail = "VideoToolbox produced a frame of an unexpected size or layout";
        return;
    }

    DecodedNv12VideoFrame frame;
    frame.width = width;
    frame.height = height;
    frame.stride = static_cast<std::int32_t> (width);
    std::int64_t ticks = 0;
    frame.timestamp100ns = cmTimeTo100ns (presentationTime, ticks) ? ticks : 0;
    frame.durationMicros = frameDurationMicros (presentationDuration, impl.settings.frameRate);

    try
    {
        frame.nv12.resize (packedBytes);
        if (CVPixelBufferLockBaseAddress (image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
            return;
        const auto* luma = static_cast<const std::uint8_t*> (CVPixelBufferGetBaseAddressOfPlane (image, 0));
        const auto* chroma = static_cast<const std::uint8_t*> (CVPixelBufferGetBaseAddressOfPlane (image, 1));
        const auto lumaStride = CVPixelBufferGetBytesPerRowOfPlane (image, 0);
        const auto chromaStride = CVPixelBufferGetBytesPerRowOfPlane (image, 1);
        if (luma != nullptr && chroma != nullptr)
        {
            auto* destination = frame.nv12.data();
            for (std::uint32_t y = 0; y < height; ++y)
                std::memcpy (destination + static_cast<std::size_t> (y) * width,
                             luma + static_cast<std::size_t> (y) * lumaStride, width);
            destination += static_cast<std::size_t> (width) * height;
            for (std::uint32_t y = 0; y < height / 2u; ++y)
                std::memcpy (destination + static_cast<std::size_t> (y) * width,
                             chroma + static_cast<std::size_t> (y) * chromaStride, width);
        }
        CVPixelBufferUnlockBaseAddress (image, kCVPixelBufferLock_ReadOnly);
        if (luma == nullptr || chroma == nullptr)
            return;

        std::lock_guard<std::mutex> lock (impl.outputMutex);
        impl.outputs.push_back (std::move (frame));
    }
    catch (...)
    {
        std::lock_guard<std::mutex> lock (impl.outputMutex);
        impl.outputError = -1;
        impl.outputErrorDetail = "out of memory while copying a decoded frame";
    }
}

[[nodiscard]] MediaFoundationVideoResult createDecompressionSession (
    MediaFoundationH264Decoder::Impl& impl)
{
    impl.destroySession();

    std::vector<const std::uint8_t*> pointers;
    std::vector<std::size_t> sizes;
    for (const auto& set : impl.sequenceParameterSets)
    {
        pointers.push_back (set.data());
        sizes.push_back (set.size());
    }
    for (const auto& set : impl.pictureParameterSets)
    {
        pointers.push_back (set.data());
        sizes.push_back (set.size());
    }

    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets (
        kCFAllocatorDefault, pointers.size(), pointers.data(), sizes.data(), 4, &impl.format);
    if (status != noErr || impl.format == nullptr)
        return makeFailure (MediaFoundationVideoError::h264DecoderConfigurationFailed, status,
                            "the H.264 SPS/PPS could not be read by macOS");

    const std::int32_t pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef pixelFormatNumber = CFNumberCreate (kCFAllocatorDefault, kCFNumberSInt32Type, &pixelFormat);
    const void* attributeKeys[] = { kCVPixelBufferPixelFormatTypeKey };
    const void* attributeValues[] = { pixelFormatNumber };
    CFDictionaryRef attributes = CFDictionaryCreate (kCFAllocatorDefault, attributeKeys, attributeValues, 1,
                                                     &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks);
    const void* specificationKeys[] = { kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder };
    const void* specificationValues[] = { kCFBooleanTrue };
    CFDictionaryRef specification = CFDictionaryCreate (kCFAllocatorDefault, specificationKeys,
                                                        specificationValues, 1,
                                                        &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks);

    VTDecompressionOutputCallbackRecord callback { decompressionOutputCallback, &impl };
    status = VTDecompressionSessionCreate (kCFAllocatorDefault, impl.format, specification,
                                           attributes, &callback, &impl.session);
    if (specification != nullptr)
        CFRelease (specification);
    if (attributes != nullptr)
        CFRelease (attributes);
    if (pixelFormatNumber != nullptr)
        CFRelease (pixelFormatNumber);

    if (status != noErr || impl.session == nullptr)
    {
        impl.session = nullptr;
        return makeFailure (MediaFoundationVideoError::h264DecoderUnavailable, status,
                            "VideoToolbox could not create an H.264 decoder");
    }

    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult decodeLengthPrefixedFrame (
    MediaFoundationH264Decoder::Impl& impl,
    const std::vector<std::uint8_t>& sample,
    const transport::VideoAccessUnitView& accessUnit)
{
    CMBlockBufferRef block = nullptr;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock (
        kCFAllocatorDefault, nullptr, sample.size(), kCFAllocatorDefault, nullptr, 0,
        sample.size(), kCMBlockBufferAssureMemoryNowFlag, &block);
    if (status == noErr && block != nullptr)
        status = CMBlockBufferReplaceDataBytes (sample.data(), block, 0, sample.size());
    if (status != noErr || block == nullptr)
    {
        if (block != nullptr)
            CFRelease (block);
        return makeFailure (MediaFoundationVideoError::decoderInputFailed, status,
                            "could not allocate decoder input");
    }

    CMSampleTimingInfo timing;
    timing.duration = CMTimeMake (static_cast<std::int64_t> (accessUnit.durationMicros), 1'000'000);
    timing.presentationTimeStamp = CMTimeMake (accessUnit.ptsDeltaMicros, 1'000'000);
    timing.decodeTimeStamp = kCMTimeInvalid;
    const std::size_t sampleSize = sample.size();
    CMSampleBufferRef sampleBuffer = nullptr;
    status = CMSampleBufferCreateReady (kCFAllocatorDefault, block, impl.format, 1, 1, &timing,
                                        1, &sampleSize, &sampleBuffer);
    CFRelease (block);
    if (status != noErr || sampleBuffer == nullptr)
        return makeFailure (MediaFoundationVideoError::decoderInputFailed, status,
                            "could not wrap the H.264 access unit for VideoToolbox");

    VTDecodeInfoFlags infoFlags = 0;
    status = VTDecompressionSessionDecodeFrame (impl.session, sampleBuffer, 0, nullptr, &infoFlags);
    if (status == kVTInvalidSessionErr)
    {
        // macOS drops decoder sessions after sleep; build a new one and retry.
        const auto rebuilt = createDecompressionSession (impl);
        if (rebuilt)
            status = VTDecompressionSessionDecodeFrame (impl.session, sampleBuffer, 0, nullptr, &infoFlags);
    }
    if (impl.session != nullptr)
        VTDecompressionSessionWaitForAsynchronousFrames (impl.session);
    CFRelease (sampleBuffer);

    if (status != noErr)
        return makeFailure (MediaFoundationVideoError::decoderInputFailed, status,
                            "VideoToolbox rejected an H.264 access unit (OSStatus "
                                + std::to_string (static_cast<std::int32_t> (status)) + ")");
    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult takeDecodedFrames (
    MediaFoundationH264Decoder::Impl& impl,
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    std::lock_guard<std::mutex> lock (impl.outputMutex);
    for (auto& frame : impl.outputs)
        completedFrames.push_back (std::move (frame));
    impl.outputs.clear();
    if (impl.outputError != 0)
    {
        auto failure = makeFailure (MediaFoundationVideoError::decoderOutputFailed,
                                    impl.outputError, impl.outputErrorDetail);
        impl.outputError = 0;
        impl.outputErrorDetail.clear();
        return failure;
    }
    return makeSuccess();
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

    // codecConfig is an AVCDecoderConfigurationRecord or Annex-B SPS/PPS.
    const auto annexbConfig = normaliseH264CodecConfig (codecConfig);
    for (const auto nal : splitAnnexBNals (annexbConfig))
    {
        const auto nalType = nal[0] & 0x1fu;
        if (nalType == 7u)
            impl->sequenceParameterSets.emplace_back (nal.begin(), nal.end());
        else if (nalType == 8u)
            impl->pictureParameterSets.emplace_back (nal.begin(), nal.end());
    }
    if (impl->sequenceParameterSets.empty() || impl->pictureParameterSets.empty())
        return makeFailure (MediaFoundationVideoError::h264DecoderConfigurationFailed, 0,
                            "the H.264 codec configuration has no SPS/PPS");

    const auto created = createDecompressionSession (*impl);
    if (! created)
        return created;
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
    if (impl == nullptr || ! impl->configured || impl->session == nullptr)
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

    std::vector<std::uint8_t> annexb (accessUnit.bytes.begin(), accessUnit.bytes.end());
    if (! normaliseH264AccessUnitToAnnexB (annexb, impl->advertisedNalLengthPrefixBytes))
        return makeFailure (MediaFoundationVideoError::invalidAccessUnit, 0,
                            "H.264 access unit could not be normalised to Annex-B");

    // VideoToolbox takes length-prefixed NAL units, with the parameter sets
    // held in the format description instead of the stream.
    std::vector<std::vector<std::uint8_t>> inBandSps;
    std::vector<std::vector<std::uint8_t>> inBandPps;
    std::vector<std::uint8_t> sample;
    sample.reserve (annexb.size() + 64);
    for (const auto nal : splitAnnexBNals (annexb))
    {
        const auto nalType = nal[0] & 0x1fu;
        if (nalType == 7u)
            inBandSps.emplace_back (nal.begin(), nal.end());
        else if (nalType == 8u)
            inBandPps.emplace_back (nal.begin(), nal.end());
        else if (nalType != 9u) // drop access unit delimiters
            appendLengthPrefixedNal (sample, nal);
    }

    if ((! inBandSps.empty() && inBandSps != impl->sequenceParameterSets)
        || (! inBandPps.empty() && inBandPps != impl->pictureParameterSets))
    {
        if (! inBandSps.empty())
            impl->sequenceParameterSets = std::move (inBandSps);
        if (! inBandPps.empty())
            impl->pictureParameterSets = std::move (inBandPps);
        const auto rebuilt = createDecompressionSession (*impl);
        if (! rebuilt)
            return rebuilt;
    }

    if (sample.empty())
        return takeDecodedFrames (*impl, completedFrames);

    const auto decoded = decodeLengthPrefixedFrame (*impl, sample, accessUnit);
    const auto taken = takeDecodedFrames (*impl, completedFrames);
    if (! decoded)
        return decoded;
    return taken;
}

MediaFoundationVideoResult MediaFoundationH264Decoder::finish (
    std::vector<DecodedNv12VideoFrame>& completedFrames)
{
    if (impl == nullptr || ! impl->configured || impl->session == nullptr)
        return makeFailure (MediaFoundationVideoError::notRunning, 0,
                            "finish was called before configure");
    if (! impl->isOwnerThread())
        return makeFailure (MediaFoundationVideoError::wrongThread, 0,
                            "decoder transforms must stay on their owner worker thread");
    if (impl->intervalFinished)
        return makeSuccess();

    VTDecompressionSessionFinishDelayedFrames (impl->session);
    VTDecompressionSessionWaitForAsynchronousFrames (impl->session);
    impl->intervalFinished = true;
    return takeDecodedFrames (*impl, completedFrames);
}

bool MediaFoundationH264Decoder::isConfigured() const noexcept
{
    return impl != nullptr && impl->configured;
}

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

struct MediaFoundationH264Capture::Impl
{
    MediaFoundationVideoCaptureSettings settings;
    std::thread::id ownerThread;

    AVCaptureSession* session = nil;
    AVCaptureDeviceInput* input = nil;
    AVCaptureVideoDataOutput* output = nil;
    JamJarAppleCameraDelegate* delegate = nil;
    dispatch_queue_t callbackQueue = nil;
    std::shared_ptr<appledetail::FrameQueue> frames;

    VTCompressionSessionRef encoder = nullptr;
    std::uint32_t encoderWidth = 0;
    std::uint32_t encoderHeight = 0;
    std::mutex encodedMutex;
    std::vector<CapturedH264AccessUnit> encoded;
    std::deque<CapturedH264AccessUnit> pendingAccessUnits;
    std::vector<std::uint8_t> codecConfig; // Annex-B SPS/PPS

    Vp8IntervalEncoder vp8Encoder;
    std::vector<std::uint8_t> vp8Packet;
    std::vector<std::uint8_t> vp8Y;
    std::vector<std::uint8_t> vp8U;
    std::vector<std::uint8_t> vp8V;
    std::uint32_t vp8FrameIndex = 0;
    bool vp8Active = false;

    std::vector<std::uint8_t> previewRgb;
    std::uint64_t nextFrameIndex = 0;
    std::uint64_t nextNativePreviewGeneration = 0;
    std::uint32_t previewCadenceSourceRate = 0;
    std::uint32_t previewCadenceTargetRate = 0;
    std::uint32_t previewCadenceAccumulator = 0;
    std::uint32_t nativePreviewCadenceSourceRate = 0;
    std::uint32_t nativePreviewCadenceTargetRate = 0;
    std::uint32_t nativePreviewCadenceAccumulator = 0;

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

    [[nodiscard]] bool isOwnerThread() const noexcept
    {
        return ownerThread == std::this_thread::get_id();
    }

    void destroyEncoder() noexcept
    {
        if (encoder != nullptr)
        {
            VTCompressionSessionCompleteFrames (encoder, kCMTimeInvalid);
            VTCompressionSessionInvalidate (encoder);
            CFRelease (encoder);
            encoder = nullptr;
        }
        encoderWidth = 0;
        encoderHeight = 0;
        std::lock_guard<std::mutex> lock (encodedMutex);
        encoded.clear();
    }

    void clear() noexcept
    {
        running.store (false, std::memory_order_release);
        keyframeRequested.store (false, std::memory_order_release);

        @autoreleasepool
        {
            if (session != nil && session.isRunning)
                [session stopRunning];
            if (output != nil)
                [output setSampleBufferDelegate: nil queue: nil];
            // Let any frame callback already in flight finish before the
            // delegate goes away.
            if (callbackQueue != nil)
                dispatch_sync (callbackQueue, ^{});
            if (frames != nullptr)
                frames->close();
            JJ_RELEASE (session);
            JJ_RELEASE (input);
            JJ_RELEASE (output);
            JJ_RELEASE (delegate);
            JJ_RELEASE (callbackQueue);
        }
        frames.reset();

        destroyEncoder();
        pendingAccessUnits.clear();
        codecConfig.clear();
        vp8Encoder.close();
        vp8Packet.clear();
        vp8Y.clear();
        vp8U.clear();
        vp8V.clear();
        vp8FrameIndex = 0;
        vp8Active = false;
        previewRgb.clear();
        nextFrameIndex = 0;
        previewCadenceSourceRate = previewCadenceTargetRate = previewCadenceAccumulator = 0;
        nativePreviewCadenceSourceRate = nativePreviewCadenceTargetRate = nativePreviewCadenceAccumulator = 0;
        encoderKind.store (H264EncoderKind::none, std::memory_order_relaxed);
        usingSynchronousEncoder.store (false, std::memory_order_relaxed);
        keyframeRequestSupported.store (false, std::memory_order_relaxed);
    }
};

namespace
{

using CaptureImpl = MediaFoundationH264Capture::Impl;

void appendParameterSets (CMFormatDescriptionRef format, std::vector<std::uint8_t>& annexb)
{
    std::size_t count = 0;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex (format, 0, nullptr, nullptr,
                                                            &count, nullptr) != noErr)
        return;
    for (std::size_t index = 0; index < count; ++index)
    {
        const std::uint8_t* bytes = nullptr;
        std::size_t size = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex (format, index, &bytes, &size,
                                                                nullptr, nullptr) == noErr
            && bytes != nullptr && size > 0)
            (void) appendAnnexBNal (annexb, std::span<const std::uint8_t> (bytes, size));
    }
}

void compressionOutputCallback (void* refcon,
                                void* /*sourceFrameRefCon*/,
                                OSStatus status,
                                VTEncodeInfoFlags flags,
                                CMSampleBufferRef sample)
{
    auto& impl = *static_cast<CaptureImpl*> (refcon);
    if (status != noErr || sample == nullptr || (flags & kVTEncodeInfo_FrameDropped) != 0
        || ! CMSampleBufferDataIsReady (sample))
    {
        if (status != noErr)
            impl.lastNativeError.store (static_cast<std::int32_t> (status), std::memory_order_relaxed);
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    bool keyframe = true;
    if (CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray (sample, false);
        attachments != nullptr && CFArrayGetCount (attachments) > 0)
    {
        const auto attachment = static_cast<CFDictionaryRef> (CFArrayGetValueAtIndex (attachments, 0));
        const void* notSync = nullptr;
        if (attachment != nullptr
            && CFDictionaryGetValueIfPresent (attachment, kCMSampleAttachmentKey_NotSync, &notSync)
            && notSync != nullptr)
            keyframe = ! CFBooleanGetValue (static_cast<CFBooleanRef> (notSync));
    }

    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription (sample);
    int nalLengthBytes = 4;
    if (format != nullptr)
    {
        (void) CMVideoFormatDescriptionGetH264ParameterSetAtIndex (format, 0, nullptr, nullptr,
                                                                   nullptr, &nalLengthBytes);
        if (keyframe || impl.codecConfig.empty())
        {
            std::vector<std::uint8_t> parameterSets;
            appendParameterSets (format, parameterSets);
            if (! parameterSets.empty())
                impl.codecConfig = std::move (parameterSets);
        }
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer (sample);
    const auto total = block != nullptr ? CMBlockBufferGetDataLength (block) : 0;
    std::vector<std::uint8_t> lengthPrefixed (total);
    std::vector<std::uint8_t> annexb;
    if (total == 0
        || CMBlockBufferCopyDataBytes (block, 0, total, lengthPrefixed.data()) != kCMBlockBufferNoErr
        || ! convertLengthPrefixedAccessUnitToAnnexB (lengthPrefixed,
                                                      static_cast<std::size_t> (std::clamp (nalLengthBytes, 1, 4)),
                                                      annexb))
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    CapturedH264AccessUnit accessUnit;
    std::int64_t ticks = 0;
    accessUnit.captureTimestamp100ns = cmTimeTo100ns (CMSampleBufferGetPresentationTimeStamp (sample), ticks)
        ? ticks : 0;
    accessUnit.durationMicros = frameDurationMicros (CMSampleBufferGetDuration (sample),
                                                     impl.frameRate.load (std::memory_order_relaxed));
    accessUnit.randomAccess = keyframe;
    accessUnit.codec = transport::CodecKind::h264;
    if (keyframe && ! impl.codecConfig.empty())
    {
        // Carry SPS/PPS in-band on every IDR, as the Windows encoder does, so a
        // receiver can start from any keyframe.
        accessUnit.codecConfig = impl.codecConfig;
        accessUnit.bytes = impl.codecConfig;
        accessUnit.bytes.insert (accessUnit.bytes.end(), annexb.begin(), annexb.end());
    }
    else
    {
        accessUnit.bytes = std::move (annexb);
    }
    accessUnit.width = impl.encoderWidth;
    accessUnit.height = impl.encoderHeight;
    accessUnit.frameRate = impl.frameRate.load (std::memory_order_relaxed);

    if (accessUnit.bytes.size() > impl.settings.maxEncodedAccessUnitBytes)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return;
    }

    std::lock_guard<std::mutex> lock (impl.encodedMutex);
    impl.encoded.push_back (std::move (accessUnit));
    impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
}

[[nodiscard]] MediaFoundationVideoResult createH264Encoder (CaptureImpl& impl,
                                                            std::uint32_t width,
                                                            std::uint32_t height)
{
    impl.destroyEncoder();

    const void* specificationKeys[] = { kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder };
    const void* specificationValues[] = { kCFBooleanTrue };
    CFDictionaryRef specification = CFDictionaryCreate (kCFAllocatorDefault, specificationKeys,
                                                        specificationValues, 1,
                                                        &kCFTypeDictionaryKeyCallBacks,
                                                        &kCFTypeDictionaryValueCallBacks);
    VTCompressionSessionRef session = nullptr;
    const OSStatus status = VTCompressionSessionCreate (
        kCFAllocatorDefault, static_cast<std::int32_t> (width), static_cast<std::int32_t> (height),
        kCMVideoCodecType_H264, specification, nullptr, kCFAllocatorDefault,
        compressionOutputCallback, &impl, &session);
    if (specification != nullptr)
        CFRelease (specification);
    if (status != noErr || session == nullptr)
        return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable, status,
                            "VideoToolbox could not create an H.264 encoder");

    const auto frameRate = std::max<std::uint32_t> (1, impl.frameRate.load (std::memory_order_relaxed));
    (void) VTSessionSetProperty (session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    (void) VTSessionSetProperty (session, kVTCompressionPropertyKey_ProfileLevel,
                                 kVTProfileLevel_H264_Baseline_AutoLevel);
    (void) VTSessionSetProperty (session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    setIntProperty (session, kVTCompressionPropertyKey_AverageBitRate,
                    impl.settings.targetBitrateBitsPerSecond);
    setIntProperty (session, kVTCompressionPropertyKey_MaxKeyFrameInterval, frameRate);
    setDoubleProperty (session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 1.0);
    setIntProperty (session, kVTCompressionPropertyKey_ExpectedFrameRate, frameRate);

    // Keep bursts near the target: at most twice the average in any second.
    {
        std::int64_t bytesPerSecond = static_cast<std::int64_t> (impl.settings.targetBitrateBitsPerSecond) / 4;
        double seconds = 1.0;
        CFNumberRef bytes = CFNumberCreate (kCFAllocatorDefault, kCFNumberSInt64Type, &bytesPerSecond);
        CFNumberRef window = CFNumberCreate (kCFAllocatorDefault, kCFNumberDoubleType, &seconds);
        const void* values[] = { bytes, window };
        CFArrayRef limits = CFArrayCreate (kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
        (void) VTSessionSetProperty (session, kVTCompressionPropertyKey_DataRateLimits, limits);
        CFRelease (limits);
        CFRelease (window);
        CFRelease (bytes);
    }

    (void) VTCompressionSessionPrepareToEncodeFrames (session);

    bool hardware = false;
    CFBooleanRef usingHardware = nullptr;
    if (VTSessionCopyProperty (session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                               kCFAllocatorDefault, &usingHardware) == noErr
        && usingHardware != nullptr)
    {
        hardware = CFBooleanGetValue (usingHardware);
        CFRelease (usingHardware);
    }

    impl.encoder = session;
    impl.encoderWidth = width;
    impl.encoderHeight = height;
    impl.codecConfig.clear();
    impl.encoderKind.store (hardware ? H264EncoderKind::hardware : H264EncoderKind::software,
                            std::memory_order_relaxed);
    impl.usingSynchronousEncoder.store (! hardware, std::memory_order_relaxed);
    impl.keyframeRequestSupported.store (true, std::memory_order_relaxed);
    return makeSuccess();
}

[[nodiscard]] MediaFoundationVideoResult configureVp8Encoder (CaptureImpl& impl,
                                                              std::uint32_t width,
                                                              std::uint32_t height)
{
    if (! vp8IntervalCodecAvailable())
        return makeFailure (MediaFoundationVideoError::h264EncoderUnavailable, 0,
                            "this build has no libvpx; interval VP8 capture is unavailable");

    impl.vp8Encoder.close();
    Vp8IntervalCodecSettings vp8Settings;
    vp8Settings.width = width;
    vp8Settings.height = height;
    vp8Settings.frameRate = std::max<std::uint32_t> (1, impl.frameRate.load (std::memory_order_relaxed));
    vp8Settings.bitrateBps = static_cast<int> (impl.settings.targetBitrateBitsPerSecond);
    const auto status = impl.vp8Encoder.configure (vp8Settings);
    if (! status)
        return makeFailure (MediaFoundationVideoError::h264EncoderConfigurationFailed, 0,
                            status.message);

    impl.vp8Active = true;
    impl.vp8FrameIndex = 0;
    impl.encoderWidth = width;
    impl.encoderHeight = height;
    impl.encoderKind.store (H264EncoderKind::vp8, std::memory_order_relaxed);
    impl.keyframeRequestSupported.store (true, std::memory_order_relaxed);
    return makeSuccess();
}

struct Nv12Planes
{
    const std::uint8_t* luma = nullptr;
    std::size_t lumaStride = 0;
    const std::uint8_t* chroma = nullptr;
    std::size_t chromaStride = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

[[nodiscard]] MediaFoundationVideoResult encodeVp8Frame (CaptureImpl& impl,
                                                         const Nv12Planes& planes,
                                                         std::int64_t timestamp100ns,
                                                         std::uint32_t durationMicros,
                                                         bool forceKeyframe,
                                                         MediaFoundationCaptureReadResult& output)
{
    const auto width = planes.width;
    const auto height = planes.height;
    const auto lumaPlaneBytes = static_cast<std::size_t> (width) * height;
    const auto chromaPlaneBytes = lumaPlaneBytes / 4u;
    if (impl.vp8Y.size() != lumaPlaneBytes)
    {
        impl.vp8Y.assign (lumaPlaneBytes, 0);
        impl.vp8U.assign (chromaPlaneBytes, 0);
        impl.vp8V.assign (chromaPlaneBytes, 0);
    }

    for (std::uint32_t y = 0; y < height; ++y)
        std::memcpy (impl.vp8Y.data() + static_cast<std::size_t> (y) * width,
                     planes.luma + static_cast<std::size_t> (y) * planes.lumaStride, width);

    const auto chromaWidth = width / 2u;
    for (std::uint32_t y = 0; y < height / 2u; ++y)
    {
        const auto* uvRow = planes.chroma + static_cast<std::size_t> (y) * planes.chromaStride;
        auto* uRow = impl.vp8U.data() + static_cast<std::size_t> (y) * chromaWidth;
        auto* vRow = impl.vp8V.data() + static_cast<std::size_t> (y) * chromaWidth;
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
    frame.strideU = static_cast<int> (chromaWidth);
    frame.strideV = static_cast<int> (chromaWidth);

    Vp8EncodedFrame encoded;
    const auto encodeStatus = impl.vp8Encoder.encode (frame, impl.vp8Packet, encoded);
    if (! encodeStatus)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return makeFailure (MediaFoundationVideoError::encoderOutputFailed, 0, encodeStatus.message);
    }

    if (encoded.payload.empty() || encoded.payload.size() > impl.settings.maxEncodedAccessUnitBytes)
    {
        impl.droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
        return makeSuccess();
    }

    CapturedH264AccessUnit accessUnit;
    accessUnit.captureTimestamp100ns = timestamp100ns;
    accessUnit.durationMicros = durationMicros;
    accessUnit.randomAccess = encoded.keyframe;
    accessUnit.codec = transport::CodecKind::vp8;
    accessUnit.bytes.assign (encoded.payload.begin(), encoded.payload.end());
    if (encoded.keyframe)
        accessUnit.codecConfig.assign (kVp8IntervalCodecConfigTag,
                                       kVp8IntervalCodecConfigTag + kVp8IntervalCodecConfigBytes);
    accessUnit.width = width;
    accessUnit.height = height;
    accessUnit.frameRate = impl.frameRate.load (std::memory_order_relaxed);

    output.hasAccessUnit = true;
    output.accessUnit = std::move (accessUnit);
    impl.emittedAccessUnits.fetch_add (1, std::memory_order_relaxed);
    return makeSuccess();
}

[[nodiscard]] std::uint8_t clampToByte (int value) noexcept
{
    return static_cast<std::uint8_t> (std::clamp (value, 0, 255));
}

// A small JPEG of the camera for the local preview tile, scaled down to fit
// the preview bounds (nearest sample is plenty for a thumbnail).
[[nodiscard]] bool makeJpegPreview (CaptureImpl& impl,
                                    const Nv12Planes& planes,
                                    std::int64_t timestamp100ns,
                                    MediaFoundationJpegPreviewFrame& preview)
{
    const auto& settings = impl.settings.localPreview;
    const double scale = std::min ({ 1.0,
                                     static_cast<double> (settings.maxWidth) / planes.width,
                                     static_cast<double> (settings.maxHeight) / planes.height });
    const auto outWidth = std::max<std::uint32_t> (16, static_cast<std::uint32_t> (planes.width * scale) & ~1u);
    const auto outHeight = std::max<std::uint32_t> (16, static_cast<std::uint32_t> (planes.height * scale) & ~1u);

    impl.previewRgb.resize (static_cast<std::size_t> (outWidth) * outHeight * 3u);
    for (std::uint32_t y = 0; y < outHeight; ++y)
    {
        const auto sourceY = std::min<std::uint32_t> (planes.height - 1,
            static_cast<std::uint32_t> (static_cast<std::uint64_t> (y) * planes.height / outHeight));
        const auto* lumaRow = planes.luma + static_cast<std::size_t> (sourceY) * planes.lumaStride;
        const auto* chromaRow = planes.chroma + static_cast<std::size_t> (sourceY / 2u) * planes.chromaStride;
        auto* destination = impl.previewRgb.data() + static_cast<std::size_t> (y) * outWidth * 3u;
        for (std::uint32_t x = 0; x < outWidth; ++x)
        {
            const auto sourceX = std::min<std::uint32_t> (planes.width - 1,
                static_cast<std::uint32_t> (static_cast<std::uint64_t> (x) * planes.width / outWidth));
            const int c = static_cast<int> (lumaRow[sourceX]) - 16;
            const int d = static_cast<int> (chromaRow[(sourceX & ~1u)]) - 128;
            const int e = static_cast<int> (chromaRow[(sourceX & ~1u) + 1u]) - 128;
            destination[0] = clampToByte ((298 * c + 409 * e + 128) >> 8);
            destination[1] = clampToByte ((298 * c - 100 * d - 208 * e + 128) >> 8);
            destination[2] = clampToByte ((298 * c + 516 * d + 128) >> 8);
            destination += 3;
        }
    }

    std::vector<std::uint8_t> jpeg;
    if (! encodeJpegWithImageIO (impl.previewRgb.data(), outWidth, outHeight,
                                 static_cast<std::size_t> (outWidth) * 3u, false,
                                 settings.jpegQuality, jpeg)
        || jpeg.empty() || jpeg.size() > settings.maxJpegBytes)
        return false;

    preview.captureTimestamp100ns = timestamp100ns;
    preview.width = outWidth;
    preview.height = outHeight;
    preview.jpegBytes = std::move (jpeg);
    return true;
}

[[nodiscard]] bool advancePreviewCadence (std::uint32_t sourceFrameRate,
                                          std::uint32_t targetRate,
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
}

[[nodiscard]] MediaFoundationVideoResult openCamera (CaptureImpl& impl)
{
    const auto& settings = impl.settings;
    AVCaptureDevice* device = findCamera (settings.cameraSymbolicLink);
    if (device == nil)
        return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                            discoverCameras().count == 0
                                ? "no camera was found on this Mac"
                                : "the chosen camera is not connected");

    AVCaptureDeviceFormat* format = chooseCameraFormat (device, settings.width, settings.height,
                                                        settings.frameRate);
    std::uint32_t outWidth = settings.width;
    std::uint32_t outHeight = settings.height;
    std::uint32_t actualFrameRate = settings.frameRate;
    bool setFrameRate = false;
    if (format != nil)
    {
        const auto dimensions = CMVideoFormatDescriptionGetDimensions (format.formatDescription);
        outWidth = std::min<std::uint32_t> (outWidth, static_cast<std::uint32_t> (dimensions.width)) & ~1u;
        outHeight = std::min<std::uint32_t> (outHeight, static_cast<std::uint32_t> (dimensions.height)) & ~1u;
        if (formatSupportsFrameRate (format, settings.frameRate))
        {
            setFrameRate = true;
        }
        else
        {
            const auto maximum = formatMaxFrameRate (format);
            if (maximum >= 1.0)
                actualFrameRate = std::min<std::uint32_t> (settings.frameRate,
                                                            static_cast<std::uint32_t> (maximum));
        }
    }
    if (! validDimensions (outWidth, outHeight))
        return makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                            "the camera cannot deliver a usable picture size");

    NSError* error = nil;
    AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice: device error: &error];
    if (input == nil)
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed,
                            error != nil ? static_cast<std::int32_t> (error.code) : 0,
                            "macOS could not open the camera: "
                                + toUtf8 (error != nil ? error.localizedDescription : @"unknown error"));

    impl.session = [[AVCaptureSession alloc] init];
    impl.input = JJ_RETAIN (input);
    impl.output = [[AVCaptureVideoDataOutput alloc] init];
    impl.frames = std::make_shared<appledetail::FrameQueue>();
    impl.delegate = [[JamJarAppleCameraDelegate alloc] init];
    impl.delegate->frameQueue = impl.frames;
    impl.callbackQueue = dispatch_queue_create ("com.jamjar.camera-frames", DISPATCH_QUEUE_SERIAL);

    [impl.session beginConfiguration];
    if (! [impl.session canAddInput: impl.input])
    {
        [impl.session commitConfiguration];
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0,
                            "macOS would not attach the camera; another app may be using it");
    }
    [impl.session addInput: impl.input];

    impl.output.alwaysDiscardsLateVideoFrames = YES;
    impl.output.videoSettings = @{
        (id) kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        (id) kCVPixelBufferWidthKey: @(outWidth),
        (id) kCVPixelBufferHeightKey: @(outHeight),
    };
    [impl.output setSampleBufferDelegate: impl.delegate queue: impl.callbackQueue];
    if (! [impl.session canAddOutput: impl.output])
    {
        [impl.session commitConfiguration];
        return makeFailure (MediaFoundationVideoError::sourceReaderCreationFailed, 0,
                            "macOS would not deliver camera frames in NV12");
    }
    [impl.session addOutput: impl.output];

    // The format and frame rate are set after the input joins the session,
    // and the device stays locked across startRunning so macOS keeps them.
    const bool locked = [device lockForConfiguration: &error];
    if (locked)
    {
        @try
        {
            if (format != nil)
                device.activeFormat = format;
            if (setFrameRate)
            {
                const CMTime frameDuration = CMTimeMake (1, static_cast<std::int32_t> (settings.frameRate));
                device.activeVideoMinFrameDuration = frameDuration;
                device.activeVideoMaxFrameDuration = frameDuration;
            }
        }
        @catch (NSException*)
        {
            actualFrameRate = settings.frameRate;
        }
    }
    [impl.session commitConfiguration];
    [impl.session startRunning];
    if (locked)
        [device unlockForConfiguration];

    if (! impl.session.isRunning)
        return makeFailure (MediaFoundationVideoError::cameraActivationFailed, 0,
                            "macOS could not start the camera; another app may be using it");

    impl.width.store (outWidth, std::memory_order_relaxed);
    impl.height.store (outHeight, std::memory_order_relaxed);
    impl.frameRate.store (std::max<std::uint32_t> (1, actualFrameRate), std::memory_order_relaxed);
    return makeSuccess();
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

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraDevices (
    std::vector<MediaFoundationCameraDevice>& devices)
{
    devices.clear();
    @autoreleasepool
    {
        for (AVCaptureDevice* device in discoverCameras())
        {
            MediaFoundationCameraDevice entry;
            entry.symbolicLink = toWide (device.uniqueID);
            entry.friendlyName = toWide (device.localizedName);
            if (! entry.symbolicLink.empty())
                devices.push_back (std::move (entry));
        }
    }
    return makeSuccess();
}

MediaFoundationVideoResult MediaFoundationH264Capture::enumerateCameraModes (
    const std::wstring& cameraSymbolicLink,
    std::vector<MediaFoundationCameraMode>& modes)
{
    modes.clear();
    @autoreleasepool
    {
        AVCaptureDevice* device = findCamera (cameraSymbolicLink);
        if (device == nil)
            return makeFailure (MediaFoundationVideoError::requestedDeviceNotFound, 0,
                                "no video-capture devices are available");

        // AVFoundation describes every format without opening the camera.
        for (AVCaptureDeviceFormat* format in device.formats)
        {
            const auto dimensions = CMVideoFormatDescriptionGetDimensions (format.formatDescription);
            const auto maximum = formatMaxFrameRate (format);
            const std::array<double, 3> rates { std::floor (maximum + 0.01), 30.0, 15.0 };
            for (const auto rate : rates)
            {
                if (! formatSupportsFrameRate (format, rate))
                    continue;
                MediaFoundationCameraMode mode;
                mode.width = static_cast<std::uint32_t> (std::max (0, dimensions.width));
                mode.height = static_cast<std::uint32_t> (std::max (0, dimensions.height));
                mode.frameRate = static_cast<std::uint32_t> (rate);
                if (! mode.isValid())
                    continue;
                const bool duplicate = std::any_of (modes.begin(), modes.end(), [&mode] (const auto& existing)
                {
                    return existing.width == mode.width && existing.height == mode.height
                        && existing.frameRate == mode.frameRate;
                });
                if (! duplicate)
                    modes.push_back (mode);
            }
        }
    }

    std::sort (modes.begin(), modes.end(), [] (const auto& a, const auto& b)
    {
        const auto areaA = static_cast<std::uint64_t> (a.width) * a.height;
        const auto areaB = static_cast<std::uint64_t> (b.width) * b.height;
        return areaA != areaB ? areaA < areaB : a.frameRate < b.frameRate;
    });
    return makeSuccess();
}

MediaFoundationVideoResult MediaFoundationH264Capture::start (
    const MediaFoundationVideoCaptureSettings& settings)
{
    if (! settings.isValid())
        return makeFailure (MediaFoundationVideoError::invalidSettings, 0,
                            "video capture settings are invalid");
    if (impl == nullptr)
        impl = std::make_unique<Impl>();
    if (impl->running.load (std::memory_order_acquire))
        return makeFailure (MediaFoundationVideoError::alreadyRunning, 0,
                            "video capture is already running");

    impl->clear();
    impl->settings = settings;
    impl->ownerThread = std::this_thread::get_id();

    @autoreleasepool
    {
        const auto permission = ensureCameraPermission();
        if (! permission)
            return permission;

        const auto opened = openCamera (*impl);
        if (! opened)
        {
            impl->lastNativeError.store (opened.nativeError, std::memory_order_relaxed);
            impl->clear();
            return opened;
        }
    }

    const auto width = impl->width.load (std::memory_order_relaxed);
    const auto height = impl->height.load (std::memory_order_relaxed);
    const auto encoderResult = settings.codec == transport::CodecKind::vp8
        ? configureVp8Encoder (*impl, width, height)
        : createH264Encoder (*impl, width, height);
    if (! encoderResult)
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
        impl->pendingAccessUnits.pop_front();
        return result;
    }

    // Wait briefly so a stop request is never held up for long.
    appledetail::CapturedFrame frame;
    if (impl->frames == nullptr || ! impl->frames->pop (frame, std::chrono::milliseconds (250)))
        return result;

    struct BufferRelease
    {
        CVPixelBufferRef buffer;
        ~BufferRelease() { CVPixelBufferRelease (buffer); }
    } releaseFrame { frame.buffer };

    @autoreleasepool
    {
        impl->capturedSourceSamples.fetch_add (1, std::memory_order_relaxed);
        CVPixelBufferRef pixels = frame.buffer;
        if (CVPixelBufferGetPixelFormatType (pixels) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            || CVPixelBufferGetPlaneCount (pixels) != 2)
        {
            result.result = makeFailure (MediaFoundationVideoError::sourceFormatFailed, 0,
                                         "the camera did not deliver NV12 frames");
            return result;
        }

        // macOS normally scales to the size asked for; if a camera does not,
        // follow the real size rather than feed the encoder a mismatch.
        const auto frameWidth = static_cast<std::uint32_t> (CVPixelBufferGetWidth (pixels));
        const auto frameHeight = static_cast<std::uint32_t> (CVPixelBufferGetHeight (pixels));
        if (frameWidth != impl->encoderWidth || frameHeight != impl->encoderHeight)
        {
            if (! validDimensions (frameWidth, frameHeight))
            {
                impl->droppedAccessUnits.fetch_add (1, std::memory_order_relaxed);
                return result;
            }
            const auto rebuilt = impl->vp8Active
                ? configureVp8Encoder (*impl, frameWidth, frameHeight)
                : createH264Encoder (*impl, frameWidth, frameHeight);
            if (! rebuilt)
            {
                impl->lastNativeError.store (rebuilt.nativeError, std::memory_order_relaxed);
                result.result = rebuilt;
                return result;
            }
            impl->width.store (frameWidth, std::memory_order_relaxed);
            impl->height.store (frameHeight, std::memory_order_relaxed);
        }

        const auto sourceFrameRate = impl->frameRate.load (std::memory_order_relaxed);
        std::int64_t timestamp100ns = 0;
        if (! cmTimeTo100ns (frame.pts, timestamp100ns))
        {
            timestamp100ns = static_cast<std::int64_t> (impl->nextFrameIndex) * 10'000'000
                           / std::max<std::uint32_t> (1, sourceFrameRate);
            frame.pts = CMTimeMake (timestamp100ns, 10'000'000);
        }
        const auto durationMicros = frameDurationMicros (frame.duration, sourceFrameRate);
        ++impl->nextFrameIndex;

        if (CVPixelBufferLockBaseAddress (pixels, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        {
            result.result = makeFailure (MediaFoundationVideoError::captureReadFailed, 0,
                                         "could not read a camera frame");
            return result;
        }
        Nv12Planes planes;
        planes.luma = static_cast<const std::uint8_t*> (CVPixelBufferGetBaseAddressOfPlane (pixels, 0));
        planes.lumaStride = CVPixelBufferGetBytesPerRowOfPlane (pixels, 0);
        planes.chroma = static_cast<const std::uint8_t*> (CVPixelBufferGetBaseAddressOfPlane (pixels, 1));
        planes.chromaStride = CVPixelBufferGetBytesPerRowOfPlane (pixels, 1);
        planes.width = frameWidth;
        planes.height = frameHeight;
        const bool planesReadable = planes.luma != nullptr && planes.chroma != nullptr;

        // --- Previews (best effort; never fail the capture read) ---
        const auto& nativePreviewSettings = impl->settings.nativePreview;
        const auto nativeTarget = nativePreviewSettings.enabled
            ? std::min (nativePreviewSettings.maxFrameRate, sourceFrameRate) : 0u;
        if (planesReadable
            && advancePreviewCadence (sourceFrameRate, nativeTarget,
                                      impl->nativePreviewCadenceSourceRate,
                                      impl->nativePreviewCadenceTargetRate,
                                      impl->nativePreviewCadenceAccumulator))
        {
            const std::size_t lumaBytes = static_cast<std::size_t> (frameWidth) * frameHeight;
            if (lumaBytes + lumaBytes / 2u <= nativePreviewSettings.maxFrameBytes)
            {
                try
                {
                    MediaFoundationNv12PreviewFrame preview;
                    preview.generation = ++impl->nextNativePreviewGeneration;
                    preview.captureTimestamp100ns = timestamp100ns;
                    preview.width = frameWidth;
                    preview.height = frameHeight;
                    preview.nv12Bytes.resize (lumaBytes + lumaBytes / 2u);
                    for (std::uint32_t y = 0; y < frameHeight; ++y)
                        std::memcpy (preview.nv12Bytes.data() + static_cast<std::size_t> (y) * frameWidth,
                                     planes.luma + static_cast<std::size_t> (y) * planes.lumaStride, frameWidth);
                    for (std::uint32_t y = 0; y < frameHeight / 2u; ++y)
                        std::memcpy (preview.nv12Bytes.data() + lumaBytes + static_cast<std::size_t> (y) * frameWidth,
                                     planes.chroma + static_cast<std::size_t> (y) * planes.chromaStride, frameWidth);
                    result.hasNativePreviewFrame = true;
                    result.nativePreviewFrame = std::move (preview);
                    impl->emittedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
                }
                catch (...)
                {
                    impl->droppedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
                }
            }
            else
            {
                impl->droppedNativePreviewFrames.fetch_add (1, std::memory_order_relaxed);
            }
        }

        const auto& previewSettings = impl->settings.localPreview;
        const auto previewTarget = previewSettings.enabled
            ? std::min (previewSettings.maxFrameRate, sourceFrameRate) : 0u;
        if (planesReadable
            && advancePreviewCadence (sourceFrameRate, previewTarget,
                                      impl->previewCadenceSourceRate,
                                      impl->previewCadenceTargetRate,
                                      impl->previewCadenceAccumulator))
        {
            try
            {
                MediaFoundationJpegPreviewFrame preview;
                if (makeJpegPreview (*impl, planes, timestamp100ns, preview))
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

        const auto forceKeyframe = impl->keyframeRequested.exchange (false, std::memory_order_acq_rel);

        if (impl->vp8Active)
        {
            if (forceKeyframe)
            {
                impl->vp8Encoder.requestKeyframe();
                impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
            }
            if (planesReadable)
            {
                const auto vp8Result = encodeVp8Frame (*impl, planes, timestamp100ns, durationMicros,
                                                       forceKeyframe, result);
                if (! vp8Result)
                {
                    impl->lastNativeError.store (vp8Result.nativeError, std::memory_order_relaxed);
                    result.result = vp8Result;
                }
            }
            CVPixelBufferUnlockBaseAddress (pixels, kCVPixelBufferLock_ReadOnly);
            return result;
        }
        CVPixelBufferUnlockBaseAddress (pixels, kCVPixelBufferLock_ReadOnly);

        // --- H.264: the camera's own buffer goes straight to VideoToolbox ---
        CFDictionaryRef frameProperties = nullptr;
        if (forceKeyframe)
        {
            const void* keys[] = { kVTEncodeFrameOptionKey_ForceKeyFrame };
            const void* values[] = { kCFBooleanTrue };
            frameProperties = CFDictionaryCreate (kCFAllocatorDefault, keys, values, 1,
                                                  &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
            impl->forcedKeyframeRequests.fetch_add (1, std::memory_order_relaxed);
        }

        const CMTime duration = CMTIME_IS_NUMERIC (frame.duration)
            ? frame.duration
            : CMTimeMake (1, static_cast<std::int32_t> (std::max<std::uint32_t> (1, sourceFrameRate)));
        VTEncodeInfoFlags infoFlags = 0;
        OSStatus status = VTCompressionSessionEncodeFrame (impl->encoder, pixels, frame.pts, duration,
                                                           frameProperties, nullptr, &infoFlags);
        if (status == kVTInvalidSessionErr)
        {
            // macOS can drop encoder sessions after sleep; build a new one.
            const auto rebuilt = createH264Encoder (*impl, frameWidth, frameHeight);
            if (rebuilt)
                status = VTCompressionSessionEncodeFrame (impl->encoder, pixels, frame.pts, duration,
                                                          frameProperties, nullptr, &infoFlags);
        }
        if (frameProperties != nullptr)
            CFRelease (frameProperties);
        if (status != noErr)
        {
            impl->lastNativeError.store (static_cast<std::int32_t> (status), std::memory_order_relaxed);
            result.result = makeFailure (MediaFoundationVideoError::encoderInputFailed, status,
                                         "VideoToolbox rejected a camera frame (OSStatus "
                                             + std::to_string (static_cast<std::int32_t> (status)) + ")");
            return result;
        }
        (void) VTCompressionSessionCompleteFrames (impl->encoder, frame.pts);
    }

    {
        std::lock_guard<std::mutex> lock (impl->encodedMutex);
        for (auto& accessUnit : impl->encoded)
            impl->pendingAccessUnits.push_back (std::move (accessUnit));
        impl->encoded.clear();
    }

    if (! impl->pendingAccessUnits.empty())
    {
        result.hasAccessUnit = true;
        result.accessUnit = std::move (impl->pendingAccessUnits.front());
        impl->pendingAccessUnits.pop_front();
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

// ---------------------------------------------------------------------------
// Settings validation + error descriptions (shared contract)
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
