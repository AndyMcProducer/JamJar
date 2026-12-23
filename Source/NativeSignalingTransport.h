#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ninjam::network
{

// This is the native WebRTC/control-plane boundary. It is deliberately
// independent of the ASIO callback, codecs, and WebView. Its public methods
// may be called from the message/worker thread; libdatachannel callbacks only
// append bounded events that callers collect with drainEvents().
class NativeSignalingTransport final
{
public:
    // The control plane gives every room exactly one immutable transport
    // policy. Interval rooms use their existing reliable DataChannel framing;
    // realtime rooms negotiate native RTP tracks for direct low-latency A/V.
    enum class RoomMode : std::uint8_t
    {
        interval,
        realtime,
    };

    struct InitialTiming
    {
        double bpm = 120.0;
        std::uint32_t beatsPerInterval = 16;
        std::int64_t epochUnixMilliseconds = 0;
    };

    // URL may be stun:, turn:, or turns:. TURN credentials are supplied by
    // the embedding app/deployment; this transport deliberately has none
    // hard-coded.
    struct IceServer
    {
        std::string url;
        // Keep relay credentials deployment-supplied. Empty values are valid
        // for STUN and for deployments using an unauthenticated relay.
        std::string username;
        std::string credential;
    };

    struct Config
    {
        std::string signalingUrl = "wss://jamjar.connectall.cc";
        std::string roomId;
        std::string peerId;
        std::string displayName;
        // Optional public profile shown to room members: ISO alpha-2 country
        // code (drives the flag) and a free-text instrument label.
        std::string country;
        std::string instrument;
        // Whether the created room advertises itself in the public /rooms
        // directory. Only honoured when this peer creates the room.
        bool roomListed = true;
        // Empty uses the servers the signalling service supplies on joining.
        std::vector<IceServer> iceServers;
        // Connect only through a TURN relay, to check that the relay works.
        bool relayOnly = false;
        RoomMode roomMode = RoomMode::interval;
        // "jam" rooms carry A/V media; "hangout" rooms carry synced external
        // media plus optional cams. The signalling service always pairs a
        // hangout with realtime mode, so roomMode should be realtime then.
        std::string roomKind = "jam";
        std::optional<InitialTiming> initialTiming;

        // The outer interval transport currently emits <= 12 KiB fragments.
        // Keep the DataChannel cap comfortably above that fixed packet size.
        std::size_t maxIntervalMessageBytes = 16 * 1024;
        std::size_t maxQueuedEvents = 256;
    };

    enum class EventKind : std::uint8_t
    {
        signalingOpened,
        signalingClosed,
        signalingError,
        roomWelcome,
        roomState,
        peerJoined,
        peerLeft,
        hostChanged,
        timingScheduled,
        timingApplied,
        relayAccepted,
        peerConnectionState,
        dataChannelOpened,
        dataChannelClosed,
        peerControl,
        intervalData,
        hangoutChanged,
        playbackChanged,
        realtimeAudio,
        realtimeVideo,
        realtimeTrackOpened,
        serverError,
        diagnostic,
    };

    struct Event
    {
        EventKind kind = EventKind::diagnostic;
        std::string peerId;
        std::string detail;

        // For server/presence/timing events, this is the complete validated
        // JSON message. For direct control-channel events it is the control
        // JSON sent by that peer.
        std::string payloadJson;

        // Only intervalData owns bytes. These are a single bounded outer
        // interval manifest or fragment; codec/reassembly work stays outside
        // this class. Realtime media events own one depacketized Opus or
        // Annex-B H.264 access unit respectively.
        std::vector<std::uint8_t> binary;
        std::int64_t mediaTimestampMicros = 0;
        bool mediaKeyFrame = false;
    };

    struct Status
    {
        bool signalingOpen = false;
        bool joined = false;
        std::size_t peerConnectionCount = 0;
        // A peer is ready for interval traffic only when both of its labelled
        // channels (control + interval) are open. Keep this distinct from
        // peerConnectionCount: libdatachannel creates the PeerConnection
        // before SCTP/DataChannel negotiation finishes.
        std::size_t readyDataChannelPeerCount = 0;
        std::size_t readyRealtimeMediaPeerCount = 0;
        std::uint64_t droppedEventCount = 0;
        std::string roomId;
        std::string peerId;
    };

    NativeSignalingTransport();
    ~NativeSignalingTransport();

    NativeSignalingTransport (const NativeSignalingTransport&) = delete;
    NativeSignalingTransport& operator= (const NativeSignalingTransport&) = delete;

    // Opens the signalling WebSocket. Once it opens, this class sends join
    // automatically. Existing peers offer to the newly joined peer, which
    // gives each pair exactly one deterministic offerer.
    [[nodiscard]] bool connect (Config config, std::string* reason = nullptr);

    // Asks the signalling service to leave the room but keeps its WebSocket
    // available for a later connect()/join cycle. disconnect() closes both
    // the socket and every peer connection immediately, and discards queued
    // events belonging to that retired connection generation.
    [[nodiscard]] bool leave (std::string* reason = nullptr);
    void disconnect();

    [[nodiscard]] Status getStatus() const;
    [[nodiscard]] std::vector<Event> drainEvents();

    // Direct peer-to-peer DataChannel traffic. The caller must send only the
    // interval manifest/fragment envelopes defined by AvIntervalTransport on
    // sendInterval(). Direct control is JSON and capped at 4 KiB.
    [[nodiscard]] bool sendPeerControl (const std::string& peerId,
                                        const std::string& json,
                                        std::string* reason = nullptr);
    [[nodiscard]] std::size_t sendPeerControlToAll (const std::string& json,
                                                    std::string* reason = nullptr);
    [[nodiscard]] bool sendInterval (const std::string& peerId,
                                     std::span<const std::uint8_t> bytes,
                                     std::string* reason = nullptr);
    [[nodiscard]] std::size_t sendIntervalToAll (std::span<const std::uint8_t> bytes,
                                                 std::string* reason = nullptr);

    // Direct RTP media for realtime rooms. These functions never route bytes
    // through signalling or DataChannels. The timestamp is in the caller's
    // local monotonic media timeline and is packetized by libdatachannel.
    [[nodiscard]] std::size_t sendRealtimeAudioToAll (std::span<const std::uint8_t> opusPacket,
                                                       std::int64_t timestampMicros,
                                                       std::string* reason = nullptr);
    [[nodiscard]] std::size_t sendRealtimeVideoToAll (std::span<const std::uint8_t> h264AccessUnit,
                                                       std::int64_t timestampMicros,
                                                       bool keyFrame,
                                                       std::string* reason = nullptr);

    // The signalling service authorizes this request only for the room host
    // and enforces a minimum two-interval lead. It never changes an active
    // interval in place.
    [[nodiscard]] bool scheduleTiming (double bpm,
                                       std::uint32_t beatsPerInterval,
                                       std::optional<std::uint64_t> effectiveIntervalId = std::nullopt,
                                       std::string* reason = nullptr);

    // Hangout rooms only. settingsJson/updateJson must be a JSON object
    // literal containing the fields to send (e.g. {"streamMode":"url",...});
    // the transport adds the message type and request id. The signalling
    // service enforces hangout ownership and field validation.
    [[nodiscard]] bool sendHangoutSettings (const std::string& settingsJson,
                                            std::string* reason = nullptr);
    [[nodiscard]] bool sendPlaybackUpdate (const std::string& updateJson,
                                           std::string* reason = nullptr);

private:
    struct Impl;
    std::shared_ptr<Impl> impl;
};

} // namespace ninjam::network
