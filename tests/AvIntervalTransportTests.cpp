#include "AvIntervalTransport.h"

#include <algorithm>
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
    ninjam::AvIntervalMetadata av;
    av.intervalId = 42;
    av.intervalStartRoomMicros = 1'000'000;
    av.roomEpochMicros = 1'000'000;
    av.timingRevision = 3;
    av.audioSampleRate = 48'000;
    av.audioSampleCount = 384'000;
    av.audioCaptureStartRoomPtsMicros = 1'000'000;
    av.videoFrameCount = 240;
    av.videoCaptureStartRoomPtsMicros = 1'000'000;
    av.videoCaptureEndRoomPtsMicros = 8'999'999;
    av.videoWidth = 1'920;
    av.videoHeight = 1'080;
    av.videoFrameRate = 30;
    return av;
}

ninjam::RoomIntervalClock makeRoomClock()
{
    ninjam::RoomIntervalClock clock;
    clock.roomEpochMicros = 1'000'000;
    clock.bpm = 120.0;
    clock.beatsPerInterval = 16;
    clock.revision = 11;
    return clock;
}

ninjam::AvIntervalMetadata makeClockBoundMetadata (const ninjam::RoomIntervalClock& clock,
                                                    const std::uint64_t intervalId,
                                                    const bool video)
{
    ninjam::RoomIntervalBounds bounds;
    if (! ninjam::roomIntervalBoundsAt48kHz (clock, intervalId, bounds))
        return {};

    ninjam::AvIntervalMetadata metadata;
    metadata.intervalId = intervalId;
    metadata.intervalStartRoomMicros = bounds.startRoomMicros;
    metadata.roomEpochMicros = clock.roomEpochMicros;
    metadata.timingRevision = clock.revision;
    metadata.audioSampleRate = 48'000;
    metadata.audioSampleCount = video ? 0 : bounds.samplesAt48kHz;
    metadata.audioCaptureStartRoomPtsMicros = bounds.startRoomMicros;
    metadata.videoFrameCount = video ? 120 : 0;
    metadata.videoCaptureStartRoomPtsMicros = bounds.startRoomMicros;
    metadata.videoCaptureEndRoomPtsMicros = video ? bounds.endRoomMicros
                                                  : bounds.startRoomMicros;
    if (video)
    {
        metadata.videoWidth = 1'280;
        metadata.videoHeight = 720;
        metadata.videoFrameRate = 15;
    }
    return metadata;
}

bool hasOnlyAudioBeforeVideo (const std::vector<ninjam::transport::OutboundFragment>& fragments)
{
    auto sawVideo = false;
    for (const auto& fragment : fragments)
    {
        if (fragment.stream == ninjam::transport::StreamKind::video)
            sawVideo = true;
        else if (sawVideo)
            return false;
    }

    return true;
}

} // namespace

