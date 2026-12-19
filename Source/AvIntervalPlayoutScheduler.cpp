#include "AvIntervalPlayoutScheduler.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace ninjam::playout
{
namespace
{

constexpr std::size_t kMaximumPeerIdBytes = 128;

[[nodiscard]] AvPlayoutIssue makeIssue (AvPlayoutIssueKind kind,
                                         std::string_view peerId,
                                         std::uint64_t intervalId,
                                         std::uint64_t timingRevision,
                                         std::int64_t boundary,
                                         bool audioAffected,
                                         bool videoAffected)
{
    AvPlayoutIssue issue;
    issue.kind = kind;
    issue.peerId = peerId;
    issue.intervalId = intervalId;
    issue.timingRevision = timingRevision;
    issue.playoutBoundaryRoomMicros = boundary;
    issue.audioAffected = audioAffected;
    issue.videoAffected = videoAffected;
    return issue;
}

[[nodiscard]] bool unitKeyLess (const AvPlayoutIssue& left,
                                 const AvPlayoutIssue& right) noexcept
{
    if (left.playoutBoundaryRoomMicros != right.playoutBoundaryRoomMicros)
        return left.playoutBoundaryRoomMicros < right.playoutBoundaryRoomMicros;
    if (left.peerId != right.peerId)
        return left.peerId < right.peerId;
    if (left.intervalId != right.intervalId)
        return left.intervalId < right.intervalId;
    return left.timingRevision < right.timingRevision;
}

[[nodiscard]] bool unitKeyLess (const SynchronizedAvInterval& left,
                                 const SynchronizedAvInterval& right) noexcept
{
    if (left.playoutBoundaryRoomMicros != right.playoutBoundaryRoomMicros)
        return left.playoutBoundaryRoomMicros < right.playoutBoundaryRoomMicros;
    if (left.peerId != right.peerId)
        return left.peerId < right.peerId;
    if (left.intervalId != right.intervalId)
        return left.intervalId < right.intervalId;
    return left.timingRevision < right.timingRevision;
}

} // namespace

const char* describeAvPlayoutSchedulerError (AvPlayoutSchedulerError error) noexcept
{
    switch (error)
    {
        case AvPlayoutSchedulerError::none: return "No scheduler error.";
        case AvPlayoutSchedulerError::notConfigured: return "The A/V playout scheduler is not configured.";
        case AvPlayoutSchedulerError::invalidSettings: return "The A/V playout scheduler settings are invalid.";
        case AvPlayoutSchedulerError::invalidPeerId: return "The peer id is empty or contains a control character.";
        case AvPlayoutSchedulerError::invalidRequirements: return "At least one required A/V stream must be enabled.";
        case AvPlayoutSchedulerError::invalidSegmentMetadata: return "The segment metadata does not match its room interval.";
        case AvPlayoutSchedulerError::unknownTimingRevision: return "The segment names an unknown timing revision.";
        case AvPlayoutSchedulerError::intervalDoesNotBelongToRevision: return "The interval id does not belong to the named timing revision.";
        case AvPlayoutSchedulerError::intervalBoundaryInvalid: return "The room interval cannot be represented safely.";
        case AvPlayoutSchedulerError::intervalIdOverflow: return "The delayed playout interval id overflows.";
        case AvPlayoutSchedulerError::late: return "The segment arrived after its delayed playout boundary.";
        case AvPlayoutSchedulerError::duplicateStream: return "The peer already supplied this stream for the interval.";
        case AvPlayoutSchedulerError::pendingCapacityExceeded: return "The bounded pending A/V interval queue is full.";
        case AvPlayoutSchedulerError::bufferedByteCapacityExceeded: return "The bounded pending A/V payload buffer is full.";
        case AvPlayoutSchedulerError::invalidTimingChange: return "The BPM/BPI timing change is invalid or discontinuous.";
        case AvPlayoutSchedulerError::conflictingTimingChange: return "The timing change conflicts with a known revision.";
        case AvPlayoutSchedulerError::timingChangeIsNotFuture: return "The timing change must begin at a future interval boundary.";
        case AvPlayoutSchedulerError::queuedDataCrossesTimingChange: return "Queued data would cross the proposed timing revision.";
    }

    return "Unknown A/V playout scheduler error.";
}

bool AvIntervalPlayoutSchedulerSettings::isValid() const noexcept
{
    return initialClock.isValid()
        && requirements.isValid()
        && optionalVideoGraceMicros >= 0
        && maxPendingUnits > 0
        && maxBufferedBytes > 0;
}

AvPlayoutSchedulerError AvIntervalPlayoutScheduler::configure (
    const AvIntervalPlayoutSchedulerSettings& settings)
{
    reset();
    if (! settings.requirements.isValid())
        return AvPlayoutSchedulerError::invalidRequirements;
    if (! settings.isValid())
        return AvPlayoutSchedulerError::invalidSettings;

    settings_ = settings;
    clocks_.push_back (settings.initialClock);
    configured_ = true;
    return AvPlayoutSchedulerError::none;
}

void AvIntervalPlayoutScheduler::reset() noexcept
{
    settings_ = {};
    diagnostics_ = {};
    clocks_.clear();
    bufferedBytes_ = 0;
    pending_.clear();
    configured_ = false;
}

bool AvIntervalPlayoutScheduler::UnitKey::operator== (const UnitKey& other) const noexcept
{
    return peerId == other.peerId
        && intervalId == other.intervalId
        && timingRevision == other.timingRevision;
}

std::size_t AvIntervalPlayoutScheduler::UnitKeyHash::operator() (const UnitKey& key) const noexcept
{
    const auto combine = [] (std::size_t seed, std::size_t value)
    {
        return seed ^ (value + 0x9e3779b9u + (seed << 6u) + (seed >> 2u));
    };

    auto seed = std::hash<std::string> {} (key.peerId);
    seed = combine (seed, std::hash<std::uint64_t> {} (key.intervalId));
    return combine (seed, std::hash<std::uint64_t> {} (key.timingRevision));
}

bool AvIntervalPlayoutScheduler::isPeerIdValid (std::string_view peerId) noexcept
{
    if (peerId.empty() || peerId.size() > kMaximumPeerIdBytes)
        return false;

    for (const auto character : peerId)
    {
        const auto byte = static_cast<unsigned char> (character);
        if (byte < 0x20u || byte == 0x7fu)
            return false;
    }

    return true;
}

bool AvIntervalPlayoutScheduler::sameClock (const RoomIntervalClock& left,
                                             const RoomIntervalClock& right) noexcept
{
    return left.firstIntervalId == right.firstIntervalId
        && left.roomEpochMicros == right.roomEpochMicros
        && left.bpm == right.bpm
        && left.beatsPerInterval == right.beatsPerInterval
        && left.revision == right.revision;
}

AvIntervalPlayoutScheduler::UnitKey AvIntervalPlayoutScheduler::makeKey (
    std::string_view peerId,
    std::uint64_t intervalId,
    std::uint64_t timingRevision)
{
    UnitKey key;
    key.peerId = peerId;
    key.intervalId = intervalId;
    key.timingRevision = timingRevision;
    return key;
}

std::size_t AvIntervalPlayoutScheduler::payloadBytes (const PendingUnit& unit) noexcept
{
    const auto audioBytes = unit.audio.has_value() ? unit.audio->payload.size() : 0u;
    const auto videoBytes = unit.video.has_value() ? unit.video->payload.size() : 0u;
    return audioBytes + videoBytes;
}

bool AvIntervalPlayoutScheduler::intervalStartForClock (const RoomIntervalClock& clock,
                                                         std::uint64_t intervalId,
                                                         std::int64_t& start) noexcept
{
    if (! clock.isValid() || intervalId < clock.firstIntervalId)
        return false;

    const auto relative = intervalId - clock.firstIntervalId;
    const auto durationMicros = static_cast<long double> (clock.intervalDurationSeconds()) * 1'000'000.0L;
    const auto offsetMicros = static_cast<long double> (relative) * durationMicros;
    const auto maximumOffset = static_cast<long double> (std::numeric_limits<std::int64_t>::max()
                                                          - clock.roomEpochMicros);

    // RoomIntervalClock rounds to nearest microsecond.  Retain a one-microsecond
    // guard before calling it so that its internal int64 conversion is safe.
    if (! std::isfinite (static_cast<double> (offsetMicros))
        || offsetMicros < 0.0L
        || offsetMicros > maximumOffset - 1.0L)
        return false;

    start = clock.intervalStartMicros (intervalId);
    return start >= clock.roomEpochMicros;
}

const RoomIntervalClock* AvIntervalPlayoutScheduler::clockForInterval (
    std::uint64_t intervalId) const noexcept
{
    if (clocks_.empty() || intervalId < clocks_.front().firstIntervalId)
        return nullptr;

    const RoomIntervalClock* result = &clocks_.front();
    for (const auto& clock : clocks_)
    {
        if (clock.firstIntervalId > intervalId)
            break;
        result = &clock;
    }

    return result;
}

const RoomIntervalClock* AvIntervalPlayoutScheduler::clockForRevision (
    std::uint64_t intervalId,
    std::uint64_t timingRevision) const noexcept
{
    const auto* clock = clockForInterval (intervalId);
    if (clock == nullptr || clock->revision != timingRevision)
        return nullptr;
    return clock;
}

AvPlayoutSchedulerError AvIntervalPlayoutScheduler::validateInterval (
    std::uint64_t intervalId,
    std::uint64_t timingRevision,
    std::int64_t& sourceStart,
    std::int64_t& playoutBoundary) const noexcept
{
    if (! configured_)
        return AvPlayoutSchedulerError::notConfigured;

    const auto isKnownRevision = std::any_of (clocks_.begin(), clocks_.end(),
                                              [timingRevision] (const RoomIntervalClock& clock)
                                              {
                                                  return clock.revision == timingRevision;
                                              });
    if (! isKnownRevision)
        return AvPlayoutSchedulerError::unknownTimingRevision;

    const auto* sourceClock = clockForRevision (intervalId, timingRevision);
    if (sourceClock == nullptr)
        return AvPlayoutSchedulerError::intervalDoesNotBelongToRevision;
    if (! intervalStartForClock (*sourceClock, intervalId, sourceStart))
        return AvPlayoutSchedulerError::intervalBoundaryInvalid;

    if (intervalId > std::numeric_limits<std::uint64_t>::max() - settings_.delayIntervals)
        return AvPlayoutSchedulerError::intervalIdOverflow;

    const auto playoutIntervalId = intervalId + settings_.delayIntervals;
    const auto* playoutClock = clockForInterval (playoutIntervalId);
    if (playoutClock == nullptr
        || ! intervalStartForClock (*playoutClock, playoutIntervalId, playoutBoundary))
        return AvPlayoutSchedulerError::intervalBoundaryInvalid;

    return AvPlayoutSchedulerError::none;
}

AvPlayoutTimingChangeResult AvIntervalPlayoutScheduler::scheduleTimingChange (
    const ScheduledRoomTimingChange& change,
    std::int64_t nowRoomMicros)
{
    AvPlayoutTimingChangeResult result;
    if (! configured_)
    {
        result.error = AvPlayoutSchedulerError::notConfigured;
        return result;
    }

    if (! change.clock.isValid()
        || change.effectiveFromInterval != change.clock.firstIntervalId)
    {
        result.error = AvPlayoutSchedulerError::invalidTimingChange;
        return result;
    }

    const auto existing = std::find_if (clocks_.begin(), clocks_.end(),
                                        [&change] (const RoomIntervalClock& clock)
                                        {
                                            return clock.firstIntervalId
                                                == change.effectiveFromInterval;
                                        });
    if (existing != clocks_.end())
    {
        result.error = sameClock (*existing, change.clock)
            ? AvPlayoutSchedulerError::none
            : AvPlayoutSchedulerError::conflictingTimingChange;
        return result;
    }

    const auto& previous = clocks_.back();
    if (change.effectiveFromInterval <= previous.firstIntervalId
        || change.clock.revision <= previous.revision)
    {
        result.error = AvPlayoutSchedulerError::invalidTimingChange;
        return result;
    }

    std::int64_t transitionStart = 0;
    if (! intervalStartForClock (previous, change.effectiveFromInterval, transitionStart)
        || change.clock.roomEpochMicros != transitionStart)
    {
        result.error = AvPlayoutSchedulerError::invalidTimingChange;
        return result;
    }

    if (nowRoomMicros >= transitionStart)
    {
        result.error = AvPlayoutSchedulerError::timingChangeIsNotFuture;
        return result;
    }

    // A queued source interval before the transition can still be scheduled
    // for playout after it.  Preserve the fixed N+delay relationship by
    // recalculating that unit's *playout* boundary against the new clock.  A
    // queued source interval at/after the transition, in contrast, carries
    // old-revision metadata and must never be reinterpreted.
    std::vector<std::pair<UnitKey, std::int64_t>> rebasedBoundaries;
    std::vector<UnitKey> droppedKeys;
    for (const auto& entry : pending_)
    {
        if (entry.first.intervalId >= change.effectiveFromInterval)
        {
            if (settings_.dropQueuedDataCrossingTimingChange)
            {
                droppedKeys.push_back (entry.first);
                continue;
            }
            result.error = AvPlayoutSchedulerError::queuedDataCrossesTimingChange;
            return result;
        }

        if (entry.first.intervalId > std::numeric_limits<std::uint64_t>::max()
                                      - settings_.delayIntervals)
        {
            result.error = AvPlayoutSchedulerError::intervalIdOverflow;
            return result;
        }

        const auto playoutIntervalId = entry.first.intervalId + settings_.delayIntervals;
        if (playoutIntervalId < change.effectiveFromInterval)
            continue;

        std::int64_t rebasedBoundary = 0;
        if (! intervalStartForClock (change.clock, playoutIntervalId, rebasedBoundary))
        {
            result.error = AvPlayoutSchedulerError::invalidTimingChange;
            return result;
        }
        rebasedBoundaries.emplace_back (entry.first, rebasedBoundary);
    }

    for (const auto& key : droppedKeys)
    {
        if (const auto iterator = pending_.find (key); iterator != pending_.end())
        {
            erasePending (iterator);
            ++diagnostics_.droppedForTimingChange;
        }
    }

    clocks_.push_back (change.clock);
    for (const auto& [key, boundary] : rebasedBoundaries)
    {
        if (const auto iterator = pending_.find (key); iterator != pending_.end())
            iterator->second.playoutBoundaryRoomMicros = boundary;
    }
    return result;
}

AvPlayoutSubmitResult AvIntervalPlayoutScheduler::expectInterval (
    std::string_view peerId,
    std::uint64_t intervalId,
    std::uint64_t timingRevision,
    std::int64_t nowRoomMicros)
{
    return expectIntervalImpl (peerId, intervalId, timingRevision, std::nullopt, nowRoomMicros);
}

AvPlayoutSubmitResult AvIntervalPlayoutScheduler::expectStream (
    std::string_view peerId,
    std::uint64_t intervalId,
    std::uint64_t timingRevision,
    AvPlayoutStream stream,
    std::int64_t nowRoomMicros)
{
    return expectIntervalImpl (peerId, intervalId, timingRevision, stream, nowRoomMicros);
}

AvPlayoutSubmitResult AvIntervalPlayoutScheduler::expectIntervalImpl (
    std::string_view peerId,
    std::uint64_t intervalId,
    std::uint64_t timingRevision,
    const std::optional<AvPlayoutStream> announcedStream,
    std::int64_t nowRoomMicros)
{
    AvPlayoutSubmitResult result;
    if (! configured_)
    {
        result.error = AvPlayoutSchedulerError::notConfigured;
        return result;
    }
    if (! isPeerIdValid (peerId))
    {
        result.error = AvPlayoutSchedulerError::invalidPeerId;
        return result;
    }

    std::int64_t sourceStart = 0;
    std::int64_t boundary = 0;
    if (const auto error = validateInterval (intervalId, timingRevision, sourceStart, boundary);
        error != AvPlayoutSchedulerError::none)
    {
        result.error = error;
        if (error == AvPlayoutSchedulerError::unknownTimingRevision
            || error == AvPlayoutSchedulerError::intervalDoesNotBelongToRevision)
            ++diagnostics_.rejectedForTimingRevision;
        return result;
    }

    if (nowRoomMicros > boundary)
    {
        result.error = AvPlayoutSchedulerError::late;
        const auto audioAffected = announcedStream.has_value()
            ? *announcedStream == AvPlayoutStream::audio
            : settings_.requirements.requireAudio;
        const auto videoAffected = announcedStream.has_value()
            ? *announcedStream == AvPlayoutStream::video
            : settings_.requirements.requireVideo;
        result.issue = makeIssue (AvPlayoutIssueKind::lateArrival, peerId, intervalId,
                                  timingRevision, boundary,
                                  audioAffected, videoAffected);
        if (audioAffected)
            ++diagnostics_.lateAudioStreams;
        if (videoAffected)
            ++diagnostics_.lateVideoStreams;
        return result;
    }

    const auto key = makeKey (peerId, intervalId, timingRevision);
    if (const auto existing = pending_.find (key); existing != pending_.end())
    {
        if (announcedStream == AvPlayoutStream::audio)
            existing->second.audioExpected = true;
        else if (announcedStream == AvPlayoutStream::video)
            existing->second.videoExpected = true;
        return result;
    }

    if (pending_.size() >= settings_.maxPendingUnits)
    {
        result.error = AvPlayoutSchedulerError::pendingCapacityExceeded;
        ++diagnostics_.rejectedForPendingCapacity;
        return result;
    }

    PendingUnit unit;
    unit.sourceIntervalStartRoomMicros = sourceStart;
    unit.playoutBoundaryRoomMicros = boundary;
    if (announcedStream == AvPlayoutStream::audio)
        unit.audioExpected = true;
    else if (announcedStream == AvPlayoutStream::video)
        unit.videoExpected = true;
    pending_.emplace (key, std::move (unit));
    ++diagnostics_.expectedIntervals;
    return result;
}

AvPlayoutSubmitResult AvIntervalPlayoutScheduler::submit (
    OpaqueAvIntervalSegment segment,
    std::int64_t nowRoomMicros)
{
    AvPlayoutSubmitResult result;
    if (! configured_)
    {
        result.error = AvPlayoutSchedulerError::notConfigured;
        return result;
    }
    if (! isPeerIdValid (segment.peerId))
    {
        result.error = AvPlayoutSchedulerError::invalidPeerId;
        return result;
    }

    const auto& metadata = segment.metadata;
    std::int64_t sourceStart = 0;
    std::int64_t boundary = 0;
    if (const auto error = validateInterval (metadata.intervalId, metadata.timingRevision,
                                             sourceStart, boundary);
        error != AvPlayoutSchedulerError::none)
    {
        result.error = error;
        if (error == AvPlayoutSchedulerError::unknownTimingRevision
            || error == AvPlayoutSchedulerError::intervalDoesNotBelongToRevision)
            ++diagnostics_.rejectedForTimingRevision;
        return result;
    }

    if (! metadata.isValid()
        || metadata.roomEpochMicros != clockForRevision (metadata.intervalId,
                                                          metadata.timingRevision)->roomEpochMicros
        || metadata.intervalStartRoomMicros != sourceStart)
    {
        result.error = AvPlayoutSchedulerError::invalidSegmentMetadata;
        return result;
    }

    if (nowRoomMicros > boundary)
    {
        result.error = AvPlayoutSchedulerError::late;
        const auto isAudio = segment.stream == AvPlayoutStream::audio;
        result.issue = makeIssue (AvPlayoutIssueKind::lateArrival, segment.peerId,
                                  metadata.intervalId, metadata.timingRevision, boundary,
                                  isAudio, ! isAudio);
        if (isAudio)
            ++diagnostics_.lateAudioStreams;
        else
            ++diagnostics_.lateVideoStreams;
        return result;
    }

    const auto key = makeKey (segment.peerId, metadata.intervalId, metadata.timingRevision);
    auto iterator = pending_.find (key);
    auto createdPendingUnit = false;
    if (iterator != pending_.end())
    {
        const auto& unit = iterator->second;
        if (unit.sourceIntervalStartRoomMicros != sourceStart
            || unit.playoutBoundaryRoomMicros != boundary)
        {
            result.error = AvPlayoutSchedulerError::invalidSegmentMetadata;
            return result;
        }

        const auto duplicate = segment.stream == AvPlayoutStream::audio
            ? unit.audio.has_value()
            : unit.video.has_value();
        if (duplicate)
        {
            result.error = AvPlayoutSchedulerError::duplicateStream;
            ++diagnostics_.duplicateStreams;
            return result;
        }
    }
    else
    {
        if (pending_.size() >= settings_.maxPendingUnits)
        {
            result.error = AvPlayoutSchedulerError::pendingCapacityExceeded;
            ++diagnostics_.rejectedForPendingCapacity;
            return result;
        }

        PendingUnit unit;
        unit.sourceIntervalStartRoomMicros = sourceStart;
        unit.playoutBoundaryRoomMicros = boundary;
        iterator = pending_.emplace (key, std::move (unit)).first;
        createdPendingUnit = true;
    }

    const auto incomingBytes = segment.payload.size();
    if (incomingBytes > settings_.maxBufferedBytes - bufferedBytes_)
    {
        // Avoid leaving an empty, implicit expectation behind if this was the
        // only segment for a newly-created unit.
        if (createdPendingUnit)
            pending_.erase (iterator);

        result.error = AvPlayoutSchedulerError::bufferedByteCapacityExceeded;
        ++diagnostics_.rejectedForBufferedByteCapacity;
        return result;
    }

    if (segment.stream == AvPlayoutStream::audio)
    {
        iterator->second.audioExpected = true;
        iterator->second.audio.emplace (std::move (segment));
    }
    else
    {
        iterator->second.videoExpected = true;
        iterator->second.video.emplace (std::move (segment));
    }

    bufferedBytes_ += incomingBytes;
    ++diagnostics_.acceptedSegments;
    return result;
}

bool AvIntervalPlayoutScheduler::hasCompleteRequiredStreams (const PendingUnit& unit) const noexcept
{
    return (! requiresAudio (unit) || unit.audio.has_value())
        && (! requiresVideo (unit) || unit.video.has_value());
}

bool AvIntervalPlayoutScheduler::requiresAudio (const PendingUnit& unit) const noexcept
{
    return settings_.requirements.requireAudio || unit.audioExpected;
}

bool AvIntervalPlayoutScheduler::requiresVideo (const PendingUnit& unit) const noexcept
{
    return settings_.requirements.requireVideo || unit.videoExpected;
}

void AvIntervalPlayoutScheduler::erasePending (
    std::unordered_map<UnitKey, PendingUnit, UnitKeyHash>::iterator iterator) noexcept
{
    if (iterator == pending_.end())
        return;

    const auto bytes = payloadBytes (iterator->second);
    bufferedBytes_ = bytes > bufferedBytes_ ? 0 : bufferedBytes_ - bytes;
    pending_.erase (iterator);
}

AvIntervalPlayoutPollResult AvIntervalPlayoutScheduler::poll (
    std::int64_t nowRoomMicros,
    std::vector<SynchronizedAvInterval>& released,
    std::vector<AvPlayoutIssue>& issues)
{
    return pollWithLookahead (nowRoomMicros, 0, released, issues);
}

AvIntervalPlayoutPollResult AvIntervalPlayoutScheduler::prepare (
    std::int64_t nowRoomMicros,
    std::int64_t preparationLookaheadMicros,
    std::vector<SynchronizedAvInterval>& prepared,
    std::vector<AvPlayoutIssue>& issues)
{
    return pollWithLookahead (nowRoomMicros, preparationLookaheadMicros, prepared, issues);
}

AvIntervalPlayoutPollResult AvIntervalPlayoutScheduler::pollWithLookahead (
    std::int64_t nowRoomMicros,
    std::int64_t preparationLookaheadMicros,
    std::vector<SynchronizedAvInterval>& released,
    std::vector<AvPlayoutIssue>& issues)
{
    AvIntervalPlayoutPollResult result;
    if (! configured_)
        return result;

    // Negative lookahead would make a complete unit wait past its own
    // boundary. Treat it as ordinary deadline polling instead.
    preparationLookaheadMicros = std::max<std::int64_t> (0, preparationLookaheadMicros);
    const auto preparationCutoff = preparationLookaheadMicros
                > std::numeric_limits<std::int64_t>::max() - nowRoomMicros
        ? std::numeric_limits<std::int64_t>::max()
        : nowRoomMicros + preparationLookaheadMicros;

    const auto releasedStart = released.size();
    const auto issuesStart = issues.size();

    for (auto iterator = pending_.begin(); iterator != pending_.end();)
    {
        const auto& key = iterator->first;
        auto& unit = iterator->second;
        const auto audioFallbackBoundary = unit.playoutBoundaryRoomMicros
                                          - std::min (unit.playoutBoundaryRoomMicros,
                                                      settings_.optionalVideoGraceMicros);
        const auto audioFallbackDue = ! settings_.requirements.requireVideo
                                   && settings_.optionalVideoGraceMicros > 0
                                   && unit.audioExpected && unit.videoExpected
                                   && unit.audio.has_value() && ! unit.video.has_value()
                                   && nowRoomMicros >= audioFallbackBoundary;
        if ((hasCompleteRequiredStreams (unit)
             && unit.playoutBoundaryRoomMicros <= preparationCutoff)
            || audioFallbackDue)
        {
            const auto bytes = payloadBytes (unit);
            SynchronizedAvInterval ready;
            ready.peerId = key.peerId;
            ready.intervalId = key.intervalId;
            ready.timingRevision = key.timingRevision;
            ready.sourceIntervalStartRoomMicros = unit.sourceIntervalStartRoomMicros;
            ready.playoutBoundaryRoomMicros = unit.playoutBoundaryRoomMicros;
            ready.audio = std::move (unit.audio);
            ready.video = std::move (unit.video);

            bufferedBytes_ = bytes > bufferedBytes_ ? 0 : bufferedBytes_ - bytes;
            iterator = pending_.erase (iterator);
            released.push_back (std::move (ready));
            ++diagnostics_.releasedIntervals;
            ++result.releasedIntervals;
            continue;
        }

        if (nowRoomMicros < unit.playoutBoundaryRoomMicros)
        {
            ++iterator;
            continue;
        }

        // Packets that arrive exactly at the boundary are still on time.  An
        // incomplete unit is declared missing only on a subsequent tick.
        if (nowRoomMicros == unit.playoutBoundaryRoomMicros)
        {
            ++iterator;
            continue;
        }

        const auto audioMissing = requiresAudio (unit) && ! unit.audio.has_value();
        const auto videoMissing = requiresVideo (unit) && ! unit.video.has_value();
        issues.push_back (makeIssue (AvPlayoutIssueKind::missingAtDeadline, key.peerId,
                                    key.intervalId, key.timingRevision,
                                    unit.playoutBoundaryRoomMicros,
                                    audioMissing, videoMissing));
        if (audioMissing)
            ++diagnostics_.missingAudioIntervals;
        if (videoMissing)
            ++diagnostics_.missingVideoIntervals;

        const auto expired = iterator++;
        erasePending (expired);
        ++result.reportedIssues;
    }

    sortNewlyAppended (released, releasedStart, issues, issuesStart);
    return result;
}

void AvIntervalPlayoutScheduler::sortNewlyAppended (
    std::vector<SynchronizedAvInterval>& released,
    std::size_t releasedStart,
    std::vector<AvPlayoutIssue>& issues,
    std::size_t issuesStart)
{
    std::sort (released.begin() + static_cast<std::ptrdiff_t> (releasedStart), released.end(),
               [] (const SynchronizedAvInterval& left, const SynchronizedAvInterval& right)
               {
                   return unitKeyLess (left, right);
               });
    std::sort (issues.begin() + static_cast<std::ptrdiff_t> (issuesStart), issues.end(),
               [] (const AvPlayoutIssue& left, const AvPlayoutIssue& right)
               {
                   return unitKeyLess (left, right);
               });
}

} // namespace ninjam::playout
