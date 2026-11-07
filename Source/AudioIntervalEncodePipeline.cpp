#include "AudioIntervalEncodePipeline.h"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace ninjam
{
namespace
{

bool setFailure (AudioIntervalEncodePipelineResult& result,
                 AudioIntervalEncodePipelineError error,
                 std::string detail = {})
{
    result.error = error;
    result.detail = std::move (detail);
    return false;
}

[[nodiscard]] bool checkedAdd (std::int64_t left,
                               std::int64_t right,
                               std::int64_t& total) noexcept
{
    if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right)
        || (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right))
        return false;

    total = left + right;
    return true;
}

} // namespace

const char* describeAudioIntervalEncodePipelineError (
    AudioIntervalEncodePipelineError error) noexcept
{
    switch (error)
    {
        case AudioIntervalEncodePipelineError::none:                       return "ok";
        case AudioIntervalEncodePipelineError::notConfigured:              return "audio interval encode pipeline is not configured";
        case AudioIntervalEncodePipelineError::invalidSettings:            return "audio interval encode pipeline settings are invalid";
        case AudioIntervalEncodePipelineError::assemblerConfigurationFailed:return "audio interval assembler configuration failed";
        case AudioIntervalEncodePipelineError::codecConfigurationFailed:   return "Opus encoder configuration failed";
        case AudioIntervalEncodePipelineError::assemblerFailed:            return "audio interval assembler failed";
        case AudioIntervalEncodePipelineError::intervalMetadataInvalid:    return "assembled interval timing metadata is invalid";
        case AudioIntervalEncodePipelineError::intervalPcmInvalid:         return "assembled interval PCM does not match its metadata";
        case AudioIntervalEncodePipelineError::intervalTooLarge:           return "assembled interval exceeds the supported Opus frame count";
        case AudioIntervalEncodePipelineError::encoderResetFailed:         return "Opus encoder could not reset at an interval boundary";
        case AudioIntervalEncodePipelineError::encodeFailed:               return "Opus frame encoding failed";
        case AudioIntervalEncodePipelineError::payloadSerializationFailed: return "could not serialize the Opus interval payload";
        case AudioIntervalEncodePipelineError::manifestConstructionFailed: return "could not construct the interval manifest";
        case AudioIntervalEncodePipelineError::manifestSerializationFailed:return "could not serialize the interval manifest";
        case AudioIntervalEncodePipelineError::fragmentConstructionFailed: return "could not fragment the encoded interval";
        case AudioIntervalEncodePipelineError::outputLimitReached:         return "too many encoded intervals were produced by one call";
        case AudioIntervalEncodePipelineError::timestampOverflow:          return "a frame room timestamp overflowed";
    }

    return "unknown audio interval encode pipeline error";
}

bool AudioIntervalEncodePipelineSettings::isValid() const noexcept
{
    return assembler.isValid()
        && codec.isValid()
        && assembler.channels == codec.channels
        && preferredFragmentPayloadBytes > 0
        && preferredFragmentPayloadBytes <= transport::kMaxFragmentPayloadBytes
        && maxEncodedIntervalsPerCall > 0
        && assembler.maxIntervalsPerCall <= maxEncodedIntervalsPerCall;
}

AudioIntervalEncodePipelineResult AudioIntervalEncodePipeline::configure (
    const AudioIntervalEncodePipelineSettings& requestedSettings,
    std::uint64_t firstIntervalId)
{
    reset();
    AudioIntervalEncodePipelineResult result;

    if (! requestedSettings.isValid())
    {
        result.error = AudioIntervalEncodePipelineError::invalidSettings;
        return result;
    }

    settings = requestedSettings;
    result.assemblerResult = assembler.configure (settings.assembler, firstIntervalId);
    if (! result.assemblerResult)
    {
        result.error = AudioIntervalEncodePipelineError::assemblerConfigurationFailed;
        result.detail = describeAudioIntervalAssemblerError (result.assemblerResult.error);
        return result;
    }

    result.codecStatus = encoder.configure (settings.codec);
    if (! result.codecStatus)
    {
        assembler.reset();
        result.error = AudioIntervalEncodePipelineError::codecConfigurationFailed;
        result.detail = result.codecStatus.message();
        return result;
    }

    diagnostics = {};
    configured = true;
    return result;
}

void AudioIntervalEncodePipeline::reset() noexcept
{
    assembler.reset();
    encoder.close();
    settings = {};
    diagnostics = {};
    configured = false;
}

