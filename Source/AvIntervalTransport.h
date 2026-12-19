#pragma once

#include "IntervalProtocol.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ninjam::transport
{

// This module deliberately knows nothing about codecs, sockets, or the audio
// callback. It defines the bounded binary envelopes passed between those
// layers for one already-encoded NINJAM-style interval.
inline constexpr std::uint16_t kWireVersion = 1;
inline constexpr std::size_t kManifestWireBytes = 100;
inline constexpr std::size_t kFragmentHeaderWireBytes = 56;
inline constexpr std::uint32_t kMaxFragmentPayloadBytes = 12 * 1024;
inline constexpr std::uint32_t kMaxFragmentsPerStream = 4 * 1024;
inline constexpr std::uint32_t kMaxAudioEncodedBytes = 8 * 1024 * 1024;
inline constexpr std::uint32_t kMaxVideoEncodedBytes = 32 * 1024 * 1024;

enum class StreamKind : std::uint8_t
{
    audio = 1,
    video = 2
};

enum class CodecKind : std::uint8_t
{
    opus = 1,
    h264 = 2,
    vp9 = 3,
    av1 = 4,
    vp8 = 5
};

// A manifest is delivered before its fragments. It deliberately repeats the
// full A/V timing description in each stream so a receiver cannot accidentally
// play a video stream against a different audio interval or timing revision.
struct IntervalStreamManifest
{
    AvIntervalMetadata av;
    StreamKind stream = StreamKind::audio;
    CodecKind codec = CodecKind::opus;

    std::uint32_t encodedPayloadBytes = 0;
    std::uint32_t fragmentPayloadBytes = 0;
    std::uint32_t fragmentCount = 0;
};

struct FragmentHeader
{
    StreamKind stream = StreamKind::audio;
    CodecKind codec = CodecKind::opus;
    std::uint64_t intervalId = 0;
    std::uint64_t timingRevision = 0;

    // CRC-32 of the canonical manifest bytes. Fragments are rejected unless
    // they bind to the exact manifest already registered for this peer.
    std::uint32_t manifestFingerprint = 0;
    std::uint32_t fragmentIndex = 0;
    std::uint32_t fragmentCount = 0;
    std::uint32_t totalPayloadBytes = 0;
    std::uint32_t fragmentPayloadBytes = 0;
    std::uint32_t payloadBytes = 0;
};

struct DecodedFragment
{
    FragmentHeader header;
    std::vector<std::uint8_t> payload;
};

struct OutboundFragment
{
    StreamKind stream = StreamKind::audio;
    std::uint64_t intervalId = 0;
    std::uint64_t timingRevision = 0;
    std::uint32_t fragmentIndex = 0;
    std::vector<std::uint8_t> wireBytes;
};

enum class OutboundPriority : std::uint8_t
{
    audio = 0,
    video = 1
};

[[nodiscard]] constexpr OutboundPriority priorityFor (StreamKind stream) noexcept
{
    return stream == StreamKind::audio ? OutboundPriority::audio
                                       : OutboundPriority::video;
}

// Makes a valid manifest for one encoded stream. The requested fragment size
// is capped by validation rather than silently enlarged: callers must preserve
// the bounded DataChannel packet size.
[[nodiscard]] bool makeIntervalStreamManifest (
    const AvIntervalMetadata& av,
    StreamKind stream,
    CodecKind codec,
    std::size_t encodedPayloadBytes,
    std::size_t preferredFragmentPayloadBytes,
    IntervalStreamManifest& result,
    std::string* reason = nullptr);

[[nodiscard]] bool validateManifest (const IntervalStreamManifest& manifest,
                                     std::string* reason = nullptr);

// Validates a transport-valid manifest against the authoritative room clock
// held by the receiving companion. This is intentionally separate from the
// generic wire validation above: a wire can be structurally valid yet describe
// a 15-minute interval that does not belong to this room's BPM/BPI revision.
//
// `maximumIntervalDurationMicros` and `maximumVideoFrames` are receiver
// resource-profile limits. They must be non-zero. Audio sample counts are
// checked against the exact rounded 48 kHz boundaries, not merely a rounded
// interval duration, so fractional BPM/BPI clocks remain deterministic.
[[nodiscard]] bool validateManifestAgainstRoomClock (
    const IntervalStreamManifest& manifest,
    const RoomIntervalClock& clock,
    std::int64_t maximumIntervalDurationMicros,
    std::uint32_t maximumVideoFrames,
    std::string* reason = nullptr);

// Interval rooms run NINJAM-style: every peer keeps its own interval
// timeline (its own epoch and interval numbering) and only BPM/BPI and the
// timing revision are shared. This reconstructs the *sender's* clock from the
// manifest's own epoch/boundary plus the shared BPM/BPI, then applies the same
// exact 48 kHz checks as validateManifestAgainstRoomClock().
[[nodiscard]] bool validateManifestAgainstPeerTiming (
    const IntervalStreamManifest& manifest,
    double bpm,
    std::uint32_t beatsPerInterval,
    std::int64_t maximumIntervalDurationMicros,
    std::uint32_t maximumVideoFrames,
    std::string* reason = nullptr);

// All integer fields are written little-endian, independently of CPU
// endianness. The manifest has its own CRC-32 trailer.
[[nodiscard]] bool serializeManifest (const IntervalStreamManifest& manifest,
                                      std::vector<std::uint8_t>& wire,
                                      std::string* reason = nullptr);
[[nodiscard]] bool deserializeManifest (std::span<const std::uint8_t> wire,
                                        IntervalStreamManifest& manifest,
                                        std::string* reason = nullptr);
[[nodiscard]] bool manifestFingerprint (const IntervalStreamManifest& manifest,
                                        std::uint32_t& fingerprint,
                                        std::string* reason = nullptr);

// Fragment packets have a versioned fixed header plus one bounded payload.
// Their payload CRC prevents a corrupt fragment from poisoning an assembly.
[[nodiscard]] bool serializeFragment (const FragmentHeader& header,
                                      std::span<const std::uint8_t> payload,
                                      std::vector<std::uint8_t>& wire,
                                      std::string* reason = nullptr);
[[nodiscard]] bool deserializeFragment (std::span<const std::uint8_t> wire,
                                        DecodedFragment& fragment,
                                        std::string* reason = nullptr);

[[nodiscard]] bool makeFragments (const IntervalStreamManifest& manifest,
                                  std::span<const std::uint8_t> encodedPayload,
                                  std::vector<OutboundFragment>& fragments,
                                  std::string* reason = nullptr);

// Stable ordering deliberately sends complete audio interval data ahead of
// video data. This is only an outbound scheduling policy; it does not perform
// network I/O or bypass a DataChannel's own backpressure controls.
void orderForTransmission (std::vector<OutboundFragment>& fragments);

struct ReassemblyLimits
{
    std::size_t maxActiveStreams = 64;
    std::size_t maxBufferedBytes = 48 * 1024 * 1024;
    std::int64_t staleAfterMicros = 20'000'000;
};

enum class ReassemblyStatus : std::uint8_t
{
    accepted,
    duplicate,
    completed,
    rejected,
    expired
};

struct CompletedIntervalStream
{
    std::string peerId;
    IntervalStreamManifest manifest;
    std::vector<std::uint8_t> encodedPayload;
};

struct ReassemblyResult
{
    ReassemblyStatus status = ReassemblyStatus::rejected;
    std::optional<CompletedIntervalStream> completed;
    std::string detail;
};

// Intended for one transport/network thread. The supplied timestamps are
// local monotonic microseconds, not room-clock timestamps. A caller should set
// the deadline before the stream's planned playout boundary, then periodically
// call evictExpired even during quiet network periods.
class IntervalReassembler
{
public:
    explicit IntervalReassembler (ReassemblyLimits limits = {});

    [[nodiscard]] ReassemblyStatus registerManifest (
        std::string_view peerId,
        const IntervalStreamManifest& manifest,
        std::int64_t nowMonotonicMicros,
        std::int64_t deadlineMonotonicMicros,
        std::string* reason = nullptr);

    [[nodiscard]] ReassemblyResult submitFragment (
        std::string_view peerId,
        std::span<const std::uint8_t> wire,
        std::int64_t nowMonotonicMicros);

    // Removes assemblies whose explicit deadline has arrived or which have
    // stopped progressing for longer than staleAfterMicros.
    [[nodiscard]] std::size_t evictExpired (std::int64_t nowMonotonicMicros);

    [[nodiscard]] std::size_t activeStreams() const noexcept;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept;

private:
    struct ReassemblyKey
    {
        std::string peerId;
        std::uint64_t intervalId = 0;
        std::uint64_t timingRevision = 0;
        StreamKind stream = StreamKind::audio;

        [[nodiscard]] bool operator== (const ReassemblyKey& other) const noexcept;
    };

    struct ReassemblyKeyHash
    {
        [[nodiscard]] std::size_t operator() (const ReassemblyKey& key) const noexcept;
    };

    struct InflightAssembly
    {
        IntervalStreamManifest manifest;
        std::uint32_t fingerprint = 0;
        std::int64_t deadlineMonotonicMicros = 0;
        std::int64_t lastUpdatedMonotonicMicros = 0;
        std::vector<std::vector<std::uint8_t>> fragments;
        std::uint32_t receivedFragmentCount = 0;
        std::size_t receivedBytes = 0;
    };

    [[nodiscard]] static bool isPeerIdValid (std::string_view peerId,
                                             std::string* reason = nullptr);
    [[nodiscard]] static ReassemblyKey makeKey (std::string_view peerId,
                                                std::uint64_t intervalId,
                                                std::uint64_t timingRevision,
                                                StreamKind stream);
    [[nodiscard]] bool hasExpired (const InflightAssembly& assembly,
                                   std::int64_t nowMonotonicMicros) const noexcept;
    void eraseAssembly (std::unordered_map<ReassemblyKey,
                                           InflightAssembly,
                                           ReassemblyKeyHash>::iterator iterator);

    ReassemblyLimits limits_;
    std::size_t bufferedBytes_ = 0;
    std::unordered_map<ReassemblyKey, InflightAssembly, ReassemblyKeyHash> assemblies_;
};

} // namespace ninjam::transport
