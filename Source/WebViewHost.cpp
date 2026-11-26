#include "WebViewHost.h"

#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace ninjam
{

struct WebViewHost::ResourceProviderState
{
    std::mutex mutex;
    IntervalVideoFrameProvider intervalVideoFrameProvider;
    LocalCameraPreviewFrameProvider localCameraPreviewFrameProvider;
    RealtimeVideoFrameProvider realtimeVideoFrameProvider;
};

namespace
{

constexpr auto commandEventId = "ninjam-command";
constexpr auto nativeEventId = "ninjam-event";
constexpr auto intervalVideoResourcePath = "interval-video/frame.jpg";
constexpr auto localCameraPreviewResourcePath = "local-video/frame.jpg";
constexpr auto realtimeVideoResourcePath = "realtime-video/frame.jpg";
constexpr std::size_t maxIntervalVideoBytes = 4U * 1024U * 1024U;
constexpr std::size_t maxLocalCameraPreviewBytes = 1U * 1024U * 1024U;
constexpr std::size_t maxRealtimeVideoBytes = 4U * 1024U * 1024U;

juce::var makeObject()
{
    return juce::var { new juce::DynamicObject() };
}

juce::DynamicObject& objectFor (juce::var& value)
{
    jassert (value.getDynamicObject() != nullptr);
    return *value.getDynamicObject();
}

juce::var makeEvent (const juce::String& type, const juce::var& payload)
{
    auto event = makeObject();
    objectFor (event).setProperty ("type", type);
    objectFor (event).setProperty ("payload", payload);
    return event;
}

std::optional<juce::WebBrowserComponent::Resource> resourceFromFile (const juce::File& file,
                                                                       const juce::String& mimeType)
{
    juce::MemoryBlock data;

    if (! file.loadFileAsData (data))
        return std::nullopt;

    juce::WebBrowserComponent::Resource resource;
    resource.data.resize (data.getSize());

    if (data.getSize() != 0)
        std::memcpy (resource.data.data(), data.getData(), data.getSize());

    resource.mimeType = mimeType;
    return resource;
}

std::optional<juce::WebBrowserComponent::Resource> fallbackPage()
{
    constexpr auto html = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>JamJar</title>
<style>body{margin:0;background:#111722;color:#e8eef6;font:16px/1.5 system-ui;padding:40px}code{color:#82f0b0}</style>
</head><body><h1>JamJar is running</h1>
<p>The native ASIO/WebRTC companion started, but its bundled web UI was not found.</p>
<p>Build or copy <code>web/index.html</code> beside the executable, then restart.</p></body></html>)HTML";

    juce::WebBrowserComponent::Resource resource;
    resource.data.resize (std::strlen (html));
    std::memcpy (resource.data.data(), html, resource.data.size());
    resource.mimeType = "text/html; charset=utf-8";
    return resource;
}

juce::File executableWebRoot()
{
    return juce::File::getSpecialLocation (juce::File::currentExecutableFile)
        .getParentDirectory()
        .getChildFile ("web");
}

juce::File sourceWebRoot()
{
#if defined(NINJAM_WEB_SOURCE_DIR)
    return juce::File { juce::String { NINJAM_WEB_SOURCE_DIR } };
#else
    return {};
#endif
}

juce::File webView2UserDataDirectory()
{
    auto directory = juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                         .getChildFile ("JamJar")
                         .getChildFile ("WebView2");

   #if JUCE_WINDOWS
    // WebView2 holds an exclusive lock on a user-data folder. A per-process
    // profile lets two local companion instances run side by side for P2P
    // testing, while a reused PID remains safe once its previous process has
    // exited and released that lock.
    directory = directory.getChildFile ("instance-"
                                        + juce::String (static_cast<juce::int64> (::GetCurrentProcessId())));
   #endif

    return directory;
}

const juce::DynamicObject* childObject (const juce::DynamicObject& parent, const char* property)
{
    return parent.getProperty (property).getDynamicObject();
}

struct IntervalVideoFrameRequest
{
    std::string peerId;
    std::uint64_t generation = 0;
    std::uint32_t frameIndex = 0;
};

std::optional<std::string> parsePeerIdQueryValue (const std::string_view text)
{
    // The page sends encodeURIComponent(peerId). Reject anything that does
    // not decode to a bounded network identifier before it reaches the
    // presenter map.
    if (text.empty() || text.size() > 384)
        return std::nullopt;

    const auto decoded = juce::URL::removeEscapeChars (
        juce::String::fromUTF8 (text.data(), static_cast<int> (text.size())));
    const auto peerId = decoded.toStdString();
    if (peerId.empty() || peerId.size() > 128)
        return std::nullopt;
    for (const char c : peerId)
    {
        const auto lower = static_cast<char> (c >= 'A' && c <= 'Z' ? c + 32 : c);
        const bool ok = (lower >= 'a' && lower <= 'z') || (c >= '0' && c <= '9')
                     || c == '-' || c == '_' || c == '.' || c == ':';
        if (! ok)
            return std::nullopt;
    }
    return peerId;
}

std::optional<std::uint64_t> parseUnsignedQueryValue (const std::string_view text)
{
    if (text.empty())
        return std::nullopt;

    std::uint64_t value = 0;
    const auto parsed = std::from_chars (text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc {} || parsed.ptr != text.data() + text.size())
        return std::nullopt;
    return value;
}

std::optional<IntervalVideoFrameRequest> parseIntervalVideoFrameRequest (const juce::String& query)
{
    const auto text = query.toStdString();
    constexpr auto peerPrefix = "?p=";
    constexpr std::size_t peerPrefixLength = 3;
    constexpr auto generationSeparator = "&g=";
    constexpr std::size_t generationSeparatorLength = 3;
    constexpr auto frameSeparator = "&f=";
    constexpr std::size_t frameSeparatorLength = 3;

    if (text.size() <= peerPrefixLength || text.rfind (peerPrefix, 0) != 0)
        return std::nullopt;

    const auto generationAt = text.find (generationSeparator, peerPrefixLength);
    const auto frameAt = generationAt == std::string::npos
        ? std::string::npos
        : text.find (frameSeparator, generationAt + generationSeparatorLength);
    if (generationAt == std::string::npos || frameAt == std::string::npos)
        return std::nullopt;

    const auto peerId = parsePeerIdQueryValue (
        std::string_view { text }.substr (peerPrefixLength, generationAt - peerPrefixLength));
    const auto generation = parseUnsignedQueryValue (
        std::string_view { text }.substr (generationAt + generationSeparatorLength,
                                          frameAt - generationAt - generationSeparatorLength));
    const auto frame = parseUnsignedQueryValue (
        std::string_view { text }.substr (frameAt + frameSeparatorLength));
    if (! peerId.has_value() || ! generation.has_value() || ! frame.has_value()
        || *generation == 0 || *frame > 239)
        return std::nullopt;

    return IntervalVideoFrameRequest { *peerId, *generation, static_cast<std::uint32_t> (*frame) };
}

struct RealtimeVideoFrameRequest
{
    std::string peerId;
    std::uint64_t generation = 0;
};

std::optional<IntervalVideoFrameRequest> parseLocalPreviewFrameRequest (const juce::String& query)
{
    const auto text = query.toStdString();
    constexpr auto prefix = "?g=";
    constexpr std::size_t prefixLength = 3;
    constexpr auto frameSeparator = "&f=";
    constexpr std::size_t frameSeparatorLength = 3;

    if (text.size() <= prefixLength || text.rfind (prefix, 0) != 0)
        return std::nullopt;

    const auto separator = text.find (frameSeparator, prefixLength);
    if (separator == std::string::npos)
        return std::nullopt;

    const auto generation = parseUnsignedQueryValue (
        std::string_view { text }.substr (prefixLength, separator - prefixLength));
    const auto frame = parseUnsignedQueryValue (
        std::string_view { text }.substr (separator + frameSeparatorLength));
    if (! generation.has_value() || ! frame.has_value() || *generation == 0
        || *frame > 239)
        return std::nullopt;

    return IntervalVideoFrameRequest { {}, *generation, static_cast<std::uint32_t> (*frame) };
}

std::optional<RealtimeVideoFrameRequest> parseRealtimeVideoFrameRequest (const juce::String& query)
{
    const auto text = query.toStdString();
    constexpr auto peerPrefix = "?p=";
    constexpr std::size_t peerPrefixLength = 3;
    constexpr auto generationSeparator = "&g=";
    constexpr std::size_t generationSeparatorLength = 3;

    if (text.size() <= peerPrefixLength || text.rfind (peerPrefix, 0) != 0)
        return std::nullopt;

    const auto generationAt = text.find (generationSeparator, peerPrefixLength);
    if (generationAt == std::string::npos)
        return std::nullopt;

    const auto peerId = parsePeerIdQueryValue (
        std::string_view { text }.substr (peerPrefixLength, generationAt - peerPrefixLength));
    const auto generation = parseUnsignedQueryValue (
        std::string_view { text }.substr (generationAt + generationSeparatorLength));
    if (! peerId.has_value() || ! generation.has_value() || *generation == 0)
        return std::nullopt;

    return RealtimeVideoFrameRequest { *peerId, *generation };
}

bool looksLikeCompleteJpeg (const std::vector<std::uint8_t>& bytes)
{
    return bytes.size() >= 4
        && bytes.front() == 0xff
        && bytes[1] == 0xd8
        && bytes[bytes.size() - 2] == 0xff
        && bytes.back() == 0xd9;
}

} // namespace

WebViewHost::WebViewHost (CompanionEngine& engineIn)
    : WebViewHost (engineIn, std::make_shared<ResourceProviderState>())
{
}

WebViewHost::WebViewHost (CompanionEngine& engineIn,
                          std::shared_ptr<ResourceProviderState> resourceProviderStateIn)
    : juce::WebBrowserComponent (makeOptions (engineIn, resourceProviderStateIn)),
      engine (engineIn),
      resourceProviderState (std::move (resourceProviderStateIn))
{
    // Native camera preview is capped at 20 fps. Poll a little faster so a
    // newly published JPEG generation is not held back by this UI timer.
    startTimerHz (30);
    goToURL (juce::WebBrowserComponent::getResourceProviderRoot());
}

WebViewHost::~WebViewHost()
{
    stopTimer();

    if (resourceProviderState != nullptr)
    {
        const std::lock_guard lock (resourceProviderState->mutex);
        resourceProviderState->intervalVideoFrameProvider = {};
        resourceProviderState->localCameraPreviewFrameProvider = {};
        resourceProviderState->realtimeVideoFrameProvider = {};
    }
}

void WebViewHost::setIntervalVideoFrameProvider (IntervalVideoFrameProvider provider)
{
    if (resourceProviderState == nullptr)
        return;

    const std::lock_guard lock (resourceProviderState->mutex);
    resourceProviderState->intervalVideoFrameProvider = std::move (provider);
}

void WebViewHost::setLocalCameraPreviewFrameProvider (LocalCameraPreviewFrameProvider provider)
{
    if (resourceProviderState == nullptr)
        return;

    const std::lock_guard lock (resourceProviderState->mutex);
    resourceProviderState->localCameraPreviewFrameProvider = std::move (provider);
}

void WebViewHost::setRealtimeVideoFrameProvider (RealtimeVideoFrameProvider provider)
{
    if (resourceProviderState == nullptr)
        return;

    const std::lock_guard lock (resourceProviderState->mutex);
    resourceProviderState->realtimeVideoFrameProvider = std::move (provider);
}

juce::WebBrowserComponent::Options WebViewHost::makeOptions (
    CompanionEngine& engine,
    const std::shared_ptr<ResourceProviderState>& resourceProviderState)
{
    const auto userDataDirectory = webView2UserDataDirectory();

    const auto webView2Options = juce::WebBrowserComponent::Options::WinWebView2 {}
                                     .withUserDataFolder (userDataDirectory)
                                     .withStatusBarDisabled()
                                     .withBuiltInErrorPageDisabled()
                                     .withBackgroundColour (juce::Colour::fromRGB (16, 22, 32));

    // The UI is written against window.ninjamNative. JUCE injects this adapter
    // before page resources load, so the web bundle never needs direct access
    // to WebView2 or to native audio/network resources.
    constexpr auto bridgeScript = R"JS((function installNinjamNativeBridge () {
  // On some WebView2 starts the user script is evaluated a fraction before
  // JUCE installs its backend object. Retry rather than falling back to raw
  // chrome.webview messages, which bypass the validated JUCE event bridge.
  if (!window.__JUCE__ || !window.__JUCE__.backend) {
    window.setTimeout(installNinjamNativeBridge, 0);
    return;
  }
  var backend = window.__JUCE__.backend;
  var nextRequestId = 1;
  var pendingRequests = Object.create(null);

  // JUCE native functions are Promise based. Keeping the small adapter here
  // avoids exposing the generic JUCE helper module to the application page,
  // while allowing device enumeration and hardware-start errors to reach the
  // page that initiated the action.
  backend.addEventListener('__juce__complete', function (event) {
    if (!event || !Object.prototype.hasOwnProperty.call(pendingRequests, event.promiseId)) {
      return;
    }

    var resolve = pendingRequests[event.promiseId];
    delete pendingRequests[event.promiseId];
    resolve(event.result || { ok: false, error: 'The native companion returned an empty response.' });
  });

  function request(command, payload) {
    return new Promise(function (resolve) {
      var requestId = nextRequestId++;
      pendingRequests[requestId] = resolve;
      backend.emitEvent('__juce__invoke', {
        name: 'ninjamDispatch',
        params: [{ method: command, payload: payload || {} }],
        resultId: requestId
      });
    });
  }

  window.ninjamNative = {
    // Retain the original one-way surface for existing room/mix controls.
    // A caller that needs the command result can use request() below.
    send: function (command, payload) {
      return request(command, payload);
    },
    request: request
  };
  window.__JUCE__.backend.addEventListener('ninjam-event', function (event) {
    if (!event || !event.type || !window.NinjamCompanion ||
        typeof window.NinjamCompanion.receive !== 'function') return;
    window.NinjamCompanion.receive(event.type, event.payload || {});
  });
}()));)JS";

    return juce::WebBrowserComponent::Options {}
        .withBackend (juce::WebBrowserComponent::Options::Backend::webview2)
        .withKeepPageLoadedWhenBrowserIsHidden()
        .withNativeIntegrationEnabled()
        .withWinWebView2Options (webView2Options)
        .withResourceProvider ([resourceProviderState] (const juce::String& path)
        {
            return resourceForPath (path, resourceProviderState);
        })
        .withNativeFunction ("ninjamDispatch", [&engine] (const juce::Array<juce::var>& arguments,
                                                          juce::WebBrowserComponent::NativeFunctionCompletion complete)
        {
            if (arguments.size() != 1)
            {
                auto response = makeObject();
                auto& object = objectFor (response);
                object.setProperty ("ok", false);
                object.setProperty ("error", "A native command requires exactly one request object.");
                complete (response);
                return;
            }

            complete (engine.dispatch (arguments[0]));
        })
        .withEventListener (commandEventId, [&engine] (juce::var request)
        {
            // JUCE invokes native event listeners on its message thread. The
            // engine only mutates command state here; its audio callback reads
            // a small atomic control surface and remains independent.
            engine.dispatch (request);
        })
        .withUserScript (bridgeScript);
}

