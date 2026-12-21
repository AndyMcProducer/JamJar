#include "AppleJpeg.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

#include <algorithm>
#include <cstring>

namespace ninjam::video
{

bool encodeJpegWithImageIO (const std::uint8_t* pixels,
                            const std::uint32_t width,
                            const std::uint32_t height,
                            const std::size_t bytesPerRow,
                            const bool bgrOrder,
                            const std::uint32_t quality,
                            std::vector<std::uint8_t>& jpeg)
{
    jpeg.clear();
    if (pixels == nullptr || width == 0 || height == 0
        || bytesPerRow < static_cast<std::size_t> (width) * 3u)
        return false;

    // CoreGraphics has no 24-bit BGR layout, so widen to RGBX.
    const auto rgbxRowBytes = static_cast<std::size_t> (width) * 4u;
    std::vector<std::uint8_t> rgbx (rgbxRowBytes * height);
    for (std::uint32_t y = 0; y < height; ++y)
    {
        const auto* source = pixels + static_cast<std::size_t> (y) * bytesPerRow;
        auto* destination = rgbx.data() + static_cast<std::size_t> (y) * rgbxRowBytes;
        for (std::uint32_t x = 0; x < width; ++x)
        {
            destination[0] = bgrOrder ? source[2] : source[0];
            destination[1] = source[1];
            destination[2] = bgrOrder ? source[0] : source[2];
            destination[3] = 255;
            source += 3;
            destination += 4;
        }
    }

    bool ok = false;
    CGColorSpaceRef colourSpace = CGColorSpaceCreateWithName (kCGColorSpaceSRGB);
    CGDataProviderRef provider = CGDataProviderCreateWithData (nullptr, rgbx.data(),
                                                               rgbx.size(), nullptr);
    CGImageRef image = nullptr;
    if (colourSpace != nullptr && provider != nullptr)
        image = CGImageCreate (width, height, 8, 32, rgbxRowBytes, colourSpace,
                               kCGBitmapByteOrderDefault | kCGImageAlphaNoneSkipLast,
                               provider, nullptr, false, kCGRenderingIntentDefault);

    CFMutableDataRef data = CFDataCreateMutable (kCFAllocatorDefault, 0);
    CGImageDestinationRef destination = data != nullptr
        ? CGImageDestinationCreateWithData (data, CFSTR ("public.jpeg"), 1, nullptr)
        : nullptr;

    if (image != nullptr && destination != nullptr)
    {
        const float compression = static_cast<float> (std::clamp<std::uint32_t> (quality, 1, 100))
                                / 100.0f;
        CFNumberRef qualityNumber = CFNumberCreate (kCFAllocatorDefault, kCFNumberFloatType,
                                                    &compression);
        const void* keys[] = { kCGImageDestinationLossyCompressionQuality };
        const void* values[] = { qualityNumber };
        CFDictionaryRef options = CFDictionaryCreate (kCFAllocatorDefault, keys, values, 1,
                                                      &kCFTypeDictionaryKeyCallBacks,
                                                      &kCFTypeDictionaryValueCallBacks);
        CGImageDestinationAddImage (destination, image, options);
        ok = CGImageDestinationFinalize (destination);
        if (options != nullptr)
            CFRelease (options);
        if (qualityNumber != nullptr)
            CFRelease (qualityNumber);
    }

    if (ok && data != nullptr)
    {
        const auto length = static_cast<std::size_t> (CFDataGetLength (data));
        const auto* bytes = CFDataGetBytePtr (data);
        if (length > 0 && bytes != nullptr)
            jpeg.assign (bytes, bytes + length);
        else
            ok = false;
    }

    if (destination != nullptr)
        CFRelease (destination);
    if (data != nullptr)
        CFRelease (data);
    if (image != nullptr)
        CGImageRelease (image);
    if (provider != nullptr)
        CGDataProviderRelease (provider);
    if (colourSpace != nullptr)
        CGColorSpaceRelease (colourSpace);
    return ok;
}

} // namespace ninjam::video
