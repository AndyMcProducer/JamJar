#pragma once

// This is deliberately a small, allocation-free-at-call-site wrapper around
// libopus.  It is for the companion's codec worker, never AudioEngine's audio
// callback.  CMake must provide the official libopus include directory, e.g.
// C:/SDKs/opus-1.5.2/include, before this header is compiled. The upstream
// source tree exposes its public headers directly from that include root.
#include <opus.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ninjam
{

constexpr std::uint32_t opusIntervalSampleRate = 48'000;
constexpr std::uint32_t opusFrameDurationMilliseconds = 20;
constexpr std::uint32_t opusSamplesPerFrame = 960;
constexpr std::size_t opusMaximumPacketBytes = 1'275;

// A frame's position is carried independently of the compressed payload. The
// interval transport serialises this alongside each Opus packet, so that a
// receiver can put it on the same interval timeline as its video frames.
struct OpusFrameTiming
{
    std::uint64_t intervalId = 0;
    std::uint32_t frameIndex = 0;
    std::uint32_t sampleOffset = 0; // Per-channel samples from interval start.
    std::int64_t captureRoomPtsMicros = 0;

    [[nodiscard]] bool isValid() const noexcept;
};

enum class OpusCodecError
{
    none,
    invalidChannelCount,
    invalidBitrate,
    invalidComplexity,
    invalidPacketLossPercent,
    notConfigured,
    frameMetadataInvalid,
    pcmBufferInvalid,
    packetBufferTooSmall,
    encodedPacketInvalid,
    pcmOutputBufferTooSmall,
    encoderCreationFailed,
    decoderCreationFailed,
    encoderConfigurationFailed,
    resetFailed,
    encodeFailed,
    decodeFailed,
    unexpectedDecodedFrameSize,
    selfTestFailed,
};

// No dynamic string is kept in a status: callers can surface both the stable
// wrapper message and libopus' diagnostic without allocating on an error path.
struct OpusCodecStatus
{
    OpusCodecError error = OpusCodecError::none;
    int opusError = OPUS_OK;

    [[nodiscard]] bool succeeded() const noexcept { return error == OpusCodecError::none; }
    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
    [[nodiscard]] const char* message() const noexcept;
    [[nodiscard]] const char* opusMessage() const noexcept;

    static OpusCodecStatus ok() noexcept;
    static OpusCodecStatus failure (OpusCodecError error, int opusError = OPUS_OK) noexcept;
};

struct OpusIntervalCodecSettings
{
    // libopus handles mono and stereo only for this transport.  Multichannel
    // would need an explicit mapping-family protocol and is intentionally not
    // accepted by the first interval format.
    std::uint8_t channels = 2;
    int bitrateBps = 96'000;
    int complexity = 10;
    bool enableDtx = false;
    bool enableInbandFec = false;
    int expectedPacketLossPercent = 0;
    int application = OPUS_APPLICATION_AUDIO;

    [[nodiscard]] bool isValid() const noexcept;
};

// Interleaved IEEE-float PCM.  `samples` must contain precisely
// channels * opusSamplesPerFrame values. The codec does no sample-rate
// conversion: AudioEngine/resampling must deliver 48 kHz before this point.
struct OpusPcmFrame
{
    OpusFrameTiming timing;
    std::uint8_t channels = 0;
    std::span<const float> samples;
};

// `payload` refers to caller-owned storage. The storage must remain alive until
// the interval packet has been fragmented and handed to the network worker.
struct OpusEncodedFrame
{
    OpusFrameTiming timing;
    std::uint8_t channels = 0;
    std::span<const std::uint8_t> payload;
};

struct OpusDecodedFrame
{
    OpusFrameTiming timing;
    std::uint8_t channels = 0;
    std::uint32_t samplesPerChannel = 0;
    bool generatedByPacketLossConcealment = false;
};

using OpusPacketBuffer = std::array<std::uint8_t, opusMaximumPacketBytes>;

// Stateful Opus objects are owned by one codec worker. configure(), reset(),
// encode(), decode(), and their destructors may allocate or take locks inside
// libopus and must never be invoked from AudioEngine's real-time callback.
class OpusIntervalEncoder final
{
public:
    OpusIntervalEncoder() = default;
    ~OpusIntervalEncoder();

    OpusIntervalEncoder (const OpusIntervalEncoder&) = delete;
    OpusIntervalEncoder& operator= (const OpusIntervalEncoder&) = delete;

    // Reconfiguration creates and validates a replacement before discarding a
    // working encoder, so a rejected settings update leaves it usable.
    [[nodiscard]] OpusCodecStatus configure (const OpusIntervalCodecSettings& settings) noexcept;
    [[nodiscard]] OpusCodecStatus reset() noexcept;
    void close() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return encoder != nullptr; }
    [[nodiscard]] const OpusIntervalCodecSettings& getSettings() const noexcept { return activeSettings; }

    // `packetBuffer` must be at least opusMaximumPacketBytes. This method does
    // not allocate; the returned payload is a view into that supplied buffer.
    [[nodiscard]] OpusCodecStatus encode (const OpusPcmFrame& pcm,
                                          std::span<std::uint8_t> packetBuffer,
                                          OpusEncodedFrame& encoded) noexcept;

private:
    OpusEncoder* encoder = nullptr;
    OpusIntervalCodecSettings activeSettings;
};

class OpusIntervalDecoder final
{
public:
    OpusIntervalDecoder() = default;
    ~OpusIntervalDecoder();

    OpusIntervalDecoder (const OpusIntervalDecoder&) = delete;
    OpusIntervalDecoder& operator= (const OpusIntervalDecoder&) = delete;

    [[nodiscard]] OpusCodecStatus configure (const OpusIntervalCodecSettings& settings) noexcept;
    [[nodiscard]] OpusCodecStatus reset() noexcept;
    void close() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept { return decoder != nullptr; }
    [[nodiscard]] const OpusIntervalCodecSettings& getSettings() const noexcept { return activeSettings; }

    // Writes exactly opusSamplesPerFrame samples per channel on success. The
    // first channels * opusSamplesPerFrame samples of `pcmOutput` are written.
    [[nodiscard]] OpusCodecStatus decode (const OpusEncodedFrame& encoded,
                                          std::span<float> pcmOutput,
                                          OpusDecodedFrame& decoded) noexcept;

    // Generates one fixed 20 ms packet-loss-concealment frame when an interval
    // fragment misses its playout deadline. It has the same timing metadata as
    // the missing network packet.
    [[nodiscard]] OpusCodecStatus decodeMissingFrame (const OpusFrameTiming& timing,
                                                       std::span<float> pcmOutput,
                                                       OpusDecodedFrame& decoded) noexcept;

private:
    OpusDecoder* decoder = nullptr;
    OpusIntervalCodecSettings activeSettings;
};

struct OpusIntervalCodecSelfTestResult
{
    OpusCodecStatus status;
    int encodedBytes = 0;
    float largestDecodedSample = 0.0f;
};

// A deliberately small source-level smoke test for a codec worker's startup
// diagnostics. It validates mono 48 kHz/20 ms round-trip behaviour, metadata
// propagation, and finite PCM output; Opus is lossy, so it does not compare
// samples bit-for-bit.
[[nodiscard]] OpusIntervalCodecSelfTestResult runOpusIntervalCodecSelfTest() noexcept;

} // namespace ninjam
