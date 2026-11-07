#include "VideoIntervalEncodePipeline.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <span>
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

ninjam::video::VideoIntervalEncodePipelineSettings makeSettings()
{
    ninjam::video::VideoIntervalEncodePipelineSettings settings;
    settings.clock.roomEpochMicros = 1'000'000;
    settings.clock.bpm = 60.0;
    settings.clock.beatsPerInterval = 1;
    settings.clock.revision = 7;
    settings.maxQueuedAccessUnits = 16;
    settings.maxQueuedBytes = 64 * 1024;
    settings.maxIntervalsPerCall = 4;
    settings.fragmentPayloadBytes = 1'024;
    return settings;
}

} // namespace

int main()
{
    using namespace ninjam;
    using namespace ninjam::transport;
    using namespace ninjam::video;

    const auto settings = makeSettings();
    constexpr auto intervalStart = std::int64_t { 1'000'000 };
    constexpr auto intervalEnd = std::int64_t { 2'000'000 };
    const std::array<std::uint8_t, 7> codecConfig { 1, 100, 0, 31, 0xff, 0xe1, 0 };
    const std::array<std::uint8_t, 5> keyframe { 0, 0, 0, 1, 0x65 };
    const std::array<std::uint8_t, 4> deltaFrame { 0, 0, 1, 0x41 };

    VideoIntervalEncodePipeline pipeline;
    std::vector<EncodedVideoInterval> completed;
    if (! expect (pipeline.configure (settings, 0).succeeded(), "pipeline configuration"))
        return 1;

    const TimestampedH264AccessUnit first {
        intervalStart, 333'333, true, keyframe, codecConfig, 640, 480, 24
    };
    const TimestampedH264AccessUnit second {
        intervalStart + 333'333, 333'333, false, deltaFrame, {}, 640, 480, 24
    };
    const TimestampedH264AccessUnit third {
        intervalStart + 666'666, 333'334, false, deltaFrame, {}, 640, 480, 24
    };
    if (! expect (pipeline.append (first, completed).succeeded()
                 && pipeline.append (second, completed).succeeded()
                 && pipeline.append (third, completed).succeeded()
                 && pipeline.advanceTo (intervalEnd, completed).succeeded(),
                 "room-clock-aligned H.264 access units are accepted"))
        return 1;

    if (! expect (completed.size() == 1
                 && completed.front().metadata.intervalId == 0
                 && completed.front().metadata.timingRevision == settings.clock.revision
                 && completed.front().metadata.videoFrameCount == 3
                 && completed.front().metadata.videoWidth == 640
                 && completed.front().metadata.videoHeight == 480
                 && completed.front().metadata.videoFrameRate == 24
                 && completed.front().metadata.videoCaptureStartRoomPtsMicros == intervalStart
                 && completed.front().metadata.videoCaptureEndRoomPtsMicros == intervalEnd
                 && ! completed.front().fragments.empty(),
                 "one shared-timestamp video interval is fragmented"))
        return 1;

    VideoIntervalPayloadView parsed;
    std::string reason;
    VideoAccessUnitView lastUnit;
    if (! expect (parseVideoIntervalPayload (completed.front().payload,
                                             completed.front().manifest, parsed, &reason)
                 && parsed.independentlyDecodable
                 && parsed.accessUnitCount == 3
                 && videoAccessUnitAt (parsed, 2, lastUnit)
                 && lastUnit.ptsDeltaMicros == 666'666
                 && lastUnit.durationMicros == 333'334
                 && ! lastUnit.randomAccess,
                 "inner payload retains H.264 PTS and keyframe information"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    VideoIntervalEncodePipeline missingConfig;
    completed.clear();
    if (! expect (missingConfig.configure (settings, 0).succeeded()
                 && missingConfig.append ({ intervalStart, 1'000'000, true, keyframe, {} }, completed).succeeded()
                 && missingConfig.advanceTo (intervalEnd, completed).succeeded()
                 && completed.empty()
                 && missingConfig.getDiagnostics().intervalsMissingCodecConfig == 1,
                 "interval without decoder configuration is dropped"))
        return 1;

    VideoIntervalEncodePipeline missingKeyframe;
    completed.clear();
    if (! expect (missingKeyframe.configure (settings, 0).succeeded()
                 && missingKeyframe.append ({ intervalStart, 1'000'000, false, deltaFrame, codecConfig }, completed).succeeded()
                 && missingKeyframe.advanceTo (intervalEnd, completed).succeeded()
                 && completed.empty()
                 && missingKeyframe.getDiagnostics().intervalsMissingStartKeyframe == 1,
                 "interval without a boundary keyframe is dropped"))
        return 1;

    VideoIntervalEncodePipeline lateFrame;
    completed.clear();
    if (! expect (lateFrame.configure (settings, 0).succeeded()
                 && lateFrame.advanceTo (intervalEnd, completed).succeeded()
                 && lateFrame.append ({ intervalStart, 333'333, true, keyframe, codecConfig }, completed).succeeded()
                 && lateFrame.getDiagnostics().droppedLateAccessUnits == 1,
                 "late H.264 access units are disclosed and dropped"))
        return 1;

    VideoIntervalEncodePipeline crossBoundary;
    completed.clear();
    if (! expect (crossBoundary.configure (settings, 0).succeeded()
                 && crossBoundary.append ({ intervalEnd - 100, 101, true, keyframe, codecConfig }, completed).error
                        == VideoIntervalEncodeError::accessUnitSpansIntervalBoundary,
                 "H.264 access units crossing a room boundary are rejected"))
        return 1;

    std::cout << "VideoIntervalEncodePipeline tests passed\n";
    return 0;
}
