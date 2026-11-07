#include "IntervalProtocol.h"

#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>

namespace
{

bool expect (bool condition, const char* description)
{
    if (condition)
        return true;

    std::cerr << "FAILED: " << description << '\n';
    return false;
}

bool approximatelyEqual (double left, double right)
{
    return std::abs (left - right) < 0.000001;
}

} // namespace

int main()
{
    using namespace ninjam;

    RoomIntervalClock firstRevision;
    firstRevision.roomEpochMicros = 1'000'000;
    firstRevision.bpm = 120.0;
    firstRevision.beatsPerInterval = 16;
    firstRevision.revision = 1;

    if (! expect (firstRevision.isValid()
                 && approximatelyEqual (firstRevision.intervalDurationSeconds(), 8.0),
                 "120 BPM / 16 BPI produces an eight second interval"))
        return 1;

    if (! expect (firstRevision.intervalStartMicros (0) == 1'000'000
                 && firstRevision.intervalStartMicros (4) == 33'000'000
                 && firstRevision.intervalIdAtMicros (32'999'999) == 3
                 && firstRevision.intervalIdAtMicros (33'000'000) == 4,
                 "BPM/BPI boundaries are exact and monotonic"))
        return 1;

    RoomIntervalClock nextRevision;
    nextRevision.firstIntervalId = 4;
    nextRevision.roomEpochMicros = firstRevision.intervalStartMicros (4);
    nextRevision.bpm = 150.0;
    nextRevision.beatsPerInterval = 12;
    nextRevision.revision = 2;

    if (! expect (nextRevision.isValid()
                 && approximatelyEqual (nextRevision.intervalDurationSeconds(), 4.8)
                 && nextRevision.intervalStartMicros (4) == firstRevision.intervalStartMicros (4)
                 && nextRevision.intervalStartMicros (5) == 37'800'000
                 && nextRevision.intervalIdAtMicros (37'799'999) == 4
                 && nextRevision.intervalIdAtMicros (37'800'000) == 5,
                 "queued BPM/BPI change preserves the shared boundary"))
        return 1;

    // Boundaries are rounded to whole microseconds. The inverse mapping must
    // use those same rounded boundaries instead of flooring the unrounded
    // duration, otherwise an exact camera keyframe retimed to a boundary can
    // be assigned to the preceding interval.
    RoomIntervalClock fractionalBoundary;
    fractionalBoundary.roomEpochMicros = 1'000'000;
    fractionalBoundary.bpm = 180.0;
    fractionalBoundary.beatsPerInterval = 1;
    fractionalBoundary.revision = 3;

    if (! expect (fractionalBoundary.isValid()
                 && fractionalBoundary.intervalStartMicros (1) == 1'333'333
                 && fractionalBoundary.intervalStartMicros (2) == 1'666'667
                 && fractionalBoundary.intervalIdAtMicros (1'333'332) == 0
                 && fractionalBoundary.intervalIdAtMicros (1'333'333) == 1
                 && fractionalBoundary.intervalIdAtMicros (1'666'666) == 1
                 && fractionalBoundary.intervalIdAtMicros (1'666'667) == 2,
                 "fractional-microsecond boundaries round and invert consistently"))
        return 1;

    // The capture assembler and inbound manifest validator must map from the
    // same rounded room boundaries, rather than rounding each interval length
    // independently. At 123 BPM the second one-beat interval has a different
    // 48 kHz count from the first.
    RoomIntervalClock fractionalSamples;
    fractionalSamples.roomEpochMicros = 1'000'000;
    fractionalSamples.bpm = 123.0;
    fractionalSamples.beatsPerInterval = 1;
    fractionalSamples.revision = 4;
    RoomIntervalBounds firstSampleBounds;
    RoomIntervalBounds secondSampleBounds;
    if (! expect (roomIntervalBoundsAt48kHz (fractionalSamples, 0, firstSampleBounds)
                 && roomIntervalBoundsAt48kHz (fractionalSamples, 1, secondSampleBounds)
                 && firstSampleBounds.samplesAt48kHz == 23'415
                 && secondSampleBounds.startSampleAt48kHz == 23'415
                 && secondSampleBounds.endSampleAt48kHz == 46'829
                 && secondSampleBounds.samplesAt48kHz == 23'414,
                 "fractional BPM/BPI sample ranges follow rounded shared boundaries"))
        return 1;

    if (! expect (! roomIntervalBoundsAt48kHz (fractionalSamples,
                                                std::numeric_limits<std::uint64_t>::max(),
                                                secondSampleBounds),
                 "an unrepresentable final interval ID is rejected"))
        return 1;

    RoomIntervalClock twelveSecond;
    twelveSecond.roomEpochMicros = 1'000'000;
    twelveSecond.bpm = 60.0;
    twelveSecond.beatsPerInterval = 12;
    RoomIntervalClock overNativeLimit = twelveSecond;
    overNativeLimit.beatsPerInterval = 13;
    if (! expect (isNativeIntervalDurationSupported (twelveSecond)
                 && ! isNativeIntervalDurationSupported (overNativeLimit),
                 "the native profile accepts BPM/BPI intervals through twelve seconds only"))
        return 1;

    const ScheduledRoomTimingChange queued { nextRevision, 4 };
    if (! expect (! queued.isSafeForCurrentInterval (4)
                 && queued.isSafeForCurrentInterval (3),
                 "a timing revision cannot split its current interval"))
        return 1;

    std::cout << "IntervalProtocol tests passed\n";
    return 0;
}
