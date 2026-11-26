#include "IntervalReceivePipeline.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace ninjam::receive
{
namespace
{

constexpr std::size_t kMaximumManifestWireBytes = transport::kManifestWireBytes;
constexpr std::size_t kMaximumFragmentWireBytes = transport::kFragmentHeaderWireBytes
                                                + transport::kMaxFragmentPayloadBytes;

enum class WirePacketKind : std::uint8_t
{
    unknown,
    manifest,
    fragment,
};

[[nodiscard]] bool hasMagic (std::span<const std::uint8_t> wire,
                             const char first,
                             const char second,
                             const char third,
                             const char fourth) noexcept
{
    return wire.size() >= 4
        && wire[0] == static_cast<std::uint8_t> (first)
        && wire[1] == static_cast<std::uint8_t> (second)
        && wire[2] == static_cast<std::uint8_t> (third)
        && wire[3] == static_cast<std::uint8_t> (fourth);
}

[[nodiscard]] WirePacketKind classifyWire (std::span<const std::uint8_t> wire) noexcept
{
    if (hasMagic (wire, 'N', 'J', 'M', 'F'))
        return WirePacketKind::manifest;

    if (hasMagic (wire, 'N', 'J', 'F', 'G'))
        return WirePacketKind::fragment;

    return WirePacketKind::unknown;
}

[[nodiscard]] std::uint16_t readLittleEndianU16 (std::span<const std::uint8_t> bytes,
                                                  std::size_t offset) noexcept
{
    return static_cast<std::uint16_t> (bytes[offset])
         | static_cast<std::uint16_t> (bytes[offset + 1]) << 8u;
}

[[nodiscard]] bool checkedMultiply (const std::uint64_t left,
                                    const std::uint64_t right,
                                    std::uint64_t& product) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
        return false;

    product = left * right;
    return true;
}

[[nodiscard]] bool checkedAdd (const std::uint64_t left,
                               const std::uint64_t right,
                               std::uint64_t& sum) noexcept
{
    if (right > std::numeric_limits<std::uint64_t>::max() - left)
        return false;

    sum = left + right;
    return true;
}

[[nodiscard]] bool isSupportedByPayloadLayer (
    const transport::IntervalStreamManifest& manifest) noexcept
{
    return (manifest.stream == transport::StreamKind::audio
            && manifest.codec == transport::CodecKind::opus)
        || (manifest.stream == transport::StreamKind::video
            && (manifest.codec == transport::CodecKind::h264
                || manifest.codec == transport::CodecKind::vp8));
}

[[nodiscard]] IntervalReceiveResult rejectedResult (
    const IntervalReceiveError error,
    std::string detail,
    const transport::ReassemblyStatus reassemblyStatus = transport::ReassemblyStatus::rejected)
{
    IntervalReceiveResult result;
    result.status = IntervalReceiveStatus::rejected;
    result.error = error;
    result.reassemblyStatus = reassemblyStatus;
    result.detail = std::move (detail);
    return result;
}

[[nodiscard]] IntervalReceiveResult expiredResult (std::string detail)
{
    IntervalReceiveResult result;
    result.status = IntervalReceiveStatus::expired;
    result.error = IntervalReceiveError::deadlineExpired;
    result.reassemblyStatus = transport::ReassemblyStatus::expired;
    result.detail = std::move (detail);
    return result;
}

} // namespace

