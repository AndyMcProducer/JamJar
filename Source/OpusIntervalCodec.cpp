#include "OpusIntervalCodec.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace ninjam
{

namespace
{

constexpr int minimumBitrateBps = 500;
constexpr int maximumBitrateBps = 512'000;

bool isSupportedApplication (int application) noexcept
{
    return application == OPUS_APPLICATION_VOIP
        || application == OPUS_APPLICATION_AUDIO
        || application == OPUS_APPLICATION_RESTRICTED_LOWDELAY;
}

OpusCodecStatus validateSettings (const OpusIntervalCodecSettings& settings) noexcept
{
    if (settings.channels != 1 && settings.channels != 2)
        return OpusCodecStatus::failure (OpusCodecError::invalidChannelCount, OPUS_BAD_ARG);

    if (settings.bitrateBps < minimumBitrateBps || settings.bitrateBps > maximumBitrateBps)
        return OpusCodecStatus::failure (OpusCodecError::invalidBitrate, OPUS_BAD_ARG);

    if (settings.complexity < 0 || settings.complexity > 10)
        return OpusCodecStatus::failure (OpusCodecError::invalidComplexity, OPUS_BAD_ARG);

    if (settings.expectedPacketLossPercent < 0 || settings.expectedPacketLossPercent > 100)
        return OpusCodecStatus::failure (OpusCodecError::invalidPacketLossPercent, OPUS_BAD_ARG);

    if (! isSupportedApplication (settings.application))
        return OpusCodecStatus::failure (OpusCodecError::encoderConfigurationFailed, OPUS_BAD_ARG);

    return OpusCodecStatus::ok();
}

OpusCodecStatus applyEncoderSettings (OpusEncoder* encoder,
                                      const OpusIntervalCodecSettings& settings) noexcept
{
    const auto configure = [] (int opusResult) noexcept
    {
        return opusResult == OPUS_OK
            ? OpusCodecStatus::ok()
            : OpusCodecStatus::failure (OpusCodecError::encoderConfigurationFailed, opusResult);
    };

    auto status = configure (opus_encoder_ctl (encoder, OPUS_SET_BITRATE (settings.bitrateBps)));
    if (! status)
        return status;

    status = configure (opus_encoder_ctl (encoder, OPUS_SET_COMPLEXITY (settings.complexity)));
    if (! status)
        return status;

    status = configure (opus_encoder_ctl (encoder, OPUS_SET_DTX (settings.enableDtx ? 1 : 0)));
    if (! status)
        return status;

    status = configure (opus_encoder_ctl (encoder, OPUS_SET_INBAND_FEC (settings.enableInbandFec ? 1 : 0)));
    if (! status)
        return status;

    return configure (opus_encoder_ctl (encoder,
                                         OPUS_SET_PACKET_LOSS_PERC (settings.expectedPacketLossPercent)));
}

bool hasRequiredPcmCapacity (std::span<float> pcmOutput, std::uint8_t channels) noexcept
{
    return pcmOutput.size() >= static_cast<std::size_t> (channels) * opusSamplesPerFrame;
}

OpusCodecStatus validatePcmFrame (const OpusPcmFrame& pcm,
                                  const OpusIntervalCodecSettings& settings) noexcept
{
    if (! pcm.timing.isValid())
        return OpusCodecStatus::failure (OpusCodecError::frameMetadataInvalid, OPUS_BAD_ARG);

    if (pcm.channels != settings.channels)
        return OpusCodecStatus::failure (OpusCodecError::invalidChannelCount, OPUS_BAD_ARG);

    const auto requiredSamples = static_cast<std::size_t> (settings.channels) * opusSamplesPerFrame;
    if (pcm.samples.size() != requiredSamples || pcm.samples.data() == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::pcmBufferInvalid, OPUS_BAD_ARG);

    return OpusCodecStatus::ok();
}

OpusCodecStatus validateEncodedFrame (const OpusEncodedFrame& encoded,
                                      const OpusIntervalCodecSettings& settings) noexcept
{
    if (! encoded.timing.isValid())
        return OpusCodecStatus::failure (OpusCodecError::frameMetadataInvalid, OPUS_BAD_ARG);

    if (encoded.channels != settings.channels)
        return OpusCodecStatus::failure (OpusCodecError::invalidChannelCount, OPUS_BAD_ARG);

    if (encoded.payload.empty() || encoded.payload.size() > opusMaximumPacketBytes
        || encoded.payload.data() == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::encodedPacketInvalid, OPUS_INVALID_PACKET);

    const auto samples = opus_packet_get_nb_samples (encoded.payload.data(),
                                                      static_cast<opus_int32> (encoded.payload.size()),
                                                      static_cast<opus_int32> (opusIntervalSampleRate));
    if (samples < 0)
        return OpusCodecStatus::failure (OpusCodecError::encodedPacketInvalid, samples);

    if (samples != static_cast<int> (opusSamplesPerFrame))
        return OpusCodecStatus::failure (OpusCodecError::encodedPacketInvalid, OPUS_BAD_ARG);

    return OpusCodecStatus::ok();
}

OpusCodecStatus validateOutput (std::span<float> pcmOutput,
                                std::uint8_t channels) noexcept
{
    if (! hasRequiredPcmCapacity (pcmOutput, channels) || pcmOutput.data() == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::pcmOutputBufferTooSmall, OPUS_BUFFER_TOO_SMALL);

    return OpusCodecStatus::ok();
}

} // namespace

bool OpusFrameTiming::isValid() const noexcept
{
    return static_cast<std::uint64_t> (sampleOffset)
        == static_cast<std::uint64_t> (frameIndex) * opusSamplesPerFrame;
}

const char* OpusCodecStatus::message() const noexcept
{
    switch (error)
    {
        case OpusCodecError::none:                       return "ok";
        case OpusCodecError::invalidChannelCount:        return "Opus interval codec supports mono or stereo only";
        case OpusCodecError::invalidBitrate:             return "Opus bitrate is outside the supported range";
        case OpusCodecError::invalidComplexity:          return "Opus complexity must be between 0 and 10";
        case OpusCodecError::invalidPacketLossPercent:   return "expected packet loss must be between 0 and 100 percent";
        case OpusCodecError::notConfigured:              return "codec has not been configured";
        case OpusCodecError::frameMetadataInvalid:       return "frame timing must use a 20 ms sample-aligned offset";
        case OpusCodecError::pcmBufferInvalid:           return "PCM input must contain exactly one interleaved 20 ms frame";
        case OpusCodecError::packetBufferTooSmall:       return "Opus packet buffer must hold 1275 bytes";
        case OpusCodecError::encodedPacketInvalid:       return "encoded payload is not exactly one 20 ms Opus packet";
        case OpusCodecError::pcmOutputBufferTooSmall:    return "PCM output cannot hold one interleaved 20 ms frame";
        case OpusCodecError::encoderCreationFailed:      return "unable to create Opus encoder";
        case OpusCodecError::decoderCreationFailed:      return "unable to create Opus decoder";
        case OpusCodecError::encoderConfigurationFailed: return "unable to apply Opus encoder settings";
        case OpusCodecError::resetFailed:                return "unable to reset Opus codec state";
        case OpusCodecError::encodeFailed:               return "Opus failed to encode the PCM frame";
        case OpusCodecError::decodeFailed:               return "Opus failed to decode the packet";
        case OpusCodecError::unexpectedDecodedFrameSize: return "Opus decoded a frame with an unexpected duration";
        case OpusCodecError::selfTestFailed:             return "Opus interval codec self-test failed";
    }

    return "unknown Opus interval codec error";
}

const char* OpusCodecStatus::opusMessage() const noexcept
{
    return opus_strerror (opusError);
}

OpusCodecStatus OpusCodecStatus::ok() noexcept
{
    return {};
}

OpusCodecStatus OpusCodecStatus::failure (OpusCodecError code, int opusCode) noexcept
{
    return { code, opusCode };
}

bool OpusIntervalCodecSettings::isValid() const noexcept
{
    return validateSettings (*this).succeeded();
}

OpusIntervalEncoder::~OpusIntervalEncoder()
{
    close();
}

OpusCodecStatus OpusIntervalEncoder::configure (const OpusIntervalCodecSettings& settings) noexcept
{
    if (const auto settingsStatus = validateSettings (settings); ! settingsStatus)
        return settingsStatus;

    auto opusResult = OPUS_OK;
    auto* replacement = opus_encoder_create (static_cast<opus_int32> (opusIntervalSampleRate),
                                             static_cast<int> (settings.channels),
                                             settings.application,
                                             &opusResult);
    if (replacement == nullptr || opusResult != OPUS_OK)
    {
        if (replacement != nullptr)
            opus_encoder_destroy (replacement);
        return OpusCodecStatus::failure (OpusCodecError::encoderCreationFailed, opusResult);
    }

    if (const auto settingsStatus = applyEncoderSettings (replacement, settings); ! settingsStatus)
    {
        opus_encoder_destroy (replacement);
        return settingsStatus;
    }

    auto* previous = encoder;
    encoder = replacement;
    activeSettings = settings;
    if (previous != nullptr)
        opus_encoder_destroy (previous);

    return OpusCodecStatus::ok();
}

OpusCodecStatus OpusIntervalEncoder::reset() noexcept
{
    if (encoder == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::notConfigured, OPUS_INVALID_STATE);

    const auto opusResult = opus_encoder_ctl (encoder, OPUS_RESET_STATE);
    return opusResult == OPUS_OK
        ? OpusCodecStatus::ok()
        : OpusCodecStatus::failure (OpusCodecError::resetFailed, opusResult);
}

void OpusIntervalEncoder::close() noexcept
{
    if (encoder != nullptr)
    {
        opus_encoder_destroy (encoder);
        encoder = nullptr;
    }
}

OpusCodecStatus OpusIntervalEncoder::encode (const OpusPcmFrame& pcm,
                                              std::span<std::uint8_t> packetBuffer,
                                              OpusEncodedFrame& encoded) noexcept
{
    encoded = {};

    if (encoder == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::notConfigured, OPUS_INVALID_STATE);

    if (const auto frameStatus = validatePcmFrame (pcm, activeSettings); ! frameStatus)
        return frameStatus;

    if (packetBuffer.size() < opusMaximumPacketBytes || packetBuffer.data() == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::packetBufferTooSmall, OPUS_BUFFER_TOO_SMALL);

    const auto encodedBytes = opus_encode_float (encoder,
                                                 pcm.samples.data(),
                                                 static_cast<int> (opusSamplesPerFrame),
                                                 packetBuffer.data(),
                                                 static_cast<opus_int32> (packetBuffer.size()));
    if (encodedBytes < 0)
        return OpusCodecStatus::failure (OpusCodecError::encodeFailed, encodedBytes);

    // libopus documents a positive byte count on success. Treat an unexpected
    // empty payload as a failed packet rather than exposing a zero-length span
    // to the interval transport.
    if (encodedBytes == 0)
        return OpusCodecStatus::failure (OpusCodecError::encodeFailed, OPUS_INTERNAL_ERROR);

    encoded.timing = pcm.timing;
    encoded.channels = activeSettings.channels;
    encoded.payload = packetBuffer.first (static_cast<std::size_t> (encodedBytes));
    return OpusCodecStatus::ok();
}

OpusIntervalDecoder::~OpusIntervalDecoder()
{
    close();
}

OpusCodecStatus OpusIntervalDecoder::configure (const OpusIntervalCodecSettings& settings) noexcept
{
    if (const auto settingsStatus = validateSettings (settings); ! settingsStatus)
        return settingsStatus;

    auto opusResult = OPUS_OK;
    auto* replacement = opus_decoder_create (static_cast<opus_int32> (opusIntervalSampleRate),
                                             static_cast<int> (settings.channels),
                                             &opusResult);
    if (replacement == nullptr || opusResult != OPUS_OK)
    {
        if (replacement != nullptr)
            opus_decoder_destroy (replacement);
        return OpusCodecStatus::failure (OpusCodecError::decoderCreationFailed, opusResult);
    }

    auto* previous = decoder;
    decoder = replacement;
    activeSettings = settings;
    if (previous != nullptr)
        opus_decoder_destroy (previous);

    return OpusCodecStatus::ok();
}

OpusCodecStatus OpusIntervalDecoder::reset() noexcept
{
    if (decoder == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::notConfigured, OPUS_INVALID_STATE);

    const auto opusResult = opus_decoder_ctl (decoder, OPUS_RESET_STATE);
    return opusResult == OPUS_OK
        ? OpusCodecStatus::ok()
        : OpusCodecStatus::failure (OpusCodecError::resetFailed, opusResult);
}

void OpusIntervalDecoder::close() noexcept
{
    if (decoder != nullptr)
    {
        opus_decoder_destroy (decoder);
        decoder = nullptr;
    }
}

OpusCodecStatus OpusIntervalDecoder::decode (const OpusEncodedFrame& encoded,
                                              std::span<float> pcmOutput,
                                              OpusDecodedFrame& decoded) noexcept
{
    decoded = {};

    if (decoder == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::notConfigured, OPUS_INVALID_STATE);

    if (const auto frameStatus = validateEncodedFrame (encoded, activeSettings); ! frameStatus)
        return frameStatus;

    if (const auto outputStatus = validateOutput (pcmOutput, activeSettings.channels); ! outputStatus)
        return outputStatus;

    const auto decodedSamples = opus_decode_float (decoder,
                                                   encoded.payload.data(),
                                                   static_cast<opus_int32> (encoded.payload.size()),
                                                   pcmOutput.data(),
                                                   static_cast<int> (opusSamplesPerFrame),
                                                   0);
    if (decodedSamples < 0)
        return OpusCodecStatus::failure (OpusCodecError::decodeFailed, decodedSamples);

    if (decodedSamples != static_cast<int> (opusSamplesPerFrame))
        return OpusCodecStatus::failure (OpusCodecError::unexpectedDecodedFrameSize, OPUS_BAD_ARG);

    decoded.timing = encoded.timing;
    decoded.channels = activeSettings.channels;
    decoded.samplesPerChannel = opusSamplesPerFrame;
    decoded.generatedByPacketLossConcealment = false;
    return OpusCodecStatus::ok();
}

OpusCodecStatus OpusIntervalDecoder::decodeMissingFrame (const OpusFrameTiming& timing,
                                                          std::span<float> pcmOutput,
                                                          OpusDecodedFrame& decoded) noexcept
{
    decoded = {};

    if (decoder == nullptr)
        return OpusCodecStatus::failure (OpusCodecError::notConfigured, OPUS_INVALID_STATE);

    if (! timing.isValid())
        return OpusCodecStatus::failure (OpusCodecError::frameMetadataInvalid, OPUS_BAD_ARG);

    if (const auto outputStatus = validateOutput (pcmOutput, activeSettings.channels); ! outputStatus)
        return outputStatus;

    const auto decodedSamples = opus_decode_float (decoder,
                                                   nullptr,
                                                   0,
                                                   pcmOutput.data(),
                                                   static_cast<int> (opusSamplesPerFrame),
                                                   0);
    if (decodedSamples < 0)
        return OpusCodecStatus::failure (OpusCodecError::decodeFailed, decodedSamples);

    if (decodedSamples != static_cast<int> (opusSamplesPerFrame))
        return OpusCodecStatus::failure (OpusCodecError::unexpectedDecodedFrameSize, OPUS_BAD_ARG);

    decoded.timing = timing;
    decoded.channels = activeSettings.channels;
    decoded.samplesPerChannel = opusSamplesPerFrame;
    decoded.generatedByPacketLossConcealment = true;
    return OpusCodecStatus::ok();
}

OpusIntervalCodecSelfTestResult runOpusIntervalCodecSelfTest() noexcept
{
    OpusIntervalCodecSelfTestResult result;

    OpusIntervalCodecSettings settings;
    settings.channels = 1;
    settings.bitrateBps = 64'000;

    OpusIntervalEncoder encoder;
    if (const auto status = encoder.configure (settings); ! status)
    {
        result.status = status;
        return result;
    }

    OpusIntervalDecoder decoder;
    if (const auto status = decoder.configure (settings); ! status)
    {
        result.status = status;
        return result;
    }

    std::array<float, opusSamplesPerFrame> source {};
    for (std::size_t sample = 0; sample < source.size(); ++sample)
    {
        constexpr auto testFrequencyHz = 440.0;
        constexpr auto twoPi = 6.28318530717958647692;
        source[sample] = static_cast<float> (0.25 * std::sin (
            twoPi * testFrequencyHz * static_cast<double> (sample) / opusIntervalSampleRate));
    }

    OpusPacketBuffer packet {};
    OpusEncodedFrame encoded;
    const OpusPcmFrame input {
        { 7, 3, 3 * opusSamplesPerFrame, 1'234'560 },
        settings.channels,
        source,
    };

    if (const auto status = encoder.encode (input, packet, encoded); ! status)
    {
        result.status = status;
        return result;
    }

    std::array<float, opusSamplesPerFrame> output {};
    OpusDecodedFrame decoded;
    if (const auto status = decoder.decode (encoded, output, decoded); ! status)
    {
        result.status = status;
        return result;
    }

    const auto metadataMatches = decoded.timing.intervalId == input.timing.intervalId
                              && decoded.timing.frameIndex == input.timing.frameIndex
                              && decoded.timing.sampleOffset == input.timing.sampleOffset
                              && decoded.timing.captureRoomPtsMicros == input.timing.captureRoomPtsMicros
                              && decoded.channels == settings.channels
                              && decoded.samplesPerChannel == opusSamplesPerFrame;

    auto largestSample = 0.0f;
    for (const auto sample : output)
    {
        if (! std::isfinite (sample))
        {
            result.status = OpusCodecStatus::failure (OpusCodecError::selfTestFailed, OPUS_INTERNAL_ERROR);
            return result;
        }

        largestSample = std::max (largestSample, std::abs (sample));
    }

    if (! metadataMatches)
    {
        result.status = OpusCodecStatus::failure (OpusCodecError::selfTestFailed, OPUS_INTERNAL_ERROR);
        return result;
    }

    result.status = OpusCodecStatus::ok();
    result.encodedBytes = static_cast<int> (encoded.payload.size());
    result.largestDecodedSample = largestSample;
    return result;
}

} // namespace ninjam
