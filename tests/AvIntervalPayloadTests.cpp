#include "AvIntervalPayload.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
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

ninjam::AvIntervalMetadata makeMetadata()
{
    ninjam::AvIntervalMetadata metadata;
    metadata.intervalId = 81;
    metadata.roomEpochMicros = 1'000'000;
    metadata.intervalStartRoomMicros = 1'000'000;
    metadata.timingRevision = 4;
    metadata.audioSampleRate = 48'000;
    metadata.audioSampleCount = 1'920;
    metadata.audioCaptureStartRoomPtsMicros = 1'000'000;
    metadata.videoFrameCount = 2;
    metadata.videoCaptureStartRoomPtsMicros = 1'000'000;
    metadata.videoCaptureEndRoomPtsMicros = 1'100'000;
    metadata.videoWidth = 1'280;
    metadata.videoHeight = 720;
    metadata.videoFrameRate = 15;
    return metadata;
}

bool makeManifest (const ninjam::AvIntervalMetadata& metadata,
                   ninjam::transport::StreamKind stream,
                   ninjam::transport::CodecKind codec,
                   std::size_t payloadBytes,
                   ninjam::transport::IntervalStreamManifest& manifest,
                   std::string& reason)
{
    return ninjam::transport::makeIntervalStreamManifest (
        metadata, stream, codec, payloadBytes, 1'024, manifest, &reason);
}

} // namespace

int main()
{
    using namespace ninjam::transport;

    const auto metadata = makeMetadata();
    std::array<std::uint8_t, 3> opusOne { 0x80, 0x11, 0x22 };
    std::array<std::uint8_t, 4> opusTwo { 0x80, 0x33, 0x44, 0x55 };
    const std::array<EncodedAudioPacket, 2> audioPackets {{ { opusOne }, { opusTwo } }};
    const AudioIntervalPayload audioInput { 1, true, 1'920, 0, audioPackets };

    std::string reason;
    std::vector<std::uint8_t> audioWire;
    IntervalStreamManifest audioManifest;
    if (!expect (serializeAudioIntervalPayload (audioInput, audioWire, &reason)
                 && makeManifest (metadata, StreamKind::audio, CodecKind::opus,
                                  audioWire.size(), audioManifest, reason),
                 "audio payload serialization and manifest"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    AudioIntervalPayloadView audioView;
    std::span<const std::uint8_t> secondPacket;
    if (!expect (parseAudioIntervalPayload (audioWire, audioManifest, audioView, &reason)
                 && audioPacketAt (audioView, 1, secondPacket)
                 && std::equal (secondPacket.begin(), secondPacket.end(),
                                opusTwo.begin(), opusTwo.end())
                 && audioView.validSamplesPerChannel == metadata.audioSampleCount,
                 "audio framing round trip retains Opus packet boundaries"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    auto corruptAudioWire = audioWire;
    corruptAudioWire[kAudioIntervalPayloadHeaderBytes] = 0;
    if (!expect (!parseAudioIntervalPayload (corruptAudioWire, audioManifest, audioView, &reason),
                 "zero-length Opus packet rejected"))
        return 1;

    std::array<std::uint8_t, 7> codecConfig { 1, 100, 0, 31, 0xff, 0xe1, 0 }; // AVC config is opaque here.
    std::array<std::uint8_t, 5> keyframe { 0, 0, 0, 1, 0x65 };
    std::array<std::uint8_t, 4> deltaFrame { 0, 0, 1, 0x41 };
    const std::array<H264AccessUnit, 2> videoUnits {{
        { 0, 33'333, true, keyframe },
        { 33'333, 33'333, false, deltaFrame },
    }};
    const VideoIntervalPayload videoInput { true, codecConfig, videoUnits };

    std::vector<std::uint8_t> videoWire;
    IntervalStreamManifest videoManifest;
    if (!expect (serializeVideoIntervalPayload (videoInput, videoWire, &reason)
                 && makeManifest (metadata, StreamKind::video, CodecKind::h264,
                                  videoWire.size(), videoManifest, reason),
                 "video payload serialization and manifest"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    VideoIntervalPayloadView videoView;
    VideoAccessUnitView secondAccessUnit;
    if (!expect (parseVideoIntervalPayload (videoWire, videoManifest, videoView, &reason)
                 && videoAccessUnitAt (videoView, 1, secondAccessUnit)
                 && secondAccessUnit.ptsDeltaMicros == 33'333
                 && !secondAccessUnit.randomAccess
                 && std::equal (secondAccessUnit.bytes.begin(), secondAccessUnit.bytes.end(),
                                deltaFrame.begin(), deltaFrame.end()),
                 "video framing round trip retains PTS and access-unit boundaries"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    auto corruptVideoWire = videoWire;
    corruptVideoWire[28] = 1; // Header reserved field must remain zero.
    if (!expect (!parseVideoIntervalPayload (corruptVideoWire, videoManifest, videoView, &reason),
                 "nonzero video reserved field rejected"))
        return 1;

    std::cout << "AvIntervalPayload tests passed\n";
    return 0;
}