const char* describeIntervalReceiveError (const IntervalReceiveError error) noexcept
{
    switch (error)
    {
        case IntervalReceiveError::none:                         return "ok";
        case IntervalReceiveError::unknownWirePacket:            return "The wire packet is neither an interval manifest nor a fragment.";
        case IntervalReceiveError::wirePacketTooLarge:           return "The wire packet exceeds the interval transport bound.";
        case IntervalReceiveError::manifestInvalid:              return "The interval manifest is malformed or failed validation.";
        case IntervalReceiveError::unsupportedStreamCodec:       return "The interval stream codec is not supported by this receive pipeline.";
        case IntervalReceiveError::manifestRejected:             return "The manifest was rejected by the bounded reassembler.";
        case IntervalReceiveError::fragmentRejected:             return "The interval fragment was rejected by the bounded reassembler.";
        case IntervalReceiveError::deadlineExpired:              return "The interval arrived after its reassembly deadline.";
        case IntervalReceiveError::audioPayloadInvalid:          return "The completed Opus interval payload is malformed.";
        case IntervalReceiveError::audioNotIndependentlyDecodable:return "The Opus interval is not independently decodable.";
        case IntervalReceiveError::audioDecodeLimitExceeded:     return "The Opus interval exceeds the configured decode bound.";
        case IntervalReceiveError::audioPacketLookupFailed:      return "An Opus packet could not be recovered from the interval payload.";
        case IntervalReceiveError::audioTimestampOverflow:       return "An Opus packet timestamp overflows the room-clock range.";
        case IntervalReceiveError::decoderConfigurationFailed:   return "The Opus decoder could not be configured.";
        case IntervalReceiveError::decoderResetFailed:           return "The Opus decoder could not reset at the interval boundary.";
        case IntervalReceiveError::audioDecodeFailed:            return "An Opus interval packet could not be decoded.";
        case IntervalReceiveError::audioDecodedLengthInvalid:    return "An Opus interval packet decoded to an unexpected frame length.";
        case IntervalReceiveError::audioDecodedPcmInvalid:       return "The decoded Opus PCM contains a non-finite sample.";
        case IntervalReceiveError::videoPayloadInvalid:          return "The completed H.264 interval payload is malformed.";
        case IntervalReceiveError::videoAccessUnitLookupFailed:  return "A video access unit could not be recovered from the interval payload.";
        case IntervalReceiveError::videoTimestampOverflow:       return "A video access-unit timestamp overflows the room-clock range.";
        case IntervalReceiveError::videoStorageInvalid:          return "A video access unit cannot be represented by owned payload storage.";
    }

    return "Unknown interval receive error.";
}

std::span<const std::uint8_t> ReceivedVideoInterval::accessUnitBytes (
    const std::size_t accessUnitIndex) const noexcept
{
    if (accessUnitIndex >= accessUnits.size())
        return {};

    const auto& accessUnit = accessUnits[accessUnitIndex];
    if (accessUnit.payloadOffset > encodedPayload.size()
        || accessUnit.payloadBytes > encodedPayload.size() - accessUnit.payloadOffset)
        return {};

    return std::span<const std::uint8_t> (encodedPayload).subspan (accessUnit.payloadOffset,
                                                                    accessUnit.payloadBytes);
}

IntervalReceivePipeline::IntervalReceivePipeline (IntervalReceivePipelineSettings initialSettings)
    : settings (std::move (initialSettings)),
      reassembler (settings.reassembly)
{
    settings.maxDecodedSamplesPerChannel = std::max<std::uint32_t> (
        settings.maxDecodedSamplesPerChannel, 1u);
    settings.maxDecodedPcmBytes = std::max<std::size_t> (settings.maxDecodedPcmBytes,
                                                          sizeof (float));
}

