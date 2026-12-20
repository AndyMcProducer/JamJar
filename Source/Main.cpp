#include "CompanionEngine.h"
#include "LocalWebServer.h"
#include "NativeGpuCameraPreview.h"
#include "NativeRoomView.h"
#include "WebViewHost.h"

#include <juce_gui_basics/juce_gui_basics.h>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

#include <cmath>
#include <cstdint>
#include <utility>

namespace ninjam
{

class MainComponent final : public juce::Component,
                            private juce::Timer
{
public:
    MainComponent()
        : browser (engine, resourceProviderState),
          nativeView (engine)
    {
        browser.setIntervalVideoFrameProvider ([this] (const std::string& peerId,
                                                       const std::uint64_t generation,
                                                       const std::uint32_t frameIndex)
        {
            const auto frame = engine.getIntervalVideoFrame (peerId, generation, frameIndex);
            if (! frame.has_value())
                return std::optional<WebViewHost::IntervalVideoFrame> {};

            WebViewHost::IntervalVideoFrame result;
            result.generation = frame->generation;
            result.frameIndex = frame->frameIndex;
            result.jpeg = frame->jpeg;
            return std::optional<WebViewHost::IntervalVideoFrame> { std::move (result) };
        });
        browser.setLocalCameraPreviewFrameProvider ([this] (const std::uint64_t generation,
                                                             const std::uint32_t frameIndex)
        {
            const auto frame = engine.getLocalCameraPreviewFrame (generation, frameIndex);
            if (! frame.has_value())
                return std::optional<WebViewHost::LocalCameraPreviewFrame> {};

            WebViewHost::LocalCameraPreviewFrame result;
            result.generation = frame->generation;
            result.frameIndex = frame->frameIndex;
            result.jpeg = frame->jpeg;
            return std::optional<WebViewHost::LocalCameraPreviewFrame> { std::move (result) };
        });
        browser.setRealtimeVideoFrameProvider ([this] (const std::string& peerId,
                                                        const std::uint64_t generation)
        {
            const auto frame = engine.getRealtimeVideoFrame (peerId, generation);
            if (! frame.has_value())
                return std::optional<WebViewHost::RealtimeVideoFrame> {};

            WebViewHost::RealtimeVideoFrame result;
            result.generation = frame->generation;
            result.jpeg = frame->jpeg;
            return std::optional<WebViewHost::RealtimeVideoFrame> { std::move (result) };
        });
        setOpaque (true);

        // The native JUCE room view is the primary UI on every platform. The
        // bundled WebView page stays reachable only via --web for the
        // CDP-based test drivers; there is no in-app switcher.
        const auto parameters = juce::JUCEApplication::getInstance() != nullptr
            ? juce::JUCEApplication::getInstance()->getCommandLineParameters()
            : juce::StringArray {};
        const auto startWithWeb = parameters.contains ("--web");

        // The localhost web server mirrors the WebView2 resource provider and
        // event stream so the same bundle can be opened in any browser (and
        // later embedded by the website). --web-port=N overrides the default.
        auto webPort = 0;
        for (const auto& parameter : parameters)
        {
            if (parameter.startsWith ("--web-port="))
                webPort = juce::jlimit (0, 65535,
                    parameter.fromFirstOccurrenceOf ("=", false, false).getIntValue());
        }
        localWeb = std::make_unique<LocalWebServer> (engine, resourceProviderState, webPort);
        browser.setLocalWebServer (localWeb.get());

        addChildComponent (nativeView);
        addChildComponent (browser);
        nativeView.setBounds (getLocalBounds());
        nativeView.setVisible (! startWithWeb);
        browser.setBounds (getLocalBounds());
        browser.setVisible (startWithWeb);
        resized();

        // This is deliberately a sibling placed after the windowed WebView2
        // component. On Windows it owns a transparent, non-activating child
        // HWND, so D3D11 can present directly above the camera viewport
        // without allowing the WebView to see raw camera frames or losing
        // pointer input to the overlay.
        addChildComponent (gpuPreview);
        gpuPreview.setAlwaysOnTop (true);
        (void) gpuPreview.initialise();
        publishGpuPreviewAvailability();

        setSize (1220, 780);
        startTimerHz (30);
    }

    ~MainComponent() override
    {
        stopTimer();
        hideNativeGpuPreview();

        // The engine owns capture and must return to the bounded JPEG
        // feedback route if the renderer goes away before it does.
        if (gpuPreviewAvailabilityPublished)
            engine.setNativeGpuPreviewAvailable (false);
    }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff0b0e13));
    }

    void resized() override
    {
        auto content = getLocalBounds();
        if (nativeView.isVisible())
            nativeView.setBounds (content);
        else
            browser.setBounds (content);

        // The DOM's ResizeObserver will shortly publish the new CSS
        // viewport. Do not keep a stale native child over a different part
        // of the responsive page while that happens.
        hideNativeGpuPreview();
    }