std::optional<juce::WebBrowserComponent::Resource> WebViewHost::resourceForPath (
    const juce::String& requestedPath,
    const std::shared_ptr<ResourceProviderState>& resourceProviderState)
{
    auto path = requestedPath;

    const auto queryIndex = path.indexOfChar ('?');
    const auto query = queryIndex >= 0 ? path.substring (queryIndex) : juce::String {};

    if (queryIndex >= 0)
        path = path.substring (0, queryIndex);

    if (path.isEmpty() || path == "/")
        path = "index.html";

    while (path.startsWithChar ('/'))
        path = path.substring (1);

    // The resource provider is an application privilege boundary. Only files
    // from our own bundle are permitted, plus two validated native JPEG
    // routes. No local traversal, network URL, or arbitrary extension can
    // reach this provider.
    if (path.isEmpty() || path.contains ("..") || path.containsChar (':')
        || path.containsChar ('\\') || path.containsChar ('#'))
        return std::nullopt;

    if (path == intervalVideoResourcePath)
        return intervalVideoResourceForPath (query, resourceProviderState);

    if (path == localCameraPreviewResourcePath)
        return localCameraPreviewResourceForPath (query, resourceProviderState);

    if (path == realtimeVideoResourcePath)
        return realtimeVideoResourceForPath (query, resourceProviderState);

    // Web assets in this bundle do not need query parameters. Rejecting them
    // makes the dynamic image route the only cache-busting URL surface.
    if (query.isNotEmpty())
        return std::nullopt;

    const auto resourceFromRoot = [&] (const juce::File& root)
        -> std::optional<juce::WebBrowserComponent::Resource>
    {
        const auto candidate = root.getChildFile (path);
        return candidate.existsAsFile() ? resourceFromFile (candidate, mimeTypeFor (path))
                                        : std::nullopt;
    };

   #if JUCE_DEBUG
    // During a local debug run, prefer the workspace bundle. It makes an
    // updated UI available on the next new WebView without relying on a
    // relink solely to copy assets beside a locked test executable.
    if (const auto resource = resourceFromRoot (sourceWebRoot()))
        return resource;
   #endif

    if (const auto resource = resourceFromRoot (executableWebRoot()))
        return resource;

   #if ! JUCE_DEBUG
    if (const auto resource = resourceFromRoot (sourceWebRoot()))
        return resource;
   #endif

    return path == "index.html" ? fallbackPage() : std::nullopt;
}

