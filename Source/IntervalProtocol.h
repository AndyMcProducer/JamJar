#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace ninjam
{

// Interval audio is always assembled on this canonical 48 kHz timeline,
// independently of the selected ASIO device's callback block size.
inline constexpr std::uint32_t kIntervalTimelineSampleRate = 48'000;

// Canonical room timing. `roomEpochMicros` is chosen by the room coordinator
// far enough in the future for every peer to calculate a clock offset before
// interval zero. It is a room-clock timestamp, not a local audio callback time.
struct RoomIntervalClock
{
    // A timing revision may start at a non-zero global interval when a host
    // schedules a BPM/BPI change.  Keeping this base makes the newly-sized
    // intervals continuous with the old timing revision.
    std::uint64_t firstIntervalId = 0;
    std::int64_t roomEpochMicros = 0;
    double bpm = 120.0;
    std::uint32_t beatsPerInterval = 16;
    std::uint64_t revision = 0;

    [[nodiscard]] bool isValid() const noexcept
    {
        return roomEpochMicros > 0
            && std::isfinite (bpm)
            && bpm >= 20.0
            && bpm <= 400.0
            && beatsPerInterval > 0
            && beatsPerInterval <= 256;
    }

    [[nodiscard]] double intervalDurationSeconds() const noexcept
    {
        return (static_cast<double> (beatsPerInterval) * 60.0) / bpm;
    }

    [[nodiscard]] std::int64_t intervalStartMicros (std::uint64_t intervalId) const noexcept
    {
        // Calculate in a floating representation first, then saturate before
        // converting back to int64. This keeps the boundary function
        // monotonic even for an out-of-range interval id, which is important
        // because intervalIdAtMicros() performs a boundary search below.
        const auto forwards = intervalId >= firstIntervalId;
        const auto relativeInterval = forwards ? intervalId - firstIntervalId
                                               : firstIntervalId - intervalId;
        // Keep the same double-precision arithmetic previously used by this
        // wire-visible clock calculation, so peers do not get a platform-
        // dependent long-double boundary sequence.
        const auto magnitude = static_cast<double> (relativeInterval)
                             * intervalDurationSeconds()
                             * 1'000'000.0;
        if (! std::isfinite (magnitude))
            return forwards ? std::numeric_limits<std::int64_t>::max()
                            : std::numeric_limits<std::int64_t>::min();

        const auto roundedOffset = std::round (forwards ? magnitude : -magnitude);
        const auto minimumOffset = static_cast<double> (std::numeric_limits<std::int64_t>::min())
                                 - static_cast<double> (roomEpochMicros);
        const auto maximumOffset = static_cast<double> (std::numeric_limits<std::int64_t>::max())
                                 - static_cast<double> (roomEpochMicros);
        if (roundedOffset <= minimumOffset)
            return std::numeric_limits<std::int64_t>::min();
        if (roundedOffset >= maximumOffset)
            return std::numeric_limits<std::int64_t>::max();

        return roomEpochMicros + static_cast<std::int64_t> (roundedOffset);
    }

    [[nodiscard]] std::uint64_t intervalIdAtMicros (std::int64_t roomMicros) const noexcept
    {
        if (roomMicros <= roomEpochMicros)
            return firstIntervalId;

        // intervalStartMicros() deliberately rounds each shared boundary to
        // the nearest microsecond. Its inverse must therefore search those
        // same rounded boundaries instead of flooring an unrounded duration:
        // at 180 BPM / 1 BPI, for example, interval 1 starts at 333333 us,
        // while floor(333333 / 333333.333...) incorrectly selects interval 0.
        // A binary search also keeps this exact at every later fractional-us
        // boundary, rather than accumulating a rounding drift.
        std::uint64_t lower = firstIntervalId;
        std::uint64_t upper = std::numeric_limits<std::uint64_t>::max();
        while (lower < upper)
        {
            const auto distance = upper - lower;
            const auto midpoint = lower + distance / 2u + distance % 2u;
            if (intervalStartMicros (midpoint) <= roomMicros)
                lower = midpoint;
            else
                upper = midpoint - 1u;
        }

        return lower;
    }
};

// The native companion keeps one full interval plus its four-second output
// preparation window in bounded FIFOs. Keep the timing policy next to the
// clock so the control plane, media worker, and camera bridge cannot drift
// apart on what the native profile can safely represent.
inline constexpr double kMaximumNativeIntervalSeconds = 12.0;
inline constexpr std::uint32_t kMaximumNativeVideoPresentationFrames = 240;

[[nodiscard]] inline bool isNativeIntervalDurationSupported (
    const RoomIntervalClock& clock) noexcept
{
    const auto duration = clock.intervalDurationSeconds();
    return clock.isValid()
        && std::isfinite (duration)
        && duration > 0.0
        && duration <= kMaximumNativeIntervalSeconds;
}

// A single, rounded room boundary has a potentially different 48 kHz sample
// count from simply rounding its duration in isolation. For example, a
// fractional-BPM clock can alternate between neighbouring sample counts.
// Keep the exact boundary-to-sample mapping here so capture, validation, and
// playout use the same timeline.
struct RoomIntervalBounds
{
    std::int64_t startRoomMicros = 0;
    std::int64_t endRoomMicros = 0;
    std::int64_t startSampleAt48kHz = 0;
    std::int64_t endSampleAt48kHz = 0;
    std::uint32_t samplesAt48kHz = 0;
};

[[nodiscard]] inline bool roomIntervalBoundsAt48kHz (
    const RoomIntervalClock& clock,
    const std::uint64_t intervalId,
    RoomIntervalBounds& bounds) noexcept
{
    if (! clock.isValid()
        || intervalId < clock.firstIntervalId
        || intervalId == std::numeric_limits<std::uint64_t>::max())
        return false;

    const auto start = clock.intervalStartMicros (intervalId);
    const auto end = clock.intervalStartMicros (intervalId + 1u);
    if (start < clock.roomEpochMicros || end <= start)
        return false;

    const auto toSampleIndex = [&clock] (const std::int64_t roomMicros,
                                         std::int64_t& sampleIndex) noexcept
    {
        // roomEpochMicros is positive for a valid clock and the caller has
        // already checked roomMicros >= roomEpochMicros, so this subtraction
        // cannot underflow.
        const auto elapsed = static_cast<long double> (roomMicros - clock.roomEpochMicros);
        const auto samples = elapsed * static_cast<long double> (kIntervalTimelineSampleRate)
                           / 1'000'000.0L;
        if (! std::isfinite (samples)
            || samples < static_cast<long double> (std::numeric_limits<std::int64_t>::min())
            || samples > static_cast<long double> (std::numeric_limits<std::int64_t>::max()))
            return false;

        sampleIndex = static_cast<std::int64_t> (std::llround (samples));
        return true;
    };

    RoomIntervalBounds candidate;
    candidate.startRoomMicros = start;
    candidate.endRoomMicros = end;
    if (! toSampleIndex (start, candidate.startSampleAt48kHz)
        || ! toSampleIndex (end, candidate.endSampleAt48kHz)
        || candidate.endSampleAt48kHz <= candidate.startSampleAt48kHz)
        return false;

    const auto sampleCount = static_cast<std::uint64_t> (
        candidate.endSampleAt48kHz - candidate.startSampleAt48kHz);
    if (sampleCount > std::numeric_limits<std::uint32_t>::max())
        return false;

    candidate.samplesAt48kHz = static_cast<std::uint32_t> (sampleCount);
    bounds = candidate;
    return true;
}

// Tempo changes are control-plane messages. A receiver must reject any change
// effective at or before the current interval, which prevents a BPM/BPI change
// from splitting an interval in the middle.
struct ScheduledRoomTimingChange
{
    RoomIntervalClock clock;
    std::uint64_t effectiveFromInterval = 0;

    [[nodiscard]] bool isSafeForCurrentInterval (std::uint64_t currentInterval) const noexcept
    {
        return clock.isValid() && effectiveFromInterval > currentInterval;
    }
};

// One interval is the atomic A/V transfer unit. Audio and video share the same
// interval id and room timestamp. The transport can encode these streams
// independently, but playback must queue both for this common playout boundary
// rather than treating video as a separate live WebRTC stream.
struct VideoFrameTimestamp
{
    std::uint32_t frameIndex = 0;
    std::int64_t captureRoomPtsMicros = 0;
};

struct AvIntervalMetadata
{
    std::uint64_t intervalId = 0;
    std::int64_t intervalStartRoomMicros = 0;
    std::int64_t roomEpochMicros = 0;
    std::uint64_t timingRevision = 0;

    std::uint32_t audioSampleRate = 48'000;
    std::uint32_t audioSampleCount = 0;
    std::int64_t audioCaptureStartRoomPtsMicros = 0;

    std::uint32_t videoFrameCount = 0;
    std::int64_t videoCaptureStartRoomPtsMicros = 0;
    std::int64_t videoCaptureEndRoomPtsMicros = 0;

    // The H.264 elementary stream does not make the decoder's input media
    // type self-describing on every Windows MFT. Carry the capture format in
    // the shared interval metadata so a remote companion can configure its
    // decoder for the actual camera selection rather than assuming 720p.
    // These stay zero for audio-only metadata.
    std::uint32_t videoWidth = 0;
    std::uint32_t videoHeight = 0;
    std::uint32_t videoFrameRate = 0;

    [[nodiscard]] bool hasValidVideoFormat() const noexcept
    {
        constexpr std::uint64_t maximumDecodedNv12Bytes = 64ULL * 1024ULL * 1024ULL;
        const auto decodedNv12Bytes = static_cast<std::uint64_t> (videoWidth)
                                    * static_cast<std::uint64_t> (videoHeight) * 3ULL / 2ULL;
        return videoWidth >= 16 && videoHeight >= 16
            && videoWidth <= 7'680 && videoHeight <= 7'680
            && (videoWidth % 2u) == 0 && (videoHeight % 2u) == 0
            && videoFrameRate >= 1 && videoFrameRate <= 120
            && decodedNv12Bytes <= maximumDecodedNv12Bytes;
    }

    [[nodiscard]] bool isValid() const noexcept
    {
        return audioSampleRate == 48'000
            && intervalStartRoomMicros >= roomEpochMicros
            && audioCaptureStartRoomPtsMicros >= intervalStartRoomMicros
            && videoCaptureEndRoomPtsMicros >= videoCaptureStartRoomPtsMicros
            && (videoFrameCount == 0 || hasValidVideoFormat());
    }
};

} // namespace ninjam