AudioIntervalEncodePipelineResult AudioIntervalEncodePipeline::append (
    const TimestampedAudioPcm& source,
    std::vector<EncodedAudioInterval>& completed)
{
    AudioIntervalEncodePipelineResult result;
    if (! configured)
    {
        result.error = AudioIntervalEncodePipelineError::notConfigured;
        return result;
    }

    std::vector<AssembledAudioInterval> assembled;
    result.assemblerResult = assembler.append (source, assembled);
    if (! result.assemblerResult)
    {
        result.error = AudioIntervalEncodePipelineError::assemblerFailed;
        result.detail = describeAudioIntervalAssemblerError (result.assemblerResult.error);
        return result;
    }

    auto encodeResult = encodeCompletedIntervals (assembled, completed);
    encodeResult.assemblerResult = result.assemblerResult;
    return encodeResult;
}

AudioIntervalEncodePipelineResult AudioIntervalEncodePipeline::advanceTo (
    std::int64_t roomPtsMicros,
    std::vector<EncodedAudioInterval>& completed)
{
    AudioIntervalEncodePipelineResult result;
    if (! configured)
    {
        result.error = AudioIntervalEncodePipelineError::notConfigured;
        return result;
    }

    std::vector<AssembledAudioInterval> assembled;
    result.assemblerResult = assembler.advanceTo (roomPtsMicros, assembled);
    if (! result.assemblerResult)
    {
        result.error = AudioIntervalEncodePipelineError::assemblerFailed;
        result.detail = describeAudioIntervalAssemblerError (result.assemblerResult.error);
        return result;
    }

    auto encodeResult = encodeCompletedIntervals (assembled, completed);
    encodeResult.assemblerResult = result.assemblerResult;
    return encodeResult;
}

AudioIntervalEncodePipelineResult AudioIntervalEncodePipeline::encodeCompletedIntervals (
    std::vector<AssembledAudioInterval>& assembled,
    std::vector<EncodedAudioInterval>& completed)
{
    AudioIntervalEncodePipelineResult result;
    if (assembled.size() > settings.maxEncodedIntervalsPerCall)
    {
        result.error = AudioIntervalEncodePipelineError::outputLimitReached;
        return result;
    }

    for (const auto& interval : assembled)
    {
        EncodedAudioInterval encoded;
        if (! encodeInterval (interval, encoded, result))
            return result;

        completed.push_back (std::move (encoded));
        ++result.completedIntervals;
    }

    return result;
}

