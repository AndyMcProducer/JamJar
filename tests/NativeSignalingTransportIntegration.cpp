#include "NativeSignalingTransport.h"

#include "AvIntervalTransport.h"

#include <juce_core/juce_core.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace
{

using Clock = std::chrono::steady_clock;
using Transport = ninjam::network::NativeSignalingTransport;

struct ObservedEvents
{
    bool joined = false;
    bool channelsReady = false;
    bool receivedInterval = false;
    bool realtimeTracksReady = false;
    bool receivedRealtimeAudio = false;
    bool receivedRealtimeVideo = false;
    bool timingScheduled = false;
    std::string path;
    std::vector<std::string> failures;
};

void consumeEvents (Transport& transport,
                    ObservedEvents& observed,
                    const std::vector<std::uint8_t>& expectedInterval,
                    const std::vector<std::uint8_t>& expectedRealtimeAudio = {})
{
    for (auto event : transport.drainEvents())
    {
        switch (event.kind)
        {
            case Transport::EventKind::roomWelcome:
                observed.joined = true;
                if (event.payloadJson.find ("iceServers") != std::string::npos)
                    observed.failures.push_back ("relay logins were passed on with the welcome");
                break;

            case Transport::EventKind::diagnostic:
                if (event.detail.rfind ("Connected ", 0) == 0)
                    observed.path = event.detail;
                break;

            case Transport::EventKind::dataChannelOpened:
                // Each pair exposes both labelled channels. The status count
                // below confirms that the connection is actually usable.
                observed.channelsReady = true;
                break;

            case Transport::EventKind::intervalData:
                observed.receivedInterval = event.binary == expectedInterval;
                if (! observed.receivedInterval)
                    observed.failures.push_back ("received interval bytes differed from the sent fragment");
                break;

            case Transport::EventKind::realtimeAudio:
                if (! expectedRealtimeAudio.empty())
                {
                    observed.receivedRealtimeAudio = event.binary == expectedRealtimeAudio;
                    if (! observed.receivedRealtimeAudio)
                        observed.failures.push_back ("received realtime Opus bytes differed from the sent packet");
                }
                break;

            case Transport::EventKind::realtimeVideo:
                if (! expectedRealtimeAudio.empty())
                {
                    // The test sender's tiny Annex-B IDR access unit is
                    // intentionally not decoded here; this asserts native
                    // RTP H.264 packetization/depacketization, not a codec.
                    observed.receivedRealtimeVideo = ! event.binary.empty();
                }
                break;

            case Transport::EventKind::timingScheduled:
                observed.timingScheduled = true;
                break;

            case Transport::EventKind::signalingError:
            case Transport::EventKind::serverError:
                observed.failures.push_back (event.detail.empty() ? "signalling error" : event.detail);
                break;

            default:
                break;
        }
    }
}

template <typename Predicate>
bool waitFor (Transport& first,
              ObservedEvents& firstObserved,
              Transport& second,
              ObservedEvents& secondObserved,
              const std::vector<std::uint8_t>& expectedInterval,
              std::chrono::milliseconds timeout,
              Predicate&& predicate)
{
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline)
    {
        consumeEvents (first, firstObserved, expectedInterval);
        consumeEvents (second, secondObserved, expectedInterval);
        if (! firstObserved.failures.empty() || ! secondObserved.failures.empty())
            return false;
        if (predicate())
            return true;

        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }

    consumeEvents (first, firstObserved, expectedInterval);
    consumeEvents (second, secondObserved, expectedInterval);
    return predicate() && firstObserved.failures.empty() && secondObserved.failures.empty();
}

// JAMJAR_SIGNALING_URL picks a server other than the live one, and
// JAMJAR_RELAY_ONLY=1 proves that its TURN relay carries every connection.
Transport::Config baseConfig()
{
    Transport::Config config;
    if (const auto url = juce::SystemStats::getEnvironmentVariable ("JAMJAR_SIGNALING_URL", {}); url.isNotEmpty())
        config.signalingUrl = url.toStdString();
    config.relayOnly = juce::SystemStats::getEnvironmentVariable ("JAMJAR_RELAY_ONLY", {}) == "1";
    return config;
}

std::string uniqueSuffix()
{
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds> (
        std::chrono::system_clock::now().time_since_epoch()).count();
    return std::to_string (milliseconds);
}

