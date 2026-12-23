#include "NativeSignalingTransport.h"

#include <juce_core/juce_core.h>
#include <rtc/rtc.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace ninjam::network
{
namespace
{

constexpr std::size_t kMaximumSignalingBytes = 64 * 1024;
constexpr std::size_t kMaximumControlBytes = 4 * 1024;
constexpr std::size_t kMinimumIntervalMessageBytes = 1024;
constexpr std::size_t kMaximumIntervalMessageBytes = 64 * 1024;
constexpr std::size_t kMinimumQueuedEvents = 16;
constexpr std::size_t kMaximumQueuedEvents = 4096;
constexpr char kControlChannelLabel[] = "ninjam-control-v1";
constexpr char kIntervalChannelLabel[] = "ninjam-interval-v1";
constexpr char kRealtimeAudioMid[] = "jamjar-audio";
constexpr char kRealtimeVideoMid[] = "jamjar-video";
constexpr std::uint8_t kRealtimeOpusPayloadType = 111;
constexpr std::uint8_t kRealtimeH264PayloadType = 96;
constexpr std::size_t kMaximumRealtimeAudioBytes = 1'275;
constexpr std::size_t kMaximumRealtimeVideoAccessUnitBytes = 4 * 1024 * 1024;

[[nodiscard]] const char* roomModeName (const NativeSignalingTransport::RoomMode mode) noexcept
{
    return mode == NativeSignalingTransport::RoomMode::realtime ? "realtime" : "interval";
}

[[nodiscard]] bool isRealtimeMode (const NativeSignalingTransport::Config& config) noexcept
{
    return config.roomMode == NativeSignalingTransport::RoomMode::realtime;
}

// RTP does not carry the sender's FrameInfo::isKeyFrame flag, so the
// depacketizer never marks received access units. The depacketized payload
// is Annex-B, so scan for an IDR slice NAL (type 5) to recover the flag the
// native decoder needs before it will configure.
[[nodiscard]] bool annexBContainsIdrNal (const rtc::binary& frame) noexcept
{
    const auto byteAt = [&frame] (std::size_t index) -> std::uint8_t
    {
        return std::to_integer<std::uint8_t> (frame[index]);
    };

    for (std::size_t index = 0; index + 4 < frame.size(); ++index)
    {
        const bool startCode = byteAt (index) == 0x00 && byteAt (index + 1) == 0x00
                            && ((byteAt (index + 2) == 0x01)
                                || (byteAt (index + 2) == 0x00 && byteAt (index + 3) == 0x01));
        if (! startCode)
            continue;

        const auto headerIndex = byteAt (index + 2) == 0x01 ? index + 3 : index + 4;
        if (headerIndex >= frame.size())
            return false;
        if ((byteAt (headerIndex) & 0x1Fu) == 5u)
            return true;
    }
    return false;
}

[[nodiscard]] juce::String asJuceString (std::string_view text)
{
    return juce::String::fromUTF8 (text.data(), static_cast<int> (text.size()));
}

[[nodiscard]] std::string asStdString (const juce::String& text)
{
    return text.toStdString();
}

[[nodiscard]] bool isIdentifier (std::string_view value) noexcept
{
    if (value.size() < 3 || value.size() > 64)
        return false;

    const auto isAlphaNumeric = [] (unsigned char character)
    {
        return (character >= 'a' && character <= 'z')
            || (character >= 'A' && character <= 'Z')
            || (character >= '0' && character <= '9');
    };

    if (! isAlphaNumeric (static_cast<unsigned char> (value.front())))
        return false;

    return std::all_of (value.begin() + 1, value.end(), [&] (char character)
    {
        const auto byte = static_cast<unsigned char> (character);
        return isAlphaNumeric (byte) || character == '_' || character == '-';
    });
}

[[nodiscard]] bool isDisplayName (std::string_view value) noexcept
{
    if (value.empty() || value.size() > 48)
        return false;

    return std::all_of (value.begin(), value.end(), [] (char character)
    {
        const auto byte = static_cast<unsigned char> (character);
        return byte >= 0x20u && byte != 0x7fu;
    });
}

[[nodiscard]] bool isSignalingUrl (std::string_view value) noexcept
{
    if (value.empty() || value.size() > 2048)
        return false;

    return (value.starts_with ("ws://") || value.starts_with ("wss://"))
        && std::none_of (value.begin(), value.end(), [] (char character)
        {
            const auto byte = static_cast<unsigned char> (character);
            return byte <= 0x20u || byte == 0x7fu;
        });
}

void setReason (std::string* reason, std::string text)
{
    if (reason != nullptr)
        *reason = std::move (text);
}

[[nodiscard]] bool parseObject (std::string_view json,
                                juce::var& parsed,
                                const juce::DynamicObject*& object,
                                std::string* reason = nullptr)
{
    if (json.empty() || json.size() > kMaximumSignalingBytes)
    {
        setReason (reason, "JSON payload is empty or exceeds the control-plane size limit.");
        return false;
    }

    const auto result = juce::JSON::parse (asJuceString (json), parsed);
    if (result.failed())
    {
        setReason (reason, "JSON payload is invalid.");
        return false;
    }

    object = parsed.getDynamicObject();
    if (object == nullptr)
    {
        setReason (reason, "JSON payload must be an object.");
        return false;
    }

    return true;
}

[[nodiscard]] std::optional<std::string> stringProperty (const juce::DynamicObject& object,
                                                           const char* name,
                                                           std::size_t maximumBytes,
                                                           bool allowEmpty = false)
{
    const auto value = object.getProperty (name);
    if (! value.isString())
        return std::nullopt;

    const auto text = asStdString (value.toString());
    if (text.size() > maximumBytes || (! allowEmpty && text.empty()))
        return std::nullopt;

    return text;
}

[[nodiscard]] bool isFiniteNumber (const juce::var& value) noexcept
{
    if (! value.isInt() && ! value.isInt64() && ! value.isDouble())
        return false;

    return std::isfinite (static_cast<double> (value));
}

[[nodiscard]] std::string makeJson (juce::var object)
{
    return asStdString (juce::JSON::toString (object, true));
}

[[nodiscard]] juce::var makeObject()
{
    return juce::var { new juce::DynamicObject() };
}

[[nodiscard]] juce::DynamicObject& objectFor (juce::var& value)
{
    jassert (value.getDynamicObject() != nullptr);
    return *value.getDynamicObject();
}

[[nodiscard]] const char* stateName (rtc::PeerConnection::State state) noexcept
{
    switch (state)
    {
        case rtc::PeerConnection::State::New:          return "new";
        case rtc::PeerConnection::State::Connecting:   return "connecting";
        case rtc::PeerConnection::State::Connected:    return "connected";
        case rtc::PeerConnection::State::Disconnected: return "disconnected";
        case rtc::PeerConnection::State::Failed:       return "failed";
        case rtc::PeerConnection::State::Closed:       return "closed";
    }

    return "unknown";
}

} // namespace

struct NativeSignalingTransport::Impl final : std::enable_shared_from_this<Impl>
{
    struct Peer
    {
        std::shared_ptr<rtc::PeerConnection> connection;
        std::shared_ptr<rtc::DataChannel> control;
        std::shared_ptr<rtc::DataChannel> interval;
        // Realtime rooms use one bidirectional Opus and one bidirectional
        // H.264 RTP track per peer connection. The packetizer and depacketizer
        // form a single handler chain so a track can send and receive without
        // exposing a socket or media object to the WebView.
        std::shared_ptr<rtc::Track> realtimeAudio;
        std::shared_ptr<rtc::Track> realtimeVideo;
        bool announcedReady = false;
    };

    mutable std::mutex mutex;
    Config config;
    std::vector<IceServer> suppliedIceServers;   // from the signalling service
    std::shared_ptr<rtc::WebSocket> signaling;
    std::unordered_map<std::string, Peer> peers;
    std::vector<Event> events;
    std::atomic<std::uint64_t> requestSequence { 0 };
    std::atomic<std::uint32_t> nextRealtimeSsrc { 10'000 };
    std::uint64_t generation = 0;
    std::uint64_t droppedEventCount = 0;
    bool signalingOpen = false;
    bool joined = false;

    [[nodiscard]] bool isCurrent (std::uint64_t callbackGeneration) const
    {
        std::scoped_lock lock (mutex);
        return generation == callbackGeneration;
    }

    // A callback can be in flight while disconnect()/connect() advances the
    // transport generation.  Checking the generation before doing work is
    // not enough: it leaves a race between that check and appending the
    // event.  Keep the generation comparison and queue insertion under this
    // one lock so a former room can never publish an event into a new room.
    void queueEventLocked (Event event)
    {
        const auto eventLimit = std::clamp (config.maxQueuedEvents,
                                            kMinimumQueuedEvents,
                                            kMaximumQueuedEvents);
        if (events.size() >= eventLimit)
        {
            events.erase (events.begin());
            ++droppedEventCount;
        }

        events.push_back (std::move (event));
    }

    void queueEventForGeneration (std::uint64_t callbackGeneration,
                                  Event event)
    {
        std::scoped_lock lock (mutex);
        if (generation != callbackGeneration)
            return;

        queueEventLocked (std::move (event));
    }

    void diagnosticForGeneration (std::uint64_t callbackGeneration,
                                  std::string detail,
                                  std::string peerId = {})
    {
        Event event;
        event.kind = EventKind::diagnostic;
        event.peerId = std::move (peerId);
        event.detail = std::move (detail);
        queueEventForGeneration (callbackGeneration, std::move (event));
    }

    [[nodiscard]] std::string nextRequestId()
    {
        const auto number = requestSequence.fetch_add (1, std::memory_order_relaxed) + 1;
        return "r-" + std::to_string (number);
    }

    [[nodiscard]] std::shared_ptr<rtc::WebSocket> currentSocket (std::uint64_t callbackGeneration) const
    {
        std::scoped_lock lock (mutex);
        if (generation != callbackGeneration || signaling == nullptr || ! signaling->isOpen())
            return {};

        return signaling;
    }

    [[nodiscard]] bool sendSignaling (std::uint64_t callbackGeneration,
                                      const std::string& json,
                                      std::string* reason = nullptr)
    {
        if (json.empty() || json.size() > kMaximumSignalingBytes)
        {
            setReason (reason, "Signalling JSON exceeds the 64 KiB control-plane limit.");
            return false;
        }

        const auto socket = currentSocket (callbackGeneration);
        if (socket == nullptr)
        {
            setReason (reason, "The signalling WebSocket is not open.");
            return false;
        }

        try
        {
            if (! socket->send (rtc::string (json)))
            {
                setReason (reason, "The signalling WebSocket is back-pressured.");
                return false;
            }
        }
        catch (const std::exception& error)
        {
            setReason (reason, std::string ("Unable to send signalling JSON: ") + error.what());
            return false;
        }

        return true;
    }

    [[nodiscard]] bool sendSignalingForCurrentConnection (const std::string& json,
                                                           std::string* reason = nullptr)
    {
        std::uint64_t currentGeneration = 0;
        bool canSend = false;
        {
            std::scoped_lock lock (mutex);
            currentGeneration = generation;
            canSend = signalingOpen && joined;
        }

        if (! canSend)
        {
            setReason (reason, "Join a room before sending signalling messages.");
            return false;
        }

        return sendSignaling (currentGeneration, json, reason);
    }

    void onSignalingOpen (std::uint64_t callbackGeneration)
    {
        Config currentConfig;
        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration)
                return;

            signalingOpen = true;
            joined = false;
            currentConfig = config;
        }

        Event opened;
        opened.kind = EventKind::signalingOpened;
        queueEventForGeneration (callbackGeneration, std::move (opened));

        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", "join");
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        object.setProperty ("roomId", asJuceString (currentConfig.roomId));
        object.setProperty ("peerId", asJuceString (currentConfig.peerId));
        object.setProperty ("displayName", asJuceString (currentConfig.displayName));
        if (! currentConfig.country.empty())
            object.setProperty ("country", asJuceString (currentConfig.country));
        if (! currentConfig.instrument.empty())
            object.setProperty ("instrument", asJuceString (currentConfig.instrument));
        object.setProperty ("listed", currentConfig.roomListed);
        object.setProperty ("mode", roomModeName (currentConfig.roomMode));
        if (currentConfig.roomKind != "jam")
            object.setProperty ("kind", asJuceString (currentConfig.roomKind));

        if (currentConfig.roomMode == RoomMode::interval && currentConfig.initialTiming.has_value())
        {
            auto timing = makeObject();
            auto& timingObject = objectFor (timing);
            timingObject.setProperty ("bpm", currentConfig.initialTiming->bpm);
            timingObject.setProperty ("bpi", static_cast<int> (currentConfig.initialTiming->beatsPerInterval));
            timingObject.setProperty ("epochMs",
                                      static_cast<juce::int64> (currentConfig.initialTiming->epochUnixMilliseconds));
            object.setProperty ("initialTiming", timing);
        }

        std::string reason;
        if (! sendSignaling (callbackGeneration, makeJson (std::move (request)), &reason))
            diagnosticForGeneration (callbackGeneration, std::move (reason));
    }

    void closePeersForGeneration (std::uint64_t callbackGeneration)
    {
        std::vector<std::shared_ptr<rtc::PeerConnection>> connections;
        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration)
                return;

            for (auto& [peerId, peer] : peers)
            {
                juce::ignoreUnused (peerId);
                if (peer.connection != nullptr)
                    connections.push_back (std::move (peer.connection));
            }
            peers.clear();
        }

        for (const auto& connection : connections)
        {
            connection->resetCallbacks();
            connection->close();
        }
    }

    void onSignalingClosed (std::uint64_t callbackGeneration)
    {
        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration)
                return;

            signalingOpen = false;
            joined = false;
            signaling.reset();
        }

        closePeersForGeneration (callbackGeneration);
        Event closed;
        closed.kind = EventKind::signalingClosed;
        queueEventForGeneration (callbackGeneration, std::move (closed));
    }

    void onSignalingError (std::uint64_t callbackGeneration, std::string message)
    {
        if (! isCurrent (callbackGeneration))
            return;

        Event event;
        event.kind = EventKind::signalingError;
        event.detail = std::move (message);
        queueEventForGeneration (callbackGeneration, std::move (event));
    }

    [[nodiscard]] rtc::Configuration makePeerConfiguration() const
    {
        Config currentConfig;
        std::vector<IceServer> suppliedServers;
        {
            std::scoped_lock lock (mutex);
            currentConfig = config;
            suppliedServers = suppliedIceServers;
        }

        rtc::Configuration peerConfiguration;
        peerConfiguration.disableAutoNegotiation = true;
        peerConfiguration.maxMessageSize = std::clamp (currentConfig.maxIntervalMessageBytes,
                                                        kMinimumIntervalMessageBytes,
                                                        kMaximumIntervalMessageBytes);
        if (currentConfig.relayOnly)
            peerConfiguration.iceTransportPolicy = rtc::TransportPolicy::Relay;
        const auto& servers = currentConfig.iceServers.empty() ? suppliedServers : currentConfig.iceServers;
        peerConfiguration.iceServers.reserve (servers.size());
        for (const auto& server : servers)
        {
            try
            {
                auto iceServer = rtc::IceServer (server.url);
                iceServer.username = server.username;
                iceServer.password = server.credential;
                peerConfiguration.iceServers.push_back (std::move (iceServer));
            }
            catch (const std::exception&)
            {
                // One unusable address must not stop a direct connection.
            }
        }

        return peerConfiguration;
    }

    // Keeps the STUN/TURN servers from a join message and removes them from
    // the copy passed on, so relay logins never reach the UI or diagnostics.
    [[nodiscard]] std::string takeIceServers (std::uint64_t callbackGeneration,
                                              juce::var& message,
                                              std::string original)
    {
        auto* object = message.getDynamicObject();
        if (object == nullptr || ! object->hasProperty ("iceServers"))
            return original;

        std::vector<IceServer> supplied;
        if (const auto* entries = object->getProperty ("iceServers").getArray())
        {
            for (const auto& entry : *entries)
            {
                const auto username = entry.getProperty ("username", {}).toString();
                const auto credential = entry.getProperty ("credential", {}).toString();
                const auto* urls = entry.getProperty ("urls", {}).getArray();
                if (urls == nullptr || username.length() > 1024 || credential.length() > 1024)
                    continue;
                for (const auto& value : *urls)
                {
                    const auto url = value.toString().trim();
                    // The bundled ICE library relays over UDP only.
                    const auto usable = url.startsWithIgnoreCase ("stun:")
                                     || (url.startsWithIgnoreCase ("turn:")
                                         && ! url.containsIgnoreCase ("transport=tcp"));
                    if (usable && url.length() <= 1024 && supplied.size() < 16)
                        supplied.push_back ({ url.toStdString(), username.toStdString(), credential.toStdString() });
                }
            }
        }

        {
            std::scoped_lock lock (mutex);
            if (generation == callbackGeneration)
                suppliedIceServers = std::move (supplied);
        }

        object->removeProperty ("iceServers");
        return makeJson (message);
    }

    [[nodiscard]] std::uint32_t allocateRealtimeSsrc() noexcept
    {
        // Zero is reserved/invalid in RTP. Wrapping is harmless here because
        // a fresh peer connection is also a fresh SRTP association, but skip
        // it explicitly so a long-lived process never emits an invalid SSRC.
        auto value = nextRealtimeSsrc.fetch_add (1, std::memory_order_relaxed);
        if (value == 0)
            value = nextRealtimeSsrc.fetch_add (1, std::memory_order_relaxed);
        return value;
    }

    void queueRealtimeFrame (std::uint64_t callbackGeneration,
                             std::string peerId,
                             const bool video,
                             rtc::binary frame,
                             rtc::FrameInfo info)
    {
        const auto maximumBytes = video ? kMaximumRealtimeVideoAccessUnitBytes
                                        : kMaximumRealtimeAudioBytes;
        if (frame.empty() || frame.size() > maximumBytes)
        {
            diagnosticForGeneration (callbackGeneration,
                                     video ? "Dropped an invalid realtime H.264 access unit."
                                           : "Dropped an invalid realtime Opus packet.",
                                     std::move (peerId));
            return;
        }

        Event event;
        event.kind = video ? EventKind::realtimeVideo : EventKind::realtimeAudio;
        event.peerId = std::move (peerId);
        event.mediaKeyFrame = video ? (info.isKeyFrame || annexBContainsIdrNal (frame))
                                    : info.isKeyFrame;
        if (info.timestampSeconds.has_value())
            event.mediaTimestampMicros = std::chrono::duration_cast<std::chrono::microseconds> (
                *info.timestampSeconds).count();
        event.binary.reserve (frame.size());
        for (const auto byte : frame)
            event.binary.push_back (std::to_integer<std::uint8_t> (byte));
        queueEventForGeneration (callbackGeneration, std::move (event));
    }

    [[nodiscard]] bool configureRealtimeTracks (
        Peer& peer,
        const std::uint64_t callbackGeneration,
        const std::string& peerId,
        const std::string& localPeerId)
    {
#if RTC_ENABLE_MEDIA
        try
        {
            if (peer.connection == nullptr)
                return false;

            const auto audioSsrc = allocateRealtimeSsrc();
            auto audioDescription = rtc::Description::Audio (
                kRealtimeAudioMid, rtc::Description::Direction::SendRecv);
            audioDescription.addOpusCodec (kRealtimeOpusPayloadType);
            audioDescription.addSSRC (audioSsrc, "jamjar-audio-" + localPeerId);
            peer.realtimeAudio = peer.connection->addTrack (audioDescription);

            const auto audioRtp = std::make_shared<rtc::RtpPacketizationConfig> (
                audioSsrc, "jamjar-audio-" + localPeerId, kRealtimeOpusPayloadType,
                rtc::OpusRtpPacketizer::DefaultClockRate);
            const auto audioPacketizer = std::make_shared<rtc::OpusRtpPacketizer> (audioRtp);
            audioPacketizer->addToChain (std::make_shared<rtc::RtcpSrReporter> (audioRtp));
            audioPacketizer->addToChain (std::make_shared<rtc::RtcpNackResponder>());
            audioPacketizer->addToChain (std::make_shared<rtc::OpusRtpDepacketizer>());
            audioPacketizer->addToChain (std::make_shared<rtc::RtcpReceivingSession>());
            peer.realtimeAudio->setMediaHandler (audioPacketizer);

            const auto videoSsrc = allocateRealtimeSsrc();
            auto videoDescription = rtc::Description::Video (
                kRealtimeVideoMid, rtc::Description::Direction::SendRecv);
            videoDescription.addH264Codec (kRealtimeH264PayloadType);
            videoDescription.addSSRC (videoSsrc, "jamjar-video-" + localPeerId);
            peer.realtimeVideo = peer.connection->addTrack (videoDescription);

            const auto videoRtp = std::make_shared<rtc::RtpPacketizationConfig> (
                videoSsrc, "jamjar-video-" + localPeerId, kRealtimeH264PayloadType,
                rtc::H264RtpPacketizer::ClockRate);
            const auto videoPacketizer = std::make_shared<rtc::H264RtpPacketizer> (
                rtc::NalUnit::Separator::StartSequence, videoRtp);
            videoPacketizer->addToChain (std::make_shared<rtc::RtcpSrReporter> (videoRtp));
            videoPacketizer->addToChain (std::make_shared<rtc::RtcpNackResponder>());
            videoPacketizer->addToChain (std::make_shared<rtc::H264RtpDepacketizer> (
                rtc::NalUnit::Separator::StartSequence));
            videoPacketizer->addToChain (std::make_shared<rtc::RtcpReceivingSession>());
            peer.realtimeVideo->setMediaHandler (videoPacketizer);

            const auto weak = weak_from_this();
            peer.realtimeAudio->onFrame ([weak, callbackGeneration, peerId]
                                         (rtc::binary frame, rtc::FrameInfo info)
            {
                if (const auto state = weak.lock())
                    state->queueRealtimeFrame (callbackGeneration, peerId, false,
                                                std::move (frame), std::move (info));
            });
            peer.realtimeVideo->onFrame ([weak, callbackGeneration, peerId]
                                         (rtc::binary frame, rtc::FrameInfo info)
            {
                if (const auto state = weak.lock())
                    state->queueRealtimeFrame (callbackGeneration, peerId, true,
                                                std::move (frame), std::move (info));
            });
            return peer.realtimeAudio != nullptr && peer.realtimeVideo != nullptr;
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not configure realtime RTP tracks: ") + error.what(),
                                     peerId);
        }