IntervalReceiveResult IntervalReceivePipeline::submitWire (
    const std::string_view peerId,
    const std::span<const std::uint8_t> wire,
    const std::int64_t nowMonotonicMicros,
    const std::int64_t deadlineMonotonicMicros)
{
    switch (classifyWire (wire))
    {
        case WirePacketKind::manifest:
        {
            if (wire.size() != kMaximumManifestWireBytes)
                return rejectedResult (IntervalReceiveError::manifestInvalid,
                                       "The manifest has an unexpected byte length.");

            transport::IntervalStreamManifest manifest;
            std::string reason;
            if (!transport::deserializeManifest (wire, manifest, &reason))
                return rejectedResult (IntervalReceiveError::manifestInvalid, std::move (reason));

            if (!isSupportedByPayloadLayer (manifest))
                return rejectedResult (IntervalReceiveError::unsupportedStreamCodec,
                                       "This receive pipeline currently accepts only Opus audio and H.264 video intervals.");

            const auto reassemblyStatus = reassembler.registerManifest (peerId, manifest,
                                                                         nowMonotonicMicros,
                                                                         deadlineMonotonicMicros,
                                                                         &reason);
            IntervalReceiveResult result;
            result.reassemblyStatus = reassemblyStatus;
            result.detail = std::move (reason);

            switch (reassemblyStatus)
            {
                case transport::ReassemblyStatus::accepted:
                    result.status = IntervalReceiveStatus::manifestAccepted;
                    return result;

                case transport::ReassemblyStatus::duplicate:
                    result.status = IntervalReceiveStatus::manifestDuplicate;
                    return result;

                case transport::ReassemblyStatus::rejected:
                    result.status = IntervalReceiveStatus::rejected;
                    result.error = IntervalReceiveError::manifestRejected;
                    return result;

                case transport::ReassemblyStatus::expired:
                case transport::ReassemblyStatus::completed:
                    return rejectedResult (IntervalReceiveError::manifestRejected,
                                           "The reassembler returned an invalid status for a manifest.",
                                           reassemblyStatus);
            }

            return rejectedResult (IntervalReceiveError::manifestRejected,
                                   "The reassembler returned an unknown manifest status.",
                                   reassemblyStatus);
        }

        case WirePacketKind::fragment:
        {
            if (wire.size() > kMaximumFragmentWireBytes)
                return rejectedResult (IntervalReceiveError::wirePacketTooLarge,
                                       "The fragment exceeds the maximum header plus payload size.");

            auto reassemblyResult = reassembler.submitFragment (peerId, wire, nowMonotonicMicros);
            switch (reassemblyResult.status)
            {
                case transport::ReassemblyStatus::accepted:
                {
                    IntervalReceiveResult result;
                    result.status = IntervalReceiveStatus::fragmentAccepted;
                    result.reassemblyStatus = reassemblyResult.status;
                    result.detail = std::move (reassemblyResult.detail);
                    return result;
                }

                case transport::ReassemblyStatus::duplicate:
                {
                    IntervalReceiveResult result;
                    result.status = IntervalReceiveStatus::fragmentDuplicate;
                    result.reassemblyStatus = reassemblyResult.status;
                    result.detail = std::move (reassemblyResult.detail);
                    return result;
                }

                case transport::ReassemblyStatus::expired:
                    return expiredResult (std::move (reassemblyResult.detail));

                case transport::ReassemblyStatus::rejected:
                    return rejectedResult (IntervalReceiveError::fragmentRejected,
                                           std::move (reassemblyResult.detail),
                                           reassemblyResult.status);

                case transport::ReassemblyStatus::completed:
                    if (!reassemblyResult.completed.has_value())
                        return rejectedResult (IntervalReceiveError::fragmentRejected,
                                               "The reassembler completed without supplying a stream.",
                                               reassemblyResult.status);

                    return decodeCompleted (std::move (*reassemblyResult.completed));
            }

            return rejectedResult (IntervalReceiveError::fragmentRejected,
                                   "The reassembler returned an unknown fragment status.");
        }

        case WirePacketKind::unknown:
            return rejectedResult (IntervalReceiveError::unknownWirePacket,
                                   "The wire packet does not begin with a supported interval envelope magic.");
    }

    return rejectedResult (IntervalReceiveError::unknownWirePacket,
                           "The wire packet could not be classified.");
}

std::size_t IntervalReceivePipeline::evictExpired (const std::int64_t nowMonotonicMicros)
{
    return reassembler.evictExpired (nowMonotonicMicros);
}

std::size_t IntervalReceivePipeline::activeStreams() const noexcept
{
    return reassembler.activeStreams();
}

std::size_t IntervalReceivePipeline::bufferedBytes() const noexcept
{
    return reassembler.bufferedBytes();
}

IntervalReceiveResult IntervalReceivePipeline::decodeCompleted (
    transport::CompletedIntervalStream&& completed)
{
    if (completed.manifest.stream == transport::StreamKind::audio
        && completed.manifest.codec == transport::CodecKind::opus)
        return decodeAudio (completed);

    if (completed.manifest.stream == transport::StreamKind::video
        && (completed.manifest.codec == transport::CodecKind::h264
            || completed.manifest.codec == transport::CodecKind::vp8))
        return decodeVideo (std::move (completed));

    return rejectedResult (IntervalReceiveError::unsupportedStreamCodec,
                           "The completed interval uses a codec this pipeline cannot parse.",
                           transport::ReassemblyStatus::completed);
}

