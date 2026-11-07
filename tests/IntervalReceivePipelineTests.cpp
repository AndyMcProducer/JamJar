#include "IntervalReceivePipeline.h"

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

bool expect (const bool condition, const char* description)
{
    if (condition)
        return true;

    std::cerr << "FAILED: " << description << '\n';
    return false;
}

bool sameBytes (const std::span<const std::uint8_t> left,
                const std::span<const std::uint8_t> right)
{
    return left.size() == right.size()
        && std::equal (left.begin(), left.end(), right.begin());
}

ninjam::AvIntervalMetadata makeMetadata (const std::uint32_t audioSamples,
                                         const std::uint32_t videoFrames)
{
    ninjam::AvIntervalMetadata metadata;
    metadata.intervalId = 42;
    metadata.intervalStartRoomMicros = 1'000'000;
    metadata.roomEpochMicros = 1'000'000;
    metadata.timingRevision = 7;
    metadata.audioSampleRate = ninjam::opusIntervalSampleRate;
    metadata.audioSampleCount = audioSamples;
    metadata.audioCaptureStartRoomPtsMicros = 1'000'000;
    metadata.videoFrameCount = videoFrames;
    metadata.videoCaptureStartRoomPtsMicros = 1'000'000;
    metadata.videoCaptureEndRoomPtsMicros = 1'066'666;
    if (videoFrames != 0)
    {
        metadata.videoWidth = 1'280;
        metadata.videoHeight = 720;
        metadata.videoFrameRate = 15;
    }
    return metadata;
}

