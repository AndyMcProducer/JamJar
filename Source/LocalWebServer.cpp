#include "LocalWebServer.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>
#include <utility>

namespace ninjam
{

namespace
{

constexpr int kDefaultPreferredPort = 17654;
constexpr int kPortScanRange = 16;
constexpr std::size_t kMaxRequestHeadBytes = 256U * 1024U;
constexpr std::size_t kMaxRequestBodyBytes = 1024U * 1024U;
constexpr int kReadTimeoutMs = 10'000;
constexpr int kWriteTimeoutMs = 5'000;
constexpr auto sseKeepAliveIntervalMs = 15'000;
constexpr std::size_t kMaxQueuedSseEvents = 512;

// Implemented in JavaScript and injected into every text/html response (or
// served directly at /jamjar-bridge.js). It provides the same
// window.__JUCE__.backend surface the WebView2 user script installs, backed
// by fetch() for commands and EventSource for state events, so the bundled
// page needs no changes to run from a plain browser.
constexpr auto kBridgeScript = R"JAMJAR((function installNinjamLocalBridge () {
  "use strict";
  var listeners = Object.create(null);

  function deliver (eventId, payload) {
    var list = listeners[eventId];
    if (!list) { return; }
    list.slice().forEach(function (callback) {
      if (typeof callback === "function") {
        try { callback(payload); } catch (error) { /* keep other listeners alive */ }
      }
    });
  }

  function postJson (path, body) {
    return fetch(path, {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(body || {})
    }).then(function (response) { return response.json(); });
  }

  var backend = {
    addEventListener: function (eventId, callback) {
      if (typeof callback !== "function") { return null; }
      var list = listeners[eventId] || (listeners[eventId] = []);
      list.push(callback);
      return [eventId, list.length - 1];
    },
    removeEventListener: function (token) {
      if (!Array.isArray(token) || !listeners[token[0]]) { return; }
      listeners[token[0]][token[1]] = null;
    },
    emitEvent: function (eventId, payload) {
      if (eventId === "ninjam-command") {
        postJson("/api/command", {
          method: payload && payload.method,
          payload: (payload && payload.payload) || {}
        }).catch(function () {});
        return;
      }
      if (eventId === "__juce__invoke") {
        var request = payload || {};
        postJson("/api/invoke", request)
          .then(function (result) {
            deliver("__juce__complete", { promiseId: request.resultId, result: result });
          })
          .catch(function () {
            deliver("__juce__complete", {
              promiseId: request.resultId,
              result: { ok: false, error: "The local companion bridge request failed." }
            });
          });
      }
    },
    emitByBackend: function (eventId, payload) { deliver(eventId, payload); }
  };

  window.__JUCE__ = window.__JUCE__ || {};
  window.__JUCE__.backend = backend;

  try {
    var events = new EventSource("/api/events");
    events.onmessage = function (event) {
      var data = null;
      try { data = JSON.parse(event.data); } catch (error) { return; }
      if (data && data.type) { deliver("ninjam-event", data); }
    };
  } catch (error) { /* state events are best-effort; commands still work */ }

  window.ninjamNative = {
    send: function (command, payload) {
      return postJson("/api/command", { method: command, payload: payload || {} });
    },
    request: function (command, payload) {
      return postJson("/api/command", { method: command, payload: payload || {} });
    }
  };
}());
)JAMJAR";

struct HttpRequest
{
    juce::String method;
    std::string target;
    std::int64_t contentLength = 0;
    std::string body;
};

bool readSome (juce::StreamingSocket& socket, std::string& buffer, int timeoutMs)
{
    if (! socket.waitUntilReady (true, timeoutMs))
        return false;

    char chunk[8192];
    const auto received = socket.read (chunk, static_cast<int> (sizeof (chunk)), false);
    if (received <= 0)
        return false;

    buffer.append (chunk, static_cast<std::size_t> (received));
    return true;
}

