#include "AudioIntervalAssembler.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ninjam
{
namespace
{

constexpr std::size_t kMinimumBufferSamplesPerChannel = 960;

[[nodiscard]] bool checkedMultiply (std::size_t left,
                                    std::size_t right,
                                    std::size_t& result) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left)
        return false;

    result = left * right;
    return true;
}

} // namespace

const char* describeAudioIntervalAssemblerError (AudioIntervalAssemblerError error) noexcept
{
    switch (error)
    {
        case AudioIntervalAssemblerError::none:                         return "ok";
        case AudioIntervalAssemblerError::notConfigured:                return "audio interval assembler is not configured";
        case AudioIntervalAssemblerError::invalidClock:                 return "room interval clock is invalid";
        case AudioIntervalAssemblerError::invalidFirstInterval:         return "first output interval predates the room clock";
        case AudioIntervalAssemblerError::invalidChannelCount:          return "audio interval assembly supports mono or stereo PCM only";
        case AudioIntervalAssemblerError::invalidBufferLimit:           return "audio interval buffer limit is invalid";
        case AudioIntervalAssemblerError::intervalExceedsBufferLimit:   return "one room interval exceeds the configured PCM buffer limit";
        case AudioIntervalAssemblerError::invalidSampleRate:            return "audio interval assembly requires 48 kHz PCM";
        case AudioIntervalAssemblerError::invalidChunkLayout:           return "PCM chunk must contain complete interleaved frames";
        case AudioIntervalAssemblerError::invalidCaptureTimestamp:      return "PCM capture timestamp cannot be represented on the room sample grid";
        case AudioIntervalAssemblerError::captureTimestampBeforeTimeline:return "PCM chunk ends before the current capture timeline";
        case AudioIntervalAssemblerError::nonFinitePcm:                 return "PCM chunk contains a non-finite sample";
        case AudioIntervalAssemblerError::bufferCapacityExceeded:       return "PCM chunk or timestamp gap exceeds the bounded staging buffer";
        case AudioIntervalAssemblerError::outputLimitReached:           return "too many completed intervals were produced by one append";
        case AudioIntervalAssemblerError::intervalTimingInvalid:        return "room interval timing cannot be converted to a valid PCM range";
    }

    return "unknown audio interval assembler error";
}

bool AudioIntervalAssemblerSettings::isValid() const noexcept
{
    return clock.isValid()
        && (channels == 1 || channels == 2)
        && maxBufferedSamplesPerChannel >= kMinimumBufferSamplesPerChannel
        && maxIntervalsPerCall != 0;
}

AudioIntervalAssemblerResult AudioIntervalAssembler::configure (
    const AudioIntervalAssemblerSettings& requestedSettings,
    std::uint64_t firstIntervalId)
{
    AudioIntervalAssemblerResult result;

    if (! requestedSettings.clock.isValid())
    {
        result.error = AudioIntervalAssemblerError::invalidClock;
        return result;
    }

    if (requestedSettings.channels != 1 && requestedSettings.channels != 2)
    {
        result.error = AudioIntervalAssemblerError::invalidChannelCount;
        return result;
    }

    if (requestedSettings.maxBufferedSamplesPerChannel < kMinimumBufferSamplesPerChannel
        || requestedSettings.maxIntervalsPerCall == 0)
    {
        result.error = AudioIntervalAssemblerError::invalidBufferLimit;
        return result;
    }

    if (firstIntervalId < requestedSettings.clock.firstIntervalId)
    {
        result.error = AudioIntervalAssemblerError::invalidFirstInterval;
        return result;
    }

    settings = requestedSettings;
    SampleIndex intervalStart = 0;
    SampleIndex intervalEnd = 0;
    if (! intervalSampleRange (firstIntervalId, intervalStart, intervalEnd)
        || intervalEnd <= intervalStart)
    {
        result.error = AudioIntervalAssemblerError::intervalTimingInvalid;
        return result;
    }

    const auto intervalSamples = static_cast<std::uint64_t> (intervalEnd - intervalStart);
    if (intervalSamples > settings.maxBufferedSamplesPerChannel)
    {
        result.error = AudioIntervalAssemblerError::intervalExceedsBufferLimit;
        return result;
    }

    pendingPcm.clear();
    pendingCoverage.clear();
    pendingStartSample = intervalStart;
    nextIntervalId = firstIntervalId;
    diagnostics = {};
    configured = true;
    return result;
}