bool failWithEvents (const ObservedEvents& first, const ObservedEvents& second, const char* fallback)
{
    std::cerr << "FAILED: " << fallback << '\n';
    for (const auto& failure : first.failures)
        std::cerr << "  first peer: " << failure << '\n';
    for (const auto& failure : second.failures)
        std::cerr << "  second peer: " << failure << '\n';
    return false;
}

} // namespace

int main()
{
    const auto suffix = uniqueSuffix();
    const auto roomId = "transport-" + suffix;
    const auto firstPeerId = "alice-" + suffix;
    const auto secondPeerId = "bobby-" + suffix;
    // Exercise the same bounded packet size used by a real interval fragment:
    // 12 KiB payload plus the 56-byte outer fragment header. A tiny control
    // packet proves SCTP opened, but it would not catch an MTU/message-size
    // regression in the actual Opus interval route.
    std::vector<std::uint8_t> fragment (ninjam::transport::kMaxFragmentPayloadBytes
                                        + ninjam::transport::kFragmentHeaderWireBytes);
    for (std::size_t index = 0; index < fragment.size(); ++index)
        fragment[index] = static_cast<std::uint8_t> ((index * 31u + 7u) & 0xffu);

    Transport first;
    Transport second;
    ObservedEvents firstObserved;
    ObservedEvents secondObserved;

    auto firstConfig = baseConfig();
    firstConfig.roomId = roomId;
    firstConfig.peerId = firstPeerId;
    firstConfig.displayName = "Alice test";
    const auto initialEpoch = std::chrono::duration_cast<std::chrono::milliseconds> (
        std::chrono::system_clock::now().time_since_epoch()).count() + 10'000;
    firstConfig.initialTiming = Transport::InitialTiming { 120.0, 1, initialEpoch };

    auto secondConfig = baseConfig();
    secondConfig.roomId = roomId;
    secondConfig.peerId = secondPeerId;
    secondConfig.displayName = "Bobby test";

    std::string reason;
    if (! first.connect (firstConfig, &reason))
    {
        std::cerr << "FAILED: first native transport could not connect: " << reason << '\n';
        return 1;
    }

    const auto cleanup = [&]
    {
        first.disconnect();
        second.disconnect();
    };

    if (! waitFor (first, firstObserved, second, secondObserved, fragment,
                   std::chrono::seconds (5), [&] { return first.getStatus().joined; }))
    {
        const auto ignored = failWithEvents (firstObserved, secondObserved,
                                             "first peer did not join the local signalling room");
        static_cast<void> (ignored);
        cleanup();
        return 1;
    }

    if (! second.connect (secondConfig, &reason))
    {
        std::cerr << "FAILED: second native transport could not connect: " << reason << '\n';
        cleanup();
        return 1;
    }

    const auto ready = waitFor (first, firstObserved, second, secondObserved, fragment,
                                std::chrono::seconds (15), [&]
    {
        return first.getStatus().joined && second.getStatus().joined
            && first.getStatus().peerConnectionCount == 1
            && second.getStatus().peerConnectionCount == 1
            && first.getStatus().readyDataChannelPeerCount == 1
            && second.getStatus().readyDataChannelPeerCount == 1
            && firstObserved.channelsReady && secondObserved.channelsReady;
    });
    if (! ready)
    {
        const auto ignored = failWithEvents (firstObserved, secondObserved,
                                             "native peers did not establish their labelled data channels");
        static_cast<void> (ignored);
        cleanup();
        return 1;
    }

    if (! first.sendInterval (secondPeerId, fragment, &reason))
    {
        std::cerr << "FAILED: native interval fragment send failed: " << reason << '\n';
        cleanup();
        return 1;
    }

    if (! first.scheduleTiming (123.0, 12, std::nullopt, &reason))
    {
        std::cerr << "FAILED: native BPM/BPI schedule request failed: " << reason << '\n';
        cleanup();
        return 1;
    }

    const auto delivered = waitFor (first, firstObserved, second, secondObserved, fragment,
                                    std::chrono::seconds (5), [&]
    {
        return secondObserved.receivedInterval
            && firstObserved.timingScheduled
            && secondObserved.timingScheduled;
    });

    if (! delivered)
    {
        const auto ignored = failWithEvents (firstObserved, secondObserved,
                                             "native interval delivery or shared BPM/BPI schedule did not arrive");
        static_cast<void> (ignored);
        cleanup();
        return 1;
    }

    // A callback from the old socket/data channels may still be in flight
    // when a user leaves and immediately joins another room.  disconnect()
    // must clear any already queued events and reject any late callback before
    // a new connect advances to its generation.
    if (! first.sendInterval (secondPeerId, fragment, &reason))
    {
        std::cerr << "FAILED: could not create an in-flight interval before disconnect: " << reason << '\n';
        cleanup();
        return 1;
    }

    second.disconnect();
    const auto emptyDeadline = Clock::now() + std::chrono::milliseconds (300);
    while (Clock::now() < emptyDeadline)
    {
        const auto events = second.drainEvents();
        if (! events.empty())
        {
            std::cerr << "FAILED: disconnected transport retained an event from its old room\n";
            cleanup();
            return 1;
        }
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }

    auto rejoinConfig = secondConfig;
    const auto rejoinRoomId = "rejoin-" + suffix;
    rejoinConfig.roomId = rejoinRoomId;
    rejoinConfig.initialTiming = Transport::InitialTiming {
        120.0,
        4,
        std::chrono::duration_cast<std::chrono::milliseconds> (
            std::chrono::system_clock::now().time_since_epoch()).count() + 10'000,
    };
    if (! second.connect (rejoinConfig, &reason))
    {
        std::cerr << "FAILED: second transport could not rejoin after disconnect: " << reason << '\n';
        cleanup();
        return 1;
    }

    bool sawRejoinWelcome = false;
    bool sawOldRoomEvent = false;
    const auto rejoinDeadline = Clock::now() + std::chrono::seconds (5);
    while (Clock::now() < rejoinDeadline && ! sawRejoinWelcome)
    {
        for (const auto& event : second.drainEvents())
        {
            if (event.payloadJson.find (roomId) != std::string::npos)
                sawOldRoomEvent = true;
            if (event.kind == Transport::EventKind::roomWelcome)
                sawRejoinWelcome = true;
        }
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }

    if (! sawRejoinWelcome || sawOldRoomEvent || ! second.getStatus().joined)
    {
        std::cerr << "FAILED: a transport reconnect delivered an old-room event or missed its new welcome\n";
        cleanup();
        return 1;
    }

    cleanup();

    // Realtime rooms deliberately omit timing and DataChannel traffic. This
    // confirms the native peers negotiate direct SRTP tracks through the same
    // signalling service, then preserve one depacketized 20 ms Opus payload.
    Transport realtimeFirst;
    Transport realtimeSecond;
    ObservedEvents realtimeFirstObserved;
    ObservedEvents realtimeSecondObserved;
    const auto realtimeRoomId = "realtime-" + suffix;
    const std::vector<std::uint8_t> realtimePacket { 0xf8, 0xff, 0xfe, 0x7f };
    const std::vector<std::uint8_t> realtimeVideo { 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21 };

    auto realtimeFirstConfig = baseConfig();
    realtimeFirstConfig.roomId = realtimeRoomId;
    realtimeFirstConfig.peerId = "live-a-" + suffix;
    realtimeFirstConfig.displayName = "Realtime Alice";
    realtimeFirstConfig.roomMode = Transport::RoomMode::realtime;

    auto realtimeSecondConfig = baseConfig();
    realtimeSecondConfig.roomId = realtimeRoomId;
    realtimeSecondConfig.peerId = "live-b-" + suffix;
    realtimeSecondConfig.displayName = "Realtime Bobby";
    realtimeSecondConfig.roomMode = Transport::RoomMode::realtime;

    if (! realtimeFirst.connect (realtimeFirstConfig, &reason))
    {
        std::cerr << "FAILED: first realtime transport could not connect: " << reason << '\n';
        return 1;
    }
    const auto realtimeCleanup = [&]
    {
        realtimeFirst.disconnect();
        realtimeSecond.disconnect();
    };

    const auto realtimeJoinDeadline = Clock::now() + std::chrono::seconds (5);
    while (Clock::now() < realtimeJoinDeadline && ! realtimeFirst.getStatus().joined)
    {
        consumeEvents (realtimeFirst, realtimeFirstObserved, fragment);
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }
    if (! realtimeFirst.getStatus().joined)
    {
        const auto ignored = failWithEvents (realtimeFirstObserved, realtimeSecondObserved,
                                             "first peer did not join the realtime room");
        static_cast<void> (ignored);
        realtimeCleanup();
        return 1;
    }

    if (! realtimeSecond.connect (realtimeSecondConfig, &reason))
    {
        std::cerr << "FAILED: second realtime transport could not connect: " << reason << '\n';
        realtimeCleanup();
        return 1;
    }

    const auto realtimeTrackDeadline = Clock::now() + std::chrono::seconds (15);
    while (Clock::now() < realtimeTrackDeadline)
    {
        consumeEvents (realtimeFirst, realtimeFirstObserved, fragment, realtimePacket);
        consumeEvents (realtimeSecond, realtimeSecondObserved, fragment, realtimePacket);
        if (! realtimeFirstObserved.failures.empty() || ! realtimeSecondObserved.failures.empty())
            break;
        if (realtimeFirst.getStatus().joined && realtimeSecond.getStatus().joined
            && realtimeFirst.getStatus().peerConnectionCount == 1
            && realtimeSecond.getStatus().peerConnectionCount == 1
            && realtimeFirst.getStatus().readyRealtimeMediaPeerCount == 1
            && realtimeSecond.getStatus().readyRealtimeMediaPeerCount == 1)
        {
            realtimeFirstObserved.realtimeTracksReady = true;
            realtimeSecondObserved.realtimeTracksReady = true;
            break;
        }
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }

    if (! realtimeFirstObserved.realtimeTracksReady || ! realtimeSecondObserved.realtimeTracksReady)
    {
        const auto ignored = failWithEvents (realtimeFirstObserved, realtimeSecondObserved,
                                             "native peers did not establish direct realtime RTP tracks");
        static_cast<void> (ignored);
        realtimeCleanup();
        return 1;
    }

    if (realtimeFirst.sendRealtimeAudioToAll (realtimePacket, 20'000, &reason) != 1)
    {
        std::cerr << "FAILED: direct realtime Opus send failed: " << reason << '\n';
        realtimeCleanup();
        return 1;
    }
    if (realtimeFirst.sendRealtimeVideoToAll (realtimeVideo, 20'000, true, &reason) != 1)
    {
        std::cerr << "FAILED: direct realtime H.264 send failed: " << reason << '\n';
        realtimeCleanup();
        return 1;
    }

    const auto realtimeReceiveDeadline = Clock::now() + std::chrono::seconds (5);
    while (Clock::now() < realtimeReceiveDeadline
           && (! realtimeSecondObserved.receivedRealtimeAudio || ! realtimeSecondObserved.receivedRealtimeVideo
               || realtimeFirstObserved.path.empty() || realtimeSecondObserved.path.empty()))
    {
        consumeEvents (realtimeFirst, realtimeFirstObserved, fragment, realtimePacket);
        consumeEvents (realtimeSecond, realtimeSecondObserved, fragment, realtimePacket);
        if (! realtimeFirstObserved.failures.empty() || ! realtimeSecondObserved.failures.empty())
            break;
        std::this_thread::sleep_for (std::chrono::milliseconds (20));
    }

    if (! realtimeSecondObserved.receivedRealtimeAudio || ! realtimeSecondObserved.receivedRealtimeVideo)
    {
        const auto ignored = failWithEvents (realtimeFirstObserved, realtimeSecondObserved,
                                             "direct realtime Opus or H.264 packet did not arrive");
        static_cast<void> (ignored);
        realtimeCleanup();
        return 1;
    }

    std::cout << "interval: " << firstObserved.path << "\nrealtime: " << realtimeFirstObserved.path << '\n';
    const std::string relayed = "Connected through a TURN relay.";
    if (firstConfig.relayOnly && (firstObserved.path != relayed || realtimeFirstObserved.path != relayed))
    {
        std::cerr << "FAILED: a relay-only connection did not use the relay\n";
        realtimeCleanup();
        return 1;
    }

    std::cout << "NativeSignalingTransport integration passed (interval DataChannel + realtime RTP)\n" << std::flush;
    realtimeCleanup();
    return 0;
}
