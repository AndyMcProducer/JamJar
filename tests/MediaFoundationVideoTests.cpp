#include "MediaFoundationVideo.h"

#include <cassert>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <vector>

int main (int argc, char* argv[])
{
    using namespace ninjam::video;

    bool enumerateCameras = false;
    for (int index = 1; index < argc; ++index)
    {
        const std::string_view argument { argv[index] };
        if (argument == "--enumerate-cameras")
        {
            enumerateCameras = true;
            continue;
        }

        std::cerr << "Usage: NINJAMMediaFoundationVideoTests [--enumerate-cameras]\n";
        return 2;
    }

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

    MediaFoundationJpegPreviewSettings preview;
    assert (preview.isValid());
    assert (preview.maxFrameRate == 15);
    preview.maxFrameRate = 0;
    assert (! preview.isValid());
    preview.maxFrameRate = 16;
    assert (! preview.isValid());
    preview.maxFrameRate = 15;
    preview.maxJpegBytes = 4 * 1024 * 1024 + 1;
    assert (! preview.isValid());
    preview.maxJpegBytes = 1 * 1024 * 1024;
    assert (preview.isValid());
    capture.localPreview = preview;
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

    // The default CTest invocation deliberately does not enumerate or
    // activate a camera, so it remains safe on development machines without
    // camera permission.  The explicit probe below exercises discovery only:
    // it does not call IMFActivate::ActivateObject or turn a camera on.
    if (enumerateCameras)
    {
        std::vector<MediaFoundationCameraDevice> cameras;
        const auto enumeration = MediaFoundationH264Capture::enumerateCameraDevices (cameras);
        if (! enumeration)
        {
            std::cerr << "Camera enumeration failed: "
                      << (enumeration.detail.empty()
                              ? describeMediaFoundationVideoError (enumeration.error)
                              : enumeration.detail)
                      << " (HRESULT " << enumeration.nativeError << ")\n";
            return 1;
        }

        std::cout << "Media Foundation enumerated " << cameras.size() << " camera(s)\n";
        for (const auto& camera : cameras)
            std::wcout << L" - " << camera.friendlyName << L"\n";

        if (cameras.empty())
        {
            std::cerr << "No Media Foundation video-capture devices were found.\n";
            return 1;
        }
    }

    std::cout << "MediaFoundationVideo settings tests passed\n";
    return 0;
}
