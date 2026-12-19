#include "AvIntervalPlayoutScheduler.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace
{

bool expect (bool condition, const char* description)
{
    if (condition)
        return true;

    std::cerr << "FAILED: " << description << '\n';
    return false;
}

ninjam::RoomIntervalClock makeClock()
{
    ninjam::RoomIntervalClock clock;
    clock.firstIntervalId = 0;
    clock.roomEpochMicros = 1'000'000;
    clock.bpm = 60.0;
    clock.beatsPerInterval = 1;
    clock.revision = 3;
    return clock;
}

ninjam::AvIntervalMetadata makeMetadata (const ninjam::RoomIntervalClock& clock,
                                         std::uint64_t intervalId,
                                         bool video)
{
    const auto start = clock.intervalStartMicros (intervalId);
    ninjam::AvIntervalMetadata metadata;
    metadata.intervalId = intervalId;
    metadata.intervalStartRoomMicros = start;
    metadata.roomEpochMicros = clock.roomEpochMicros;
    metadata.timingRevision = clock.revision;
    metadata.audioSampleRate = 48'000;
    metadata.audioSampleCount = video ? 0 : 48'000;
    metadata.audioCaptureStartRoomPtsMicros = start;
    metadata.videoFrameCount = video ? 30 : 0;
    metadata.videoCaptureStartRoomPtsMicros = start;
    metadata.videoCaptureEndRoomPtsMicros = start + 1'000'000;
    if (video)
    {
        metadata.videoWidth = 1'280;
        metadata.videoHeight = 720;
        metadata.videoFrameRate = 15;
    }
    return metadata;
}

ninjam::playout::OpaqueAvIntervalSegment makeSegment (
    std::string peerId,
    const ninjam::RoomIntervalClock& clock,
    std::uint64_t intervalId,
    ninjam::playout::AvPlayoutStream stream,
    std::vector<std::uint8_t> payload)
{
    ninjam::playout::OpaqueAvIntervalSegment segment;
    segment.peerId = std::move (peerId);
    segment.metadata = makeMetadata (clock, intervalId,
                                     stream == ninjam::playout::AvPlayoutStream::video);
    segment.stream = stream;
    segment.payload = std::move (payload);
    return segment;
}

ninjam::playout::AvIntervalPlayoutSchedulerSettings makeSettings()
{
    ninjam::playout::AvIntervalPlayoutSchedulerSettings settings;
    settings.initialClock = makeClock();
    settings.delayIntervals = 2;
    settings.requirements.requireAudio = true;
    settings.requirements.requireVideo = true;
    settings.maxPendingUnits = 8;
    settings.maxBufferedBytes = 128;
    return settings;
}

} // namespace

