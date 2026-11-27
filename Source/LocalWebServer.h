#pragma once

#include "CompanionEngine.h"
#include "WebViewHost.h"

#include <juce_core/juce_core.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace ninjam
{

// Serves the bundled web UI over plain HTTP on the loopback interface so the
// same page that normally runs inside WebView2 can be opened in any browser
// (and later iframed by the website). Commands travel over POST endpoints and
// state events over Server-Sent Events; the page-side shim implements the
// window.__JUCE__.backend contract the bundle already expects, so no page
// changes are required.
//
// Loopback only: nothing here is reachable from the LAN. CORS headers are
// still emitted because a future https page embedding this UI in an iframe
// counts as a private-network context for Chrome's PNA checks.
class LocalWebServer final
{
public:
    // `preferredPort` <= 0 picks a deterministic default and then falls back
    // through a small range before resorting to an ephemeral port.
    LocalWebServer (CompanionEngine& engine,
                    std::shared_ptr<WebViewHost::ResourceProviderState> resources,
                    int preferredPort);
    ~LocalWebServer();

    LocalWebServer (const LocalWebServer&) = delete;
    LocalWebServer& operator= (const LocalWebServer&) = delete;

    int getPort() const noexcept { return port; }
    juce::String getUrl() const
    {
        return "http://127.0.0.1:" + juce::String (port);
    }

    // Thread-safe, non-blocking. Serializes one {type, payload} event and
    // fans it out to every connected SSE subscriber, dropping the oldest
    // queued events if a client falls behind.
    void publishEvent (const juce::String& type, const juce::var& payload);

private:
    struct Subscriber;

    void acceptLoop();
    void handleClient (juce::StreamingSocket* socket);
    void serveSse (juce::StreamingSocket* socket);
    void writeHttpResponse (juce::StreamingSocket& socket,
                            int statusCode,
                            const juce::String& statusText,
                            const juce::String& contentType,
                            const std::string& body,
                            bool extraHeaders = false) const;
    void writeJson (juce::StreamingSocket& socket, int statusCode,
                    const juce::var& value) const;

    CompanionEngine& engine;
    std::shared_ptr<WebViewHost::ResourceProviderState> resources;

    juce::StreamingSocket listener;
    std::thread acceptThread;
    std::atomic<bool> stopping { false };
    int port = 0;

    std::mutex clientsMutex;
    std::unordered_set<juce::StreamingSocket*> clients;
    std::atomic<int> activeClients { 0 };

    std::mutex subscribersMutex;
    std::vector<std::shared_ptr<Subscriber>> subscribers;
};

} // namespace ninjam