IntervalReceiveResult IntervalReceivePipeline::decodeAudio (
    const transport::CompletedIntervalStream& completed)
{
    transport::AudioIntervalPayloadView payload;
    std::string reason;
    if (!transport::parseAudioIntervalPayload (completed.encodedPayload, completed.manifest,
                                               payload, &reason))
        return rejectedResult (IntervalReceiveError::audioPayloadInvalid, std::move (reason),
                               transport::ReassemblyStatus::completed);

    if (!payload.independentlyDecodable)
        return rejectedResult (IntervalReceiveError::audioNotIndependentlyDecodable,
                               "A delayed interval must reset an Opus decoder at its own boundary.",
                               transport::ReassemblyStatus::completed);

    std::uint64_t decodedSamplesPerChannel = 0;
    if (!checkedAdd (payload.preSkipSamples, payload.validSamplesPerChannel,
                     decodedSamplesPerChannel)
        || decodedSamplesPerChannel > settings.maxDecodedSamplesPerChannel)
    {
        return rejectedResult (IntervalReceiveError::audioDecodeLimitExceeded,
                               "The Opus packet count or pre-skip exceeds the configured decode duration bound.",
                               transport::ReassemblyStatus::completed);
    }

    std::uint64_t interleavedSampleCount = 0;
    std::uint64_t pcmBytes = 0;
    if (!checkedMultiply (payload.validSamplesPerChannel, payload.channels, interleavedSampleCount)
        || !checkedMultiply (interleavedSampleCount, sizeof (float), pcmBytes)
        || pcmBytes > settings.maxDecodedPcmBytes
        || interleavedSampleCount > std::numeric_limits<std::size_t>::max())
    {
        return rejectedResult (IntervalReceiveError::audioDecodeLimitExceeded,
                               "The valid Opus PCM output exceeds the configured memory bound.",
                               transport::ReassemblyStatus::completed);
    }

    std::uint64_t packetCoverageSamples = 0;
    if (!checkedMultiply (payload.packetCount, opusSamplesPerFrame, packetCoverageSamples)
        || packetCoverageSamples < decodedSamplesPerChannel)
    {
        return rejectedResult (IntervalReceiveError::audioPayloadInvalid,
                               "The Opus packet count does not cover the requested pre-skip and valid samples.",
                               transport::ReassemblyStatus::completed);
    }

    OpusIntervalCodecSettings decoderSettings;
    decoderSettings.channels = payload.channels;

    OpusIntervalDecoder decoder;
    auto codecStatus = decoder.configure (decoderSettings);
    if (!codecStatus)
    {
        auto result = rejectedResult (IntervalReceiveError::decoderConfigurationFailed,
                                      codecStatus.message(),
                                      transport::ReassemblyStatus::completed);
        result.codecStatus = codecStatus;
        return result;
    }

    // Every accepted v1 audio interval is independently decodable, so reset
    // before packet zero even though this decoder object is newly configured.
    // Keeping the explicit reset makes the interval-boundary invariant clear
    // if decoder allocation is later pooled.
    codecStatus = decoder.reset();
    if (!codecStatus)
    {
        auto result = rejectedResult (IntervalReceiveError::decoderResetFailed,
                                      codecStatus.message(),
                                      transport::ReassemblyStatus::completed);
        result.codecStatus = codecStatus;
        return result;
    }

    ReceivedAudioInterval audio;
    audio.peerId = completed.peerId;
    audio.metadata = completed.manifest.av;
    audio.channels = payload.channels;
    audio.independentlyDecodable = payload.independentlyDecodable;
    audio.encodedPacketCount = payload.packetCount;
    audio.validSamplesPerChannel = payload.validSamplesPerChannel;
    audio.preSkipSamples = payload.preSkipSamples;
    audio.interleavedPcm.resize (static_cast<std::size_t> (interleavedSampleCount));

    std::array<float, opusSamplesPerFrame * 2> decodedFrame {};
    auto packetOffset = std::size_t { 0 };
    auto outputOffset = std::size_t { 0 };
    const auto timelineStart = static_cast<std::uint64_t> (payload.preSkipSamples);
    const auto timelineEnd = decodedSamplesPerChannel;

    for (std::uint32_t packetIndex = 0; packetIndex < payload.packetCount; ++packetIndex)
    {
        const auto lengthOffset = static_cast<std::size_t> (packetIndex) * sizeof (std::uint16_t);
        if (lengthOffset > payload.packetLengthTable.size()
            || sizeof (std::uint16_t) > payload.packetLengthTable.size() - lengthOffset)
        {
            return rejectedResult (IntervalReceiveError::audioPacketLookupFailed,
                                   "The validated Opus packet-length table cannot be indexed.",
                                   transport::ReassemblyStatus::completed);
        }

        const auto packetBytes = readLittleEndianU16 (payload.packetLengthTable, lengthOffset);
        if (packetBytes == 0 || packetOffset > payload.packetData.size()
            || packetBytes > payload.packetData.size() - packetOffset)
        {
            return rejectedResult (IntervalReceiveError::audioPacketLookupFailed,
                                   "The validated Opus packet data cannot be indexed.",
                                   transport::ReassemblyStatus::completed);
        }

        const auto captureOffsetMicros = static_cast<std::int64_t> (packetIndex)
                                       * static_cast<std::int64_t> (opusFrameDurationMilliseconds)
                                       * 1'000;
        if (completed.manifest.av.audioCaptureStartRoomPtsMicros
            > std::numeric_limits<std::int64_t>::max() - captureOffsetMicros)
        {
            return rejectedResult (IntervalReceiveError::audioTimestampOverflow,
                                   "The Opus packet's room-clock PTS exceeds int64 range.",
                                   transport::ReassemblyStatus::completed);
        }

        const auto frameSampleOffset = static_cast<std::uint32_t> (
            static_cast<std::uint64_t> (packetIndex) * opusSamplesPerFrame);
        const OpusEncodedFrame encoded {
            { completed.manifest.av.intervalId,
              packetIndex,
              frameSampleOffset,
              completed.manifest.av.audioCaptureStartRoomPtsMicros + captureOffsetMicros },
            payload.channels,
            payload.packetData.subspan (packetOffset, packetBytes),
        };

        OpusDecodedFrame decoded;
        codecStatus = decoder.decode (encoded,
                                      std::span<float> (decodedFrame.data(),
                                                        static_cast<std::size_t> (payload.channels)
                                                            * opusSamplesPerFrame),
                                      decoded);
        if (!codecStatus)
        {
            auto result = rejectedResult (IntervalReceiveError::audioDecodeFailed,
                                          codecStatus.message(),
                                          transport::ReassemblyStatus::completed);
            result.codecStatus = codecStatus;
            return result;
        }

        if (decoded.channels != payload.channels
            || decoded.samplesPerChannel != opusSamplesPerFrame
            || decoded.generatedByPacketLossConcealment)
        {
            return rejectedResult (IntervalReceiveError::audioDecodedLengthInvalid,
                                   "The Opus decoder did not return one ordinary 20 ms frame.",
                                   transport::ReassemblyStatus::completed);
        }

        const auto frameStart = static_cast<std::uint64_t> (packetIndex) * opusSamplesPerFrame;
        const auto frameEnd = frameStart + opusSamplesPerFrame;
        const auto copyStart = std::max (frameStart, timelineStart);
        const auto copyEnd = std::min (frameEnd, timelineEnd);
        if (copyStart < copyEnd)
        {
            const auto sourceOffset = static_cast<std::size_t> (
                (copyStart - frameStart) * payload.channels);
            const auto copySamples = static_cast<std::size_t> (
                (copyEnd - copyStart) * payload.channels);
            if (copySamples > audio.interleavedPcm.size() - outputOffset)
            {
                return rejectedResult (IntervalReceiveError::audioDecodedLengthInvalid,
                                       "The Opus interval trim would overrun its PCM output.",
                                       transport::ReassemblyStatus::completed);
            }

            std::copy_n (decodedFrame.begin() + static_cast<std::ptrdiff_t> (sourceOffset),
                         static_cast<std::ptrdiff_t> (copySamples),
                         audio.interleavedPcm.begin() + static_cast<std::ptrdiff_t> (outputOffset));
            outputOffset += copySamples;
        }

        packetOffset += packetBytes;
    }

    if (packetOffset != payload.packetData.size()
        || outputOffset != audio.interleavedPcm.size())
    {
        return rejectedResult (IntervalReceiveError::audioDecodedLengthInvalid,
                               "The decoded Opus interval does not exactly fill its valid PCM timeline.",
                               transport::ReassemblyStatus::completed);
    }

    if (!std::all_of (audio.interleavedPcm.begin(), audio.interleavedPcm.end(),
                      [] (const float sample) { return std::isfinite (sample); }))
    {
        return rejectedResult (IntervalReceiveError::audioDecodedPcmInvalid,
                               "The decoded Opus interval contains a non-finite PCM sample.",
                               transport::ReassemblyStatus::completed);
    }

    IntervalReceiveResult result;
    result.status = IntervalReceiveStatus::completedAudio;
    result.reassemblyStatus = transport::ReassemblyStatus::completed;
    result.audio = std::move (audio);
    result.detail = "The independently decodable Opus interval was reassembled and decoded.";
    return result;
}