void AudioIntervalAssembler::reset() noexcept
{
    pendingPcm.clear();
    pendingCoverage.clear();
    pendingStartSample = 0;
    nextIntervalId = 0;
    diagnostics = {};
    configured = false;
}

bool AudioIntervalAssembler::roomPtsToSampleIndex (std::int64_t roomPtsMicros,
                                                    SampleIndex& result) const noexcept
{
    if (! configured || roomPtsMicros < settings.clock.roomEpochMicros)
        return false;

    const auto elapsed = static_cast<long double> (roomPtsMicros - settings.clock.roomEpochMicros);
    const auto samples = elapsed * static_cast<long double> (kIntervalAudioSampleRate) / 1'000'000.0L;
    if (! std::isfinite (static_cast<double> (samples))
        || samples > static_cast<long double> (std::numeric_limits<SampleIndex>::max())
        || samples < static_cast<long double> (std::numeric_limits<SampleIndex>::min()))
        return false;

    result = static_cast<SampleIndex> (std::llround (samples));
    return true;
}

bool AudioIntervalAssembler::intervalSampleRange (std::uint64_t intervalId,
                                                   SampleIndex& start,
                                                   SampleIndex& end) const noexcept
{
    if (! configured && ! settings.clock.isValid())
        return false;

    RoomIntervalBounds bounds;
    if (! roomIntervalBoundsAt48kHz (settings.clock, intervalId, bounds))
        return false;

    start = bounds.startSampleAt48kHz;
    end = bounds.endSampleAt48kHz;
    return true;
}

AudioIntervalAssemblerError AudioIntervalAssembler::validateSource (
    const TimestampedAudioPcm& source) const noexcept
{
    if (! configured)
        return AudioIntervalAssemblerError::notConfigured;

    if (source.channels != settings.channels)
        return AudioIntervalAssemblerError::invalidChannelCount;

    if (source.sampleRate != kIntervalAudioSampleRate)
        return AudioIntervalAssemblerError::invalidSampleRate;

    if (source.interleavedSamples.empty()
        || source.interleavedSamples.size() % source.channels != 0
        || source.interleavedSamples.data() == nullptr)
        return AudioIntervalAssemblerError::invalidChunkLayout;

    SampleIndex ignored = 0;
    if (! roomPtsToSampleIndex (source.captureStartRoomPtsMicros, ignored))
        return AudioIntervalAssemblerError::invalidCaptureTimestamp;

    for (const auto sample : source.interleavedSamples)
        if (! std::isfinite (sample))
            return AudioIntervalAssemblerError::nonFinitePcm;

    return AudioIntervalAssemblerError::none;
}

bool AudioIntervalAssembler::appendSilence (std::size_t frames,
                                             AudioIntervalAssemblerResult& result)
{
    if (frames == 0)
        return true;

    const auto bufferedFrames = pendingCoverage.size();
    if (frames > settings.maxBufferedSamplesPerChannel - bufferedFrames)
    {
        diagnostics.rejectedOverflowSamplesPerChannel += frames;
        result.error = AudioIntervalAssemblerError::bufferCapacityExceeded;
        return false;
    }

    std::size_t values = 0;
    if (! checkedMultiply (frames, settings.channels, values))
    {
        diagnostics.rejectedOverflowSamplesPerChannel += frames;
        result.error = AudioIntervalAssemblerError::bufferCapacityExceeded;
        return false;
    }

    pendingPcm.insert (pendingPcm.end(), values, 0.0f);
    pendingCoverage.insert (pendingCoverage.end(), frames, 0);
    diagnostics.synthesizedGapSamplesPerChannel += frames;
    result.synthesizedGapSamplesPerChannel += frames;
    return true;
}

bool AudioIntervalAssembler::appendPcm (std::span<const float> samples,
                                         std::size_t frames,
                                         AudioIntervalAssemblerResult& result)
{
    if (frames == 0)
        return true;

    const auto bufferedFrames = pendingCoverage.size();
    if (frames > settings.maxBufferedSamplesPerChannel - bufferedFrames)
    {
        diagnostics.rejectedOverflowSamplesPerChannel += frames;
        result.error = AudioIntervalAssemblerError::bufferCapacityExceeded;
        return false;
    }

    std::size_t expectedValues = 0;
    if (! checkedMultiply (frames, settings.channels, expectedValues)
        || samples.size() != expectedValues)
    {
        result.error = AudioIntervalAssemblerError::invalidChunkLayout;
        return false;
    }

    pendingPcm.insert (pendingPcm.end(), samples.begin(), samples.end());
    pendingCoverage.insert (pendingCoverage.end(), frames, 1);
    diagnostics.acceptedInputSamplesPerChannel += frames;
    result.acceptedSamplesPerChannel += frames;
    return true;
}

