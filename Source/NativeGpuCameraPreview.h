#pragma once

#include "MediaFoundationVideo.h"

#include <juce_gui_extra/juce_gui_extra.h>

#include <memory>

namespace ninjam
{

#if JUCE_WINDOWS
using NativeGpuCameraPreviewBase = juce::HWNDComponent;
#else
using NativeGpuCameraPreviewBase = juce::Component;
#endif

// A Windows-only presentation surface for the local camera. It deliberately
// receives already-owned NV12 snapshots from the capture worker via the JUCE
// message thread; it never opens a camera, encodes video, or participates in
// NINJAM interval timing. If D3D11 is unavailable, callers leave the existing
// WebView JPEG preview visible instead.
class NativeGpuCameraPreview final : public NativeGpuCameraPreviewBase
{
public:
    NativeGpuCameraPreview();
    ~NativeGpuCameraPreview() override;

    // Creates an HWND hosted by this component and a hardware-only D3D11
    // device. WARP is deliberately not used: a failed hardware probe is a
    // signal to use the bounded JPEG fallback.
    [[nodiscard]] bool initialise();
    [[nodiscard]] bool isHardwareAvailable() const noexcept;
    [[nodiscard]] juce::String getDetail() const;

    // Message-thread only. The newest frame replaces the previous one; there
    // is no preview queue, so presentation can never stall camera capture.
    // Returns true only when the D3D child has successfully queued a present
    // for this frame, allowing Main to keep the JPEG safety preview visible
    // until the overlay is genuinely ready.
    [[nodiscard]] bool submitFrame (
        std::shared_ptr<const video::MediaFoundationNv12PreviewFrame> frame);
    void clearFrame();
    void setPreviewVisible (bool shouldBeVisible);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (NativeGpuCameraPreview)
};

} // namespace ninjam
