#pragma once

#include "AvIntervalPayload.h"
#include "OpusIntervalCodec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ninjam::receive
{

// This worker-side pipeline is the counterpart to the interval encode
// pipelines.  It accepts only bounded manifest/fragment envelopes, and it
// never touches AudioEngine's real-time callback or a socket directly.
//
// Fragments without a previously accepted manifest are intentionally rejected:
// retaining orphan fragments would let an untrusted peer consume memory before
// supplying the stream's deadline and timing metadata.
enum class IntervalReceiveStatus : std::uint8_t
{
    manifestAccepted,
    manifestDuplicate,
    fragmentAccepted,
    fragmentDuplicate,
    completedAudio,
    completedVideo,
    rejected,
    expired,
};

enum class IntervalReceiveError : std::uint8_t
{
    none,
    unknownWirePacket,
    wirePacketTooLarge,
    manifestInvalid,
    unsupportedStreamCodec,
    manifestRejected,
    fragmentRejected,
    deadlineExpired,
    audioPayloadInvalid,
    audioNotIndependentlyDecodable,
    audioDecodeLimitExceeded,
    audioPacketLookupFailed,
    audioTimestampOverflow,
    decoderConfigurationFailed,
    decoderResetFailed,
    audioDecodeFailed,
    audioDecodedLengthInvalid,
    audioDecodedPcmInvalid,
    videoPayloadInvalid,
    videoAccessUnitLookupFailed,
    videoTimestampOverflow,
    videoStorageInvalid,
};

[[nodiscard]] const char* describeIntervalReceiveError (IntervalReceiveError error) noexcept;

struct IntervalReceivePipelineSettings
{
    // Passed directly to the outer reassembler, which clamps zero values to a
    // safe minimum.  The application should choose the deadline separately for
    // every manifest, before that interval's intended playout boundary.
    transport::ReassemblyLimits reassembly;

    // Caps decode work, including samples later removed by pre-skip.  The
    // default matches the transport's 15 minute maximum interval; a companion
    // that negotiates smaller BPM/BPI ranges should lower it accordingly.
    std::uint32_t maxDecodedSamplesPerChannel = 48'000u * 60u * 15u;

    // Caps the returned, interleaved IEEE-float PCM allocation.  This is
    // intentionally independent of the encoded-payload bound, because a small
    // Opus payload can expand substantially during decoding.
    std::size_t maxDecodedPcmBytes = 64u * 1024u * 1024u;
};

// `interleavedPcm` contains exactly
// `validSamplesPerChannel * channels` samples.  Pre-skip and padded tail
// samples are not exposed, so this vector is ready to queue on the interval's
// shared A/V timeline.
struct ReceivedAudioInterval
{
    std::string peerId;
    AvIntervalMetadata metadata;
    std::uint8_t channels = 0;
    bool independentlyDecodable = false;
    std::uint32_t encodedPacketCount = 0;
    std::uint32_t validSamplesPerChannel = 0;
    std::uint32_t preSkipSamples = 0;
    std::vector<float> interleavedPcm;
};

// `payloadOffset` and `payloadBytes` identify the access-unit bytes within
// ReceivedVideoInterval::encodedPayload.  Offsets rather than borrowed spans
// remain valid when a completed result is moved between worker queues.
struct ReceivedVideoAccessUnit
{
    std::int64_t ptsDeltaMicros = 0;
    std::int64_t presentationRoomPtsMicros = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    std::size_t payloadOffset = 0;
    std::size_t payloadBytes = 0;
};

// The original, complete NJVU payload is retained as owned backing storage.
// This preserves codec configuration and every access-unit byte without
// making another potentially large copy after reassembly.
struct ReceivedVideoInterval
{
    std::string peerId;
    AvIntervalMetadata metadata;
    transport::CodecKind codec = transport::CodecKind::h264;
    bool independentlyDecodable = false;
    std::vector<std::uint8_t> encodedPayload;
    std::vector<std::uint8_t> codecConfig;
    std::vector<ReceivedVideoAccessUnit> accessUnits;

    [[nodiscard]] std::span<const std::uint8_t> accessUnitBytes (
        std::size_t accessUnitIndex) const noexcept;
};

// A completed result contains exactly one of `audio` or `video`.  A rejected
// result may still have `reassemblyStatus == completed`: that means the outer
// bounded reassembly succeeded, but the codec payload then failed validation
// or decoding.
struct IntervalReceiveResult
{
    IntervalReceiveStatus status = IntervalReceiveStatus::rejected;
    IntervalReceiveError error = IntervalReceiveError::none;
    transport::ReassemblyStatus reassemblyStatus = transport::ReassemblyStatus::rejected;
    OpusCodecStatus codecStatus = OpusCodecStatus::ok();
    std::optional<ReceivedAudioInterval> audio;
    std::optional<ReceivedVideoInterval> video;
    std::string detail;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == IntervalReceiveError::none
            && status != IntervalReceiveStatus::rejected
            && status != IntervalReceiveStatus::expired;
    }

    [[nodiscard]] bool completed() const noexcept
    {
        return status == IntervalReceiveStatus::completedAudio
            || status == IntervalReceiveStatus::completedVideo;
    }
};

// One instance is owned by one non-real-time receive/codec worker.  It is not
// internally synchronised.  `deadlineMonotonicMicros` is used only when `wire`
// is a manifest; it is ignored for fragments because the accepted manifest has
// already fixed their deadline.
class IntervalReceivePipeline final
{
public:
    explicit IntervalReceivePipeline (IntervalReceivePipelineSettings settings = {});

    IntervalReceivePipeline (const IntervalReceivePipeline&) = delete;
    IntervalReceivePipeline& operator= (const IntervalReceivePipeline&) = delete;

    [[nodiscard]] const IntervalReceivePipelineSettings& getSettings() const noexcept
    {
        return settings;
    }

    [[nodiscard]] IntervalReceiveResult submitWire (
        std::string_view peerId,
        std::span<const std::uint8_t> wire,
        std::int64_t nowMonotonicMicros,
        std::int64_t deadlineMonotonicMicros);

    // Call this on the same worker during quiet network periods as well as
    // after packets arrive, so incomplete intervals cannot outlive playout.
    [[nodiscard]] std::size_t evictExpired (std::int64_t nowMonotonicMicros);
    [[nodiscard]] std::size_t activeStreams() const noexcept;
    [[nodiscard]] std::size_t bufferedBytes() const noexcept;

private:
    [[nodiscard]] IntervalReceiveResult decodeCompleted (
        transport::CompletedIntervalStream&& completed);
    [[nodiscard]] IntervalReceiveResult decodeAudio (
        const transport::CompletedIntervalStream& completed);
    [[nodiscard]] IntervalReceiveResult decodeVideo (
        transport::CompletedIntervalStream&& completed);

    IntervalReceivePipelineSettings settings;
    transport::IntervalReassembler reassembler;
};

} // namespace ninjam::receive