void AudioIntervalAssembler::discardThrough (SampleIndex exclusiveEnd)
{
    if (exclusiveEnd <= pendingStartSample || pendingCoverage.empty())
        return;

    const auto available = static_cast<SampleIndex> (pendingCoverage.size());
    const auto eraseFrames = static_cast<std::size_t> (std::min (available,
                                                                  exclusiveEnd - pendingStartSample));
    if (eraseFrames == 0)
        return;

    const auto values = eraseFrames * settings.channels;
    pendingPcm.erase (pendingPcm.begin(), pendingPcm.begin() + static_cast<std::ptrdiff_t> (values));
    pendingCoverage.erase (pendingCoverage.begin(),
                           pendingCoverage.begin() + static_cast<std::ptrdiff_t> (eraseFrames));
    pendingStartSample += static_cast<SampleIndex> (eraseFrames);

    if (pendingCoverage.empty() && pendingStartSample < exclusiveEnd)
        pendingStartSample = exclusiveEnd;
}

bool AudioIntervalAssembler::emitReadyIntervals (
    std::vector<AssembledAudioInterval>& completed,
    AudioIntervalAssemblerResult& result)
{
    const auto bufferedEnd = [&] ()
    {
        return pendingStartSample + static_cast<SampleIndex> (pendingCoverage.size());
    };

    while (true)
    {
        SampleIndex intervalStart = 0;
        SampleIndex intervalEnd = 0;
        if (! intervalSampleRange (nextIntervalId, intervalStart, intervalEnd))
        {
            result.error = AudioIntervalAssemblerError::intervalTimingInvalid;
            return false;
        }

        if (bufferedEnd() < intervalEnd)
            return true;

        if (result.completedIntervals >= settings.maxIntervalsPerCall)
        {
            result.error = AudioIntervalAssemblerError::outputLimitReached;
            return false;
        }

        const auto intervalFrames64 = intervalEnd - intervalStart;
        if (intervalFrames64 <= 0
            || static_cast<std::uint64_t> (intervalFrames64)
                   > std::numeric_limits<std::uint32_t>::max())
        {
            result.error = AudioIntervalAssemblerError::intervalTimingInvalid;
            return false;
        }

        const auto intervalFrames = static_cast<std::size_t> (intervalFrames64);
        std::size_t intervalValues = 0;
        if (! checkedMultiply (intervalFrames, settings.channels, intervalValues))
        {
            result.error = AudioIntervalAssemblerError::intervalTimingInvalid;
            return false;
        }

        AssembledAudioInterval output;
        output.channels = settings.channels;
        output.interleavedSamples.assign (intervalValues, 0.0f);
        output.metadata.intervalId = nextIntervalId;
        output.metadata.intervalStartRoomMicros = settings.clock.intervalStartMicros (nextIntervalId);
        output.metadata.roomEpochMicros = settings.clock.roomEpochMicros;
        output.metadata.timingRevision = settings.clock.revision;
        output.metadata.audioSampleRate = kIntervalAudioSampleRate;
        output.metadata.audioSampleCount = static_cast<std::uint32_t> (intervalFrames);
        output.metadata.audioCaptureStartRoomPtsMicros = output.metadata.intervalStartRoomMicros;
        output.metadata.videoFrameCount = 0;
        output.metadata.videoCaptureStartRoomPtsMicros = output.metadata.intervalStartRoomMicros;
        output.metadata.videoCaptureEndRoomPtsMicros = output.metadata.intervalStartRoomMicros;

        const auto overlapStart = std::max (intervalStart, pendingStartSample);
        const auto overlapEnd = std::min (intervalEnd, bufferedEnd());
        if (overlapEnd > overlapStart)
        {
            const auto destinationFrame = static_cast<std::size_t> (overlapStart - intervalStart);
            const auto sourceFrame = static_cast<std::size_t> (overlapStart - pendingStartSample);
            const auto overlapFrames = static_cast<std::size_t> (overlapEnd - overlapStart);
            const auto destinationValue = destinationFrame * settings.channels;
            const auto sourceValue = sourceFrame * settings.channels;
            const auto overlapValues = overlapFrames * settings.channels;
            std::copy_n (pendingPcm.begin() + static_cast<std::ptrdiff_t> (sourceValue),
                         static_cast<std::ptrdiff_t> (overlapValues),
                         output.interleavedSamples.begin() + static_cast<std::ptrdiff_t> (destinationValue));

            const auto missingFromCoverage = static_cast<std::size_t> (std::count (
                pendingCoverage.begin() + static_cast<std::ptrdiff_t> (sourceFrame),
                pendingCoverage.begin() + static_cast<std::ptrdiff_t> (sourceFrame + overlapFrames),
                static_cast<std::uint8_t> (0)));
            const auto missingOutsideCoverage = intervalFrames - overlapFrames;
            output.missingSamplesPerChannel = static_cast<std::uint32_t> (
                missingFromCoverage + missingOutsideCoverage);
        }
        else
        {
            output.missingSamplesPerChannel = static_cast<std::uint32_t> (intervalFrames);
        }

        completed.push_back (std::move (output));
        ++result.completedIntervals;
        ++diagnostics.completedIntervals;
        if (completed.back().containsCaptureGap())
            ++diagnostics.intervalsContainingGaps;

        discardThrough (intervalEnd);
        ++nextIntervalId;
    }
}