bool encodeAudioPacket (ninjam::OpusIntervalEncoder& encoder,
                        const std::uint32_t frameIndex,
                        std::array<std::uint8_t, ninjam::opusMaximumPacketBytes>& storage,
                        std::size_t& bytes)
{
    std::array<float, ninjam::opusSamplesPerFrame> pcm {};
    for (std::size_t sample = 0; sample < pcm.size(); ++sample)
    {
        const auto absoluteSample = static_cast<double> (frameIndex) * ninjam::opusSamplesPerFrame
                                  + static_cast<double> (sample);
        pcm[sample] = static_cast<float> (0.25 * std::sin (absoluteSample * 0.013));
    }

    ninjam::OpusEncodedFrame encoded;
    const ninjam::OpusPcmFrame input {
        { 42,
          frameIndex,
          frameIndex * ninjam::opusSamplesPerFrame,
          1'000'000 + static_cast<std::int64_t> (frameIndex) * 20'000 },
        1,
        pcm,
    };

    if (!encoder.encode (input, storage, encoded).succeeded())
        return false;

    bytes = encoded.payload.size();
    return true;
}

bool makeAudioWire (std::vector<std::uint8_t>& manifestWire,
                    std::vector<ninjam::transport::OutboundFragment>& fragments,
                    std::vector<std::uint8_t>& payloadWire)
{
    using namespace ninjam;
    using namespace ninjam::transport;

    OpusIntervalCodecSettings codecSettings;
    codecSettings.channels = 1;
    codecSettings.bitrateBps = 64'000;

    OpusIntervalEncoder encoder;
    if (!encoder.configure (codecSettings).succeeded() || !encoder.reset().succeeded())
        return false;

    std::array<std::array<std::uint8_t, opusMaximumPacketBytes>, 2> packets {};
    std::array<std::size_t, 2> packetBytes {};
    if (!encodeAudioPacket (encoder, 0, packets[0], packetBytes[0])
        || !encodeAudioPacket (encoder, 1, packets[1], packetBytes[1]))
        return false;

    const std::array<EncodedAudioPacket, 2> encodedPackets {{
        { std::span<const std::uint8_t> (packets[0]).first (packetBytes[0]) },
        { std::span<const std::uint8_t> (packets[1]).first (packetBytes[1]) },
    }};

    AudioIntervalPayload audioPayload;
    audioPayload.channels = 1;
    audioPayload.independentlyDecodable = true;
    audioPayload.preSkipSamples = 120;
    audioPayload.validSamplesPerChannel = 1'000;
    audioPayload.packets = encodedPackets;

    std::string reason;
    if (!serializeAudioIntervalPayload (audioPayload, payloadWire, &reason))
    {
        std::cerr << reason << '\n';
        return false;
    }

    IntervalStreamManifest manifest;
    if (!makeIntervalStreamManifest (makeMetadata (audioPayload.validSamplesPerChannel, 2),
                                     StreamKind::audio, CodecKind::opus,
                                     payloadWire.size(), 31, manifest, &reason)
        || !serializeManifest (manifest, manifestWire, &reason)
        || !makeFragments (manifest, payloadWire, fragments, &reason))
    {
        std::cerr << reason << '\n';
        return false;
    }

    return true;
}

bool makeVideoWire (std::vector<std::uint8_t>& manifestWire,
                    std::vector<ninjam::transport::OutboundFragment>& fragments,
                    std::vector<std::uint8_t>& payloadWire,
                    std::vector<std::uint8_t>& codecConfig,
                    std::vector<std::uint8_t>& keyframe,
                    std::vector<std::uint8_t>& deltaFrame)
{
    using namespace ninjam::transport;

    codecConfig = { 1, 100, 0, 31, 0xff, 0xe1, 0 };
    keyframe = { 0, 0, 0, 1, 0x65 };
    deltaFrame = { 0, 0, 1, 0x41 };

    const std::array<H264AccessUnit, 2> accessUnits {{
        { 0, 33'333, true, keyframe },
        { 33'333, 33'333, false, deltaFrame },
    }};
    const VideoIntervalPayload videoPayload {
        true,
        codecConfig,
        accessUnits,
    };

    std::string reason;
    if (!serializeVideoIntervalPayload (videoPayload, payloadWire, &reason))
    {
        std::cerr << reason << '\n';
        return false;
    }

    IntervalStreamManifest manifest;
    if (!makeIntervalStreamManifest (makeMetadata (1'000, 2), StreamKind::video,
                                     CodecKind::h264, payloadWire.size(), 17, manifest, &reason)
        || !serializeManifest (manifest, manifestWire, &reason)
        || !makeFragments (manifest, payloadWire, fragments, &reason))
    {
        std::cerr << reason << '\n';
        return false;
    }

    return true;
}

} // namespace

int main()
{
    using namespace ninjam;
    using namespace ninjam::receive;

    std::vector<std::uint8_t> audioManifestWire;
    std::vector<transport::OutboundFragment> audioFragments;
    std::vector<std::uint8_t> audioPayloadWire;
    if (!expect (makeAudioWire (audioManifestWire, audioFragments, audioPayloadWire),
                 "construct independently-decodable Opus interval wire"))
        return 1;

    IntervalReceivePipeline audioReceiver;
    if (!expect (audioReceiver.submitWire ("peer-a", audioManifestWire, 1'000, 20'000).status
                     == IntervalReceiveStatus::manifestAccepted,
                 "audio manifest is accepted with a future deadline"))
        return 1;

    IntervalReceiveResult audioResult;
    for (auto fragment = audioFragments.rbegin(); fragment != audioFragments.rend(); ++fragment)
    {
        auto result = audioReceiver.submitWire ("peer-a", fragment->wireBytes, 2'000, 20'000);
        if (result.status == IntervalReceiveStatus::completedAudio)
            audioResult = std::move (result);
        else if (!expect (result.status == IntervalReceiveStatus::fragmentAccepted,
                          "out-of-order audio fragment is accepted"))
            return 1;
    }

    if (!expect (audioResult.succeeded()
                 && audioResult.audio.has_value()
                 && audioResult.audio->peerId == "peer-a"
                 && audioResult.audio->metadata.intervalId == 42
                 && audioResult.audio->metadata.timingRevision == 7
                 && audioResult.audio->independentlyDecodable
                 && audioResult.audio->preSkipSamples == 120
                 && audioResult.audio->validSamplesPerChannel == 1'000
                 && audioResult.audio->interleavedPcm.size() == 1'000,
                 "audio output trims pre-skip and padded final-frame samples exactly"))
        return 1;

    for (const auto sample : audioResult.audio->interleavedPcm)
    {
        if (!expect (std::isfinite (sample), "decoded audio is finite PCM"))
            return 1;
    }

    std::vector<std::uint8_t> videoManifestWire;
    std::vector<transport::OutboundFragment> videoFragments;
    std::vector<std::uint8_t> videoPayloadWire;
    std::vector<std::uint8_t> codecConfig;
    std::vector<std::uint8_t> keyframe;
    std::vector<std::uint8_t> deltaFrame;
    if (!expect (makeVideoWire (videoManifestWire, videoFragments, videoPayloadWire, codecConfig,
                                keyframe, deltaFrame),
                 "construct H.264 interval wire"))
        return 1;

    IntervalReceivePipeline videoReceiver;
    if (!expect (videoReceiver.submitWire ("peer-b", videoManifestWire, 3'000, 20'000).status
                     == IntervalReceiveStatus::manifestAccepted,
                 "video manifest is accepted"))
        return 1;

    IntervalReceiveResult videoResult;
    for (const auto& fragment : videoFragments)
    {
        auto result = videoReceiver.submitWire ("peer-b", fragment.wireBytes, 3'100, 20'000);
        if (result.status == IntervalReceiveStatus::completedVideo)
            videoResult = std::move (result);
        else if (!expect (result.status == IntervalReceiveStatus::fragmentAccepted,
                          "video fragment is accepted"))
            return 1;
    }

    if (!expect (videoResult.succeeded()
                 && videoResult.video.has_value()
                 && videoResult.video->peerId == "peer-b"
                 && videoResult.video->metadata.intervalId == 42
                 && videoResult.video->metadata.timingRevision == 7
                 && videoResult.video->independentlyDecodable
                 && videoResult.video->encodedPayload == videoPayloadWire
                 && videoResult.video->codecConfig == codecConfig
                 && videoResult.video->accessUnits.size() == 2
                 && videoResult.video->accessUnits[1].ptsDeltaMicros == 33'333
                 && videoResult.video->accessUnits[1].durationMicros == 33'333
                 && !videoResult.video->accessUnits[1].randomAccess
                 && sameBytes (videoResult.video->accessUnitBytes (0), keyframe)
                 && sameBytes (videoResult.video->accessUnitBytes (1), deltaFrame),
                 "video result keeps owned payload bytes and access-unit timing"))
        return 1;

    IntervalReceivePipeline expiredReceiver;
    if (!expect (expiredReceiver.submitWire ("peer-c", audioManifestWire, 5'000, 5'100).status
                     == IntervalReceiveStatus::manifestAccepted,
                 "short-deadline manifest is accepted"))
        return 1;

    const auto expired = expiredReceiver.submitWire ("peer-c", audioFragments.front().wireBytes,
                                                      5'100, 9'000);
    if (!expect (expired.status == IntervalReceiveStatus::expired
                 && expired.error == IntervalReceiveError::deadlineExpired
                 && expiredReceiver.activeStreams() == 0,
                 "late fragments are expired before decoding"))
        return 1;

    const std::array<std::uint8_t, 4> unknownWire { 'N', 'O', 'P', 'E' };
    const auto unknown = videoReceiver.submitWire ("peer-b", unknownWire, 4'000, 20'000);
    if (!expect (unknown.status == IntervalReceiveStatus::rejected
                 && unknown.error == IntervalReceiveError::unknownWirePacket,
                 "unknown wire envelope is rejected without buffering"))
        return 1;

    std::cout << "IntervalReceivePipeline tests passed\n";
    return 0;
}
