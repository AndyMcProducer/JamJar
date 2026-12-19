#pragma once

#include "AvIntervalTransport.h"
#include "IntervalProtocol.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ninjam::playout
{

// This scheduler is deliberately codec-neutral.  Its opaque byte vectors may
// hold decoded PCM, an H.264 access-unit bundle, or an application-owned
// render handle serialized by a higher layer.  It only makes timing and
// pairing decisions; no decoder, device, or network callback runs here.
enum class AvPlayoutStream : std::uint8_t
{
    audio,
    video,
};

enum class AvPlayoutSchedulerError : std::uint8_t
{
    none,
    notConfigured,
    invalidSettings,
    invalidPeerId,
    invalidRequirements,
    invalidSegmentMetadata,
    unknownTimingRevision,
    intervalDoesNotBelongToRevision,
    intervalBoundaryInvalid,
    intervalIdOverflow,
    late,
    duplicateStream,
    pendingCapacityExceeded,
    bufferedByteCapacityExceeded,
    invalidTimingChange,
    conflictingTimingChange,
    timingChangeIsNotFuture,
    queuedDataCrossesTimingChange,
};

[[nodiscard]] const char* describeAvPlayoutSchedulerError (
    AvPlayoutSchedulerError error) noexcept;

// A room can operate audio-only, but if video is required this scheduler will
// never release the audio by itself.  At least one stream must be required.
struct AvPlayoutRequirements
{
    bool requireAudio = true;
    bool requireVideo = true;

    [[nodiscard]] bool isValid() const noexcept
    {
        return requireAudio || requireVideo;
    }
};

// `metadata` must be the metadata of the received interval stream.  The
// payload is owned by the scheduler until the interval is released, so callers
// may safely reuse the source buffer after submit().
struct OpaqueAvIntervalSegment
{
    std::string peerId;
    AvIntervalMetadata metadata;
    AvPlayoutStream stream = AvPlayoutStream::audio;
    // Carried opaquely so the presenter can pick the right decoder without
    // the scheduler interpreting the payload.
    transport::CodecKind codec = transport::CodecKind::opus;
    std::vector<std::uint8_t> payload;
};

// A configured delay of D maps source interval N to the room-clock boundary
// at N + D.  The clock that owns that *playout* interval is used, which keeps
// the delay meaningful when a future BPM/BPI revision falls between source
// and playout.
struct AvIntervalPlayoutSchedulerSettings
{
    RoomIntervalClock initialClock;
    // Two intervals is the default NINJAM-style safety window: while peers
    // play N, the app can receive/assemble N and schedule it for N+2.
    std::uint64_t delayIntervals = 2;
    AvPlayoutRequirements requirements;

    // When video is room-optional but a peer announced it for this take, keep
    // audio briefly for a matching A/V pair. If video still is not complete
    // by this many microseconds before the boundary, release audio alone so a
    // slow camera stream never mutes the musical interval. Zero preserves
    // strict A/V waiting until the boundary.
    std::int64_t optionalVideoGraceMicros = 0;

    // Interval rooms with per-peer clocks map remote takes directly onto the
    // receiver's own future intervals (delayIntervals = 0). A local BPM/BPI
    // change may then land on an interval that already holds a take recorded
    // at the old tempo; when set, such takes are dropped (and counted) rather
    // than refusing the tempo change.
    bool dropQueuedDataCrossingTimingChange = false;

    // Limits apply across all peers.  `maxBufferedBytes` counts opaque
    // payload storage only; the unit cap also bounds map/string overhead.
    std::size_t maxPendingUnits = 128;
    std::size_t maxBufferedBytes = 48 * 1024 * 1024;

    [[nodiscard]] bool isValid() const noexcept;
};

struct AvIntervalPlayoutDiagnostics
{
    std::uint64_t acceptedSegments = 0;
    std::uint64_t expectedIntervals = 0;
    std::uint64_t releasedIntervals = 0;
    std::uint64_t duplicateStreams = 0;
    std::uint64_t lateAudioStreams = 0;
    std::uint64_t lateVideoStreams = 0;
    std::uint64_t missingAudioIntervals = 0;
    std::uint64_t missingVideoIntervals = 0;
    std::uint64_t rejectedForPendingCapacity = 0;
    std::uint64_t rejectedForBufferedByteCapacity = 0;
    std::uint64_t rejectedForTimingRevision = 0;
    std::uint64_t droppedForTimingChange = 0;
};

enum class AvPlayoutIssueKind : std::uint8_t
{
    missingAtDeadline,
    lateArrival,
};

// For missingAtDeadline, the affected flags identify streams which did not
// arrive.  For lateArrival, exactly the arriving stream's flag is set.  The
// caller can surface this directly in telemetry without inferring state from
// a dropped unit.
struct AvPlayoutIssue
{
    AvPlayoutIssueKind kind = AvPlayoutIssueKind::missingAtDeadline;
    std::string peerId;
    std::uint64_t intervalId = 0;
    std::uint64_t timingRevision = 0;
    std::int64_t playoutBoundaryRoomMicros = 0;
    bool audioAffected = false;
    bool videoAffected = false;
};

struct AvPlayoutSubmitResult
{
    AvPlayoutSchedulerError error = AvPlayoutSchedulerError::none;
    std::optional<AvPlayoutIssue> issue;

    [[nodiscard]] bool accepted() const noexcept
    {
        return error == AvPlayoutSchedulerError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return accepted(); }
};

struct AvPlayoutTimingChangeResult
{
    AvPlayoutSchedulerError error = AvPlayoutSchedulerError::none;

    [[nodiscard]] bool accepted() const noexcept
    {
        return error == AvPlayoutSchedulerError::none;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return accepted(); }
};

// Both optional segments satisfy the room-wide and per-manifest stream
// requirements. They are kept optional so an audio-only peer can share a
// room with a peer that supplied synchronized video.
struct SynchronizedAvInterval
{
    std::string peerId;
    std::uint64_t intervalId = 0;
    std::uint64_t timingRevision = 0;
    std::int64_t sourceIntervalStartRoomMicros = 0;
    std::int64_t playoutBoundaryRoomMicros = 0;
    std::optional<OpaqueAvIntervalSegment> audio;
    std::optional<OpaqueAvIntervalSegment> video;
};

struct AvIntervalPlayoutPollResult
{
    std::size_t releasedIntervals = 0;
    std::size_t reportedIssues = 0;
};

// Worker-side pairing and delayed release for per-peer interval data.  All
// public methods are intended for one worker thread.  `nowRoomMicros` is in
// the same room-clock domain as RoomIntervalClock, after any clock-offset
// conversion, rather than an audio callback or local monotonic timestamp.
class AvIntervalPlayoutScheduler final
{
public:
    AvIntervalPlayoutScheduler() = default;

    AvIntervalPlayoutScheduler (const AvIntervalPlayoutScheduler&) = delete;
    AvIntervalPlayoutScheduler& operator= (const AvIntervalPlayoutScheduler&) = delete;

    [[nodiscard]] AvPlayoutSchedulerError configure (
        const AvIntervalPlayoutSchedulerSettings& settings);
    void reset() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return configured_; }
    [[nodiscard]] const AvIntervalPlayoutSchedulerSettings& getSettings() const noexcept
    {
        return settings_;
    }
    [[nodiscard]] const AvIntervalPlayoutDiagnostics& getDiagnostics() const noexcept
    {
        return diagnostics_;
    }
    [[nodiscard]] std::size_t pendingUnits() const noexcept { return pending_.size(); }
    [[nodiscard]] std::size_t bufferedBytes() const noexcept { return bufferedBytes_; }

    // Adds a future BPM/BPI clock.  The change must begin at a continuous room
    // boundary after the last known revision.  Any source interval already
    // queued at or after that boundary makes the operation fail rather than
    // silently pairing old-revision data with the new revision.
    [[nodiscard]] AvPlayoutTimingChangeResult scheduleTimingChange (
        const ScheduledRoomTimingChange& change,
        std::int64_t nowRoomMicros);

    // Declares that a peer is expected to supply its configured streams for an
    // interval.  This is optional when at least one segment will arrive, but
    // lets the scheduler explicitly report "both streams missing" for a quiet
    // peer at the deadline.
    [[nodiscard]] AvPlayoutSubmitResult expectInterval (
        std::string_view peerId,
        std::uint64_t intervalId,
        std::uint64_t timingRevision,
        std::int64_t nowRoomMicros);

    // Records an individual stream manifest.  Unlike the room-wide
    // requirements, this expectation applies only to this peer and source
    // interval.  It lets a room mix camera-enabled and audio-only peers: an
    // announced video stream holds that peer's audio until the matching video
    // is complete, while peers that announce only audio are not made to wait
    // for a video they will never send.
    [[nodiscard]] AvPlayoutSubmitResult expectStream (
        std::string_view peerId,
        std::uint64_t intervalId,
        std::uint64_t timingRevision,
        AvPlayoutStream stream,
        std::int64_t nowRoomMicros);

    [[nodiscard]] AvPlayoutSubmitResult submit (
        OpaqueAvIntervalSegment segment,
        std::int64_t nowRoomMicros);

    // Drains all units whose N+delay boundary has arrived.  Complete units are
    // released at `now >= boundary`; incomplete ones are declared missing only
    // after `now > boundary`, allowing packets timestamped exactly on the
    // deadline to be submitted before the worker's next tick.
    [[nodiscard]] AvIntervalPlayoutPollResult poll (
        std::int64_t nowRoomMicros,
        std::vector<SynchronizedAvInterval>& released,
        std::vector<AvPlayoutIssue>& issues);

    // Releases complete, paired units shortly *before* their N+delay
    // boundary so a sequential native audio FIFO can be filled with any
    // necessary silence and PCM in time. `preparationLookaheadMicros` is a
    // scheduling horizon, not an extra playout delay: every released unit
    // retains its original playoutBoundaryRoomMicros and must still be
    // presented there. Incomplete units are never released early; they keep
    // the same exact-deadline/missing behavior as poll().
    [[nodiscard]] AvIntervalPlayoutPollResult prepare (
        std::int64_t nowRoomMicros,
        std::int64_t preparationLookaheadMicros,
        std::vector<SynchronizedAvInterval>& prepared,
        std::vector<AvPlayoutIssue>& issues);

private:
    struct UnitKey
    {
        std::string peerId;
        std::uint64_t intervalId = 0;
        std::uint64_t timingRevision = 0;

        [[nodiscard]] bool operator== (const UnitKey& other) const noexcept;
    };

    struct UnitKeyHash
    {
        [[nodiscard]] std::size_t operator() (const UnitKey& key) const noexcept;
    };

    struct PendingUnit
    {
        std::int64_t sourceIntervalStartRoomMicros = 0;
        std::int64_t playoutBoundaryRoomMicros = 0;
        bool audioExpected = false;
        bool videoExpected = false;
        std::optional<OpaqueAvIntervalSegment> audio;
        std::optional<OpaqueAvIntervalSegment> video;
    };

    [[nodiscard]] static bool isPeerIdValid (std::string_view peerId) noexcept;
    [[nodiscard]] static bool sameClock (const RoomIntervalClock& left,
                                         const RoomIntervalClock& right) noexcept;
    [[nodiscard]] static UnitKey makeKey (std::string_view peerId,
                                          std::uint64_t intervalId,
                                          std::uint64_t timingRevision);
    [[nodiscard]] static std::size_t payloadBytes (const PendingUnit& unit) noexcept;
    [[nodiscard]] static bool intervalStartForClock (const RoomIntervalClock& clock,
                                                      std::uint64_t intervalId,
                                                      std::int64_t& start) noexcept;

    [[nodiscard]] const RoomIntervalClock* clockForInterval (
        std::uint64_t intervalId) const noexcept;
    [[nodiscard]] const RoomIntervalClock* clockForRevision (
        std::uint64_t intervalId,
        std::uint64_t timingRevision) const noexcept;
    [[nodiscard]] AvPlayoutSchedulerError validateInterval (
        std::uint64_t intervalId,
        std::uint64_t timingRevision,
        std::int64_t& sourceStart,
        std::int64_t& playoutBoundary) const noexcept;
    [[nodiscard]] AvPlayoutSubmitResult expectIntervalImpl (
        std::string_view peerId,
        std::uint64_t intervalId,
        std::uint64_t timingRevision,
        std::optional<AvPlayoutStream> announcedStream,
        std::int64_t nowRoomMicros);
    [[nodiscard]] bool requiresAudio (const PendingUnit& unit) const noexcept;
    [[nodiscard]] bool requiresVideo (const PendingUnit& unit) const noexcept;
    [[nodiscard]] bool hasCompleteRequiredStreams (const PendingUnit& unit) const noexcept;
    [[nodiscard]] AvIntervalPlayoutPollResult pollWithLookahead (
        std::int64_t nowRoomMicros,
        std::int64_t preparationLookaheadMicros,
        std::vector<SynchronizedAvInterval>& released,
        std::vector<AvPlayoutIssue>& issues);
    void erasePending (
        std::unordered_map<UnitKey, PendingUnit, UnitKeyHash>::iterator iterator) noexcept;
    static void sortNewlyAppended (std::vector<SynchronizedAvInterval>& released,
                                   std::size_t releasedStart,
                                   std::vector<AvPlayoutIssue>& issues,
                                   std::size_t issuesStart);

    AvIntervalPlayoutSchedulerSettings settings_;
    AvIntervalPlayoutDiagnostics diagnostics_;
    std::vector<RoomIntervalClock> clocks_;
    std::size_t bufferedBytes_ = 0;
    std::unordered_map<UnitKey, PendingUnit, UnitKeyHash> pending_;
    bool configured_ = false;
};

} // namespace ninjam::playout
