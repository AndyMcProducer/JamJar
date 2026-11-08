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
    bool enumerateCameraModes = false;
    for (int index = 1; index < argc; ++index)
    {
        const std::string_view argument { argv[index] };
        if (argument == "--enumerate-cameras")
        {
            enumerateCameras = true;
            continue;
        }

        if (argument == "--enumerate-camera-modes")
        {
            enumerateCameraModes = true;
            continue;
        }

        std::cerr << "Usage: NINJAMMediaFoundationVideoTests [--enumerate-cameras] [--enumerate-camera-modes]\n";
        return 2;
    }

    MediaFoundationVideoCaptureSettings capture;
    assert (capture.isValid());

    MediaFoundationVideoCaptureStatus inactiveCapture;
    assert (inactiveCapture.encoderKind == H264EncoderKind::none);
    assert (! inactiveCapture.usingSynchronousEncoder);

    MediaFoundationCameraMode cameraMode { 1'280, 720, 30 };
    assert (cameraMode.isValid());
    cameraMode.width = 1'279; // NV12/H.264 dimensions must be even.
    assert (! cameraMode.isValid());
    cameraMode.width = 1'280;
    cameraMode.frameRate = 121;
    assert (! cameraMode.isValid());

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
    assert (preview.maxFrameRate == 20);
    preview.maxFrameRate = 0;
    assert (! preview.isValid());
    preview.maxFrameRate = 21;
    assert (! preview.isValid());
    preview.maxFrameRate = 20;
    preview.maxJpegBytes = 4 * 1024 * 1024 + 1;
    assert (! preview.isValid());
    preview.maxJpegBytes = 1 * 1024 * 1024;
    assert (preview.isValid());
    capture.localPreview = preview;
    assert (capture.isValid());

    MediaFoundationNv12PreviewSettings nativePreview;
    assert (nativePreview.isValid());
    assert (nativePreview.maxFrameRate == 30);
    nativePreview.maxFrameRate = 31;
    assert (! nativePreview.isValid());
    nativePreview.maxFrameRate = 30;
    nativePreview.maxFrameBytes = 4 * 1024 - 1;
    assert (! nativePreview.isValid());
    nativePreview.maxFrameBytes = 8 * 1024 * 1024;
    assert (nativePreview.isValid());
    capture.nativePreview = nativePreview;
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
    if (enumerateCameras || enumerateCameraModes)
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

        // This is deliberately opt-in because querying modes activates the
        // selected camera briefly to test the exact NV12 source-reader path
        // used by JamJar. It reads no samples and shuts the source down before
        // returning, but remains a hardware diagnostic rather than CTest.
        if (enumerateCameraModes)
        {
            std::vector<MediaFoundationCameraMode> modes;
            const auto modeEnumeration = MediaFoundationH264Capture::enumerateCameraModes (
                cameras.front().symbolicLink, modes);
            if (! modeEnumeration)
            {
                std::cerr << "Camera format query failed: "
                          << (modeEnumeration.detail.empty()
                                  ? describeMediaFoundationVideoError (modeEnumeration.error)
                                  : modeEnumeration.detail)
                          << " (HRESULT " << modeEnumeration.nativeError << ")\n";
                return 1;
            }

            std::cout << "Media Foundation verified " << modes.size()
                      << " JamJar camera mode(s)\n";
            for (const auto& mode : modes)
                std::cout << " - " << mode.width << "x" << mode.height
                          << " @ " << mode.frameRate << " fps\n";

            if (modes.empty())
            {
                std::cerr << "No compatible camera modes were found.\n";
                return 1;
            }
        }
    }

    std::cout << "MediaFoundationVideo settings tests passed\n";
    return 0;
}