int main()
{
    using namespace ninjam;
    using namespace ninjam::playout;

    const auto initialClock = makeClock();
    auto settings = makeSettings();
    AvIntervalPlayoutScheduler scheduler;
    if (! expect (scheduler.configure (settings) == AvPlayoutSchedulerError::none,
                 "scheduler accepts a valid shared BPM/BPI clock"))
        return 1;

    std::vector<SynchronizedAvInterval> released;
    std::vector<AvPlayoutIssue> issues;
    if (! expect (scheduler.submit (makeSegment ("peer-a", initialClock, 0,
                                                 AvPlayoutStream::audio, { 1, 2, 3 }),
                                   1'000'000)
                         && scheduler.submit (makeSegment ("peer-a", initialClock, 0,
                                                            AvPlayoutStream::video, { 4, 5 }),
                                              1'000'000),
                 "matching audio and video are queued as one interval"))
        return 1;

    static_cast<void> (scheduler.poll (2'999'999, released, issues));
    if (! expect (released.empty() && issues.empty(),
                 "a complete A/V interval waits for its N+delay boundary"))
        return 1;

    const auto firstPoll = scheduler.poll (3'000'000, released, issues);
    if (! expect (firstPoll.releasedIntervals == 1
                 && released.size() == 1
                 && released.front().intervalId == 0
                 && released.front().playoutBoundaryRoomMicros == 3'000'000
                 && released.front().audio->payload == std::vector<std::uint8_t> { 1, 2, 3 }
                 && released.front().video->payload == std::vector<std::uint8_t> { 4, 5 },
                 "both opaque streams release together at the delayed boundary"))
        return 1;

    // Native ASIO output uses a sequential FIFO, so a complete paired unit
    // must be made available a little before its N+delay boundary. The
    // preparation API keeps the original boundary attached to the data rather
    // than changing the musical schedule.
    AvIntervalPlayoutScheduler preparer;
    if (! expect (preparer.configure (settings) == AvPlayoutSchedulerError::none
                 && preparer.submit (makeSegment ("prepared-peer", initialClock, 0,
                                                   AvPlayoutStream::audio, { 1 }),
                                     1'000'000)
                 && preparer.submit (makeSegment ("prepared-peer", initialClock, 0,
                                                   AvPlayoutStream::video, { 2 }),
                                     1'000'000),
                 "a paired interval can be queued for native-output preparation"))
        return 1;

    released.clear();
    issues.clear();
    const auto preprepared = preparer.prepare (2'500'000, 500'000, released, issues);
    if (! expect (preprepared.releasedIntervals == 1
                 && released.size() == 1
                 && released.front().playoutBoundaryRoomMicros == 3'000'000
                 && issues.empty(),
                 "preparation releases a complete pair early while preserving its exact N+2 boundary"))
        return 1;

    // A camera-enabled room can include peers that intentionally send audio
    // only.  A received video manifest makes video required for that one
    // peer/interval without imposing video on the audio-only peer.
    auto mixedSettings = makeSettings();
    mixedSettings.requirements.requireVideo = false;
    AvIntervalPlayoutScheduler mixed;
    if (! expect (mixed.configure (mixedSettings) == AvPlayoutSchedulerError::none
                 && mixed.expectStream ("camera-peer", 0, initialClock.revision,
                                        AvPlayoutStream::audio, 1'000'000)
                 && mixed.expectStream ("camera-peer", 0, initialClock.revision,
                                        AvPlayoutStream::video, 1'000'000)
                 && mixed.submit (makeSegment ("camera-peer", initialClock, 0,
                                               AvPlayoutStream::audio, { 1 }),
                                  1'000'000),
                 "per-stream manifests establish a camera peer's A/V expectation"))
        return 1;

    released.clear();
    issues.clear();
    static_cast<void> (mixed.prepare (2'500'000, 500'000, released, issues));
    if (! expect (released.empty() && issues.empty(),
                 "an announced video stream holds only its matching peer's audio before N+2"))
        return 1;

    if (! expect (static_cast<bool> (mixed.submit (makeSegment ("camera-peer", initialClock, 0,
                                                                AvPlayoutStream::video, { 2 }),
                                                         2'500'000)),
                 "the announced video stream completes its peer interval"))
        return 1;

    static_cast<void> (mixed.prepare (2'500'000, 500'000, released, issues));
    if (! expect (released.size() == 1
                 && released.front().audio.has_value()
                 && released.front().video.has_value(),
                 "a camera peer releases a synchronized A/V pair despite room-wide video being optional"))
        return 1;

    AvIntervalPlayoutScheduler audioOnly;
    if (! expect (audioOnly.configure (mixedSettings) == AvPlayoutSchedulerError::none
                 && audioOnly.expectStream ("audio-peer", 0, initialClock.revision,
                                            AvPlayoutStream::audio, 1'000'000)
                 && audioOnly.submit (makeSegment ("audio-peer", initialClock, 0,
                                                   AvPlayoutStream::audio, { 3 }),
                                      1'000'000),
                 "an audio-only peer can announce and submit its audio stream"))
        return 1;

    released.clear();
    issues.clear();
    static_cast<void> (audioOnly.prepare (2'500'000, 500'000, released, issues));
    if (! expect (released.size() == 1
                 && released.front().audio.has_value()
                 && ! released.front().video.has_value()
                 && issues.empty(),
                 "an audio-only peer is not muted waiting for an unannounced video stream"))
        return 1;

    // A camera may announce video yet fail to complete its H.264 fragments in
    // time. Keep the normal short preparation window for a matching A/V pair,
    // then release audio alone shortly before the exact boundary instead of
    // skipping the whole musical interval.
    auto fallbackSettings = mixedSettings;
    fallbackSettings.optionalVideoGraceMicros = 250'000;
    AvIntervalPlayoutScheduler fallback;
    if (! expect (fallback.configure (fallbackSettings) == AvPlayoutSchedulerError::none
                 && fallback.expectStream ("slow-camera-peer", 0, initialClock.revision,
                                           AvPlayoutStream::audio, 1'000'000)
                 && fallback.expectStream ("slow-camera-peer", 0, initialClock.revision,
                                           AvPlayoutStream::video, 1'000'000)
                 && fallback.submit (makeSegment ("slow-camera-peer", initialClock, 0,
                                                   AvPlayoutStream::audio, { 8 }),
                                     1'000'000),
                 "a camera peer can retain audio while its video is still incomplete"))
        return 1;

    released.clear();
    issues.clear();
    static_cast<void> (fallback.prepare (2'500'000, 500'000, released, issues));
    if (! expect (released.empty() && issues.empty(),
                 "optional video receives its configured grace period before audio fallback"))
        return 1;

    static_cast<void> (fallback.prepare (2'750'000, 250'000, released, issues));
    if (! expect (released.size() == 1
                 && released.front().audio.has_value()
                 && ! released.front().video.has_value()
                 && issues.empty(),
                 "a missing optional camera stream cannot suppress its matching audio interval"))
        return 1;

    released.clear();
    issues.clear();
    if (! expect (scheduler.expectInterval ("quiet-peer", 1, initialClock.revision, 1'000'000).accepted(),
                 "an expected quiet peer can be registered without media"))
        return 1;

    static_cast<void> (scheduler.poll (4'000'000, released, issues));
    if (! expect (issues.empty(),
                 "an exact-boundary worker tick still permits on-time packets"))
        return 1;

    static_cast<void> (scheduler.poll (4'000'001, released, issues));
    if (! expect (issues.size() == 1
                 && issues.front().kind == AvPlayoutIssueKind::missingAtDeadline
                 && issues.front().audioAffected
                 && issues.front().videoAffected,
                 "both missing streams are explicitly reported after the deadline"))
        return 1;

    released.clear();
    issues.clear();
    if (! expect (scheduler.submit (makeSegment ("partial-peer", initialClock, 1,
                                                 AvPlayoutStream::audio, { 9 }),
                                   1'000'000).accepted(),
                 "an audio-only arrival is held for its video partner"))
        return 1;
    static_cast<void> (scheduler.poll (4'000'001, released, issues));
    if (! expect (released.empty()
                 && issues.size() == 1
                 && ! issues.front().audioAffected
                 && issues.front().videoAffected,
                 "the missing companion stream is identified precisely"))
        return 1;

    const auto late = scheduler.submit (makeSegment ("late-peer", initialClock, 0,
                                                      AvPlayoutStream::audio, { 7 }),
                                        3'000'001);
    if (! expect (late.error == AvPlayoutSchedulerError::late
                 && late.issue.has_value()
                 && late.issue->kind == AvPlayoutIssueKind::lateArrival
                 && late.issue->audioAffected
                 && ! late.issue->videoAffected,
                 "a post-boundary stream is explicitly reported as late"))
        return 1;

    if (! expect (scheduler.submit (makeSegment ("dup-peer", initialClock, 1,
                                                 AvPlayoutStream::audio, { 6 }),
                                   1'000'000)
                 && scheduler.submit (makeSegment ("dup-peer", initialClock, 1,
                                                    AvPlayoutStream::audio, { 6 }),
                                      1'000'000).error == AvPlayoutSchedulerError::duplicateStream,
                 "a second stream for the same peer/interval/revision is rejected"))
        return 1;

    // The new tempo starts continuously at interval 3: the old 1-second
    // rhythm yields the 4,000,000us transition, then each new BPI interval is
    // two seconds.  Source interval 2 therefore plays at interval 4 = 6s.
    RoomIntervalClock revisedClock;
    revisedClock.firstIntervalId = 3;
    revisedClock.roomEpochMicros = 4'000'000;
    revisedClock.bpm = 120.0;
    revisedClock.beatsPerInterval = 4;
    revisedClock.revision = 4;
    const ScheduledRoomTimingChange change { revisedClock, 3 };
    if (! expect (scheduler.scheduleTimingChange (change, 1'000'000).accepted(),
                 "a future BPM/BPI revision is accepted at its continuous boundary"))
        return 1;

    released.clear();
    issues.clear();
    if (! expect (scheduler.submit (makeSegment ("revision-peer", initialClock, 2,
                                                 AvPlayoutStream::audio, { 1 }),
                                   1'000'000)
                 && scheduler.submit (makeSegment ("revision-peer", initialClock, 2,
                                                    AvPlayoutStream::video, { 2 }),
                                      1'000'000),
                 "a source interval before the revision retains its original revision"))
        return 1;
    static_cast<void> (scheduler.poll (5'999'999, released, issues));
    static_cast<void> (scheduler.poll (6'000'000, released, issues));
    if (! expect (released.size() == 1
                 && released.front().playoutBoundaryRoomMicros == 6'000'000,
                 "N+delay uses the new BPM/BPI clock when playout crosses the revision"))
        return 1;

    const auto wrongRevision = scheduler.submit (makeSegment ("revision-peer", initialClock, 3,
                                                               AvPlayoutStream::audio, { 3 }),
                                                1'000'000);
    if (! expect (wrongRevision.error == AvPlayoutSchedulerError::intervalDoesNotBelongToRevision,
                 "old-revision metadata cannot enter a new-revision interval"))
        return 1;

    if (! expect (scheduler.submit (makeSegment ("revision-peer", revisedClock, 3,
                                                 AvPlayoutStream::audio, { 8 }),
                                   1'000'000)
                 && scheduler.submit (makeSegment ("revision-peer", revisedClock, 3,
                                                    AvPlayoutStream::video, { 9 }),
                                      1'000'000),
                 "matching new-revision streams remain independently pairable"))
        return 1;

    // This peer's old-revision source interval was buffered before the room
    // learned the future tempo change.  Its delayed target crosses the new
    // revision, so scheduleTimingChange() must rebase the already-queued
    // N+delay boundary instead of leaving it on the old tempo grid.
    AvIntervalPlayoutScheduler rebased;
    if (! expect (rebased.configure (settings) == AvPlayoutSchedulerError::none
                 && rebased.submit (makeSegment ("rebased-peer", initialClock, 2,
                                                  AvPlayoutStream::audio, { 1 }),
                                    1'000'000)
                 && rebased.submit (makeSegment ("rebased-peer", initialClock, 2,
                                                  AvPlayoutStream::video, { 2 }),
                                    1'000'000)
                 && rebased.scheduleTimingChange (change, 1'000'000),
                 "a future timing revision rebases queued pre-revision playout"))
        return 1;

    released.clear();
    issues.clear();
    static_cast<void> (rebased.poll (5'000'000, released, issues));
    static_cast<void> (rebased.poll (6'000'000, released, issues));
    if (! expect (released.size() == 1
                 && released.front().playoutBoundaryRoomMicros == 6'000'000,
                 "queued old-revision data does not release on the superseded tempo grid"))
        return 1;

    AvIntervalPlayoutScheduler bounded;
    auto boundedSettings = makeSettings();
    boundedSettings.maxPendingUnits = 1;
    boundedSettings.maxBufferedBytes = 3;
    if (! expect (bounded.configure (boundedSettings) == AvPlayoutSchedulerError::none
                 && bounded.submit (makeSegment ("cap-a", initialClock, 0,
                                                  AvPlayoutStream::audio, { 1, 2, 3 }),
                                    1'000'000)
                 && bounded.submit (makeSegment ("cap-b", initialClock, 0,
                                                  AvPlayoutStream::audio, { 1 }),
                                    1'000'000).error == AvPlayoutSchedulerError::pendingCapacityExceeded
                 && bounded.submit (makeSegment ("cap-a", initialClock, 0,
                                                  AvPlayoutStream::video, { 1 }),
                                    1'000'000).error == AvPlayoutSchedulerError::bufferedByteCapacityExceeded,
                 "pending-unit and payload-byte limits bound scheduler memory"))
        return 1;

    // Per-peer clocks (delay 0): a take mapped onto local interval 3 was
    // recorded at the old tempo. A local tempo change at 3 is refused by
    // default, but drops the take when dropQueuedDataCrossingTimingChange is on.
    auto direct = makeSettings();
    direct.delayIntervals = 0;
    AvIntervalPlayoutScheduler strictDirect;
    if (! expect (strictDirect.configure (direct) == AvPlayoutSchedulerError::none
                 && strictDirect.submit (makeSegment ("local-peer", initialClock, 3,
                                                       AvPlayoutStream::audio, { 1 }),
                                         1'000'000)
                 && strictDirect.scheduleTimingChange (change, 1'000'000).error
                        == AvPlayoutSchedulerError::queuedDataCrossesTimingChange,
                 "a tempo change across a queued take is refused by default"))
        return 1;

    direct.dropQueuedDataCrossingTimingChange = true;
    AvIntervalPlayoutScheduler droppingDirect;
    if (! expect (droppingDirect.configure (direct) == AvPlayoutSchedulerError::none
                 && droppingDirect.submit (makeSegment ("local-peer", initialClock, 3,
                                                         AvPlayoutStream::audio, { 1 }),
                                           1'000'000)
                 && droppingDirect.submit (makeSegment ("local-peer", initialClock, 2,
                                                         AvPlayoutStream::audio, { 2 }),
                                           1'000'000)
                 && droppingDirect.scheduleTimingChange (change, 1'000'000).accepted()
                 && droppingDirect.pendingUnits() == 1
                 && droppingDirect.bufferedBytes() == 1
                 && droppingDirect.getDiagnostics().droppedForTimingChange == 1,
                 "a local tempo change drops only the take that crosses it"))
        return 1;

    std::cout << "AvIntervalPlayoutScheduler tests passed\n";
    return 0;
}