private:
    static juce::var makeOverlayBoundsRequest (bool visible)
    {
        auto* request = new juce::DynamicObject();
        request->setProperty ("method", "preview.overlayBounds");
        auto* payload = new juce::DynamicObject();
        payload->setProperty ("visible", visible);
        request->setProperty ("payload", juce::var { payload });
        return juce::var { request };
    }

    static double sanitiseOverlayCoordinate (const double value) noexcept
    {
        return std::isfinite (value) ? juce::jlimit (-32768.0, 32768.0, value) : 0.0;
    }

    static double sanitiseOverlayExtent (const double value) noexcept
    {
        return std::isfinite (value) ? juce::jlimit (0.0, 32768.0, value) : 0.0;
    }

    [[nodiscard]] double currentPeerScale() const noexcept
    {
        if (auto* const topLevel = getTopLevelComponent())
            if (auto* const peer = topLevel->getPeer())
                return juce::jlimit (0.25, 8.0,
                                     static_cast<double> (peer->getPlatformScaleFactor()));

        return 1.0;
    }

    void publishGpuPreviewAvailability()
    {
        const auto available = gpuPreview.isHardwareAvailable();
        if (! gpuPreviewAvailabilityPublished || available != gpuPreviewAvailable)
        {
            engine.setNativeGpuPreviewAvailable (available);
            gpuPreviewAvailable = available;
            gpuPreviewAvailabilityPublished = true;
        }
    }

    void hideNativeGpuPreview()
    {
        // The WebView must expose its JPEG safety image whenever the native
        // child is hidden, including the period before a first D3D present.
        engine.setNativeGpuPreviewPresentationActive (false);
        if (! gpuPreviewShowing)
        {
            gpuPreview.clearFrame();
            return;
        }

        gpuPreview.setPreviewVisible (false);
        gpuPreview.clearFrame();
        gpuPreviewShowing = false;
    }

    void timerCallback() override
    {
        if (! browser.isVisible())
            return;

        publishGpuPreviewAvailability();

        if (! gpuPreviewAvailable)
        {
            hideNativeGpuPreview();
            return;
        }

        const auto overlay = engine.getNativeGpuPreviewOverlayBounds();
        const auto frame = engine.getLatestNativeGpuPreviewFrame();
        if (! overlay.visible || frame == nullptr)
        {
            hideNativeGpuPreview();
            return;
        }

        // `getBoundingClientRect()` is in WebView CSS pixels. A CSS pixel is
        // deviceScale physical pixels, while JUCE component bounds are logical
        // pixels and its child HWND is positioned using the peer's scale.
        // Converting through physical pixels keeps the D3D child aligned when
        // either the browser or the JUCE window moves between DPI monitors.
        const auto browserScale = juce::jlimit (0.25, 8.0,
                                                sanitiseOverlayExtent (overlay.deviceScale));
        const auto logicalScale = browserScale / currentPeerScale();
        const auto x = sanitiseOverlayCoordinate (overlay.x) * logicalScale;
        const auto y = sanitiseOverlayCoordinate (overlay.y) * logicalScale;
        const auto width = sanitiseOverlayExtent (overlay.width) * logicalScale;
        const auto height = sanitiseOverlayExtent (overlay.height) * logicalScale;
        const auto bounds = juce::Rectangle<double> (x, y, width, height)
                                .getSmallestIntegerContainer()
                                .getIntersection (getLocalBounds());

        if (bounds.getWidth() < 1 || bounds.getHeight() < 1)
        {
            hideNativeGpuPreview();
            return;
        }

        gpuPreview.setBounds (bounds);
        gpuPreview.toFront (false);
        gpuPreview.setPreviewVisible (true);
        if (! gpuPreview.submitFrame (frame))
        {
            // Do not leave an opaque HWND over the WebView until a real
            // frame has reached the swap chain. The low-rate JPEG preview is
            // still being produced by the capture worker underneath.
            gpuPreview.setPreviewVisible (false);
            gpuPreviewShowing = false;
            engine.setNativeGpuPreviewPresentationActive (false);
            // A Direct3D runtime failure can make the renderer unavailable
            // during submitFrame(). Publish that change immediately rather
            // than waiting for the next UI tick to reveal the JPEG fallback.
            publishGpuPreviewAvailability();
            return;
        }

        gpuPreviewShowing = true;
        engine.setNativeGpuPreviewPresentationActive (true);
    }

    CompanionEngine engine;
    std::shared_ptr<WebViewHost::ResourceProviderState> resourceProviderState {
        std::make_shared<WebViewHost::ResourceProviderState>()
    };
    WebViewHost browser;
    std::unique_ptr<LocalWebServer> localWeb;
    NativeRoomView nativeView;
    NativeGpuCameraPreview gpuPreview;
    bool gpuPreviewAvailable = false;
    bool gpuPreviewAvailabilityPublished = false;
    bool gpuPreviewShowing = false;
};

