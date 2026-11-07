#include "AudioIntervalAssembler.h"

#include <algorithm>
#include <cmath>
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

std::int64_t roomPtsForSample (std::int64_t roomEpochMicros, std::size_t sample)
{
    return roomEpochMicros + static_cast<std::int64_t> (std::llround (
        static_cast<long double> (sample) * 1'000'000.0L / ninjam::kIntervalAudioSampleRate));
}

ninjam::AudioIntervalAssemblerSettings makeSettings (std::uint8_t channels = 1)
{
    ninjam::AudioIntervalAssemblerSettings settings;
    settings.clock.roomEpochMicros = 1'000'000;
    settings.clock.bpm = 60.0;
    settings.clock.beatsPerInterval = 1;
    settings.clock.revision = 4;
    settings.channels = channels;
    settings.maxBufferedSamplesPerChannel = 96'000;
    settings.maxIntervalsPerCall = 4;
    return settings;
}

} // namespace

int main()
{
    using namespace ninjam;

    auto settings = makeSettings();
    AudioIntervalAssembler assembler;
    std::vector<AssembledAudioInterval> completed;
    if (! expect (assembler.configure (settings, 0).succeeded(), "assembler configuration"))
        return 1;

    std::vector<float> firstInterval (kIntervalAudioSampleRate);
    for (std::size_t index = 0; index < firstInterval.size(); ++index)
        firstInterval[index] = static_cast<float> (index) / 1000.0f;

    const auto appendPiece = [&] (std::size_t offset, std::size_t count)
    {
        const TimestampedAudioPcm piece {
            1,
            kIntervalAudioSampleRate,
            roomPtsForSample (settings.clock.roomEpochMicros, offset),
            std::span<const float> (firstInterval).subspan (offset, count),
        };
        return assembler.append (piece, completed);
    };

    if (! expect (appendPiece (0, 127).succeeded()
                 && appendPiece (127, 997).succeeded()
                 && appendPiece (1'124, firstInterval.size() - 1'124).succeeded(),
                 "arbitrary source chunks are accepted")
        || ! expect (completed.size() == 1
                     && completed.front().metadata.intervalId == 0
                     && completed.front().metadata.audioSampleCount == kIntervalAudioSampleRate
                     && ! completed.front().containsCaptureGap()
                     && completed.front().interleavedSamples == firstInterval,
                    "arbitrary chunks preserve every interval sample"))
        return 1;

    completed.clear();
    AudioIntervalAssembler gapAssembler;
    if (! expect (gapAssembler.configure (settings, 0).succeeded(), "gap assembler configuration"))
        return 1;

    constexpr std::size_t gapFrames = 500;
    std::vector<float> afterGap (kIntervalAudioSampleRate - gapFrames, 0.25f);
    const TimestampedAudioPcm lateStart {
        1,
        kIntervalAudioSampleRate,
        roomPtsForSample (settings.clock.roomEpochMicros, gapFrames),
        afterGap,
    };
    if (! expect (gapAssembler.append (lateStart, completed).succeeded()
                 && completed.size() == 1
                 && completed.front().containsCaptureGap()
                 && completed.front().missingSamplesPerChannel == gapFrames
                 && std::all_of (completed.front().interleavedSamples.begin(),
                                 completed.front().interleavedSamples.begin()
                                     + static_cast<std::ptrdiff_t> (gapFrames),
                                 [] (float sample) { return sample == 0.0f; })
                 && completed.front().interleavedSamples[gapFrames] == 0.25f,
                 "timestamp gap is rendered as disclosed silence"))
        return 1;

    completed.clear();
    AudioIntervalAssembler overlapAssembler;
    if (! expect (overlapAssembler.configure (settings, 0).succeeded(), "overlap assembler configuration"))
        return 1;

    const TimestampedAudioPcm firstHundred {
        1,
        kIntervalAudioSampleRate,
        settings.clock.roomEpochMicros,
        std::span<const float> (firstInterval).first (100),
    };
    const TimestampedAudioPcm duplicateHundred = firstHundred;
    const TimestampedAudioPcm remainder {
        1,
        kIntervalAudioSampleRate,
        roomPtsForSample (settings.clock.roomEpochMicros, 100),
        std::span<const float> (firstInterval).subspan (100),
    };
    const auto firstResult = overlapAssembler.append (firstHundred, completed);
    const auto duplicateResult = overlapAssembler.append (duplicateHundred, completed);
    if (! expect (firstResult.succeeded()
                 && duplicateResult.succeeded()
                 && duplicateResult.discardedOverlappingSamplesPerChannel == 100
                 && overlapAssembler.append (remainder, completed).succeeded()
                 && completed.size() == 1
                 && ! completed.front().containsCaptureGap()
                 && completed.front().interleavedSamples == firstInterval,
                 "overlapping duplicate PCM is discarded without disturbing alignment"))
        return 1;

    completed.clear();
    auto boundedSettings = makeSettings();
    boundedSettings.maxBufferedSamplesPerChannel = kIntervalAudioSampleRate;
    AudioIntervalAssembler boundedAssembler;
    if (! expect (boundedAssembler.configure (boundedSettings, 0).succeeded(),
                 "bounded assembler configuration"))
        return 1;

    std::vector<float> tooLarge (kIntervalAudioSampleRate + 1, 0.0f);
    const TimestampedAudioPcm oversized {
        1,
        kIntervalAudioSampleRate,
        boundedSettings.clock.roomEpochMicros,
        tooLarge,
    };
    const auto overflow = boundedAssembler.append (oversized, completed);
    if (! expect (overflow.error == AudioIntervalAssemblerError::bufferCapacityExceeded
                 && boundedAssembler.getDiagnostics().rejectedOverflowSamplesPerChannel
                        == tooLarge.size(),
                 "bounded staging buffer reports oversized input"))
        return 1;

    std::cout << "AudioIntervalAssembler tests passed\n";
    return 0;
}