std::optional<juce::WebBrowserComponent::Resource> WebViewHost::intervalVideoResourceForPath (
    const juce::String& query,
    const std::shared_ptr<ResourceProviderState>& resourceProviderState)
{
    const auto request = parseIntervalVideoFrameRequest (query);

    if (! request.has_value() || resourceProviderState == nullptr)
        return std::nullopt;

    IntervalVideoFrameProvider provider;

    {
        const std::lock_guard lock (resourceProviderState->mutex);
        provider = resourceProviderState->intervalVideoFrameProvider;
    }

    if (! provider)
        return std::nullopt;

    std::optional<IntervalVideoFrame> frame;

    try
    {
        frame = provider (request->peerId, request->generation, request->frameIndex);
    }
    catch (...)
    {
        // A native presentation fault must not turn into a WebView process
        // fault. The page will retain its truthful waiting surface instead.
        return std::nullopt;
    }

    if (! frame.has_value()
        || frame->generation != request->generation
        || frame->frameIndex != request->frameIndex
        || frame->jpeg.size() > maxIntervalVideoBytes
        || ! looksLikeCompleteJpeg (frame->jpeg))
        return std::nullopt;

    juce::WebBrowserComponent::Resource resource;
    resource.data.resize (frame->jpeg.size());
    std::memcpy (resource.data.data(), frame->jpeg.data(), frame->jpeg.size());
    resource.mimeType = "image/jpeg";
    return resource;
}

