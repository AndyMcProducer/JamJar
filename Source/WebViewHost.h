#pragma once

#include "CompanionEngine.h"

#include <juce_gui_extra/juce_gui_extra.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace ninjam
{

class WebViewHost final : public juce::WebBrowserComponent,
                          private juce::Timer
{
public:
    // A native decoder/presenter can publish a completed interval frame here
    // without granting the page filesystem, camera, or network access. `jpeg`
    // is copied into WebView2's custom resource response, so the callback
    // must return a complete immutable frame rather than borrowed storage.
    struct IntervalVideoFrame
    {
        std::uint64_t generation = 0;
        std::uint32_t frameIndex = 0;
        std::vector<std::uint8_t> jpeg;
    };

    using IntervalVideoFrameProvider = std::function<std::optional<IntervalVideoFrame>(
        std::uint64_t generation,
        std::uint32_t frameIndex)>;

    explicit WebViewHost (CompanionEngine& engine);
    ~WebViewHost() override;

    // Thread-safe. The provider may be called by the WebView resource thread,
    // so it must return promptly and synchronize with its native producer.
    // The sole route exposed to it is interval-video/frame.jpg?g=<generation>&f=<index>.
    void setIntervalVideoFrameProvider (IntervalVideoFrameProvider provider);

private:
    struct ResourceProviderState;

    WebViewHost (CompanionEngine& engine,
                 std::shared_ptr<ResourceProviderState> resourceProviderState);

    static juce::WebBrowserComponent::Options makeOptions (
        CompanionEngine& engine,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static std::optional<juce::WebBrowserComponent::Resource> resourceForPath (
        const juce::String& path,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static std::optional<juce::WebBrowserComponent::Resource> intervalVideoResourceForPath (
        const juce::String& query,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static juce::String mimeTypeFor (const juce::String& path);

    void timerCallback() override;
    void publishState();
    bool pageAboutToLoad (const juce::String& newURL) override;
    void pageFinishedLoading (const juce::String& url) override;
    void newWindowAttemptingToLoad (const juce::String& newURL) override;

    CompanionEngine& engine;
    std::shared_ptr<ResourceProviderState> resourceProviderState;
    std::uint64_t lastPublishedIntervalVideoGeneration = 0;
    std::uint64_t lastPublishedHardwareRevision = 0;
    std::int64_t lastHardwareCatalogPublishMilliseconds = 0;
};

} // namespace ninjam
