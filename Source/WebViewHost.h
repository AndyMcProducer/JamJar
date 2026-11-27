#pragma once

#include "CompanionEngine.h"

#include <juce_gui_extra/juce_gui_extra.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace ninjam
{

class LocalWebServer;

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
        const std::string& peerId,
        std::uint64_t generation,
        std::uint32_t frameIndex)>;

    // Current local-camera feedback has the same immutable JPEG handoff
    // shape, but a distinct route. It is intentionally never a WebView
    // MediaStream and is not timed as delayed interval playout.
    struct LocalCameraPreviewFrame
    {
        std::uint64_t generation = 0;
        std::uint32_t frameIndex = 0;
        std::vector<std::uint8_t> jpeg;
    };

    using LocalCameraPreviewFrameProvider = std::function<std::optional<LocalCameraPreviewFrame>(
        std::uint64_t generation,
        std::uint32_t frameIndex)>;

    struct RealtimeVideoFrame
    {
        std::uint64_t generation = 0;
        std::vector<std::uint8_t> jpeg;
    };

    using RealtimeVideoFrameProvider = std::function<std::optional<RealtimeVideoFrame>(
        const std::string& peerId,
        std::uint64_t generation)>;

    // Shared between the WebView2 resource provider and the localhost HTTP
    // server so both surfaces expose identical frame routes and validation.
    struct ResourceProviderState
    {
        std::mutex mutex;
        IntervalVideoFrameProvider intervalVideoFrameProvider;
        LocalCameraPreviewFrameProvider localCameraPreviewFrameProvider;
        RealtimeVideoFrameProvider realtimeVideoFrameProvider;
    };

    explicit WebViewHost (CompanionEngine& engine);
    WebViewHost (CompanionEngine& engine,
                 std::shared_ptr<ResourceProviderState> resourceProviderState);
    ~WebViewHost() override;

    // Thread-safe. The provider may be called by the WebView resource thread,
    // so it must return promptly and synchronize with its native producer.
    // The sole route exposed to it is interval-video/frame.jpg?g=<generation>&f=<index>.
    void setIntervalVideoFrameProvider (IntervalVideoFrameProvider provider);
    // The sole route exposed to this provider is local-video/frame.jpg?g=<generation>&f=0.
    void setLocalCameraPreviewFrameProvider (LocalCameraPreviewFrameProvider provider);
    // The sole route exposed to this provider is realtime-video/frame.jpg?g=<generation>.
    void setRealtimeVideoFrameProvider (RealtimeVideoFrameProvider provider);

    // Events are mirrored to the localhost web server (when one is attached)
    // so the same page bundle works when served over plain HTTP.
    void setLocalWebServer (LocalWebServer* server) noexcept;

    // Resolves a bundle path (optionally with a query string) using the exact
    // rules the WebView2 resource provider applies. Used by LocalWebServer.
    static std::optional<juce::WebBrowserComponent::Resource> resourceForPath (
        const juce::String& path,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);

private:
    static juce::WebBrowserComponent::Options makeOptions (
        CompanionEngine& engine,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static std::optional<juce::WebBrowserComponent::Resource> intervalVideoResourceForPath (
        const juce::String& query,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static std::optional<juce::WebBrowserComponent::Resource> localCameraPreviewResourceForPath (
        const juce::String& query,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static std::optional<juce::WebBrowserComponent::Resource> realtimeVideoResourceForPath (
        const juce::String& query,
        const std::shared_ptr<ResourceProviderState>& resourceProviderState);
    static juce::String mimeTypeFor (const juce::String& path);

    void timerCallback() override;
    void publishState();
    void emitNativeEvent (const juce::String& type, const juce::var& payload);
    bool pageAboutToLoad (const juce::String& newURL) override;
    void pageFinishedLoading (const juce::String& url) override;
    void newWindowAttemptingToLoad (const juce::String& newURL) override;

    CompanionEngine& engine;
    std::shared_ptr<ResourceProviderState> resourceProviderState;
    LocalWebServer* localWebServer = nullptr;
    std::uint64_t lastPublishedIntervalVideoGeneration = 0;
    std::uint64_t lastPublishedLocalCameraPreviewGeneration = 0;
    std::uint64_t lastPublishedRealtimeVideoGeneration = 0;
    std::uint64_t lastPublishedHardwareRevision = 0;
    std::int64_t lastHardwareCatalogPublishMilliseconds = 0;
};

} // namespace ninjam