std::optional<juce::WebBrowserComponent::Resource> WebViewHost::localCameraPreviewResourceForPath (
    const juce::String& query,
    const std::shared_ptr<ResourceProviderState>& resourceProviderState)
{
    const auto request = parseLocalPreviewFrameRequest (query);
    if (! request.has_value() || request->frameIndex != 0 || resourceProviderState == nullptr)
        return std::nullopt;

    LocalCameraPreviewFrameProvider provider;
    {
        const std::lock_guard lock (resourceProviderState->mutex);
        provider = resourceProviderState->localCameraPreviewFrameProvider;
    }

    if (! provider)
        return std::nullopt;

    std::optional<LocalCameraPreviewFrame> frame;
    try
    {
        frame = provider (request->generation, request->frameIndex);
    }
    catch (...)
    {
        // A preview fault must remain a missing image rather than propagating
        // into WebView2. Camera capture continues independently.
        return std::nullopt;
    }

    if (! frame.has_value()
        || frame->generation != request->generation
        || frame->frameIndex != 0
        || frame->jpeg.size() > maxLocalCameraPreviewBytes
        || ! looksLikeCompleteJpeg (frame->jpeg))
        return std::nullopt;

    juce::WebBrowserComponent::Resource resource;
    resource.data.resize (frame->jpeg.size());
    std::memcpy (resource.data.data(), frame->jpeg.data(), frame->jpeg.size());
    resource.mimeType = "image/jpeg";
    return resource;
}

std::optional<juce::WebBrowserComponent::Resource> WebViewHost::realtimeVideoResourceForPath (
    const juce::String& query,
    const std::shared_ptr<ResourceProviderState>& resourceProviderState)
{
    const auto request = parseRealtimeVideoFrameRequest (query);
    if (! request.has_value() || request->generation == 0 || resourceProviderState == nullptr)
        return std::nullopt;

    RealtimeVideoFrameProvider provider;
    {
        const std::lock_guard lock (resourceProviderState->mutex);
        provider = resourceProviderState->realtimeVideoFrameProvider;
    }
    if (! provider)
        return std::nullopt;

    const auto frame = provider (request->peerId, request->generation);
    // As with the interval route the generation is a cache-buster, but the
    // realtime presenter only keeps the newest snapshot per peer: accept any
    // returned frame rather than demanding an exact generation match.
    if (! frame.has_value()
        || frame->jpeg.size() > maxRealtimeVideoBytes || ! looksLikeCompleteJpeg (frame->jpeg))
        return std::nullopt;

    juce::WebBrowserComponent::Resource resource;
    resource.data.resize (frame->jpeg.size());
    std::memcpy (resource.data.data(), frame->jpeg.data(), frame->jpeg.size());
    resource.mimeType = "image/jpeg";
    return resource;
}

juce::String WebViewHost::mimeTypeFor (const juce::String& path)
{
    auto fileName = path.fromFirstOccurrenceOf ("?", false, false)
                        .fromFirstOccurrenceOf ("#", false, false)
                        .fromLastOccurrenceOf ("/", false, false);
    const auto dot = fileName.lastIndexOfChar ('.');
    const auto extension = dot >= 0 ? fileName.substring (dot).toLowerCase()
                                    : juce::String {};

    if (extension == ".html" || extension == ".htm") return "text/html; charset=utf-8";
    if (extension == ".js" || extension == ".mjs")   return "text/javascript; charset=utf-8";
    if (extension == ".css")                            return "text/css; charset=utf-8";
    if (extension == ".json")                           return "application/json; charset=utf-8";
    if (extension == ".svg")                            return "image/svg+xml";
    if (extension == ".png")                            return "image/png";
    if (extension == ".jpg" || extension == ".jpeg")  return "image/jpeg";
    if (extension == ".webp")                           return "image/webp";
    if (extension == ".woff2")                          return "font/woff2";
    return "application/octet-stream";
}

void WebViewHost::timerCallback()
{
    publishState();
}

