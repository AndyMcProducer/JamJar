#include "AudioIntervalEncodePipeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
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

std::size_t intervalSamples (const ninjam::RoomIntervalClock& clock)
{
    const auto durationMicros = clock.intervalStartMicros (1) - clock.intervalStartMicros (0);
    return static_cast<std::size_t> (std::llround (
        static_cast<long double> (durationMicros) * ninjam::opusIntervalSampleRate / 1'000'000.0L));
}

} // namespace

int main()
{
    using namespace ninjam;
    using namespace ninjam::transport;

    AudioIntervalEncodePipelineSettings settings;
    settings.assembler.clock.roomEpochMicros = 1'000'000;
    settings.assembler.clock.bpm = 123.0;
    settings.assembler.clock.beatsPerInterval = 1;
    settings.assembler.clock.revision = 7;
    settings.assembler.channels = 1;
    settings.assembler.maxBufferedSamplesPerChannel = 96'000;
    settings.assembler.maxIntervalsPerCall = 2;
    settings.codec.channels = 1;
    settings.codec.bitrateBps = 64'000;
    settings.preferredFragmentPayloadBytes = 1'024;
    settings.maxEncodedIntervalsPerCall = 2;

    AudioIntervalEncodePipeline pipeline;
    if (! expect (pipeline.configure (settings, 0).succeeded(), "pipeline configuration"))
        return 1;

    const auto sampleCount = intervalSamples (settings.assembler.clock);
    if (! expect (sampleCount % opusSamplesPerFrame != 0,
                 "test clock leaves a final partial Opus frame"))
        return 1;

    std::vector<float> pcm (sampleCount);
    for (std::size_t index = 0; index < pcm.size(); ++index)
        pcm[index] = static_cast<float> (0.2 * std::sin (static_cast<double> (index) * 0.017));

    std::vector<EncodedAudioInterval> completed;
    const TimestampedAudioPcm source {
        1, opusIntervalSampleRate, settings.assembler.clock.roomEpochMicros, pcm
    };
    const auto result = pipeline.append (source, completed);
    if (! expect (result.succeeded() && completed.size() == 1
                 && completed.front().metadata.audioSampleCount == sampleCount
                 && completed.front().independentlyDecodable()
                 && ! completed.front().manifestWire.empty()
                 && ! completed.front().fragments.empty(),
                 "PCM interval produces a self-contained encoded interval"))
    {
        std::cerr << result.detail << '\n';
        return 1;
    }

    const auto& encoded = completed.front();
    IntervalStreamManifest decodedManifest;
    std::string reason;
    if (! expect (deserializeManifest (encoded.manifestWire, decodedManifest, &reason)
                 && decodedManifest.encodedPayloadBytes == encoded.encodedPayload.size()
                 && decodedManifest.av.intervalId == 0,
                 "manifest preserves shared interval timing"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    if (! expect (validateManifestAgainstRoomClock (decodedManifest, settings.assembler.clock,
                                                    12'000'000, 240, &reason),
                 "encoded manifest is accepted by a peer using the canonical room clock"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    AudioIntervalPayloadView payload;
    const auto expectedPackets = static_cast<std::uint32_t> (
        (sampleCount + opusSamplesPerFrame - 1) / opusSamplesPerFrame);
    if (! expect (parseAudioIntervalPayload (encoded.encodedPayload, encoded.manifest, payload, &reason)
                 && payload.independentlyDecodable
                 && payload.packetCount == expectedPackets
                 && payload.validSamplesPerChannel == sampleCount,
                 "NJAU payload retains the padded-final-frame trim length"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    IntervalReassembler reassembler;
    if (! expect (reassembler.registerManifest ("peer-a", encoded.manifest, 1'000, 50'000, &reason)
                     == ReassemblyStatus::accepted,
                 "audio manifest accepted by reassembler"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    ReassemblyResult reassembled;
    for (auto iterator = encoded.fragments.rbegin(); iterator != encoded.fragments.rend(); ++iterator)
    {
        auto fragmentResult = reassembler.submitFragment ("peer-a", iterator->wireBytes, 2'000);
        if (fragmentResult.status == ReassemblyStatus::completed)
            reassembled = std::move (fragmentResult);
        else if (! expect (fragmentResult.status == ReassemblyStatus::accepted,
                          "out-of-order audio fragment accepted"))
            return 1;
    }

    if (! expect (reassembled.completed.has_value()
                 && reassembled.completed->encodedPayload == encoded.encodedPayload,
                 "reassembled audio payload matches the encoded interval"))
        return 1;

    OpusIntervalDecoder decoder;
    if (! expect (decoder.configure (settings.codec).succeeded() && decoder.reset().succeeded(),
                 "decoder reset at independently-decodable interval boundary"))
        return 1;

    std::array<float, opusSamplesPerFrame> decodedPcm {};
    for (std::uint32_t index = 0; index < payload.packetCount; ++index)
    {
        std::span<const std::uint8_t> packet;
        if (! expect (audioPacketAt (payload, index, packet), "packet view extraction"))
            return 1;

        OpusDecodedFrame decoded;
        const OpusEncodedFrame encodedFrame {
            { encoded.metadata.intervalId,
              index,
              index * opusSamplesPerFrame,
              encoded.metadata.audioCaptureStartRoomPtsMicros
                  + static_cast<std::int64_t> (index) * opusFrameDurationMilliseconds * 1'000 },
            1,
            packet,
        };
        if (! expect (decoder.decode (encodedFrame, decodedPcm, decoded).succeeded()
                     && decoded.samplesPerChannel == opusSamplesPerFrame,
                     "each framed Opus packet decodes at the interval boundary"))
            return 1;
    }

    if (! expect (pipeline.getDiagnostics().encodedIntervals == 1
                 && pipeline.getDiagnostics().encodedOpusFrames == expectedPackets,
                 "pipeline diagnostics account for encoded interval frames"))
        return 1;

    std::cout << "AudioIntervalEncodePipeline tests passed\n";
    return 0;
}
