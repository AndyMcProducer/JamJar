#include "VideoIntervalEncodePipeline.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace ninjam::video
{
namespace
{

[[nodiscard]] bool checkedAddSize (std::size_t left,
                                   std::size_t right,
                                   std::size_t& result) noexcept
{
    if (left > std::numeric_limits<std::size_t>::max() - right)
        return false;

    result = left + right;
    return true;
}

[[nodiscard]] bool checkedAddMicros (std::int64_t left,
                                     std::uint32_t right,
                                     std::int64_t& result) noexcept
{
    if (left > std::numeric_limits<std::int64_t>::max()
                 - static_cast<std::int64_t> (right))
        return false;

    result = left + static_cast<std::int64_t> (right);
    return true;
}

} // namespace

const char* describeVideoIntervalEncodeError (VideoIntervalEncodeError error) noexcept
{
    switch (error)
    {
        case VideoIntervalEncodeError::none:                             return "ok";
        case VideoIntervalEncodeError::notConfigured:                    return "video interval pipeline is not configured";
        case VideoIntervalEncodeError::invalidClock:                     return "room interval clock is invalid";
        case VideoIntervalEncodeError::invalidFirstInterval:             return "first video interval predates the room clock";
        case VideoIntervalEncodeError::invalidLimits:                    return "video interval pipeline limits are invalid";
        case VideoIntervalEncodeError::invalidFragmentPayloadBytes:      return "video fragment payload byte limit is invalid";
        case VideoIntervalEncodeError::invalidAccessUnitTimestamp:       return "H.264 access-unit timestamp is outside the room timeline";
        case VideoIntervalEncodeError::invalidAccessUnitDuration:        return "H.264 access-unit duration is invalid";
        case VideoIntervalEncodeError::invalidAccessUnitBytes:           return "H.264 access-unit bytes are empty or exceed the transport limit";
        case VideoIntervalEncodeError::invalidCodecConfig:               return "H.264 decoder configuration exceeds the transport limit";
        case VideoIntervalEncodeError::invalidVideoFormat:               return "H.264 access-unit format is invalid";
        case VideoIntervalEncodeError::nonMonotonicAccessUnitTimestamp:  return "H.264 access-unit timestamps must be monotonic";
        case VideoIntervalEncodeError::accessUnitSpansIntervalBoundary:  return "H.264 access unit crosses a room interval boundary";
        case VideoIntervalEncodeError::advanceBeforeTimeline:            return "video pipeline cannot advance before its finalized timeline";
        case VideoIntervalEncodeError::queueCapacityExceeded:            return "video pipeline input queue capacity was exceeded";
        case VideoIntervalEncodeError::outputLimitReached:               return "one pipeline call would process too many intervals";
        case VideoIntervalEncodeError::intervalTimingInvalid:            return "room interval timing cannot be represented safely";
        case VideoIntervalEncodeError::payloadSerializationFailed:       return "H.264 interval payload serialization failed";
        case VideoIntervalEncodeError::manifestCreationFailed:           return "video interval manifest creation failed";
        case VideoIntervalEncodeError::fragmentationFailed:              return "video interval payload fragmentation failed";
    }

    return "unknown video interval pipeline error";
}

bool VideoIntervalEncodePipelineSettings::isValid() const noexcept
{
    return clock.isValid()
        && maxQueuedAccessUnits > 0
        && maxQueuedAccessUnits <= transport::kMaximumVideoAccessUnitsPerInterval
        && maxQueuedBytes >= transport::kVideoIntervalPayloadHeaderBytes
        && maxQueuedBytes <= transport::kMaxVideoEncodedBytes
        && maxIntervalsPerCall > 0
        && fragmentPayloadBytes > 0
        && fragmentPayloadBytes <= transport::kMaxFragmentPayloadBytes;
}

VideoIntervalEncodeResult VideoIntervalEncodePipeline::configure (
    const VideoIntervalEncodePipelineSettings& requestedSettings,
    std::uint64_t firstIntervalId)
{
    VideoIntervalEncodeResult result;

    if (! requestedSettings.clock.isValid())
    {
        result.error = VideoIntervalEncodeError::invalidClock;
        return result;
    }

    if (! requestedSettings.isValid())
    {
        result.error = requestedSettings.fragmentPayloadBytes == 0
                    || requestedSettings.fragmentPayloadBytes > transport::kMaxFragmentPayloadBytes
            ? VideoIntervalEncodeError::invalidFragmentPayloadBytes
            : VideoIntervalEncodeError::invalidLimits;
        return result;
    }

    if (firstIntervalId < requestedSettings.clock.firstIntervalId)
    {
        result.error = VideoIntervalEncodeError::invalidFirstInterval;
        return result;
    }

    settings = requestedSettings;
    std::int64_t intervalStart = 0;
    std::int64_t intervalEnd = 0;
    if (! intervalBounds (firstIntervalId, intervalStart, intervalEnd))
    {
        result.error = VideoIntervalEncodeError::intervalTimingInvalid;
        return result;
    }

    pending.clear();
    activeCodecConfig.clear();
    queuedBytes = 0;
    nextIntervalId = firstIntervalId;
    lastObservedRoomPtsMicros = intervalStart;
    finalizedThroughRoomPtsMicros = intervalStart;
    hasObservedRoomPts = false;
    diagnostics = {};
    configured = true;
    return result;
}

void VideoIntervalEncodePipeline::reset() noexcept
{
    settings = {};
    diagnostics = {};
    pending.clear();
    activeCodecConfig.clear();
    queuedBytes = 0;
    nextIntervalId = 0;
    lastObservedRoomPtsMicros = 0;
    finalizedThroughRoomPtsMicros = 0;
    hasObservedRoomPts = false;
    configured = false;
}

bool VideoIntervalEncodePipeline::intervalBounds (std::uint64_t intervalId,
                                                   std::int64_t& start,
                                                   std::int64_t& end) const noexcept
{
    RoomIntervalBounds bounds;
    if (! roomIntervalBoundsAt48kHz (settings.clock, intervalId, bounds))
        return false;

    start = bounds.startRoomMicros;
    end = bounds.endRoomMicros;
    return true;
}

VideoIntervalEncodeError VideoIntervalEncodePipeline::validateAccessUnit (
    const TimestampedH264AccessUnit& accessUnit,
    std::uint64_t& intervalId) const noexcept
{
    if (! configured)
        return VideoIntervalEncodeError::notConfigured;

    if (accessUnit.bytes.empty() || accessUnit.bytes.data() == nullptr
        || accessUnit.bytes.size() > transport::kMaxVideoEncodedBytes)
        return VideoIntervalEncodeError::invalidAccessUnitBytes;

    if (accessUnit.codecConfig.size() > transport::kMaximumVideoCodecConfigBytes
        || (! accessUnit.codecConfig.empty() && accessUnit.codecConfig.data() == nullptr))
        return VideoIntervalEncodeError::invalidCodecConfig;

    if (accessUnit.durationMicros == 0)
        return VideoIntervalEncodeError::invalidAccessUnitDuration;

    if (accessUnit.width < 16 || accessUnit.height < 16
        || accessUnit.width > 7'680 || accessUnit.height > 7'680
        || (accessUnit.width % 2u) != 0 || (accessUnit.height % 2u) != 0
        || accessUnit.frameRate == 0 || accessUnit.frameRate > 120)
    {
        return VideoIntervalEncodeError::invalidVideoFormat;
    }

    std::int64_t endPts = 0;
    if (! checkedAddMicros (accessUnit.captureRoomPtsMicros, accessUnit.durationMicros, endPts)
        || accessUnit.captureRoomPtsMicros < settings.clock.roomEpochMicros)
        return VideoIntervalEncodeError::invalidAccessUnitTimestamp;

    intervalId = settings.clock.intervalIdAtMicros (accessUnit.captureRoomPtsMicros);
    std::int64_t intervalStart = 0;
    std::int64_t intervalEnd = 0;
    if (! intervalBounds (intervalId, intervalStart, intervalEnd)
        || accessUnit.captureRoomPtsMicros < intervalStart
        || accessUnit.captureRoomPtsMicros >= intervalEnd)
        return VideoIntervalEncodeError::invalidAccessUnitTimestamp;

    if (endPts > intervalEnd)
        return VideoIntervalEncodeError::accessUnitSpansIntervalBoundary;

    return VideoIntervalEncodeError::none;
}

void VideoIntervalEncodePipeline::discardQueuedForCurrentInterval (std::size_t count) noexcept
{
    if (count == 0 || pending.empty())
        return;

    count = std::min (count, pending.size());
    std::size_t removedBytes = 0;
    for (std::size_t index = 0; index < count; ++index)
    {
        const auto& item = pending[index];
        const auto bytes = item.bytes.size() + item.codecConfig.size();
        removedBytes = bytes > std::numeric_limits<std::size_t>::max() - removedBytes
            ? std::numeric_limits<std::size_t>::max()
            : removedBytes + bytes;
    }

    queuedBytes = removedBytes > queuedBytes ? 0 : queuedBytes - removedBytes;
    pending.erase (pending.begin(), pending.begin() + static_cast<std::ptrdiff_t> (count));
}

bool VideoIntervalEncodePipeline::appendCompletedInterval (
    std::int64_t intervalStart,
    std::int64_t intervalEnd,
    std::vector<EncodedVideoInterval>& completed,
    VideoIntervalEncodeResult& result)
{
    std::size_t currentCount = 0;
    while (currentCount < pending.size()
           && pending[currentCount].captureRoomPtsMicros < intervalEnd)
        ++currentCount;

    if (currentCount == 0)
    {
        ++diagnostics.intervalsWithoutVideo;
        return true;
    }

    // Codec configuration is a timeline value. A config attached to the first
    // keyframe is usable now; any config seen later is retained for the next
    // interval instead of accidentally changing the decoder setup under the
    // first frame of this interval.
    auto codecConfigForInterval = activeCodecConfig;
    auto codecConfigForNextInterval = activeCodecConfig;
    for (std::size_t index = 0; index < currentCount; ++index)
    {
        const auto& item = pending[index];
        if (! item.codecConfig.empty())
        {
            if (index == 0 && item.captureRoomPtsMicros == intervalStart)
                codecConfigForInterval = item.codecConfig;
            codecConfigForNextInterval = item.codecConfig;
        }
    }

    const auto& first = pending.front();
    const auto missingStartKeyframe = first.captureRoomPtsMicros != intervalStart || ! first.randomAccess;
    const auto missingCodecConfig = codecConfigForInterval.empty();
    if (missingStartKeyframe || missingCodecConfig)
    {
        if (missingStartKeyframe)
            ++diagnostics.intervalsMissingStartKeyframe;
        if (missingCodecConfig)
            ++diagnostics.intervalsMissingCodecConfig;

        diagnostics.droppedIncompleteIntervalAccessUnits += currentCount;
        result.droppedIncompleteIntervalAccessUnits += currentCount;
        activeCodecConfig = std::move (codecConfigForNextInterval);
        discardQueuedForCurrentInterval (currentCount);
        return true;
    }

    for (std::size_t index = 1; index < currentCount; ++index)
    {
        const auto& item = pending[index];
        if (item.width != first.width || item.height != first.height
            || item.frameRate != first.frameRate || item.codec != first.codec)
        {
            diagnostics.droppedIncompleteIntervalAccessUnits += currentCount;
            result.droppedIncompleteIntervalAccessUnits += currentCount;
            // A format renegotiation is not allowed to make this interval's
            // manifest ambiguous. Drop it just like an incomplete take, keep
            // the newest codec configuration for the next interval, and
            // continue advancing rather than wedging this source boundary.
            activeCodecConfig = std::move (codecConfigForNextInterval);
            discardQueuedForCurrentInterval (currentCount);
            return true;
        }
    }

    // A capture source can deliver slightly more frames per room interval
    // than its negotiated rate (for example a 20 fps camera under a 15 fps
    // media type). Receivers bound a manifest by duration*rate, so thin
    // evenly-spaced excess frames here instead of emitting a manifest every
    // peer is required to reject.
    const auto intervalDurationMicros = static_cast<std::uint64_t> (intervalEnd - intervalStart);
    const auto declaredFrameRate = static_cast<std::uint64_t> (first.frameRate);
    std::uint64_t allowedFrames = kMaximumNativeVideoPresentationFrames;
    if (declaredFrameRate != 0
        && intervalDurationMicros <= std::numeric_limits<std::uint64_t>::max() / declaredFrameRate)
    {
        const auto rateProduct = intervalDurationMicros * declaredFrameRate;
        const auto frameCeiling = rateProduct / 1'000'000u
                                + (rateProduct % 1'000'000u == 0 ? 0u : 1u);
        const auto frameLimitByRate = frameCeiling == std::numeric_limits<std::uint64_t>::max()
            ? frameCeiling : frameCeiling + 1u;
        allowedFrames = std::max<std::uint64_t> (1u, std::min<std::uint64_t> (
            frameLimitByRate, kMaximumNativeVideoPresentationFrames));
    }

    std::vector<std::size_t> keptIndices;
    keptIndices.reserve (currentCount);
    if (currentCount <= allowedFrames)
    {
        for (std::size_t index = 0; index < currentCount; ++index)
            keptIndices.push_back (index);
    }
    else
    {
        const auto thinned = currentCount - static_cast<std::size_t> (allowedFrames);
        diagnostics.thinnedIntervalAccessUnits += thinned;
        result.thinnedIntervalAccessUnits += thinned;
        for (std::uint64_t kept = 0; kept < allowedFrames; ++kept)
        {
            keptIndices.push_back (static_cast<std::size_t> (
                (static_cast<std::uint64_t> (kept) * currentCount) / allowedFrames));
        }
    }

    std::vector<transport::H264AccessUnit> accessUnits;
    accessUnits.reserve (keptIndices.size());
    for (const auto index : keptIndices)
    {
        const auto& item = pending[index];
        if (item.captureRoomPtsMicros < intervalStart
            || item.captureRoomPtsMicros >= intervalEnd)
        {
            result.error = VideoIntervalEncodeError::intervalTimingInvalid;
            return false;
        }

        accessUnits.push_back ({
            item.captureRoomPtsMicros - intervalStart,
            item.durationMicros,
            item.randomAccess,
            item.bytes,
        });
    }

    transport::VideoIntervalPayload innerPayload;
    innerPayload.independentlyDecodable = true;
    innerPayload.codecConfig = codecConfigForInterval;
    innerPayload.accessUnits = accessUnits;

    EncodedVideoInterval output;
    output.metadata.intervalId = nextIntervalId;
    output.metadata.intervalStartRoomMicros = intervalStart;
    output.metadata.roomEpochMicros = settings.clock.roomEpochMicros;
    output.metadata.timingRevision = settings.clock.revision;
    output.metadata.audioSampleRate = 48'000;
    output.metadata.audioSampleCount = 0;
    output.metadata.audioCaptureStartRoomPtsMicros = intervalStart;
    output.metadata.videoFrameCount = static_cast<std::uint32_t> (keptIndices.size());
    output.metadata.videoCaptureStartRoomPtsMicros = intervalStart;
    output.metadata.videoCaptureEndRoomPtsMicros = intervalEnd;
    output.metadata.videoWidth = first.width;
    output.metadata.videoHeight = first.height;
    output.metadata.videoFrameRate = first.frameRate;

    std::string reason;
    if (! transport::serializeVideoIntervalPayload (innerPayload, output.payload, &reason))
    {
        result.error = VideoIntervalEncodeError::payloadSerializationFailed;
        return false;
    }

    if (! transport::makeIntervalStreamManifest (output.metadata,
                                                  transport::StreamKind::video,
                                                  first.codec,
                                                  output.payload.size(),
                                                  settings.fragmentPayloadBytes,
                                                  output.manifest,
                                                  &reason))
    {
        result.error = VideoIntervalEncodeError::manifestCreationFailed;
        return false;
    }

    if (! transport::makeFragments (output.manifest, output.payload, output.fragments, &reason))
    {
        result.error = VideoIntervalEncodeError::fragmentationFailed;
        return false;
    }

    completed.push_back (std::move (output));
    ++result.completedIntervals;
    ++diagnostics.emittedIntervals;
    activeCodecConfig = std::move (codecConfigForNextInterval);
    discardQueuedForCurrentInterval (currentCount);
    return true;
}

bool VideoIntervalEncodePipeline::emitReadyIntervals (
    std::int64_t roomPtsMicros,
    std::vector<EncodedVideoInterval>& completed,
    VideoIntervalEncodeResult& result)
{
    while (true)
    {
        std::int64_t intervalStart = 0;
        std::int64_t intervalEnd = 0;
        if (! intervalBounds (nextIntervalId, intervalStart, intervalEnd))
        {
            result.error = VideoIntervalEncodeError::intervalTimingInvalid;
            return false;
        }

        if (intervalEnd > roomPtsMicros)
            return true;

        if (result.processedIntervals >= settings.maxIntervalsPerCall)
        {
            result.error = VideoIntervalEncodeError::outputLimitReached;
            return false;
        }

        if (! appendCompletedInterval (intervalStart, intervalEnd, completed, result))
            return false;

        ++result.processedIntervals;
        finalizedThroughRoomPtsMicros = intervalEnd;
        if (nextIntervalId == std::numeric_limits<std::uint64_t>::max())
        {
            result.error = VideoIntervalEncodeError::intervalTimingInvalid;
            return false;
        }
        ++nextIntervalId;
    }
}

VideoIntervalEncodeResult VideoIntervalEncodePipeline::advanceTo (
    std::int64_t roomPtsMicros,
    std::vector<EncodedVideoInterval>& completed)
{
    VideoIntervalEncodeResult result;
    if (! configured)
    {
        result.error = VideoIntervalEncodeError::notConfigured;
        return result;
    }

    if (roomPtsMicros < finalizedThroughRoomPtsMicros)
    {
        result.error = VideoIntervalEncodeError::advanceBeforeTimeline;
        return result;
    }

    (void) emitReadyIntervals (roomPtsMicros, completed, result);
    return result;
}

VideoIntervalEncodeResult VideoIntervalEncodePipeline::append (
    const TimestampedH264AccessUnit& accessUnit,
    std::vector<EncodedVideoInterval>& completed)
{
    VideoIntervalEncodeResult result;
    if (! configured)
    {
        result.error = VideoIntervalEncodeError::notConfigured;
        return result;
    }

    std::uint64_t inputIntervalId = 0;
    if (const auto validation = validateAccessUnit (accessUnit, inputIntervalId);
        validation != VideoIntervalEncodeError::none)
    {
        result.error = validation;
        return result;
    }

    if (hasObservedRoomPts && accessUnit.captureRoomPtsMicros < lastObservedRoomPtsMicros)
    {
        result.error = VideoIntervalEncodeError::nonMonotonicAccessUnitTimestamp;
        return result;
    }
    hasObservedRoomPts = true;
    lastObservedRoomPtsMicros = accessUnit.captureRoomPtsMicros;

    if (! emitReadyIntervals (accessUnit.captureRoomPtsMicros, completed, result))
        return result;

    if (inputIntervalId < nextIntervalId)
    {
        ++diagnostics.droppedLateAccessUnits;
        ++result.droppedLateAccessUnits;
        return result;
    }

    // emitReadyIntervals() reaches exactly the interval which contains this
    // PTS. Any mismatch would mean a room-clock conversion bug, not a frame
    // that can safely be queued under a different interval ID.
    if (inputIntervalId != nextIntervalId)
    {
        result.error = VideoIntervalEncodeError::intervalTimingInvalid;
        return result;
    }

    std::size_t inputBytes = 0;
    if (! checkedAddSize (accessUnit.bytes.size(), accessUnit.codecConfig.size(), inputBytes)
        || pending.size() >= settings.maxQueuedAccessUnits
        || inputBytes > settings.maxQueuedBytes - queuedBytes)
    {
        ++diagnostics.rejectedQueueAccessUnits;
        result.error = VideoIntervalEncodeError::queueCapacityExceeded;
        return result;
    }

    PendingAccessUnit stored;
    stored.captureRoomPtsMicros = accessUnit.captureRoomPtsMicros;
    stored.durationMicros = accessUnit.durationMicros;
    stored.randomAccess = accessUnit.randomAccess;
    stored.bytes.assign (accessUnit.bytes.begin(), accessUnit.bytes.end());
    stored.codecConfig.assign (accessUnit.codecConfig.begin(), accessUnit.codecConfig.end());
    stored.width = accessUnit.width;
    stored.height = accessUnit.height;
    stored.frameRate = accessUnit.frameRate;
    stored.codec = accessUnit.codec;
    pending.push_back (std::move (stored));
    queuedBytes += inputBytes;
    ++diagnostics.acceptedAccessUnits;
    ++result.acceptedAccessUnits;
    return result;
}

} // namespace ninjam::video