std::optional<HttpRequest> readHttpRequest (juce::StreamingSocket& socket)
{
    std::string head;
    const auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::milliseconds (kReadTimeoutMs);

    while (head.find ("\r\n\r\n") == std::string::npos)
    {
        if (juce::Time::getCurrentTime() > deadline || head.size() > kMaxRequestHeadBytes)
            return std::nullopt;
        if (! readSome (socket, head, 2'000))
            return std::nullopt;
    }

    const auto headerEnd = head.find ("\r\n\r\n");
    const auto headText = juce::String::fromUTF8 (head.data(), static_cast<int> (headerEnd));
    auto lines = juce::StringArray::fromLines (headText);
    if (lines.isEmpty())
        return std::nullopt;

    HttpRequest request;
    {
        request.method = lines[0].upToFirstOccurrenceOf (" ", false, false);
        auto remainder = lines[0].fromFirstOccurrenceOf (" ", false, false).trim();
        const auto secondSpace = remainder.indexOfChar (' ');
        request.target = (secondSpace >= 0
            ? remainder.substring (0, secondSpace)
            : remainder).toStdString();
    }

    for (int i = 1; i < lines.size(); ++i)
    {
        const auto colon = lines[i].indexOfChar (':');
        if (colon <= 0)
            continue;
        const auto name = lines[i].substring (0, colon).trim().toLowerCase();
        const auto value = lines[i].substring (colon + 1).trim();
        if (name == "content-length")
        {
            const auto parsed = value.getLargeIntValue();
            if (parsed >= 0 && parsed <= static_cast<juce::int64> (kMaxRequestBodyBytes))
                request.contentLength = parsed;
        }
    }

    if (request.contentLength > 0)
    {
        request.body = head.substr (headerEnd + 4);
        while (request.body.size() < static_cast<std::size_t> (request.contentLength))
        {
            if (juce::Time::getCurrentTime() > deadline)
                return std::nullopt;
            if (! readSome (socket, request.body, 2'000))
                return std::nullopt;
        }
        request.body.resize (static_cast<std::size_t> (request.contentLength));
    }

    return request;
}

// Inserts the bridge script into an HTML document so window.__JUCE__.backend
// exists before any page script runs. Falls back to document start.
std::string injectBridgeScript (const std::string& html)
{
    const std::string needle = "</head";
    const auto position = std::search (html.begin(), html.end(),
        needle.begin(), needle.end(),
        [] (char a, char b) { return std::tolower (static_cast<unsigned char> (a))
                                        == std::tolower (static_cast<unsigned char> (b)); });
    const std::string tag = "<script src=\"/jamjar-bridge.js\"></script>";

    if (position != html.end())
        return html.substr (0, static_cast<std::size_t> (position - html.begin())) + tag
             + html.substr (static_cast<std::size_t> (position - html.begin()));

    return tag + html;
}

} // namespace

struct LocalWebServer::Subscriber
{
    juce::StreamingSocket* socket = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::string> events;
    bool dead = false;
};

LocalWebServer::LocalWebServer (CompanionEngine& engineIn,
                                std::shared_ptr<WebViewHost::ResourceProviderState> resourcesIn,
                                int preferredPortIn)
    : engine (engineIn),
      resources (std::move (resourcesIn))
{
    const auto tryListen = [this] (int portNumber)
    {
        return listener.createListener (portNumber, "127.0.0.1");
    };

    const auto preferred = preferredPortIn > 0 ? preferredPortIn : kDefaultPreferredPort;
    for (int candidate = preferred; candidate < preferred + kPortScanRange; ++candidate)
    {
        if (tryListen (candidate))
        {
            port = candidate;
            break;
        }
    }
    if (port == 0 && tryListen (0))
        port = listener.getBoundPort();

    if (port != 0)
        acceptThread = std::thread ([this] { acceptLoop(); });
}

LocalWebServer::~LocalWebServer()
{
    stopping.store (true, std::memory_order_release);
    listener.close();

    {
        const std::lock_guard lock (clientsMutex);
        for (auto* client : clients)
            client->close();
    }
    {
        const std::lock_guard lock (subscribersMutex);
        for (auto& subscriber : subscribers)
        {
            const std::lock_guard subscriberLock (subscriber->mutex);
            subscriber->dead = true;
            subscriber->cv.notify_all();
        }
    }

    if (acceptThread.joinable())
        acceptThread.join();

    // Client handlers are detached; closing their sockets above makes them
    // exit promptly. Wait briefly so none outlive `this`.
    const auto deadline = juce::Time::getCurrentTime() + juce::RelativeTime::seconds (2);
    while (activeClients.load (std::memory_order_acquire) != 0
           && juce::Time::getCurrentTime() < deadline)
        juce::Thread::sleep (5);
}

void LocalWebServer::publishEvent (const juce::String& type, const juce::var& payload)
{
    if (stopping.load (std::memory_order_acquire))
        return;

    auto event = juce::var { new juce::DynamicObject() };
    auto* object = event.getDynamicObject();
    if (object == nullptr)
        return;
    object->setProperty ("type", type);
    object->setProperty ("payload", payload);

    const auto line = "data: " + juce::JSON::toString (event, true).toStdString() + "\n\n";

    std::vector<std::shared_ptr<Subscriber>> targets;
    {
        const std::lock_guard lock (subscribersMutex);
        targets = subscribers;
    }

    for (auto& subscriber : targets)
    {
        {
            const std::lock_guard lock (subscriber->mutex);
            subscriber->events.push_back (line);
            while (subscriber->events.size() > kMaxQueuedSseEvents)
                subscriber->events.pop_front();
        }
        subscriber->cv.notify_one();
    }
}

void LocalWebServer::acceptLoop()
{
    while (! stopping.load (std::memory_order_acquire))
    {
        std::unique_ptr<juce::StreamingSocket> client (listener.waitForNextConnection());
        if (client == nullptr)
        {
            if (stopping.load (std::memory_order_acquire))
                break;
            continue;
        }

        auto* raw = client.release();
        activeClients.fetch_add (1, std::memory_order_acq_rel);
        {
            const std::lock_guard lock (clientsMutex);
            clients.insert (raw);
        }
        std::thread ([this, raw]
        {
            handleClient (raw);
            activeClients.fetch_sub (1, std::memory_order_acq_rel);
        }).detach();
    }
}

void LocalWebServer::handleClient (juce::StreamingSocket* socket)
{
    struct ClientGuard
    {
        LocalWebServer& owner;
        juce::StreamingSocket* socket;
        ~ClientGuard()
        {
            {
                const std::lock_guard lock (owner.clientsMutex);
                owner.clients.erase (socket);
            }
            socket->close();
            delete socket;
        }
    } guard { *this, socket };

    const auto request = readHttpRequest (*socket);
    if (! request.has_value())
        return;

    const auto& method = request->method;
    const auto target = juce::String::fromUTF8 (request->target.data(),
                                                static_cast<int> (request->target.size()));

    if (method == "OPTIONS")
    {
        writeHttpResponse (*socket, 204, "No Content", "text/plain", "", true);
        return;
    }

    if (method == "GET" && target.startsWith ("/api/events"))
    {
        serveSse (socket);
        return;
    }

    if (method == "POST" && (target == "/api/command" || target.startsWith ("/api/command?")))
    {
        const auto body = juce::JSON::parse (juce::String::fromUTF8 (
            request->body.data(), static_cast<int> (request->body.size())));
        juce::var result = juce::var { new juce::DynamicObject() };
        if (auto* object = result.getDynamicObject())
        {
            object->setProperty ("ok", false);
            object->setProperty ("error", "Malformed command request.");
        }

        const auto* requestObject = body.getDynamicObject();
        if (requestObject != nullptr)
        {
            auto command = juce::var { new juce::DynamicObject() };
            auto* commandObject = command.getDynamicObject();
            commandObject->setProperty ("method", requestObject->getProperty ("method"));
            commandObject->setProperty ("payload", requestObject->getProperty ("payload"));
            result = engine.dispatch (command);
        }
        writeJson (*socket, 200, result);
        return;
    }

    if (method == "POST" && (target == "/api/invoke" || target.startsWith ("/api/invoke?")))
    {
        const auto body = juce::JSON::parse (juce::String::fromUTF8 (
            request->body.data(), static_cast<int> (request->body.size())));
        const auto* invokeObject = body.getDynamicObject();
        const auto resultId = invokeObject != nullptr
            ? invokeObject->getProperty ("resultId")
            : juce::var {};

        juce::var result = juce::var { new juce::DynamicObject() };
        if (auto* object = result.getDynamicObject())
        {
            object->setProperty ("ok", false);
            object->setProperty ("error", "Malformed invoke request.");
        }

        const auto name = invokeObject != nullptr
            ? invokeObject->getProperty ("name").toString()
            : juce::String {};
        const auto* paramsArray = invokeObject != nullptr
            ? invokeObject->getProperty ("params").getArray()
            : nullptr;
        if (name == "ninjamDispatch" && paramsArray != nullptr && paramsArray->size() == 1)
            result = engine.dispatch (paramsArray->getReference (0));

        auto response = juce::var { new juce::DynamicObject() };
        auto* responseObject = response.getDynamicObject();
        responseObject->setProperty ("promiseId", resultId);
        responseObject->setProperty ("result", result);
        writeJson (*socket, 200, response);
        return;
    }

    if (method == "GET" && (target == "/jamjar-bridge.js" || target.startsWith ("/jamjar-bridge.js?")))
    {
        writeHttpResponse (*socket, 200, "OK", "text/javascript; charset=utf-8",
                           kBridgeScript, true);
        return;
    }

    if (method != "GET" && method != "HEAD")
    {
        writeHttpResponse (*socket, 405, "Method Not Allowed", "text/plain",
                           "Only GET, HEAD, POST, and OPTIONS are supported.\n", true);
        return;
    }

    // Everything else resolves through the exact same provider the WebView2
    // resource handler uses, including the three JPEG frame routes.
    auto resource = resources != nullptr
        ? WebViewHost::resourceForPath (target, resources)
        : std::nullopt;

    if (! resource.has_value())
    {
        writeHttpResponse (*socket, 404, "Not Found", "text/plain",
                           "Not found.\n", true);
        return;
    }

    auto body = std::string (reinterpret_cast<const char*> (resource->data.data()),
                             resource->data.size());
    auto mimeType = resource->mimeType.toStdString();

    if (mimeType.find ("text/html") != std::string::npos)
    {
        body = injectBridgeScript (body);
        mimeType = "text/html; charset=utf-8";
    }

    writeHttpResponse (*socket, 200, "OK", juce::String::fromUTF8 (mimeType.data(),
                                                                    static_cast<int> (mimeType.size())),
                       body, true);
}

void LocalWebServer::serveSse (juce::StreamingSocket* socket)
{
    auto subscriber = std::make_shared<Subscriber>();
    subscriber->socket = socket;
    {
        const std::lock_guard lock (subscribersMutex);
        subscribers.push_back (subscriber);
    }
    struct SubscriberGuard
    {
        LocalWebServer& owner;
        std::shared_ptr<Subscriber> subscriber;
        ~SubscriberGuard()
        {
            const std::lock_guard lock (owner.subscribersMutex);
            const auto it = std::find (owner.subscribers.begin(), owner.subscribers.end(), subscriber);
            if (it != owner.subscribers.end())
                owner.subscribers.erase (it);
        }
    } subscriberGuard { *this, subscriber };

    const std::string headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: keep-alive\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Private-Network: true\r\n"
        "\r\n"
        ":ok\n\n";
    if (! socket->waitUntilReady (false, kWriteTimeoutMs)
        || socket->write (headers.data(), static_cast<int> (headers.size())) < 0)
        return;

    for (;;)
    {
        std::string event;
        {
            std::unique_lock lock (subscriber->mutex);
            subscriber->cv.wait_for (lock, std::chrono::milliseconds (sseKeepAliveIntervalMs),
                [&] { return subscriber->dead || ! subscriber->events.empty(); });
            if (subscriber->dead)
                return;
            if (subscriber->events.empty())
                event = ":ka\n\n";
            else
            {
                event = std::move (subscriber->events.front());
                subscriber->events.pop_front();
            }
        }

        if (! socket->waitUntilReady (false, kWriteTimeoutMs)
            || socket->write (event.data(), static_cast<int> (event.size())) < 0)
            return;
    }
}

void LocalWebServer::writeHttpResponse (juce::StreamingSocket& socket,
                                        int statusCode,
                                        const juce::String& statusText,
                                        const juce::String& contentType,
                                        const std::string& body,
                                        bool extraHeaders) const
{
    const auto statusLine = "HTTP/1.1 " + juce::String (statusCode) + " "
                          + statusText + "\r\n";
    auto headers = statusLine
        + "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + juce::String (static_cast<juce::int64> (body.size())) + "\r\n"
        + "Cache-Control: no-store\r\n"
        + "Connection: close\r\n";
    if (extraHeaders)
    {
        headers += "Access-Control-Allow-Origin: *\r\n"
                   "Access-Control-Allow-Private-Network: true\r\n"
                   "Access-Control-Allow-Headers: *\r\n"
                   "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                   "Vary: Origin\r\n";
    }
    headers += "\r\n";

    if (! socket.waitUntilReady (false, kWriteTimeoutMs))
        return;
    const auto headerBytes = headers.toStdString();
    if (socket.write (headerBytes.data(), static_cast<int> (headerBytes.size())) < 0)
        return;
    if (! body.empty())
    {
        if (! socket.waitUntilReady (false, kWriteTimeoutMs))
            return;
        (void) socket.write (body.data(), static_cast<int> (body.size()));
    }
}

void LocalWebServer::writeJson (juce::StreamingSocket& socket, int statusCode,
                                const juce::var& value) const
{
    const auto body = juce::JSON::toString (value, true).toStdString();
    writeHttpResponse (socket, statusCode, statusCode == 200 ? "OK" : "Error",
                       "application/json; charset=utf-8", body, true);
}

} // namespace ninjam