class MainWindow final : public juce::DocumentWindow
{
public:
    MainWindow()
        : juce::DocumentWindow ("JamJar",
                                juce::Colour::fromRGB (16, 22, 32),
                                juce::DocumentWindow::allButtons)
    {
        setUsingNativeTitleBar (true);
        setResizable (true, true);
        setContentOwned (new MainComponent(), true);
        centreWithSize (1220, 780);
        setVisible (true);
    }

    void closeButtonPressed() override
    {
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }
};

class NinjamCompanionApplication final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override    { return "JamJar"; }
    const juce::String getApplicationVersion() override { return JAMJAR_VERSION_STRING; }
    // A local P2P test needs two independent native peers. Each process owns
    // its own audio engine, signalling connection, and WebView2 profile, so
    // JUCE must not forward a second launch back into the first process.
    bool moreThanOneInstanceAllowed() override          { return true; }

    void initialise (const juce::String& commandLine) override
    {
        juce::ignoreUnused (commandLine);
       #if JUCE_WINDOWS
        // JUCE's WebView2 backend does not handle permission requests, so
        // getUserMedia calls (the VDO.Ninja video tiles used by Sonobus rooms)
        // would be denied silently. This switch auto-accepts camera and
        // microphone capture for content inside this app's WebView only.
        SetEnvironmentVariableA ("WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS",
                                 "--auto-accept-camera-and-microphone-capture");
       #endif
        mainWindow = std::make_unique<MainWindow>();
    }

    void shutdown() override
    {
        mainWindow.reset();
    }

    void systemRequestedQuit() override
    {
        quit();
    }

private:
    std::unique_ptr<MainWindow> mainWindow;
};

} // namespace ninjam

START_JUCE_APPLICATION (ninjam::NinjamCompanionApplication)
