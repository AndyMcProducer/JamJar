#pragma once

#include "AudioIntervalAssembler.h"
#include "AvIntervalPayload.h"
#include "AvIntervalTransport.h"
#include "OpusIntervalCodec.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ninjam
{

// This is the capture/codec worker's outbound audio path. It accepts
// timestamped 48 kHz PCM only after AudioEngine's real-time callback has
// handed it to a worker, then turns complete NINJAM-style intervals into:
//
//   PCM interval -> fixed 20 ms Opus packets -> NJAU payload
//                -> manifest + bounded DataChannel fragments
//
// It deliberately owns no socket and must never run on the ASIO callback.
enum class AudioIntervalEncodePipelineError : std::uint8_t
{
    none,
    notConfigured,
    invalidSettings,
    assemblerConfigurationFailed,
    codecConfigurationFailed,
    assemblerFailed,
    intervalMetadataInvalid,
    intervalPcmInvalid,
    intervalTooLarge,
    encoderResetFailed,
    encodeFailed,
    payloadSerializationFailed,
    manifestConstructionFailed,
    manifestSerializationFailed,
    fragmentConstructionFailed,
    outputLimitReached,
    timestampOverflow,
};

[[nodiscard]] const char* describeAudioIntervalEncodePipelineError (
    AudioIntervalEncodePipelineError error) noexcept;

struct AudioIntervalEncodePipelineSettings
{
    AudioIntervalAssemblerSettings assembler;
    OpusIntervalCodecSettings codec;

    // The outer fragment header is added by AvIntervalTransport. This must
    // remain no greater than its fixed DataChannel-safe payload limit.
    std::size_t preferredFragmentPayloadBytes = transport::kMaxFragmentPayloadBytes;
    std::size_t maxEncodedIntervalsPerCall = 8;

    [[nodiscard]] bool isValid() const noexcept;
};

struct AudioIntervalEncodePipelineDiagnostics
{
    std::uint64_t encodedIntervals = 0;
    std::uint64_t encodedOpusFrames = 0;
    std::uint64_t encodedPayloadBytes = 0;
    std::uint64_t emittedFragments = 0;
    std::uint64_t intervalsContainingCaptureGaps = 0;
    std::uint64_t encoderFailures = 0;
    std::uint64_t payloadFailures = 0;
    std::uint64_t transportFailures = 0;
};

// All byte storage is owned by the result so it remains valid while a network
// worker sends the manifest followed by every fragment. `manifestWire` must be
// sent before `fragments`; the latter are already individually checksummed.
struct EncodedAudioInterval
{
    AvIntervalMetadata metadata;
    std::uint8_t channels = 0;
    std::uint32_t missingSamplesPerChannel = 0;
    transport::IntervalStreamManifest manifest;
    std::vector<std::uint8_t> manifestWire;
    std::vector<std::uint8_t> encodedPayload;
    std::vector<transport::OutboundFragment> fragments;

    [[nodiscard]] bool independentlyDecodable() const noexcept { return true; }
};

struct AudioIntervalEncodePipelineResult
{
    AudioIntervalEncodePipelineError error = AudioIntervalEncodePipelineError::none;
    AudioIntervalAssemblerResult assemblerResult;
    OpusCodecStatus codecStatus;
    std::size_t completedIntervals = 0;
    std::string detail;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == AudioIntervalEncodePipelineError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
};

class AudioIntervalEncodePipeline final
{
public:
    AudioIntervalEncodePipeline() = default;

    AudioIntervalEncodePipeline (const AudioIntervalEncodePipeline&) = delete;
    AudioIntervalEncodePipeline& operator= (const AudioIntervalEncodePipeline&) = delete;

    [[nodiscard]] AudioIntervalEncodePipelineResult configure (
        const AudioIntervalEncodePipelineSettings& settings,
        std::uint64_t firstIntervalId);
    void reset() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return configured; }
    [[nodiscard]] const AudioIntervalEncodePipelineSettings& getSettings() const noexcept
    {
        return settings;
    }
    [[nodiscard]] const AudioIntervalEncodePipelineDiagnostics& getDiagnostics() const noexcept
    {
        return diagnostics;
    }
    [[nodiscard]] const AudioIntervalAssemblerDiagnostics& getAssemblerDiagnostics() const noexcept
    {
        return assembler.getDiagnostics();
    }

    // Appends arbitrary capture-worker PCM. Each completed interval is reset
    // at the encoder boundary, allowing a decoder to reset at the matching
    // interval boundary and decode it independently of older takes.
    [[nodiscard]] AudioIntervalEncodePipelineResult append (
        const TimestampedAudioPcm& source,
        std::vector<EncodedAudioInterval>& completed);

    // Represents a capture discontinuity or idle period without moving work
    // into the real-time thread. Any finished intervals are zero-filled by the
    // assembler and carry missingSamplesPerChannel in their output.
    [[nodiscard]] AudioIntervalEncodePipelineResult advanceTo (
        std::int64_t roomPtsMicros,
        std::vector<EncodedAudioInterval>& completed);

private:
    [[nodiscard]] AudioIntervalEncodePipelineResult encodeCompletedIntervals (
        std::vector<AssembledAudioInterval>& assembled,
        std::vector<EncodedAudioInterval>& completed);
    [[nodiscard]] bool encodeInterval (const AssembledAudioInterval& input,
                                       EncodedAudioInterval& output,
                                       AudioIntervalEncodePipelineResult& result);

    AudioIntervalEncodePipelineSettings settings;
    AudioIntervalAssembler assembler;
    OpusIntervalEncoder encoder;
    AudioIntervalEncodePipelineDiagnostics diagnostics;
    bool configured = false;
};

} // namespace ninjam
