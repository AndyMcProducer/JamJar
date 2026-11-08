#include "CompanionEngine.h"
#include "WebViewHost.h"

#include <juce_gui_basics/juce_gui_basics.h>

#include <cstdint>
#include <utility>

namespace ninjam
{

class MainComponent final : public juce::Component
{
public:
    MainComponent()
        : browser (engine)
    {
        browser.setIntervalVideoFrameProvider ([this] (const std::uint64_t generation,
                                                       const std::uint32_t frameIndex)
        {
            const auto frame = engine.getIntervalVideoFrame (generation, frameIndex);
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
        setOpaque (true);
        addAndMakeVisible (browser);
        setSize (1220, 780);
    }

    void resized() override
    {
        browser.setBounds (getLocalBounds());
    }

private:
    CompanionEngine engine;
    WebViewHost browser;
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
    const juce::String getApplicationVersion() override { return "0.1.0"; }
    // A local P2P test needs two independent native peers. Each process owns
    // its own audio engine, signalling connection, and WebView2 profile, so
    // JUCE must not forward a second launch back into the first process.
    bool moreThanOneInstanceAllowed() override          { return true; }

    void initialise (const juce::String& commandLine) override
    {
        juce::ignoreUnused (commandLine);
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