bool AudioIntervalEncodePipeline::encodeInterval (
    const AssembledAudioInterval& input,
    EncodedAudioInterval& output,
    AudioIntervalEncodePipelineResult& result)
{
    if (! input.metadata.isValid())
        return setFailure (result, AudioIntervalEncodePipelineError::intervalMetadataInvalid);

    if (input.channels != settings.codec.channels
        || input.metadata.audioSampleRate != opusIntervalSampleRate
        || input.metadata.audioSampleCount == 0)
        return setFailure (result, AudioIntervalEncodePipelineError::intervalPcmInvalid);

    const auto sampleCount = static_cast<std::size_t> (input.metadata.audioSampleCount);
    if (sampleCount > std::numeric_limits<std::size_t>::max() / input.channels
        || input.interleavedSamples.size() != sampleCount * input.channels)
    {
        return setFailure (result, AudioIntervalEncodePipelineError::intervalPcmInvalid);
    }

    const auto frameCount = (sampleCount + opusSamplesPerFrame - 1u) / opusSamplesPerFrame;
    if (frameCount == 0 || frameCount > transport::kMaximumAudioPacketsPerInterval
        || frameCount > std::numeric_limits<std::uint32_t>::max())
    {
        return setFailure (result, AudioIntervalEncodePipelineError::intervalTooLarge);
    }

    // The reset is required by our protocol's independently-decodable flag.
    // Receivers reset their decoder at the same shared interval boundary.
    result.codecStatus = encoder.reset();
    if (! result.codecStatus)
    {
        ++diagnostics.encoderFailures;
        return setFailure (result, AudioIntervalEncodePipelineError::encoderResetFailed,
                           result.codecStatus.message());
    }

    std::vector<OpusPacketBuffer> packetStorage (frameCount);
    std::vector<transport::EncodedAudioPacket> packetViews;
    packetViews.reserve (frameCount);
    std::array<float, opusSamplesPerFrame * 2> paddedFrame {};

    for (std::size_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
    {
        const auto sampleOffset = frameIndex * opusSamplesPerFrame;
        const auto availableSamples = std::min<std::size_t> (
            opusSamplesPerFrame, sampleCount - sampleOffset);
        const auto frameValueCount = static_cast<std::size_t> (opusSamplesPerFrame) * input.channels;
        std::span<const float> frame;

        if (availableSamples == opusSamplesPerFrame)
        {
            frame = std::span<const float> (input.interleavedSamples).subspan (
                sampleOffset * input.channels, frameValueCount);
        }
        else
        {
            std::fill (paddedFrame.begin(), paddedFrame.end(), 0.0f);
            const auto availableValueCount = availableSamples * input.channels;
            std::copy_n (input.interleavedSamples.begin()
                             + static_cast<std::ptrdiff_t> (sampleOffset * input.channels),
                         static_cast<std::ptrdiff_t> (availableValueCount),
                         paddedFrame.begin());
            frame = std::span<const float> (paddedFrame.data(), frameValueCount);
        }

        const auto frameOffsetMicros = static_cast<std::int64_t> (frameIndex)
                                     * static_cast<std::int64_t> (opusFrameDurationMilliseconds) * 1'000;
        std::int64_t capturePts = 0;
        if (! checkedAdd (input.metadata.audioCaptureStartRoomPtsMicros,
                          frameOffsetMicros, capturePts))
        {
            return setFailure (result, AudioIntervalEncodePipelineError::timestampOverflow);
        }

        const OpusPcmFrame pcm {
            { input.metadata.intervalId,
              static_cast<std::uint32_t> (frameIndex),
              static_cast<std::uint32_t> (sampleOffset),
              capturePts },
            input.channels,
            frame,
        };
        OpusEncodedFrame encodedFrame;
        result.codecStatus = encoder.encode (pcm, packetStorage[frameIndex], encodedFrame);
        if (! result.codecStatus)
        {
            ++diagnostics.encoderFailures;
            return setFailure (result, AudioIntervalEncodePipelineError::encodeFailed,
                               result.codecStatus.message());
        }

        packetViews.push_back ({ encodedFrame.payload });
    }

    transport::AudioIntervalPayload payload;
    payload.channels = input.channels;
    payload.independentlyDecodable = true;
    payload.validSamplesPerChannel = input.metadata.audioSampleCount;
    payload.preSkipSamples = 0;
    payload.packets = packetViews;

    output = {};
    output.metadata = input.metadata;
    output.channels = input.channels;
    output.missingSamplesPerChannel = input.missingSamplesPerChannel;
    if (! transport::serializeAudioIntervalPayload (payload, output.encodedPayload, &result.detail))
    {
        ++diagnostics.payloadFailures;
        return setFailure (result, AudioIntervalEncodePipelineError::payloadSerializationFailed,
                           std::move (result.detail));
    }

    if (! transport::makeIntervalStreamManifest (output.metadata,
                                                  transport::StreamKind::audio,
                                                  transport::CodecKind::opus,
                                                  output.encodedPayload.size(),
                                                  settings.preferredFragmentPayloadBytes,
                                                  output.manifest,
                                                  &result.detail))
    {
        ++diagnostics.transportFailures;
        return setFailure (result, AudioIntervalEncodePipelineError::manifestConstructionFailed,
                           std::move (result.detail));
    }

    if (! transport::serializeManifest (output.manifest, output.manifestWire, &result.detail))
    {
        ++diagnostics.transportFailures;
        return setFailure (result, AudioIntervalEncodePipelineError::manifestSerializationFailed,
                           std::move (result.detail));
    }

    if (! transport::makeFragments (output.manifest, output.encodedPayload,
                                    output.fragments, &result.detail))
    {
        ++diagnostics.transportFailures;
        return setFailure (result, AudioIntervalEncodePipelineError::fragmentConstructionFailed,
                           std::move (result.detail));
    }

    transport::orderForTransmission (output.fragments);
    ++diagnostics.encodedIntervals;
    diagnostics.encodedOpusFrames += frameCount;
    diagnostics.encodedPayloadBytes += output.encodedPayload.size();
    diagnostics.emittedFragments += output.fragments.size();
    if (input.containsCaptureGap())
        ++diagnostics.intervalsContainingCaptureGaps;
    return true;
}

} // namespace ninjam