AudioIntervalAssemblerResult AudioIntervalAssembler::advanceTo (
    std::int64_t roomPtsMicros,
    std::vector<AssembledAudioInterval>& completed)
{
    AudioIntervalAssemblerResult result;
    if (! configured)
    {
        result.error = AudioIntervalAssemblerError::notConfigured;
        return result;
    }

    SampleIndex target = 0;
    if (! roomPtsToSampleIndex (roomPtsMicros, target))
    {
        result.error = AudioIntervalAssemblerError::invalidCaptureTimestamp;
        return result;
    }

    if (! emitReadyIntervals (completed, result))
        return result;

    const auto pendingEnd = pendingStartSample + static_cast<SampleIndex> (pendingCoverage.size());
    if (target < pendingEnd)
    {
        result.error = AudioIntervalAssemblerError::captureTimestampBeforeTimeline;
        return result;
    }

    const auto gap = static_cast<std::uint64_t> (target - pendingEnd);
    if (gap > std::numeric_limits<std::size_t>::max()
        || ! appendSilence (static_cast<std::size_t> (gap), result))
        return result;

    (void) emitReadyIntervals (completed, result);
    return result;
}

AudioIntervalAssemblerResult AudioIntervalAssembler::append (
    const TimestampedAudioPcm& source,
    std::vector<AssembledAudioInterval>& completed)
{
    AudioIntervalAssemblerResult result;
    if (const auto validation = validateSource (source);
        validation != AudioIntervalAssemblerError::none)
    {
        result.error = validation;
        return result;
    }

    if (! emitReadyIntervals (completed, result))
        return result;

    SampleIndex sourceStart = 0;
    if (! roomPtsToSampleIndex (source.captureStartRoomPtsMicros, sourceStart))
    {
        result.error = AudioIntervalAssemblerError::invalidCaptureTimestamp;
        return result;
    }

    auto sourceFrames = source.frames();
    std::size_t sourceOffsetFrames = 0;
    const auto pendingEnd = pendingStartSample + static_cast<SampleIndex> (pendingCoverage.size());
    if (sourceStart < pendingEnd)
    {
        const auto overlap = std::min<std::uint64_t> (
            static_cast<std::uint64_t> (pendingEnd - sourceStart), sourceFrames);
        sourceOffsetFrames = static_cast<std::size_t> (overlap);
        sourceFrames -= sourceOffsetFrames;
        diagnostics.discardedOverlappingSamplesPerChannel += overlap;
        result.discardedOverlappingSamplesPerChannel += static_cast<std::size_t> (overlap);
        sourceStart += static_cast<SampleIndex> (overlap);

        if (sourceFrames == 0)
            return result;
    }

    const auto timelineEnd = pendingStartSample + static_cast<SampleIndex> (pendingCoverage.size());
    if (sourceStart > timelineEnd)
    {
        const auto gap = static_cast<std::uint64_t> (sourceStart - timelineEnd);
        if (gap > std::numeric_limits<std::size_t>::max()
            || ! appendSilence (static_cast<std::size_t> (gap), result))
            return result;

        if (! emitReadyIntervals (completed, result))
            return result;
    }

    const auto sourceValuesOffset = sourceOffsetFrames * settings.channels;
    const auto sourceValues = sourceFrames * settings.channels;
    const auto remaining = source.interleavedSamples.subspan (sourceValuesOffset, sourceValues);
    if (! appendPcm (remaining, sourceFrames, result))
        return result;

    (void) emitReadyIntervals (completed, result);
    return result;
}

} // namespace ninjam