#else
        juce::ignoreUnused (peer, callbackGeneration, peerId, localPeerId);
        diagnosticForGeneration (callbackGeneration,
                                 "This libdatachannel build has RTP media tracks disabled.", peerId);
#endif
        return false;
    }

    [[nodiscard]] std::shared_ptr<rtc::PeerConnection> makePeerConnection (
        const std::string& peerId,
        std::uint64_t callbackGeneration)
    {
        Config currentConfig;
        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration)
                return {};
            currentConfig = config;
        }

        try
        {
            auto connection = std::make_shared<rtc::PeerConnection> (makePeerConfiguration());
            const auto weak = weak_from_this();

            connection->onLocalDescription ([weak, callbackGeneration, peerId]
                                             (rtc::Description description)
            {
                if (const auto state = weak.lock())
                    state->onLocalDescription (callbackGeneration, peerId, std::move (description));
            });
            connection->onLocalCandidate ([weak, callbackGeneration, peerId]
                                           (rtc::Candidate candidate)
            {
                if (const auto state = weak.lock())
                    state->onLocalCandidate (callbackGeneration, peerId, std::move (candidate));
            });
            connection->onStateChange ([weak, callbackGeneration, peerId]
                                       (rtc::PeerConnection::State connectionState)
            {
                if (const auto state = weak.lock())
                    state->onPeerConnectionState (callbackGeneration, peerId, connectionState);
            });
            connection->onDataChannel ([weak, callbackGeneration, peerId]
                                       (std::shared_ptr<rtc::DataChannel> channel)
            {
                if (const auto state = weak.lock())
                    state->acceptRemoteDataChannel (callbackGeneration, peerId, std::move (channel));
            });

            Peer peer;
            peer.connection = connection;
            if (isRealtimeMode (currentConfig))
            {
                if (! configureRealtimeTracks (peer, callbackGeneration, peerId, currentConfig.peerId))
                {
                    connection->resetCallbacks();
                    connection->close();
                    return {};
                }
            }

            {
                std::scoped_lock lock (mutex);
                if (generation != callbackGeneration || peers.contains (peerId))
                    return {};

                peers.emplace (peerId, std::move (peer));
            }

            return connection;
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not create peer connection: ") + error.what(),
                                     peerId);
        }

        return {};
    }

    void bindDataChannel (std::uint64_t callbackGeneration,
                          const std::string& peerId,
                          const std::shared_ptr<rtc::DataChannel>& channel)
    {
        if (channel == nullptr)
            return;

        const auto channelLabel = std::string (channel->label());
        const auto weak = weak_from_this();
        channel->onOpen ([weak, callbackGeneration, peerId, channelLabel]
        {
            if (const auto state = weak.lock())
                state->onDataChannelOpen (callbackGeneration, peerId, channelLabel);
        });
        channel->onClosed ([weak, callbackGeneration, peerId, channelLabel]
        {
            if (const auto state = weak.lock())
                state->onDataChannelClosed (callbackGeneration, peerId, channelLabel);
        });
        channel->onError ([weak, callbackGeneration, peerId, channelLabel] (rtc::string message)
        {
            if (const auto state = weak.lock())
                state->diagnosticForGeneration (callbackGeneration,
                                                "DataChannel '" + channelLabel + "' error: " + message,
                                                peerId);
        });
        channel->onMessage ([weak, callbackGeneration, peerId, channelLabel]
                            (rtc::message_variant message)
        {
            if (const auto state = weak.lock())
                state->onDataChannelMessage (callbackGeneration, peerId, channelLabel, std::move (message));
        });
    }

    [[nodiscard]] bool createLocalDataChannels (std::uint64_t callbackGeneration,
                                                 const std::string& peerId,
                                                 const std::shared_ptr<rtc::PeerConnection>& connection)
    {
        try
        {
            rtc::DataChannelInit controlInit;
            controlInit.protocol = "ninjam-p2p-v1";

            rtc::DataChannelInit intervalInit;
            intervalInit.protocol = "ninjam-p2p-v1";
            intervalInit.reliability.unordered = false; // reliable, ordered SCTP

            const auto control = connection->createDataChannel (kControlChannelLabel, controlInit);
            const auto interval = connection->createDataChannel (kIntervalChannelLabel, intervalInit);
            if (control == nullptr || interval == nullptr)
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Could not create the required NINJAM DataChannels.",
                                         peerId);
                return false;
            }

            bindDataChannel (callbackGeneration, peerId, control);
            bindDataChannel (callbackGeneration, peerId, interval);

            std::scoped_lock lock (mutex);
            const auto iterator = peers.find (peerId);
            if (generation != callbackGeneration || iterator == peers.end()
                || iterator->second.connection != connection)
                return false;

            iterator->second.control = control;
            iterator->second.interval = interval;
            return true;
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not create DataChannels: ") + error.what(),
                                     peerId);
            return false;
        }
    }

    void beginOffer (std::uint64_t callbackGeneration, const std::string& peerId)
    {
        if (! isCurrent (callbackGeneration) || ! isIdentifier (peerId))
            return;

        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration || peerId == config.peerId || peers.contains (peerId))
                return;
        }

        const auto connection = makePeerConnection (peerId, callbackGeneration);
        if (connection == nullptr)
            return;

        if (! createLocalDataChannels (callbackGeneration, peerId, connection))
            return;

        try
        {
            // All channels are present before the offer is generated. The
            // remote peer only binds channels announced in this SDP.
            connection->setLocalDescription (rtc::Description::Type::Offer);
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not create WebRTC offer: ") + error.what(),
                                     peerId);
        }
    }

    void onLocalDescription (std::uint64_t callbackGeneration,
                             const std::string& peerId,
                             rtc::Description description)
    {
        if (! isCurrent (callbackGeneration))
            return;

        const auto type = description.type();
        const char* messageType = nullptr;
        if (type == rtc::Description::Type::Offer)
            messageType = "offer";
        else if (type == rtc::Description::Type::Answer)
            messageType = "answer";
        else
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Ignoring unsupported local SDP description type.",
                                     peerId);
            return;
        }

        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", messageType);
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        object.setProperty ("to", asJuceString (peerId));
        object.setProperty ("sdp", asJuceString (static_cast<rtc::string> (description)));

        std::string reason;
        if (! sendSignaling (callbackGeneration, makeJson (std::move (request)), &reason))
            diagnosticForGeneration (callbackGeneration, std::move (reason), peerId);
    }

    void onLocalCandidate (std::uint64_t callbackGeneration,
                           const std::string& peerId,
                           rtc::Candidate candidate)
    {
        if (! isCurrent (callbackGeneration))
            return;

        const auto candidateText = std::string (candidate.candidate());
        if (candidateText.empty() || candidateText.size() > 4 * 1024)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Ignoring an invalid local ICE candidate.",
                                     peerId);
            return;
        }

        auto candidateObject = makeObject();
        auto& candidateJson = objectFor (candidateObject);
        candidateJson.setProperty ("candidate", asJuceString (candidateText));
        const auto mid = std::string (candidate.mid());
        candidateJson.setProperty ("sdpMid", asJuceString (mid.empty() ? "0" : mid));

        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", "ice-candidate");
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        object.setProperty ("to", asJuceString (peerId));
        object.setProperty ("candidate", candidateObject);

        std::string reason;
        if (! sendSignaling (callbackGeneration, makeJson (std::move (request)), &reason))
            diagnosticForGeneration (callbackGeneration, std::move (reason), peerId);
    }

    void onPeerConnectionState (std::uint64_t callbackGeneration,
                                const std::string& peerId,
                                rtc::PeerConnection::State connectionState)
    {
        if (! isCurrent (callbackGeneration))
            return;

        Event event;
        event.kind = EventKind::peerConnectionState;
        event.peerId = peerId;
        event.detail = stateName (connectionState);
        queueEventForGeneration (callbackGeneration, std::move (event));

        if (connectionState == rtc::PeerConnection::State::Connected)
            reportConnectionPath (callbackGeneration, peerId);
    }

    // Says whether media goes straight to the peer or through a relay.
    void reportConnectionPath (std::uint64_t callbackGeneration, const std::string& peerId)
    {
        std::shared_ptr<rtc::PeerConnection> connection;
        {
            std::scoped_lock lock (mutex);
            const auto iterator = peers.find (peerId);
            if (generation != callbackGeneration || iterator == peers.end())
                return;
            connection = iterator->second.connection;
        }

        rtc::Candidate local, remote;
        if (connection == nullptr || ! connection->getSelectedCandidatePair (&local, &remote))
            return;
        const auto relayed = local.type() == rtc::Candidate::Type::Relayed
                          || remote.type() == rtc::Candidate::Type::Relayed;
        diagnosticForGeneration (callbackGeneration,
                                 relayed ? "Connected through a TURN relay." : "Connected directly.",
                                 peerId);
    }

    void acceptRemoteDataChannel (std::uint64_t callbackGeneration,
                                  const std::string& peerId,
                                  std::shared_ptr<rtc::DataChannel> channel)
    {
        if (! isCurrent (callbackGeneration) || channel == nullptr)
            return;

        const auto label = std::string (channel->label());
        if (label != kControlChannelLabel && label != kIntervalChannelLabel)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Closing an unknown remote DataChannel.",
                                     peerId);
            channel->close();
            return;
        }

        bindDataChannel (callbackGeneration, peerId, channel);
        std::scoped_lock lock (mutex);
        const auto iterator = peers.find (peerId);
        if (generation != callbackGeneration || iterator == peers.end())
            return;

        if (label == kControlChannelLabel)
            iterator->second.control = std::move (channel);
        else
            iterator->second.interval = std::move (channel);
    }

    [[nodiscard]] bool bothChannelsOpen (const Peer& peer) const
    {
        return peer.control != nullptr && peer.control->isOpen()
            && peer.interval != nullptr && peer.interval->isOpen();
    }

    void onDataChannelOpen (std::uint64_t callbackGeneration,
                            const std::string& peerId,
                            const std::string& label)
    {
        if (! isCurrent (callbackGeneration))
            return;

        bool announce = false;
        {
            std::scoped_lock lock (mutex);
            const auto iterator = peers.find (peerId);
            if (generation != callbackGeneration || iterator == peers.end())
                return;

            if (! iterator->second.announcedReady && bothChannelsOpen (iterator->second))
            {
                iterator->second.announcedReady = true;
                announce = true;
            }
        }

        Event event;
        event.kind = EventKind::dataChannelOpened;
        event.peerId = peerId;
        event.detail = label;
        queueEventForGeneration (callbackGeneration, std::move (event));

        if (announce)
            sendRelayDataChannelReady (callbackGeneration, peerId);
    }

    void onDataChannelClosed (std::uint64_t callbackGeneration,
                              const std::string& peerId,
                              const std::string& label)
    {
        if (! isCurrent (callbackGeneration))
            return;

        Event event;
        event.kind = EventKind::dataChannelClosed;
        event.peerId = peerId;
        event.detail = label;
        queueEventForGeneration (callbackGeneration, std::move (event));
    }

    void sendRelayDataChannelReady (std::uint64_t callbackGeneration, const std::string& peerId)
    {
        auto data = makeObject();
        objectFor (data).setProperty ("protocolVersion", 1);

        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", "control");
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        object.setProperty ("to", asJuceString (peerId));
        object.setProperty ("kind", "data-channel-ready");
        object.setProperty ("data", data);

        std::string reason;
        if (! sendSignaling (callbackGeneration, makeJson (std::move (request)), &reason))
            diagnosticForGeneration (callbackGeneration, std::move (reason), peerId);
    }

    void onDataChannelMessage (std::uint64_t callbackGeneration,
                               const std::string& peerId,
                               const std::string& label,
                               rtc::message_variant message)
    {
        if (! isCurrent (callbackGeneration))
            return;

        if (label == kControlChannelLabel)
        {
            const auto* text = std::get_if<rtc::string> (&message);
            if (text == nullptr || text->empty() || text->size() > kMaximumControlBytes)
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped malformed direct control message.",
                                         peerId);
                return;
            }

            juce::var parsed;
            const juce::DynamicObject* object = nullptr;
            if (! parseObject (*text, parsed, object))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped non-object direct control JSON.",
                                         peerId);
                return;
            }

            Event event;
            event.kind = EventKind::peerControl;
            event.peerId = peerId;
            event.payloadJson = *text;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (label != kIntervalChannelLabel)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped message from unknown DataChannel.",
                                     peerId);
            return;
        }

        const auto* binary = std::get_if<rtc::binary> (&message);
        std::size_t maximumBytes = 0;
        {
            std::scoped_lock lock (mutex);
            maximumBytes = std::clamp (config.maxIntervalMessageBytes,
                                       kMinimumIntervalMessageBytes,
                                       kMaximumIntervalMessageBytes);
        }

        if (binary == nullptr || binary->empty() || binary->size() > maximumBytes)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped malformed interval DataChannel message.",
                                     peerId);
            return;
        }

        Event event;
        event.kind = EventKind::intervalData;
        event.peerId = peerId;
        event.binary.reserve (binary->size());
        for (const auto byte : *binary)
            event.binary.push_back (std::to_integer<std::uint8_t> (byte));
        queueEventForGeneration (callbackGeneration, std::move (event));
    }

    void removePeer (std::uint64_t callbackGeneration, const std::string& peerId)
    {
        std::shared_ptr<rtc::PeerConnection> connection;
        {
            std::scoped_lock lock (mutex);
            if (generation != callbackGeneration)
                return;

            const auto iterator = peers.find (peerId);
            if (iterator == peers.end())
                return;

            connection = std::move (iterator->second.connection);
            peers.erase (iterator);
        }

        if (connection != nullptr)
        {
            connection->resetCallbacks();
            connection->close();
        }
    }

    void onOffer (std::uint64_t callbackGeneration,
                  const std::string& peerId,
                  const std::string& sdp)
    {
        if (! isIdentifier (peerId) || sdp.empty() || sdp.size() > 48 * 1024)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped malformed WebRTC offer.",
                                     peerId);
            return;
        }

        // A new joiner is the answerer. If a stale peer connection exists,
        // replace it rather than accidentally creating two SCTP associations.
        removePeer (callbackGeneration, peerId);
        const auto connection = makePeerConnection (peerId, callbackGeneration);
        if (connection == nullptr)
            return;

        try
        {
            connection->setRemoteDescription (rtc::Description (sdp, rtc::Description::Type::Offer));
            connection->setLocalDescription (rtc::Description::Type::Answer);
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not answer WebRTC offer: ") + error.what(),
                                     peerId);
            removePeer (callbackGeneration, peerId);
        }
    }

    void onAnswer (std::uint64_t callbackGeneration,
                   const std::string& peerId,
                   const std::string& sdp)
    {
        if (! isIdentifier (peerId) || sdp.empty() || sdp.size() > 48 * 1024)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped malformed WebRTC answer.",
                                     peerId);
            return;
        }

        std::shared_ptr<rtc::PeerConnection> connection;
        bool unknownPeer = false;
        {
            std::scoped_lock lock (mutex);
            const auto iterator = peers.find (peerId);
            if (generation != callbackGeneration || iterator == peers.end())
                unknownPeer = true;
            else
                connection = iterator->second.connection;
        }

        if (unknownPeer)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped answer for an unknown peer connection.",
                                     peerId);
            return;
        }

        try
        {
            connection->setRemoteDescription (rtc::Description (sdp, rtc::Description::Type::Answer));
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not apply WebRTC answer: ") + error.what(),
                                     peerId);
        }
    }

    void onRemoteCandidate (std::uint64_t callbackGeneration,
                            const std::string& peerId,
                            const juce::DynamicObject& message)
    {
        const auto candidateValue = message.getProperty ("candidate");
        if (candidateValue.isVoid() || candidateValue.isUndefined())
        {
            // The service uses JSON null for end-of-candidates. libdatachannel
            // needs no explicit marker here, so this is intentionally a no-op.
            return;
        }

        const auto* candidateObject = candidateValue.getDynamicObject();
        if (candidateObject == nullptr)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped malformed remote ICE candidate.",
                                     peerId);
            return;
        }

        const auto candidate = stringProperty (*candidateObject, "candidate", 4 * 1024);
        auto mid = stringProperty (*candidateObject, "sdpMid", 128);
        if (! candidate.has_value())
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped remote ICE candidate without candidate text.",
                                     peerId);
            return;
        }
        if (! mid.has_value())
            mid = "0";

        std::shared_ptr<rtc::PeerConnection> connection;
        bool unknownPeer = false;
        {
            std::scoped_lock lock (mutex);
            const auto iterator = peers.find (peerId);
            if (generation != callbackGeneration || iterator == peers.end())
                unknownPeer = true;
            else
                connection = iterator->second.connection;
        }

        if (unknownPeer)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped ICE candidate for an unknown peer connection.",
                                     peerId);
            return;
        }

        try
        {
            connection->addRemoteCandidate (rtc::Candidate (*candidate, *mid));
        }
        catch (const std::exception& error)
        {
            diagnosticForGeneration (callbackGeneration,
                                     std::string ("Could not apply remote ICE candidate: ") + error.what(),
                                     peerId);
        }
    }

    void handleSignalingMessage (std::uint64_t callbackGeneration, rtc::message_variant message)
    {
        if (! isCurrent (callbackGeneration))
            return;

        const auto* text = std::get_if<rtc::string> (&message);
        if (text == nullptr)
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped an unexpected binary signalling message.");
            return;
        }

        juce::var parsed;
        const juce::DynamicObject* object = nullptr;
        std::string parseError;
        if (! parseObject (*text, parsed, object, &parseError))
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped invalid signalling JSON: " + parseError);
            return;
        }

        const auto type = stringProperty (*object, "type", 64);
        if (! type.has_value())
        {
            diagnosticForGeneration (callbackGeneration,
                                     "Dropped signalling JSON without a message type.");
            return;
        }

        const auto original = std::string (*text);
        const auto peerId = stringProperty (*object, "from", 64);

        if (*type == "hello")
        {
            Event event;
            event.kind = EventKind::diagnostic;
            event.detail = "Signalling hello received.";
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "welcome")
        {
            {
                std::scoped_lock lock (mutex);
                if (generation != callbackGeneration)
                    return;
                joined = true;
            }

            Event event;
            event.kind = EventKind::roomWelcome;
            event.payloadJson = takeIceServers (callbackGeneration, parsed, original);
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "room-state")
        {
            Event event;
            event.kind = EventKind::roomState;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "peer-joined")
        {
            const auto* peerObject = object->getProperty ("peer").getDynamicObject();
            const auto joinedPeer = peerObject == nullptr
                ? std::optional<std::string> {}
                : stringProperty (*peerObject, "peerId", 64);
            if (! joinedPeer.has_value() || ! isIdentifier (*joinedPeer))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped peer-joined event with invalid peer ID.");
                return;
            }

            Event event;
            event.kind = EventKind::peerJoined;
            event.peerId = *joinedPeer;
            event.payloadJson = takeIceServers (callbackGeneration, parsed, original);
            queueEventForGeneration (callbackGeneration, std::move (event));

            // The existing peer is always the offerer. A just-joined peer
            // receives offers from everyone already in the room instead.
            beginOffer (callbackGeneration, *joinedPeer);
            return;
        }

        if (*type == "peer-left")
        {
            const auto leavingPeer = stringProperty (*object, "peerId", 64);
            if (! leavingPeer.has_value() || ! isIdentifier (*leavingPeer))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped peer-left event with invalid peer ID.");
                return;
            }

            removePeer (callbackGeneration, *leavingPeer);
            Event event;
            event.kind = EventKind::peerLeft;
            event.peerId = *leavingPeer;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "host-changed")
        {
            Event event;
            event.kind = EventKind::hostChanged;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "timing-scheduled" || *type == "schedule-accepted")
        {
            Event event;
            event.kind = EventKind::timingScheduled;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "timing-applied")
        {
            Event event;
            event.kind = EventKind::timingApplied;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "hangout-changed" || *type == "hangout-accepted")
        {
            Event event;
            event.kind = EventKind::hangoutChanged;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "playback" || *type == "playback-accepted")
        {
            Event event;
            event.kind = EventKind::playbackChanged;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "offer" || *type == "answer")
        {
            if (! peerId.has_value() || ! isIdentifier (*peerId))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped SDP relay without a valid sender.");
                return;
            }
            const auto sdp = stringProperty (*object, "sdp", 48 * 1024);
            if (! sdp.has_value())
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped SDP relay without valid SDP.",
                                         *peerId);
                return;
            }

            if (*type == "offer")
                onOffer (callbackGeneration, *peerId, *sdp);
            else
                onAnswer (callbackGeneration, *peerId, *sdp);
            return;
        }

        if (*type == "ice-candidate")
        {
            if (! peerId.has_value() || ! isIdentifier (*peerId))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped ICE relay without a valid sender.");
                return;
            }
            onRemoteCandidate (callbackGeneration, *peerId, *object);
            return;
        }

        if (*type == "control")
        {
            if (! peerId.has_value() || ! isIdentifier (*peerId))
            {
                diagnosticForGeneration (callbackGeneration,
                                         "Dropped signalling control relay without a valid sender.");
                return;
            }

            Event event;
            event.kind = EventKind::peerControl;
            event.peerId = *peerId;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "relay-accepted")
        {
            Event event;
            event.kind = EventKind::relayAccepted;
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "left")
        {
            closePeersForGeneration (callbackGeneration);
            {
                std::scoped_lock lock (mutex);
                if (generation == callbackGeneration)
                    joined = false;
            }

            Event event;
            event.kind = EventKind::roomState;
            event.detail = "left";
            event.payloadJson = original;
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        if (*type == "error")
        {
            Event event;
            event.kind = EventKind::serverError;
            event.payloadJson = original;
            event.detail = stringProperty (*object, "message", 1024).value_or ("Signalling service rejected a request.");
            queueEventForGeneration (callbackGeneration, std::move (event));
            return;
        }

        diagnosticForGeneration (callbackGeneration,
                                 "Ignoring unsupported signalling message type '" + *type + "'.");
    }

    [[nodiscard]] bool start (Config newConfig, std::string* reason)
    {
        if (! isSignalingUrl (newConfig.signalingUrl))
        {
            setReason (reason, "The signalling URL must be a ws:// or wss:// URL without whitespace.");
            return false;
        }
        if (! isIdentifier (newConfig.roomId) || ! isIdentifier (newConfig.peerId))
        {
            setReason (reason, "Room ID and peer ID must be 3–64 character signalling identifiers.");
            return false;
        }
        if (! isDisplayName (newConfig.displayName))
        {
            setReason (reason, "Display name must be 1–48 printable characters.");
            return false;
        }
        if ((! newConfig.country.empty()
             && (newConfig.country.size() != 2
                 || ! std::all_of (newConfig.country.begin(), newConfig.country.end(),
                                   [] (const char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); })))
            || newConfig.instrument.size() > 48)
        {
            setReason (reason, "Profile country must be an ISO alpha-2 code and instrument at most 48 characters.");
            return false;
        }
        if (newConfig.roomMode != RoomMode::interval && newConfig.roomMode != RoomMode::realtime)
        {
            setReason (reason, "Room mode is invalid.");
            return false;
        }
        if (newConfig.roomKind != "jam" && newConfig.roomKind != "hangout")
        {
            setReason (reason, "Room kind must be jam or hangout.");
            return false;
        }
        if (newConfig.roomKind == "hangout" && newConfig.roomMode != RoomMode::realtime)
        {
            setReason (reason, "Hangout rooms use the realtime transport.");
            return false;
        }
        if (newConfig.roomMode == RoomMode::interval && newConfig.initialTiming.has_value()
            && (! std::isfinite (newConfig.initialTiming->bpm)
                || newConfig.initialTiming->bpm < 20.0
                || newConfig.initialTiming->bpm > 400.0
                || newConfig.initialTiming->beatsPerInterval == 0
                || newConfig.initialTiming->beatsPerInterval > 256
                || newConfig.initialTiming->epochUnixMilliseconds <= 0))
        {
            setReason (reason, "Initial BPM, BPI, or room epoch is invalid.");
            return false;
        }
        if (newConfig.iceServers.size() > 16
            || std::any_of (newConfig.iceServers.begin(), newConfig.iceServers.end(), [] (const IceServer& server)
            {
                return server.url.empty() || server.url.size() > 1024
                    || server.username.size() > 1024 || server.credential.size() > 1024;
            }))
        {
            setReason (reason, "At most 16 bounded STUN/TURN URLs may be supplied.");
            return false;
        }

        stop();
        const auto signalingUrl = newConfig.signalingUrl;

        std::uint64_t callbackGeneration = 0;
        std::shared_ptr<rtc::WebSocket> socket;
        try
        {
            rtc::WebSocket::Configuration websocketConfiguration;
            websocketConfiguration.maxMessageSize = kMaximumSignalingBytes;
            websocketConfiguration.pingInterval = std::chrono::seconds (20);
            socket = std::make_shared<rtc::WebSocket> (websocketConfiguration);
        }
        catch (const std::exception& error)
        {
            setReason (reason, std::string ("Could not construct WebSocket: ") + error.what());
            return false;
        }

        {
            std::scoped_lock lock (mutex);
            ++generation;
            callbackGeneration = generation;
            config = std::move (newConfig);
            suppliedIceServers.clear();
            droppedEventCount = 0;
            signaling = socket;
            signalingOpen = false;
            joined = false;
        }

        const auto weak = weak_from_this();
        socket->onOpen ([weak, callbackGeneration]
        {
            if (const auto state = weak.lock())
                state->onSignalingOpen (callbackGeneration);
        });
        socket->onClosed ([weak, callbackGeneration]
        {
            if (const auto state = weak.lock())
                state->onSignalingClosed (callbackGeneration);
        });
        socket->onError ([weak, callbackGeneration] (rtc::string message)
        {
            if (const auto state = weak.lock())
                state->onSignalingError (callbackGeneration, std::move (message));
        });
        socket->onMessage ([weak, callbackGeneration] (rtc::message_variant message)
        {
            if (const auto state = weak.lock())
                state->handleSignalingMessage (callbackGeneration, std::move (message));
        });

        try
        {
            socket->open (signalingUrl);
        }
        catch (const std::exception& error)
        {
            setReason (reason, std::string ("Could not open signalling WebSocket: ") + error.what());
            socket->resetCallbacks();
            socket->forceClose();
            std::scoped_lock lock (mutex);
            if (generation == callbackGeneration)
                signaling.reset();
            return false;
        }

        return true;
    }

    [[nodiscard]] bool requestLeave (std::string* reason)
    {
        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", "leave");
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        return sendSignalingForCurrentConnection (makeJson (std::move (request)), reason);
    }

    void stop()
    {
        std::shared_ptr<rtc::WebSocket> socket;
        std::vector<std::shared_ptr<rtc::PeerConnection>> connections;
        {
            std::scoped_lock lock (mutex);
            ++generation;
            signalingOpen = false;
            joined = false;
            // Events describe a particular join/session.  Do not let events
            // already queued for the old room reach a caller after leave or
            // reconnect; callbacks still in flight are rejected by
            // queueEventForGeneration().
            events.clear();
            socket = std::move (signaling);
            for (auto& [peerId, peer] : peers)
            {
                juce::ignoreUnused (peerId);
                if (peer.connection != nullptr)
                    connections.push_back (std::move (peer.connection));
            }
            peers.clear();
        }

        if (socket != nullptr)
        {
            socket->resetCallbacks();
            socket->close();
        }
        for (const auto& connection : connections)
        {
            connection->resetCallbacks();
            connection->close();
        }
    }

    [[nodiscard]] Status status() const
    {
        std::scoped_lock lock (mutex);
        Status status;
        status.signalingOpen = signalingOpen;
        status.joined = joined;
        status.peerConnectionCount = peers.size();
        for (const auto& [peerId, peer] : peers)
        {
            juce::ignoreUnused (peerId);
            if (bothChannelsOpen (peer))
                ++status.readyDataChannelPeerCount;
            if (peer.realtimeAudio != nullptr && peer.realtimeVideo != nullptr
                && peer.realtimeAudio->isOpen() && peer.realtimeVideo->isOpen())
                ++status.readyRealtimeMediaPeerCount;
        }
        status.droppedEventCount = droppedEventCount;
        status.roomId = config.roomId;
        status.peerId = config.peerId;
        return status;
    }

    [[nodiscard]] std::vector<Event> takeEvents()
    {
        std::scoped_lock lock (mutex);
        std::vector<Event> result;
        result.swap (events);
        return result;
    }

    [[nodiscard]] std::shared_ptr<rtc::DataChannel> channelFor (const std::string& peerId,
                                                                 bool control,
                                                                 std::size_t* maximumBytes = nullptr) const
    {
        std::scoped_lock lock (mutex);
        const auto iterator = peers.find (peerId);
        if (iterator == peers.end())
            return {};

        if (maximumBytes != nullptr)
            *maximumBytes = std::clamp (config.maxIntervalMessageBytes,
                                        kMinimumIntervalMessageBytes,
                                        kMaximumIntervalMessageBytes);
        return control ? iterator->second.control : iterator->second.interval;
    }

    [[nodiscard]] bool sendDirectControl (const std::string& peerId,
                                           const std::string& json,
                                           std::string* reason)
    {
        juce::var parsed;
        const juce::DynamicObject* object = nullptr;
        if (json.size() > kMaximumControlBytes || ! parseObject (json, parsed, object, reason))
        {
            if (reason != nullptr && reason->empty())
                *reason = "Direct control JSON exceeds its 4 KiB limit.";
            return false;
        }

        const auto channel = channelFor (peerId, true);
        if (channel == nullptr || ! channel->isOpen())
        {
            setReason (reason, "The peer control DataChannel is not open.");
            return false;
        }

        try
        {
            if (! channel->send (rtc::string (json)))
            {
                setReason (reason, "The peer control DataChannel is back-pressured.");
                return false;
            }
        }
        catch (const std::exception& error)
        {
            setReason (reason, std::string ("Could not send direct control JSON: ") + error.what());
            return false;
        }

        return true;
    }

    [[nodiscard]] std::size_t broadcastDirectControl (const std::string& json,
                                                       std::string* reason)
    {
        std::vector<std::string> peerIds;
        {
            std::scoped_lock lock (mutex);
            peerIds.reserve (peers.size());
            for (const auto& [peerId, peer] : peers)
            {
                juce::ignoreUnused (peer);
                peerIds.push_back (peerId);
            }
        }

        std::size_t sent = 0;
        std::string firstFailure;
        for (const auto& peerId : peerIds)
        {
            std::string peerReason;
            if (sendDirectControl (peerId, json, &peerReason))
                ++sent;
            else if (firstFailure.empty())
                firstFailure = std::move (peerReason);
        }
        if (sent == 0 && ! firstFailure.empty())
            setReason (reason, std::move (firstFailure));
        return sent;
    }

    [[nodiscard]] bool sendIntervalBytes (const std::string& peerId,
                                           std::span<const std::uint8_t> bytes,
                                           std::string* reason)
    {
        std::size_t maximumBytes = 0;
        const auto channel = channelFor (peerId, false, &maximumBytes);
        if (bytes.empty() || bytes.size() > maximumBytes)
        {
            setReason (reason, "Interval packet is empty or exceeds the configured DataChannel packet cap.");
            return false;
        }
        if (channel == nullptr || ! channel->isOpen())
        {
            setReason (reason, "The peer interval DataChannel is not open.");
            return false;
        }
        if (channel->maxMessageSize() != 0 && bytes.size() > channel->maxMessageSize())
        {
            setReason (reason, "Interval packet exceeds the negotiated DataChannel packet cap.");
            return false;
        }

        try
        {
            if (! channel->send (reinterpret_cast<const rtc::byte*> (bytes.data()), bytes.size()))
            {
                setReason (reason, "The peer interval DataChannel is back-pressured.");
                return false;
            }
        }
        catch (const std::exception& error)
        {
            setReason (reason, std::string ("Could not send interval packet: ") + error.what());
            return false;
        }

        return true;
    }

    [[nodiscard]] std::size_t broadcastInterval (std::span<const std::uint8_t> bytes,
                                                  std::string* reason)
    {
        std::vector<std::string> peerIds;
        {
            std::scoped_lock lock (mutex);
            peerIds.reserve (peers.size());
            for (const auto& [peerId, peer] : peers)
            {
                juce::ignoreUnused (peer);
                peerIds.push_back (peerId);
            }
        }

        std::size_t sent = 0;
        std::string firstFailure;
        for (const auto& peerId : peerIds)
        {
            std::string peerReason;
            if (sendIntervalBytes (peerId, bytes, &peerReason))
                ++sent;
            else if (firstFailure.empty())
                firstFailure = std::move (peerReason);
        }

        if (sent == 0 && ! firstFailure.empty())
            setReason (reason, std::move (firstFailure));
        return sent;
    }

    [[nodiscard]] std::size_t broadcastRealtimeFrame (
        const std::span<const std::uint8_t> bytes,
        const std::int64_t timestampMicros,
        const bool video,
        const bool keyFrame,
        std::string* reason)
    {
        const auto maximumBytes = video ? kMaximumRealtimeVideoAccessUnitBytes
                                        : kMaximumRealtimeAudioBytes;
        if (bytes.empty() || bytes.size() > maximumBytes || timestampMicros < 0)
        {
            setReason (reason, video ? "Realtime H.264 access unit is invalid or too large."
                                    : "Realtime Opus packet is invalid or too large.");
            return 0;
        }

        std::vector<std::shared_ptr<rtc::Track>> tracks;
        {
            std::scoped_lock lock (mutex);
            if (! isRealtimeMode (config))
            {
                setReason (reason, "Realtime RTP media is available only in a realtime room.");
                return 0;
            }

            tracks.reserve (peers.size());
            for (const auto& [peerId, peer] : peers)
            {
                juce::ignoreUnused (peerId);
                const auto& track = video ? peer.realtimeVideo : peer.realtimeAudio;
                if (track != nullptr && track->isOpen())
                    tracks.push_back (track);
            }
        }

        if (tracks.empty())
        {
            setReason (reason, "No direct realtime RTP tracks are open yet.");
            return 0;
        }

        const auto frameTime = std::chrono::duration<double, std::micro> (
            static_cast<double> (timestampMicros));
        std::size_t sent = 0;
        std::string firstFailure;
        for (const auto& track : tracks)
        {
            try
            {
                rtc::FrameInfo frameInfo { frameTime };
                frameInfo.isKeyFrame = keyFrame;
                track->sendFrame (reinterpret_cast<const rtc::byte*> (bytes.data()), bytes.size(),
                                  std::move (frameInfo));
                ++sent;
            }
            catch (const std::exception& error)
            {
                if (firstFailure.empty())
                    firstFailure = error.what();
            }
        }

        if (sent == 0)
            setReason (reason, firstFailure.empty() ? "Realtime RTP send failed." : firstFailure);
        return sent;
    }

    [[nodiscard]] bool requestTiming (double bpm,
                                      std::uint32_t beatsPerInterval,
                                      std::optional<std::uint64_t> effectiveIntervalId,
                                      std::string* reason)
    {
        if (! std::isfinite (bpm) || bpm < 20.0 || bpm > 400.0
            || beatsPerInterval == 0 || beatsPerInterval > 256)
        {
            setReason (reason, "BPM must be 20–400 and BPI must be 1–256.");
            return false;
        }

        auto request = makeObject();
        auto& object = objectFor (request);
        object.setProperty ("type", "schedule-timing");
        object.setProperty ("requestId", asJuceString (nextRequestId()));
        object.setProperty ("bpm", bpm);
        object.setProperty ("bpi", static_cast<int> (beatsPerInterval));
        if (effectiveIntervalId.has_value())
        {
            if (*effectiveIntervalId > static_cast<std::uint64_t> (std::numeric_limits<std::int64_t>::max()))
            {
                setReason (reason, "The effective interval ID is outside the signalling JSON integer range.");
                return false;
            }
            object.setProperty ("effectiveIntervalId", static_cast<juce::int64> (*effectiveIntervalId));
        }

        return sendSignalingForCurrentConnection (makeJson (std::move (request)), reason);
    }

    [[nodiscard]] bool sendRoomFields (const char* type,
                                       const std::string& fieldsJson,
                                       std::string* reason)
    {
        if (fieldsJson.empty() || fieldsJson.size() > 8 * 1024)
        {
            setReason (reason, "Hangout fields must be a JSON object under 8 KiB.");
            return false;
        }

        juce::var parsed;
        const juce::DynamicObject* fields = nullptr;
        std::string parseError;
        if (! parseObject (fieldsJson, parsed, fields, &parseError) || fields == nullptr)
        {
            setReason (reason, "Hangout fields must be a JSON object: " + parseError);
            return false;
        }

        const auto open = fieldsJson.find ('{');
        const auto close = fieldsJson.rfind ('}');
        if (open == std::string::npos || close == std::string::npos || close <= open)
        {
            setReason (reason, "Hangout fields must be a JSON object.");
            return false;
        }

        const auto body = fieldsJson.substr (open + 1, close - open - 1);
        const auto hasBody = body.find_first_not_of (" \t\r\n") != std::string::npos;

        // Our type/requestId are appended last so they win over any
        // duplicate keys a caller might have included in the fields.
        std::string json = "{";
        if (hasBody)
            json += body + ",";
        json += "\"type\":\"" + std::string (type)
              + "\",\"requestId\":\"" + nextRequestId() + "\"}";

        return sendSignalingForCurrentConnection (json, reason);
    }
};