IntervalReceiveResult IntervalReceivePipeline::decodeVideo (
    transport::CompletedIntervalStream&& completed)
{
    ReceivedVideoInterval video;
    video.peerId = completed.peerId;
    video.metadata = completed.manifest.av;
    video.codec = completed.manifest.codec;
    video.encodedPayload = std::move (completed.encodedPayload);

    transport::VideoIntervalPayloadView payload;
    std::string reason;
    if (!transport::parseVideoIntervalPayload (video.encodedPayload, completed.manifest,
                                               payload, &reason))
    {
        return rejectedResult (IntervalReceiveError::videoPayloadInvalid, std::move (reason),
                               transport::ReassemblyStatus::completed);
    }

    video.independentlyDecodable = payload.independentlyDecodable;
    video.codecConfig.assign (payload.codecConfig.begin(), payload.codecConfig.end());
    video.accessUnits.reserve (payload.accessUnitCount);

    for (std::uint32_t accessUnitIndex = 0; accessUnitIndex < payload.accessUnitCount;
         ++accessUnitIndex)
    {
        transport::VideoAccessUnitView accessUnit;
        if (!transport::videoAccessUnitAt (payload, accessUnitIndex, accessUnit))
        {
            return rejectedResult (IntervalReceiveError::videoAccessUnitLookupFailed,
                                   "The validated video access-unit table cannot be indexed.",
                                   transport::ReassemblyStatus::completed);
        }

        if (accessUnit.ptsDeltaMicros > std::numeric_limits<std::int64_t>::max()
                                       - video.metadata.videoCaptureStartRoomPtsMicros)
        {
            return rejectedResult (IntervalReceiveError::videoTimestampOverflow,
                                   "The video access-unit room-clock PTS exceeds int64 range.",
                                   transport::ReassemblyStatus::completed);
        }

        const auto payloadBegin = video.encodedPayload.data();
        const auto payloadEnd = payloadBegin + video.encodedPayload.size();
        const auto* accessUnitBegin = accessUnit.bytes.data();
        const auto* accessUnitEnd = accessUnitBegin + accessUnit.bytes.size();
        if (accessUnitBegin < payloadBegin || accessUnitEnd > payloadEnd)
        {
            return rejectedResult (IntervalReceiveError::videoStorageInvalid,
                                   "The video access-unit bytes do not belong to the owned payload.",
                                   transport::ReassemblyStatus::completed);
        }

        ReceivedVideoAccessUnit ownedAccessUnit;
        ownedAccessUnit.ptsDeltaMicros = accessUnit.ptsDeltaMicros;
        ownedAccessUnit.presentationRoomPtsMicros
            = video.metadata.videoCaptureStartRoomPtsMicros + accessUnit.ptsDeltaMicros;
        ownedAccessUnit.durationMicros = accessUnit.durationMicros;
        ownedAccessUnit.randomAccess = accessUnit.randomAccess;
        ownedAccessUnit.payloadOffset = static_cast<std::size_t> (accessUnitBegin - payloadBegin);
        ownedAccessUnit.payloadBytes = accessUnit.bytes.size();
        video.accessUnits.push_back (ownedAccessUnit);
    }

    IntervalReceiveResult result;
    result.status = IntervalReceiveStatus::completedVideo;
    result.reassemblyStatus = transport::ReassemblyStatus::completed;
    result.video = std::move (video);
    result.detail = "The H.264 interval was reassembled with owned payload storage.";
    return result;
}

} // namespace ninjam::receive
