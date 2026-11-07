#include "MediaFoundationVideo.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <vector>

int main()
{
    using namespace ninjam::video;

    MediaFoundationVideoCaptureSettings capture;
    assert (capture.isValid());

    capture.width = 1'279; // NV12/H.264 dimensions must be even.
    assert (! capture.isValid());
    capture.width = 1'280;
    capture.height = 720;

    capture.maxEncodedAccessUnitBytes = 4'095;
    assert (! capture.isValid());
    capture.maxEncodedAccessUnitBytes = 4 * 1024 * 1024;
    assert (capture.isValid());

    MediaFoundationH264DecoderSettings decoder;
    assert (decoder.isValid());
    decoder.maxDecodedFrameBytes = 1;
    assert (! decoder.isValid());

    // Completes the public end-of-interval API without touching a camera or
    // creating a hardware decoder. A configured decoder is required before
    // a real drain can begin.
    MediaFoundationH264Decoder unconfiguredDecoder;
    std::vector<DecodedNv12VideoFrame> finalFrames;
    const auto finish = unconfiguredDecoder.finish (finalFrames);
#if defined(_WIN32)
    assert (finish.error == MediaFoundationVideoError::notRunning);
#else
    assert (finish.error == MediaFoundationVideoError::unsupportedPlatform);
#endif

    assert (std::string_view { describeMediaFoundationVideoError (
        MediaFoundationVideoError::h264EncoderUnavailable) }.find ("H.264")
            != std::string_view::npos);

    // This test deliberately does not enumerate or activate a camera, so it
    // remains safe on development machines without camera permission.
    std::cout << "MediaFoundationVideo settings tests passed\n";
    return 0;
}