NativeSignalingTransport::NativeSignalingTransport()
    : impl (std::make_shared<Impl>())
{
}

NativeSignalingTransport::~NativeSignalingTransport()
{
    disconnect();
}

bool NativeSignalingTransport::connect (Config config, std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl->start (std::move (config), reason);
#else
    juce::ignoreUnused (config);
    setReason (reason, "This libdatachannel build has WebSocket support disabled. Reconfigure with NO_WEBSOCKET=OFF.");
    return false;
#endif
}

bool NativeSignalingTransport::leave (std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl->requestLeave (reason);
#else
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

void NativeSignalingTransport::disconnect()
{
    if (impl != nullptr)
        impl->stop();
}

NativeSignalingTransport::Status NativeSignalingTransport::getStatus() const
{
    return impl != nullptr ? impl->status() : Status {};
}

std::vector<NativeSignalingTransport::Event> NativeSignalingTransport::drainEvents()
{
    return impl != nullptr ? impl->takeEvents() : std::vector<Event> {};
}

bool NativeSignalingTransport::sendPeerControl (const std::string& peerId,
                                                 const std::string& json,
                                                 std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    if (impl == nullptr || ! isIdentifier (peerId))
    {
        setReason (reason, "Peer ID is invalid.");
        return false;
    }
    return impl->sendDirectControl (peerId, json, reason);
#else
    juce::ignoreUnused (peerId, json);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

std::size_t NativeSignalingTransport::sendPeerControlToAll (const std::string& json,
                                                             std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl != nullptr ? impl->broadcastDirectControl (json, reason) : 0;
#else
    juce::ignoreUnused (json);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return 0;
#endif
}

bool NativeSignalingTransport::sendInterval (const std::string& peerId,
                                              std::span<const std::uint8_t> bytes,
                                              std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    if (impl == nullptr || ! isIdentifier (peerId))
    {
        setReason (reason, "Peer ID is invalid.");
        return false;
    }
    return impl->sendIntervalBytes (peerId, bytes, reason);
#else
    juce::ignoreUnused (peerId, bytes);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

std::size_t NativeSignalingTransport::sendIntervalToAll (std::span<const std::uint8_t> bytes,
                                                          std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl != nullptr ? impl->broadcastInterval (bytes, reason) : 0;
#else
    juce::ignoreUnused (bytes);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return 0;
#endif
}

std::size_t NativeSignalingTransport::sendRealtimeAudioToAll (
    const std::span<const std::uint8_t> opusPacket,
    const std::int64_t timestampMicros,
    std::string* reason)
{
#if RTC_ENABLE_MEDIA
    return impl != nullptr ? impl->broadcastRealtimeFrame (opusPacket, timestampMicros,
                                                           false, false, reason)
                           : 0;
#else
    juce::ignoreUnused (opusPacket, timestampMicros);
    setReason (reason, "This libdatachannel build has RTP media tracks disabled.");
    return 0;
#endif
}

std::size_t NativeSignalingTransport::sendRealtimeVideoToAll (
    const std::span<const std::uint8_t> h264AccessUnit,
    const std::int64_t timestampMicros,
    const bool keyFrame,
    std::string* reason)
{
#if RTC_ENABLE_MEDIA
    return impl != nullptr ? impl->broadcastRealtimeFrame (h264AccessUnit, timestampMicros,
                                                           true, keyFrame, reason)
                           : 0;
#else
    juce::ignoreUnused (h264AccessUnit, timestampMicros, keyFrame);
    setReason (reason, "This libdatachannel build has RTP media tracks disabled.");
    return 0;
#endif
}

bool NativeSignalingTransport::scheduleTiming (double bpm,
                                                std::uint32_t beatsPerInterval,
                                                std::optional<std::uint64_t> effectiveIntervalId,
                                                std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl != nullptr
        && impl->requestTiming (bpm, beatsPerInterval, effectiveIntervalId, reason);
#else
    juce::ignoreUnused (bpm, beatsPerInterval, effectiveIntervalId);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

bool NativeSignalingTransport::sendHangoutSettings (const std::string& settingsJson,
                                                    std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl != nullptr && impl->sendRoomFields ("hangout-settings", settingsJson, reason);
#else
    juce::ignoreUnused (settingsJson);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

bool NativeSignalingTransport::sendPlaybackUpdate (const std::string& updateJson,
                                                   std::string* reason)
{
#if RTC_ENABLE_WEBSOCKET
    return impl != nullptr && impl->sendRoomFields ("playback-update", updateJson, reason);
#else
    juce::ignoreUnused (updateJson);
    setReason (reason, "This libdatachannel build has WebSocket support disabled.");
    return false;
#endif
}

} // namespace ninjam::network
