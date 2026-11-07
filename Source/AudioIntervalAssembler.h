#pragma once

#include "IntervalProtocol.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ninjam
{

inline constexpr std::uint32_t kIntervalAudioSampleRate = kIntervalTimelineSampleRate;

// A timestamped PCM chunk produced by a worker that has already removed audio
// device callback concerns. captureStartRoomPtsMicros is the room-clock time
// of the first interleaved frame, not a local wall-clock value.
struct TimestampedAudioPcm
{
    std::uint8_t channels = 0;
    std::uint32_t sampleRate = kIntervalAudioSampleRate;
    std::int64_t captureStartRoomPtsMicros = 0;
    std::span<const float> interleavedSamples;

    [[nodiscard]] std::size_t frames() const noexcept
    {
        return channels == 0 ? 0 : interleavedSamples.size() / channels;
    }
};

enum class AudioIntervalAssemblerError : std::uint8_t
{
    none,
    notConfigured,
    invalidClock,
    invalidFirstInterval,
    invalidChannelCount,
    invalidBufferLimit,
    intervalExceedsBufferLimit,
    invalidSampleRate,
    invalidChunkLayout,
    invalidCaptureTimestamp,
    captureTimestampBeforeTimeline,
    nonFinitePcm,
    bufferCapacityExceeded,
    outputLimitReached,
    intervalTimingInvalid,
};

[[nodiscard]] const char* describeAudioIntervalAssemblerError (
    AudioIntervalAssemblerError error) noexcept;

// The pending PCM buffer is intentionally finite. A configured buffer must be
// large enough to hold one complete interval; callers should normally choose
// several intervals to absorb normal worker scheduling jitter.
struct AudioIntervalAssemblerSettings
{
    RoomIntervalClock clock;
    std::uint8_t channels = 2;
    std::size_t maxBufferedSamplesPerChannel = kIntervalAudioSampleRate * 60u;
    std::size_t maxIntervalsPerCall = 8;

    [[nodiscard]] bool isValid() const noexcept;
};

struct AudioIntervalAssemblerDiagnostics
{
    std::uint64_t acceptedInputSamplesPerChannel = 0;
    std::uint64_t synthesizedGapSamplesPerChannel = 0;
    std::uint64_t discardedOverlappingSamplesPerChannel = 0;
    std::uint64_t rejectedOverflowSamplesPerChannel = 0;
    std::uint64_t completedIntervals = 0;
    std::uint64_t intervalsContainingGaps = 0;
};

// Every emitted interval owns its PCM because the next append may compact the
// assembler's internal staging buffer. The worker may pass this directly to
// its Opus packetizer without ever involving the audio callback.
struct AssembledAudioInterval
{
    AvIntervalMetadata metadata;
    std::uint8_t channels = 0;
    std::vector<float> interleavedSamples;
    std::uint32_t missingSamplesPerChannel = 0;

    [[nodiscard]] bool containsCaptureGap() const noexcept
    {
        return missingSamplesPerChannel != 0;
    }
};

struct AudioIntervalAssemblerResult
{
    AudioIntervalAssemblerError error = AudioIntervalAssemblerError::none;
    std::size_t completedIntervals = 0;
    std::size_t acceptedSamplesPerChannel = 0;
    std::size_t synthesizedGapSamplesPerChannel = 0;
    std::size_t discardedOverlappingSamplesPerChannel = 0;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == AudioIntervalAssemblerError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
};

// Converts timestamped 48 kHz PCM into exact NINJAM-style interval buffers.
// This class is deliberately non-real-time: it allocates while completing an
// interval and is intended to run on the capture/codec worker, after
// AudioEngine's preallocated FIFO has been drained.
class AudioIntervalAssembler final
{
public:
    AudioIntervalAssembler() = default;

    [[nodiscard]] AudioIntervalAssemblerResult configure (
        const AudioIntervalAssemblerSettings& settings,
        std::uint64_t firstIntervalId);
    void reset() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return configured; }
    [[nodiscard]] const AudioIntervalAssemblerSettings& getSettings() const noexcept
    {
        return settings;
    }
    [[nodiscard]] const AudioIntervalAssemblerDiagnostics& getDiagnostics() const noexcept
    {
        return diagnostics;
    }

    // Appends a finite, contiguous source chunk. Arbitrary source chunk
    // boundaries are safe. Timestamp gaps are represented as zero PCM and are
    // disclosed in the emitted interval's missingSamplesPerChannel field.
    [[nodiscard]] AudioIntervalAssemblerResult append (
        const TimestampedAudioPcm& source,
        std::vector<AssembledAudioInterval>& completed);

    // Explicitly advances the capture timeline. This is useful when a device
    // reports a discontinuity or goes idle: complete intervals crossed by the
    // advance are emitted with documented zero-filled gaps.
    [[nodiscard]] AudioIntervalAssemblerResult advanceTo (
        std::int64_t roomPtsMicros,
        std::vector<AssembledAudioInterval>& completed);

private:
    using SampleIndex = std::int64_t;

    [[nodiscard]] bool roomPtsToSampleIndex (std::int64_t roomPtsMicros,
                                               SampleIndex& result) const noexcept;
    [[nodiscard]] bool intervalSampleRange (std::uint64_t intervalId,
                                             SampleIndex& start,
                                             SampleIndex& end) const noexcept;
    [[nodiscard]] AudioIntervalAssemblerError validateSource (
        const TimestampedAudioPcm& source) const noexcept;

    [[nodiscard]] bool appendSilence (std::size_t frames,
                                      AudioIntervalAssemblerResult& result);
    [[nodiscard]] bool appendPcm (std::span<const float> samples,
                                  std::size_t frames,
                                  AudioIntervalAssemblerResult& result);
    [[nodiscard]] bool emitReadyIntervals (
        std::vector<AssembledAudioInterval>& completed,
        AudioIntervalAssemblerResult& result);
    void discardThrough (SampleIndex exclusiveEnd);

    AudioIntervalAssemblerSettings settings;
    AudioIntervalAssemblerDiagnostics diagnostics;
    std::vector<float> pendingPcm;
    std::vector<std::uint8_t> pendingCoverage;
    SampleIndex pendingStartSample = 0;
    std::uint64_t nextIntervalId = 0;
    bool configured = false;
};

} // namespace ninjam