void WebViewHost::publishState()
{
    const auto state = engine.getState();
    const auto* root = state.getDynamicObject();

    if (root == nullptr)
        return;

    const auto* nativeVideo = childObject (*root, "video");
    const auto* nativeTransport = childObject (*root, "transport");
    const auto* nativeMedia = childObject (*root, "media");

    // Device discovery is native-owned and can happen before a WebView2
    // document has installed its request/reply helper. Publish the cached
    // catalogue through the same state channel that already drives room,
    // meter, and capture state. Repeating it at a low rate prevents a missed
    // first-navigation event from leaving every selector disabled forever.
    const auto hardwareState = root->getProperty ("hardware");
    if (const auto* hardware = hardwareState.getDynamicObject())
    {
        const auto revisionValue = static_cast<juce::int64> (hardware->getProperty ("revision"));
        const auto revision = revisionValue > 0 ? static_cast<std::uint64_t> (revisionValue) : 0;
        const auto nowMilliseconds = juce::Time::getCurrentTime().toMilliseconds();
        constexpr auto republishIntervalMilliseconds = 1'000;

        if (revision != lastPublishedHardwareRevision
            || nowMilliseconds - lastHardwareCatalogPublishMilliseconds
                   >= republishIntervalMilliseconds)
        {
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("hardware", hardwareState));
            lastPublishedHardwareRevision = revision;
            lastHardwareCatalogPublishMilliseconds = nowMilliseconds;
        }
    }

    if (const auto* room = childObject (*root, "room"))
    {
        auto payload = makeObject();
        auto& object = objectFor (payload);
        object.setProperty ("room", room->getProperty ("id"));
        object.setProperty ("kind", room->getProperty ("kind"));
        object.setProperty ("hangout", room->getProperty ("hangout"));
        object.setProperty ("mode", room->getProperty ("mode"));
        // Keep the WebView's presence display tied to the native signalling
        // state. A submitted join command is not the same thing as actually
        // being accepted into a room.
        object.setProperty ("joined", room->getProperty ("connected"));
        object.setProperty ("joinRequested", room->getProperty ("joinRequested"));
        object.setProperty ("connected", room->getProperty ("connected"));
        object.setProperty ("peerId", room->getProperty ("peerId"));
        object.setProperty ("hostPeerId", room->getProperty ("hostPeerId"));
        object.setProperty ("peerCount", room->getProperty ("peerCount"));
        object.setProperty ("peers", room->getProperty ("peers"));
        object.setProperty ("peerConnectionCount", nativeTransport != nullptr
                                                    ? nativeTransport->getProperty ("peerConnectionCount")
                                                    : juce::var { 0 });
        object.setProperty ("readyDataChannelPeerCount", nativeTransport != nullptr
                                                            ? nativeTransport->getProperty ("readyDataChannelPeerCount")
                                                            : juce::var { 0 });
        object.setProperty ("readyRealtimeMediaPeerCount", nativeTransport != nullptr
                                                            ? nativeTransport->getProperty ("readyRealtimeMediaPeerCount")
                                                            : juce::var { 0 });
        object.setProperty ("signalingUrl", nativeTransport != nullptr
                                            ? nativeTransport->getProperty ("signalingUrl")
                                            : juce::var {});
        if (nativeVideo != nullptr)
            object.setProperty ("remoteVideos", nativeVideo->getProperty ("remoteVideos"));
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("room", payload));

        // Before server acceptance, the engine has a locally seeded fallback
        // clock. It must never be presented as a live room clock in the UI.
        const auto roomConnected = static_cast<bool> (room->getProperty ("connected"));
        const auto roomMode = room->getProperty ("mode").toString();
        if (roomConnected && roomMode == "interval")
        {
            auto timingPayload = makeObject();
            auto& timing = objectFor (timingPayload);
            timing.setProperty ("bpm", room->getProperty ("bpm"));
            timing.setProperty ("bpi", room->getProperty ("beatsPerInterval"));
            timing.setProperty ("interval", room->getProperty ("currentInterval"));
            timing.setProperty ("revision", room->getProperty ("timingRevision"));
            timing.setProperty ("pending", room->getProperty ("pendingTiming"));
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("roomTiming", timingPayload));

            const auto intervalSeconds = static_cast<double> (room->getProperty ("intervalDurationSeconds"));
            const auto intervalStart = static_cast<juce::int64> (room->getProperty ("currentIntervalStartMicros"));
            const auto nowMicros = static_cast<juce::int64> (room->getProperty ("nowMicros"));
            const auto preRollSeconds = intervalStart > nowMicros
                ? static_cast<double> (intervalStart - nowMicros) / 1'000'000.0
                : 0.0;
            const auto phase = juce::jlimit (0.0, intervalSeconds,
                                             static_cast<double> (nowMicros - intervalStart) / 1'000'000.0);

            auto transportPayload = makeObject();
            auto& transport = objectFor (transportPayload);
            transport.setProperty ("phase", phase);
            transport.setProperty ("intervalSeconds", intervalSeconds);
            transport.setProperty ("interval", room->getProperty ("currentInterval"));
            transport.setProperty ("preRollSeconds", preRollSeconds);
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("transport", transportPayload));
        }

        // The native camera capture path is opt-in. The media worker decodes
        // a complete remote frame sequence during its preparation lookahead;
        // this event exposes only frame timing plus a fixed local route. The
        // page may preload JPEGs, but schedules its first visible frame at
        // the exact N+2 room boundary supplied below.
        const auto remotePresentationAvailable = nativeVideo != nullptr
                                              && static_cast<bool> (nativeVideo->getProperty (
                                                  "remotePresentationAvailable"));
        const auto remoteGeneration = nativeVideo != nullptr
                                    ? static_cast<juce::int64> (nativeVideo->getProperty (
                                        "remotePresentationGeneration"))
                                    : 0;

        if (roomConnected && roomMode == "interval" && remotePresentationAvailable && remoteGeneration > 0
            && static_cast<std::uint64_t> (remoteGeneration)
                   != lastPublishedIntervalVideoGeneration)
        {
            const auto peerId = nativeVideo->getProperty ("remotePeerId").toString().toStdString();
            const auto presentation = engine.getIntervalVideoPresentation (
                peerId, static_cast<std::uint64_t> (remoteGeneration));
            if (presentation.has_value())
            {
                auto videoPayload = makeObject();
                auto& video = objectFor (videoPayload);
                video.setProperty ("prepared", true);
                video.setProperty ("state", "prepared");
                video.setProperty ("interval", static_cast<juce::int64> (presentation->intervalId));
                video.setProperty ("peerName", juce::String::fromUTF8 (presentation->peerId.c_str()));
                video.setProperty ("peerId", juce::String::fromUTF8 (presentation->peerId.c_str()));
                video.setProperty ("resource", intervalVideoResourcePath);
                video.setProperty ("generation", static_cast<juce::int64> (presentation->generation));
                video.setProperty ("playoutBoundaryMicros",
                                   static_cast<juce::int64> (presentation->playoutBoundaryRoomMicros));
                // The boundary is in the signalling server's clock domain.
                // Give the WebView a native-calculated relative delay rather
                // than asking it to compare that timestamp with its own wall
                // clock, which may differ from the server by seconds.
                const auto roomNowMicros = static_cast<juce::int64> (
                    room->getProperty ("nowMicros"));
                const auto delayMicros = juce::jmax<juce::int64> (
                    0, presentation->playoutBoundaryRoomMicros - roomNowMicros);
                video.setProperty ("startDelayMillis",
                                   static_cast<juce::int64> ((delayMicros + 999) / 1'000));
                video.setProperty ("timingRevision",
                                   static_cast<juce::int64> (presentation->timingRevision));
                video.setProperty ("width", static_cast<int> (presentation->width));
                video.setProperty ("height", static_cast<int> (presentation->height));
                video.setProperty ("sourceHint", juce::String (juce::CharPointer_UTF8 ("NATIVE JPEG FRAME SEQUENCE — ARMED FOR N+2")));

                juce::Array<juce::var> frames;
                frames.ensureStorageAllocated (static_cast<int> (presentation->frames.size()));
                for (const auto& frame : presentation->frames)
                {
                    auto framePayload = makeObject();
                    auto& frameObject = objectFor (framePayload);
                    frameObject.setProperty ("offsetMicros",
                                             static_cast<juce::int64> (frame.presentationOffsetMicros));
                    frameObject.setProperty ("durationMicros",
                                             static_cast<juce::int64> (frame.presentationDurationMicros));
                    frames.add (framePayload);
                }
                video.setProperty ("frames", juce::var { frames });
                emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("intervalVideo", videoPayload));
                lastPublishedIntervalVideoGeneration = presentation->generation;
            }
        }
        else if (lastPublishedIntervalVideoGeneration != 0
                 && (! roomConnected || roomMode != "interval" || ! remotePresentationAvailable))
        {
            auto videoPayload = makeObject();
            auto& video = objectFor (videoPayload);
            video.setProperty ("clear", true);
            video.setProperty ("state", "staged");
            video.setProperty ("sourceHint", juce::String (juce::CharPointer_UTF8 ("NATIVE A/V PIPELINE — REMOTE INTERVAL CLEARED")));
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("intervalVideo", videoPayload));
            lastPublishedIntervalVideoGeneration = 0;
        }

        // A direct room's receiver publishes a single current native JPEG
        // snapshot. This is not a WebView camera stream and carries no
        // interval schedule: the page only fetches the bounded local resource
        // when its native generation advances.
        const auto realtimePresentationAvailable = nativeVideo != nullptr
                                                && static_cast<bool> (nativeVideo->getProperty (
                                                    "realtimePresentationAvailable"));
        const auto realtimeGeneration = nativeVideo != nullptr
                                      ? static_cast<juce::int64> (nativeVideo->getProperty (
                                          "realtimePresentationGeneration"))
                                      : 0;
        if (roomConnected && roomMode == "realtime" && realtimePresentationAvailable
            && realtimeGeneration > 0
            && static_cast<std::uint64_t> (realtimeGeneration)
                   != lastPublishedRealtimeVideoGeneration)
        {
            auto videoPayload = makeObject();
            auto& video = objectFor (videoPayload);
            video.setProperty ("available", true);
            video.setProperty ("resource", realtimeVideoResourcePath);
            video.setProperty ("generation", realtimeGeneration);
            video.setProperty ("peerName", nativeVideo->getProperty ("realtimePeerId"));
            video.setProperty ("peerId", nativeVideo->getProperty ("realtimePeerId"));
            video.setProperty ("width", nativeVideo->getProperty ("realtimeFrameWidth"));
            video.setProperty ("height", nativeVideo->getProperty ("realtimeFrameHeight"));
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("realtimeVideo", videoPayload));
            lastPublishedRealtimeVideoGeneration = static_cast<std::uint64_t> (realtimeGeneration);
        }
        else if (lastPublishedRealtimeVideoGeneration != 0
                 && (! roomConnected || roomMode != "realtime" || ! realtimePresentationAvailable))
        {
            auto videoPayload = makeObject();
            objectFor (videoPayload).setProperty ("clear", true);
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("realtimeVideo", videoPayload));
            lastPublishedRealtimeVideoGeneration = 0;
        }

        // Raw depacketized H.264 access units for the page's WebCodecs
        // decoder. Base64 keeps the JSON event channel intact; the mailbox
        // depth bounds backlog so a slow page sees dropped deltas, not lag.
        const auto accessUnits = engine.drainRealtimeVideoAccessUnits();
        if (! accessUnits.empty())
        {
            auto frames = juce::Array<juce::var>();
            frames.ensureStorageAllocated (static_cast<int> (accessUnits.size()));
            for (const auto& unit : accessUnits)
            {
                auto frame = makeObject();
                auto& object = objectFor (frame);
                object.setProperty ("peerId", juce::String (unit.peerId));
                object.setProperty ("sequence", static_cast<juce::int64> (unit.sequence));
                object.setProperty ("timestampMicros", static_cast<juce::int64> (unit.timestampMicros));
                object.setProperty ("durationMicros", static_cast<juce::int64> (unit.durationMicros));
                object.setProperty ("keyFrame", unit.keyFrame);
                object.setProperty ("width", static_cast<int> (unit.width));
                object.setProperty ("height", static_cast<int> (unit.height));
                object.setProperty ("frameRate", static_cast<int> (unit.frameRate));
                object.setProperty ("data", juce::Base64::toBase64 (
                    unit.bytes.data(), unit.bytes.size()));
                frames.add (frame);
            }
            auto auPayload = makeObject();
            objectFor (auPayload).setProperty ("frames", frames);
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("realtimeVideoAu", auPayload));
        }
    }

    // Local camera feedback is intentionally independent of room membership:
    // it proves that an offline preflight really opened the native device.
    // Unlike `intervalVideo`, this single JPEG is current-state feedback and
    // carries no musical playout timing.
    if (nativeVideo != nullptr)
    {
        const auto localPreviewAvailable = static_cast<bool> (
            nativeVideo->getProperty ("localPreviewAvailable"));
        const auto localPreviewGeneration = static_cast<juce::int64> (
            nativeVideo->getProperty ("localPreviewGeneration"));

        if (localPreviewAvailable && localPreviewGeneration > 0
            && static_cast<std::uint64_t> (localPreviewGeneration)
                   != lastPublishedLocalCameraPreviewGeneration)
        {
            auto previewPayload = makeObject();
            auto& preview = objectFor (previewPayload);
            preview.setProperty ("available", true);
            preview.setProperty ("running", nativeVideo->getProperty ("running"));
            preview.setProperty ("resource", localCameraPreviewResourcePath);
            preview.setProperty ("generation", localPreviewGeneration);
            preview.setProperty ("frameIndex", 0);
            preview.setProperty ("width", nativeVideo->getProperty ("localPreviewWidth"));
            preview.setProperty ("height", nativeVideo->getProperty ("localPreviewHeight"));
            preview.setProperty ("detail", juce::String (juce::CharPointer_UTF8 ("NATIVE JPEG PREVIEW — CURRENT CAMERA SOURCE")));
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("localCameraPreview", previewPayload));
            lastPublishedLocalCameraPreviewGeneration = static_cast<std::uint64_t> (
                localPreviewGeneration);
        }
        else if (lastPublishedLocalCameraPreviewGeneration != 0
                 && (! localPreviewAvailable || localPreviewGeneration <= 0))
        {
            auto previewPayload = makeObject();
            auto& preview = objectFor (previewPayload);
            preview.setProperty ("available", false);
            preview.setProperty ("running", false);
            preview.setProperty ("clear", true);
            preview.setProperty ("detail", "Native camera preview stopped.");
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("localCameraPreview", previewPayload));
            lastPublishedLocalCameraPreviewGeneration = 0;
        }
    }

    if (nativeVideo != nullptr)
    {
        auto capturePayload = makeObject();
        auto& capture = objectFor (capturePayload);
        capture.setProperty ("requested", nativeVideo->getProperty ("requested"));
        capture.setProperty ("running", nativeVideo->getProperty ("running"));
        capture.setProperty ("preflight", nativeVideo->getProperty ("preflight"));
        // A selected symbolic link is not permission to access a camera. The
        // page may display this restored preference, but capture/capability
        // activation remains an explicit user action.
        capture.setProperty ("cameraSymbolicLink",
                             nativeVideo->getProperty ("cameraSymbolicLink"));
        // Keep the format fields in the incremental event as well as the
        // full state snapshot. The WebView can then update its negotiated
        // format label as soon as the native camera worker opens the device.
        capture.setProperty ("requestedWidth", nativeVideo->getProperty ("requestedWidth"));
        capture.setProperty ("requestedHeight", nativeVideo->getProperty ("requestedHeight"));
        capture.setProperty ("requestedFrameRate", nativeVideo->getProperty ("requestedFrameRate"));
        capture.setProperty ("requestedBitrateBps", nativeVideo->getProperty ("requestedBitrateBps"));
        capture.setProperty ("width", nativeVideo->getProperty ("width"));
        capture.setProperty ("height", nativeVideo->getProperty ("height"));
        capture.setProperty ("frameRate", nativeVideo->getProperty ("frameRate"));
        capture.setProperty ("encoderKind", nativeVideo->getProperty ("encoderKind"));
        capture.setProperty ("previewFrameRate", nativeVideo->getProperty ("previewFrameRate"));
        // Raw NV12 frames stay exclusively in Main's native D3D overlay.
        // The bundled page receives only the active/fallback mode so it can
        // hide its JPEG element and report the correct camera status.
        capture.setProperty ("gpuPreviewAvailable",
                             nativeVideo->getProperty ("gpuPreviewAvailable"));
        capture.setProperty ("gpuPreviewActive",
                             nativeVideo->getProperty ("gpuPreviewActive"));
        capture.setProperty ("gpuPreviewFrameRate",
                             nativeVideo->getProperty ("gpuPreviewFrameRate"));
        capture.setProperty ("gpuPreviewDetail",
                             nativeVideo->getProperty ("gpuPreviewDetail"));
        capture.setProperty ("error", nativeVideo->getProperty ("error"));
        capture.setProperty ("detail", nativeVideo->getProperty ("detail"));
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("videoCapture", capturePayload));
    }

    if (const auto* audio = childObject (*root, "audio"))
    {
        const auto audioRunning = static_cast<bool> (audio->getProperty ("running"));

        auto audioPayload = makeObject();
        auto& audioPayloadObject = objectFor (audioPayload);
        audioPayloadObject.setProperty ("running", audioRunning);
        audioPayloadObject.setProperty ("deviceType", audio->getProperty ("deviceType"));
        audioPayloadObject.setProperty ("inputDevice", audio->getProperty ("inputDevice"));
        audioPayloadObject.setProperty ("outputDevice", audio->getProperty ("outputDevice"));
        audioPayloadObject.setProperty ("sampleRate", audio->getProperty ("sampleRate"));
        audioPayloadObject.setProperty ("blockSize", audio->getProperty ("blockSize"));
        audioPayloadObject.setProperty ("is48kHzCompatible", audio->getProperty ("is48kHzCompatible"));
        audioPayloadObject.setProperty ("localMonitorGain", audio->getProperty ("localMonitorGain"));
        // A failed default route must be visible to the musician, but it is
        // recoverable: device.list/device.select remain available so they can
        // choose a working driver or endpoint. Keep this in the inline audio
        // hardware state instead of raising the full-screen room-error layer.
        audioPayloadObject.setProperty ("startupError", audio->getProperty ("startupError"));
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("audio", audioPayload));

        auto meterPayload = makeObject();
        auto& meter = objectFor (meterPayload);
        meter.setProperty ("available", audioRunning);
        if (audioRunning)
        {
            const auto peak = static_cast<float> (audio->getProperty ("inputPeak"));
            meter.setProperty ("db", 20.0f * std::log10 (juce::jmax (peak, 0.000001f)));
        }
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("meter", meterPayload));

        const auto* room = childObject (*root, "room");
        const auto* transport = nativeTransport;
        const auto connected = room != nullptr && static_cast<bool> (room->getProperty ("connected"));
        const auto signalingOpen = transport != nullptr
                                && static_cast<bool> (transport->getProperty ("signalingOpen"));
        const auto peerConnectionCount = transport != nullptr
                                     ? static_cast<int> (transport->getProperty ("peerConnectionCount"))
                                     : 0;
        const auto readyDataChannelPeerCount = transport != nullptr
                                             ? static_cast<int> (transport->getProperty ("readyDataChannelPeerCount"))
                                             : 0;

        auto diagnosticsPayload = makeObject();
        auto& diagnostics = objectFor (diagnosticsPayload);
        juce::String channelState;
        if (! connected)
            channelState = "OFFLINE";
        else if (peerConnectionCount <= 0)
            channelState = "WAITING FOR PEER";
        else if (readyDataChannelPeerCount >= peerConnectionCount)
            channelState = "OPEN";
        else if (readyDataChannelPeerCount > 0)
            channelState = juce::String (readyDataChannelPeerCount) + "/"
                         + juce::String (peerConnectionCount) + " READY";
        else
            channelState = "NEGOTIATING";
        diagnostics.setProperty ("offset", room != nullptr
                                        ? room->getProperty ("clockState").toString().toUpperCase()
                                        : "UNKNOWN");
        diagnostics.setProperty ("queue", audio->getProperty ("queuedCaptureSamples").toString() + " samples");
        diagnostics.setProperty ("path", ! connected ? (signalingOpen ? "CONNECTING" : "WAITING")
                                                       : (readyDataChannelPeerCount > 0 ? "DIRECT P2P"
                                                                                        : (peerConnectionCount > 0 ? "PEER LINK" : "ROOM READY")));
        diagnostics.setProperty ("channel", channelState);
        diagnostics.setProperty ("mediaRunning", nativeMedia != nullptr
                                                     ? nativeMedia->getProperty ("running")
                                                     : juce::var { false });
        diagnostics.setProperty ("captureFormatAccepted", nativeMedia != nullptr
                                                             ? nativeMedia->getProperty ("captureFormatAccepted")
                                                             : juce::var { false });
        diagnostics.setProperty ("outboundAudioIntervals", nativeMedia != nullptr
                                                              ? nativeMedia->getProperty ("outboundAudioIntervals")
                                                              : juce::var { 0 });
        diagnostics.setProperty ("receivedAudioIntervals", nativeMedia != nullptr
                                                              ? nativeMedia->getProperty ("receivedAudioIntervals")
                                                              : juce::var { 0 });
        diagnostics.setProperty ("releasedAudioIntervals", nativeMedia != nullptr
                                                              ? nativeMedia->getProperty ("releasedAudioIntervals")
                                                              : juce::var { 0 });
        diagnostics.setProperty ("mediaError", nativeMedia != nullptr
                                                   ? nativeMedia->getProperty ("lastError")
                                                   : juce::var { "unavailable" });
        diagnostics.setProperty ("mediaDetail", nativeMedia != nullptr
                                                    ? nativeMedia->getProperty ("detail")
                                                    : juce::var {});
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("diagnostics", diagnosticsPayload));

        // Keep interval I/O separate from generic room status so the page can
        // show concrete proof of capture -> send -> receive -> release rather
        // than inferring media health from clock synchronisation alone.
        if (nativeMedia != nullptr)
        {
            auto mediaPayload = makeObject();
            auto& media = objectFor (mediaPayload);
            media.setProperty ("mode", nativeMedia->getProperty ("mode"));
            media.setProperty ("running", nativeMedia->getProperty ("running"));
            media.setProperty ("captureFormatAccepted",
                               nativeMedia->getProperty ("captureFormatAccepted"));
            media.setProperty ("outboundAudioIntervals",
                               nativeMedia->getProperty ("outboundAudioIntervals"));
            media.setProperty ("outboundWirePackets",
                               nativeMedia->getProperty ("outboundWirePackets"));
            media.setProperty ("inboundWirePackets",
                               nativeMedia->getProperty ("inboundWirePackets"));
            media.setProperty ("receivedAudioIntervals",
                               nativeMedia->getProperty ("receivedAudioIntervals"));
            media.setProperty ("releasedAudioIntervals",
                               nativeMedia->getProperty ("releasedAudioIntervals"));
            media.setProperty ("rejectedInboundPackets",
                               nativeMedia->getProperty ("rejectedInboundPackets"));
            media.setProperty ("playoutIssues", nativeMedia->getProperty ("playoutIssues"));
            media.setProperty ("lastError", nativeMedia->getProperty ("lastError"));
            media.setProperty ("detail", nativeMedia->getProperty ("detail"));
            media.setProperty ("realtimeEncodedPackets",
                               nativeMedia->getProperty ("realtimeEncodedPackets"));
            media.setProperty ("realtimeSentPackets",
                               nativeMedia->getProperty ("realtimeSentPackets"));
            media.setProperty ("realtimeReceivedPackets",
                               nativeMedia->getProperty ("realtimeReceivedPackets"));
            media.setProperty ("realtimeDecodedPackets",
                               nativeMedia->getProperty ("realtimeDecodedPackets"));
            emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("media", mediaPayload));
        }

        // Do not turn an audio-startup failure into a blocking room overlay.
        // The inline audio panel receives startupError above and remains the
        // recovery surface for selecting another native device.
    }

    if (const auto* metronome = childObject (*root, "metronome"))
    {
        // This is state only. The click itself is synthesized and mixed by
        // AudioEngine's native callback; the embedded page only renders the
        // control and status for it.
        auto payload = makeObject();
        auto& object = objectFor (payload);
        object.setProperty ("enabled", metronome->getProperty ("enabled"));
        object.setProperty ("available", metronome->getProperty ("available"));
        object.setProperty ("gain", metronome->getProperty ("gain"));
        object.setProperty ("detail", metronome->getProperty ("detail"));
        emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("metronome", payload));
    }
}

bool WebViewHost::pageAboutToLoad (const juce::String& newURL)
{
    const auto& allowedRoot = juce::WebBrowserComponent::getResourceProviderRoot();
    return newURL == "about:blank" || newURL.startsWith (allowedRoot);
}

void WebViewHost::pageFinishedLoading (const juce::String& url)
{
    juce::ignoreUnused (url);
    // A navigation creates a fresh JS scheduler, so resend the current
    // prepared interval even if this host announced it before the reload.
    lastPublishedIntervalVideoGeneration = 0;
    lastPublishedLocalCameraPreviewGeneration = 0;
    lastPublishedRealtimeVideoGeneration = 0;
    lastPublishedHardwareRevision = 0;
    lastHardwareCatalogPublishMilliseconds = 0;
    publishState();

    auto payload = makeObject();
    objectFor (payload).setProperty ("message", "Native companion bridge ready");
    emitEventIfBrowserIsVisible (nativeEventId, makeEvent ("event", payload));
}

void WebViewHost::newWindowAttemptingToLoad (const juce::String& newURL)
{
    // Deliberately ignore pop-ups/external navigation. The WebView has native
    // privileges, so all content must come from the bundled resource provider.
    juce::ignoreUnused (newURL);
}

} // namespace ninjam
