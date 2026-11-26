#pragma once

#include "AvIntervalPayload.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ninjam::video
{

// One already-encoded H.264 access unit from a camera/encoder worker. The
// pipeline owns copies only after append() accepts this input, so a capture
// worker can reuse its encoder buffers immediately after the call returns.
struct TimestampedH264AccessUnit
{
    std::int64_t captureRoomPtsMicros = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    std::span<const std::uint8_t> bytes;

    // Optional AVCDecoderConfigurationRecord or Annex-B parameter-set block.
    // A new value takes effect at this frame and is retained for subsequent
    // intervals. It is copied into every independently decodable output.
    std::span<const std::uint8_t> codecConfig;

    // The capture format is carried with every access unit because a camera
    // can renegotiate its native format between starts. The interval encoder
    // rejects a mixed-format interval rather than publishing metadata which
    // would configure a remote decoder for the wrong elementary stream.
    std::uint32_t width = 1'280;
    std::uint32_t height = 720;
    std::uint32_t frameRate = 15;

    // Identifies the elementary stream inside `bytes`. VP8 interval capture
    // reuses this struct; the name is historical. Kept last so existing
    // positional aggregate initialisers keep compiling.
    transport::CodecKind codec = transport::CodecKind::h264;
};

enum class VideoIntervalEncodeError : std::uint8_t
{
    none,
    notConfigured,
    invalidClock,
    invalidFirstInterval,
    invalidLimits,
    invalidFragmentPayloadBytes,
    invalidAccessUnitTimestamp,
    invalidAccessUnitDuration,
    invalidAccessUnitBytes,
    invalidCodecConfig,
    invalidVideoFormat,
    nonMonotonicAccessUnitTimestamp,
    accessUnitSpansIntervalBoundary,
    advanceBeforeTimeline,
    queueCapacityExceeded,
    outputLimitReached,
    intervalTimingInvalid,
    payloadSerializationFailed,
    manifestCreationFailed,
    fragmentationFailed,
};

[[nodiscard]] const char* describeVideoIntervalEncodeError (
    VideoIntervalEncodeError error) noexcept;

// The input queue is intentionally bounded in both frame count and memory.
// `maxIntervalsPerCall` bounds work done by a timer/capture-worker tick even
// after a long capture discontinuity.
struct VideoIntervalEncodePipelineSettings
{
    RoomIntervalClock clock;
    std::size_t maxQueuedAccessUnits = 4'096;
    std::size_t maxQueuedBytes = transport::kMaxVideoEncodedBytes;
    std::size_t maxIntervalsPerCall = 8;
    std::size_t fragmentPayloadBytes = transport::kMaxFragmentPayloadBytes;

    [[nodiscard]] bool isValid() const noexcept;
};

struct VideoIntervalEncodeDiagnostics
{
    std::uint64_t acceptedAccessUnits = 0;
    std::uint64_t emittedIntervals = 0;
    std::uint64_t intervalsWithoutVideo = 0;
    std::uint64_t intervalsMissingStartKeyframe = 0;
    std::uint64_t intervalsMissingCodecConfig = 0;
    std::uint64_t droppedLateAccessUnits = 0;
    std::uint64_t droppedIncompleteIntervalAccessUnits = 0;
    std::uint64_t thinnedIntervalAccessUnits = 0;
    std::uint64_t rejectedQueueAccessUnits = 0;
};

// `payload` is the complete NJVU inner payload. `fragments` contains only the
// outer DataChannel envelopes; all output ownership remains with this result,
// making it safe to hand the result to the transport worker after append().
struct EncodedVideoInterval
{
    AvIntervalMetadata metadata;
    transport::IntervalStreamManifest manifest;
    std::vector<std::uint8_t> payload;
    std::vector<transport::OutboundFragment> fragments;
};

struct VideoIntervalEncodeResult
{
    VideoIntervalEncodeError error = VideoIntervalEncodeError::none;
    std::size_t acceptedAccessUnits = 0;
    std::size_t processedIntervals = 0;
    std::size_t completedIntervals = 0;
    std::size_t droppedLateAccessUnits = 0;
    std::size_t droppedIncompleteIntervalAccessUnits = 0;
    std::size_t thinnedIntervalAccessUnits = 0;

    [[nodiscard]] bool succeeded() const noexcept
    {
        return error == VideoIntervalEncodeError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
};

// Groups H.264 access units using a single, immutable RoomIntervalClock
// revision. When a room timing revision becomes effective, construct/configure
// another pipeline at that exact boundary; never change a clock underneath a
// partially queued interval.
//
// It deliberately runs outside Media Foundation/camera callbacks. The capture
// worker must call advanceTo() as the room clock crosses interval boundaries,
// including when no video frame was received, so missing independent keyframes
// are detected rather than carried into a later interval.
class VideoIntervalEncodePipeline final
{
public:
    VideoIntervalEncodePipeline() = default;

    [[nodiscard]] VideoIntervalEncodeResult configure (
        const VideoIntervalEncodePipelineSettings& settings,
        std::uint64_t firstIntervalId);
    void reset() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return configured; }
    [[nodiscard]] const VideoIntervalEncodePipelineSettings& getSettings() const noexcept
    {
        return settings;
    }
    [[nodiscard]] const VideoIntervalEncodeDiagnostics& getDiagnostics() const noexcept
    {
        return diagnostics;
    }

    // Accepts a frame on the room-clock timeline. The first access unit of an
    // emitted interval must be a random-access H.264 frame exactly at that
    // interval's start and must have (or inherit) decoder configuration.
    // Otherwise the entire incomplete interval is dropped and recorded in the
    // diagnostics rather than creating a non-decodable video segment.
    [[nodiscard]] VideoIntervalEncodeResult append (
        const TimestampedH264AccessUnit& accessUnit,
        std::vector<EncodedVideoInterval>& completed);

    // Finalizes every interval ending at or before `roomPtsMicros`. It does
    // not invent video: an empty or incomplete interval is reported/dropped.
    [[nodiscard]] VideoIntervalEncodeResult advanceTo (
        std::int64_t roomPtsMicros,
        std::vector<EncodedVideoInterval>& completed);

private:
    struct PendingAccessUnit
    {
        std::int64_t captureRoomPtsMicros = 0;
        std::uint32_t durationMicros = 0;
        bool randomAccess = false;
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint8_t> codecConfig;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t frameRate = 0;
        transport::CodecKind codec = transport::CodecKind::h264;
    };

    [[nodiscard]] bool intervalBounds (std::uint64_t intervalId,
                                       std::int64_t& start,
                                       std::int64_t& end) const noexcept;
    [[nodiscard]] bool appendCompletedInterval (
        std::int64_t intervalStart,
        std::int64_t intervalEnd,
        std::vector<EncodedVideoInterval>& completed,
        VideoIntervalEncodeResult& result);
    [[nodiscard]] bool emitReadyIntervals (
        std::int64_t roomPtsMicros,
        std::vector<EncodedVideoInterval>& completed,
        VideoIntervalEncodeResult& result);
    [[nodiscard]] VideoIntervalEncodeError validateAccessUnit (
        const TimestampedH264AccessUnit& accessUnit,
        std::uint64_t& intervalId) const noexcept;
    void discardQueuedForCurrentInterval (std::size_t count) noexcept;

    VideoIntervalEncodePipelineSettings settings;
    VideoIntervalEncodeDiagnostics diagnostics;
    std::vector<PendingAccessUnit> pending;
    std::vector<std::uint8_t> activeCodecConfig;
    std::size_t queuedBytes = 0;
    std::uint64_t nextIntervalId = 0;
    std::int64_t lastObservedRoomPtsMicros = 0;
    std::int64_t finalizedThroughRoomPtsMicros = 0;
    bool hasObservedRoomPts = false;
    bool configured = false;
};

} // namespace ninjam::video