int main()
{
    using namespace ninjam::transport;

    const auto metadata = makeMetadata();
    std::vector<std::uint8_t> audioPayload (25 * 1024 + 33);
    for (std::size_t index = 0; index < audioPayload.size(); ++index)
        audioPayload[index] = static_cast<std::uint8_t> ((index * 17u) & 0xffu);

    IntervalStreamManifest audioManifest;
    std::string reason;
    if (!expect (makeIntervalStreamManifest (metadata, StreamKind::audio, CodecKind::opus,
                                             audioPayload.size(), kMaxFragmentPayloadBytes,
                                             audioManifest, &reason),
                 "audio manifest construction"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    std::vector<std::uint8_t> manifestWire;
    IntervalStreamManifest roundTrippedManifest;
    if (!expect (serializeManifest (audioManifest, manifestWire, &reason)
                 && deserializeManifest (manifestWire, roundTrippedManifest, &reason),
                 "manifest wire round trip")
        || !expect (roundTrippedManifest.av.intervalId == metadata.intervalId
                    && roundTrippedManifest.av.timingRevision == metadata.timingRevision
                    && roundTrippedManifest.av.audioSampleCount == metadata.audioSampleCount
                    && roundTrippedManifest.av.videoWidth == metadata.videoWidth
                    && roundTrippedManifest.av.videoHeight == metadata.videoHeight
                    && roundTrippedManifest.av.videoFrameRate == metadata.videoFrameRate
                    && roundTrippedManifest.av.videoCaptureEndRoomPtsMicros
                         == metadata.videoCaptureEndRoomPtsMicros,
                    "manifest preserves shared A/V timing fields"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    std::vector<OutboundFragment> audioFragments;
    if (!expect (makeFragments (audioManifest, audioPayload, audioFragments, &reason)
                 && audioFragments.size() == audioManifest.fragmentCount,
                 "bounded audio fragmentation"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    IntervalReassembler reassembler;
    if (!expect (reassembler.registerManifest ("peer-a", audioManifest, 1'000, 10'000, &reason)
                     == ReassemblyStatus::accepted,
                 "manifest registration"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    if (!expect (reassembler.submitFragment ("peer-b", audioFragments.front().wireBytes, 1'500).status
                     == ReassemblyStatus::rejected,
                 "reassembly key includes the peer id"))
        return 1;

    ReassemblyResult completed;
    for (auto iterator = audioFragments.rbegin(); iterator != audioFragments.rend(); ++iterator)
    {
        auto result = reassembler.submitFragment ("peer-a", iterator->wireBytes, 2'000);
        if (result.status == ReassemblyStatus::completed)
            completed = std::move (result);
        else if (!expect (result.status == ReassemblyStatus::accepted,
                          "out-of-order fragment accepted"))
            return 1;
    }

    if (!expect (completed.status == ReassemblyStatus::completed
                 && completed.completed.has_value()
                 && completed.completed->encodedPayload == audioPayload
                 && completed.completed->manifest.av.videoFrameCount == metadata.videoFrameCount,
                 "out-of-order stream reassembly"))
        return 1;

    auto corruptFragment = audioFragments.front().wireBytes;
    corruptFragment.back() ^= 0x80u;
    DecodedFragment decoded;
    if (!expect (!deserializeFragment (corruptFragment, decoded, &reason),
                 "corrupt fragment checksum rejection"))
        return 1;

    auto corruptManifest = manifestWire;
    corruptManifest[12] ^= 0x01u;
    if (!expect (!deserializeManifest (corruptManifest, roundTrippedManifest, &reason),
                 "corrupt manifest checksum rejection"))
        return 1;

    IntervalReassembler expiredReassembler;
    if (!expect (expiredReassembler.registerManifest ("peer-a", audioManifest, 1'000, 1'500,
                                                       &reason)
                     == ReassemblyStatus::accepted,
                 "expiring manifest registration")
        || !expect (expiredReassembler.submitFragment ("peer-a",
                                                        audioFragments.front().wireBytes, 1'500).status
                         == ReassemblyStatus::expired,
                    "deadline eviction on fragment arrival")
        || !expect (expiredReassembler.activeStreams() == 0,
                    "expired assembly is removed"))
        return 1;

    ReassemblyLimits staleLimits;
    staleLimits.staleAfterMicros = 100;
    IntervalReassembler staleReassembler (staleLimits);
    if (!expect (staleReassembler.registerManifest ("peer-a", audioManifest, 1'000, 10'000,
                                                     &reason)
                     == ReassemblyStatus::accepted,
                 "stale assembly registration")
        || !expect (staleReassembler.submitFragment ("peer-a",
                                                      audioFragments.front().wireBytes, 1'001).status
                         == ReassemblyStatus::accepted,
                    "partial stale assembly acceptance")
        || !expect (staleReassembler.evictExpired (1'102) == 1,
                    "stale assembly eviction")
        || !expect (staleReassembler.activeStreams() == 0,
                    "stale assembly removal"))
        return 1;

    std::vector<std::uint8_t> videoPayload (2'000, 0x5a);
    IntervalStreamManifest videoManifest;
    std::vector<OutboundFragment> videoFragments;
    if (!expect (makeIntervalStreamManifest (metadata, StreamKind::video, CodecKind::h264,
                                             videoPayload.size(), 1'024, videoManifest, &reason)
                 && makeFragments (videoManifest, videoPayload, videoFragments, &reason),
                 "video manifest and fragments"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    std::vector<OutboundFragment> mixed = videoFragments;
    mixed.insert (mixed.end(), audioFragments.begin(), audioFragments.end());
    orderForTransmission (mixed);
    if (!expect (!mixed.empty()
                 && mixed.front().stream == StreamKind::audio
                 && hasOnlyAudioBeforeVideo (mixed),
                 "audio fragments are explicitly prioritized over video"))
        return 1;

    // Wire framing alone intentionally permits a broad interval duration, but
    // a native receiver must bind it to its own authoritative BPM/BPI clock
    // before allocating/decoding media.
    const auto roomClock = makeRoomClock();
    const auto clockBoundAudio = makeClockBoundMetadata (roomClock, 3, false);
    IntervalStreamManifest authoritativeAudio;
    if (! expect (makeIntervalStreamManifest (clockBoundAudio, StreamKind::audio,
                                              CodecKind::opus, 1'024, 1'024,
                                              authoritativeAudio, &reason)
                 && validateManifestAgainstRoomClock (authoritativeAudio, roomClock,
                                                       12'000'000, 240, &reason),
                 "a clock-bound audio manifest is accepted before decode"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    auto wrongAudioCount = authoritativeAudio;
    ++wrongAudioCount.av.audioSampleCount;
    if (! expect (! validateManifestAgainstRoomClock (wrongAudioCount, roomClock,
                                                       12'000'000, 240, &reason),
                 "an audio sample count differing by one is rejected before decode"))
        return 1;

    auto wrongAudioEpoch = authoritativeAudio;
    ++wrongAudioEpoch.av.roomEpochMicros;
    if (! expect (! validateManifestAgainstRoomClock (wrongAudioEpoch, roomClock,
                                                       12'000'000, 240, &reason),
                 "a mismatched room epoch is rejected before decode"))
        return 1;

    const auto clockBoundVideo = makeClockBoundMetadata (roomClock, 3, true);
    IntervalStreamManifest authoritativeVideo;
    if (! expect (makeIntervalStreamManifest (clockBoundVideo, StreamKind::video,
                                              CodecKind::h264, 1'024, 1'024,
                                              authoritativeVideo, &reason)
                 && validateManifestAgainstRoomClock (authoritativeVideo, roomClock,
                                                       12'000'000, 240, &reason),
                 "a clock-bound video manifest is accepted before reassembly"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    auto wrongVideoWindow = authoritativeVideo;
    --wrongVideoWindow.av.videoCaptureEndRoomPtsMicros;
    if (! expect (! validateManifestAgainstRoomClock (wrongVideoWindow, roomClock,
                                                       12'000'000, 240, &reason),
                 "a video capture window that misses its interval boundary is rejected"))
        return 1;

    auto excessiveFrames = authoritativeVideo;
    excessiveFrames.av.videoFrameCount = 122; // 8 seconds at 15 fps allows 121 incl. tolerance.
    if (! expect (! validateManifestAgainstRoomClock (excessiveFrames, roomClock,
                                                       12'000'000, 240, &reason),
                 "a video frame count beyond its duration/frame-rate bound is rejected"))
        return 1;

    // Per-peer clocks: a sender with its own (unrelated) epoch is accepted on
    // the shared BPM/BPI alone, while a wrong tempo or length is still caught.
    auto senderClock = roomClock;
    senderClock.roomEpochMicros += 3'217'000;
    senderClock.firstIntervalId = 0;
    const auto senderAudioMetadata = makeClockBoundMetadata (senderClock, 5, false);
    IntervalStreamManifest senderAudio;
    if (! expect (makeIntervalStreamManifest (senderAudioMetadata, StreamKind::audio,
                                              CodecKind::opus, 1'024, 1'024, senderAudio, &reason)
                 && ! validateManifestAgainstRoomClock (senderAudio, roomClock, 12'000'000, 240)
                 && validateManifestAgainstPeerTiming (senderAudio, roomClock.bpm,
                                                       roomClock.beatsPerInterval,
                                                       12'000'000, 240, &reason),
                 "a take on the sender's own interval timeline is accepted by shared BPM/BPI"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    if (! expect (! validateManifestAgainstPeerTiming (senderAudio, roomClock.bpm + 1.0,
                                                         roomClock.beatsPerInterval, 12'000'000, 240),
                 "a take recorded at another BPM is rejected"))
        return 1;

    auto senderShortTake = senderAudio;
    --senderShortTake.av.audioSampleCount;
    if (! expect (! validateManifestAgainstPeerTiming (senderShortTake, roomClock.bpm,
                                                         roomClock.beatsPerInterval, 12'000'000, 240),
                 "a sender take one sample short is rejected"))
        return 1;

    const auto senderVideoMetadata = makeClockBoundMetadata (senderClock, 5, true);
    IntervalStreamManifest senderVideo;
    if (! expect (makeIntervalStreamManifest (senderVideoMetadata, StreamKind::video,
                                              CodecKind::h264, 1'024, 1'024, senderVideo, &reason)
                 && validateManifestAgainstPeerTiming (senderVideo, roomClock.bpm,
                                                       roomClock.beatsPerInterval,
                                                       12'000'000, 240, &reason),
                 "a sender video take on its own timeline is accepted"))
    {
        std::cerr << reason << '\n';
        return 1;
    }

    std::cout << "AvIntervalTransport tests passed\n";
    return 0;
}
