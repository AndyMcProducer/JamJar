#include "AvIntervalTransport.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

namespace ninjam::transport
{
namespace
{

constexpr std::array<std::uint8_t, 4> kManifestMagic { 'N', 'J', 'M', 'F' };
constexpr std::array<std::uint8_t, 4> kFragmentMagic { 'N', 'J', 'F', 'G' };

constexpr std::size_t kManifestChecksumOffset = 96;
constexpr std::size_t kFragmentPayloadChecksumOffset = 52;
constexpr std::size_t kMaximumPeerIdBytes = 256;
constexpr std::uint32_t kMaximumAudioSamplesPerInterval = 48'000 * 60 * 15;
constexpr std::uint32_t kMaximumVideoFramesPerInterval = 1'000'000;
constexpr std::uint16_t kLegacyDefaultVideoWidth = 1'280;
constexpr std::uint16_t kLegacyDefaultVideoHeight = 720;
constexpr std::uint16_t kLegacyDefaultVideoFrameRate = 15;

bool fail (std::string* reason, const char* message)
{
    if (reason != nullptr)
        *reason = message;

    return false;
}

void writeU16 (std::span<std::uint8_t> wire, std::size_t offset, std::uint16_t value) noexcept
{
    wire[offset] = static_cast<std::uint8_t> (value & 0xffu);
    wire[offset + 1] = static_cast<std::uint8_t> ((value >> 8u) & 0xffu);
}

void writeU32 (std::span<std::uint8_t> wire, std::size_t offset, std::uint32_t value) noexcept
{
    for (std::size_t index = 0; index < sizeof (value); ++index)
        wire[offset + index] = static_cast<std::uint8_t> ((value >> (index * 8u)) & 0xffu);
}

void writeU64 (std::span<std::uint8_t> wire, std::size_t offset, std::uint64_t value) noexcept
{
    for (std::size_t index = 0; index < sizeof (value); ++index)
        wire[offset + index] = static_cast<std::uint8_t> ((value >> (index * 8u)) & 0xffu);
}

void writeI64 (std::span<std::uint8_t> wire, std::size_t offset, std::int64_t value) noexcept
{
    writeU64 (wire, offset, std::bit_cast<std::uint64_t> (value));
}

[[nodiscard]] std::uint16_t readU16 (std::span<const std::uint8_t> wire,
                                      std::size_t offset) noexcept
{
    return static_cast<std::uint16_t> (wire[offset])
         | static_cast<std::uint16_t> (wire[offset + 1]) << 8u;
}

[[nodiscard]] std::uint32_t readU32 (std::span<const std::uint8_t> wire,
                                      std::size_t offset) noexcept
{
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < sizeof (value); ++index)
        value |= static_cast<std::uint32_t> (wire[offset + index]) << (index * 8u);

    return value;
}

[[nodiscard]] std::uint64_t readU64 (std::span<const std::uint8_t> wire,
                                      std::size_t offset) noexcept
{
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < sizeof (value); ++index)
        value |= static_cast<std::uint64_t> (wire[offset + index]) << (index * 8u);

    return value;
}

[[nodiscard]] std::int64_t readI64 (std::span<const std::uint8_t> wire,
                                    std::size_t offset) noexcept
{
    return std::bit_cast<std::int64_t> (readU64 (wire, offset));
}

[[nodiscard]] std::uint32_t crc32 (std::span<const std::uint8_t> bytes) noexcept
{
    std::uint32_t crc = 0xffffffffu;

    for (const auto byte : bytes)
    {
        crc ^= byte;

        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1u) ^ ((crc & 1u) != 0 ? 0xedb88320u : 0u);
    }

    return ~crc;
}

[[nodiscard]] bool matchesMagic (std::span<const std::uint8_t> wire,
                                 const std::array<std::uint8_t, 4>& magic) noexcept
{
    return wire.size() >= magic.size()
        && std::equal (magic.begin(), magic.end(), wire.begin());
}

[[nodiscard]] bool isKnownStream (StreamKind stream) noexcept
{
    return stream == StreamKind::audio || stream == StreamKind::video;
}

[[nodiscard]] bool codecMatchesStream (StreamKind stream, CodecKind codec) noexcept
{
    switch (stream)
    {
        case StreamKind::audio:
            return codec == CodecKind::opus;

        case StreamKind::video:
            return codec == CodecKind::h264
                || codec == CodecKind::vp8
                || codec == CodecKind::vp9
                || codec == CodecKind::av1;
    }

    return false;
}

[[nodiscard]] std::uint32_t maximumPayloadBytesFor (StreamKind stream) noexcept
{
    return stream == StreamKind::audio ? kMaxAudioEncodedBytes : kMaxVideoEncodedBytes;
}

[[nodiscard]] std::uint32_t expectedFragmentCount (std::uint32_t totalPayloadBytes,
                                                    std::uint32_t fragmentPayloadBytes) noexcept
{
    if (totalPayloadBytes == 0 || fragmentPayloadBytes == 0)
        return 0;

    return static_cast<std::uint32_t> (
        (static_cast<std::uint64_t> (totalPayloadBytes)
         + static_cast<std::uint64_t> (fragmentPayloadBytes) - 1u)
        / static_cast<std::uint64_t> (fragmentPayloadBytes));
}

[[nodiscard]] bool validateAvMetadata (const AvIntervalMetadata& av,
                                       StreamKind stream,
                                       std::string* reason)
{
    if (!av.isValid()
        || av.roomEpochMicros <= 0
        || av.intervalStartRoomMicros <= 0)
        return fail (reason, "The A/V interval metadata has invalid room timing.");

    if (av.videoCaptureStartRoomPtsMicros < av.intervalStartRoomMicros)
        return fail (reason, "The video start PTS predates the interval boundary.");

    if (av.audioSampleCount > kMaximumAudioSamplesPerInterval)
        return fail (reason, "The audio sample count exceeds the transport safety bound.");

    if (av.videoFrameCount > kMaximumVideoFramesPerInterval)
        return fail (reason, "The video frame count exceeds the transport safety bound.");

    if (stream == StreamKind::audio && av.audioSampleCount == 0)
        return fail (reason, "An audio stream manifest requires a non-zero audio sample count.");

    if (stream == StreamKind::video && av.videoFrameCount == 0)
        return fail (reason, "A video stream manifest requires a non-zero video frame count.");

    if (stream == StreamKind::video && ! av.hasValidVideoFormat())
        return fail (reason, "A video stream manifest requires a bounded H.264 frame size and frame rate.");

    return true;
}

[[nodiscard]] bool validateFragmentHeader (const FragmentHeader& header,
                                           std::size_t actualPayloadBytes,
                                           std::string* reason)
{
    if (!isKnownStream (header.stream))
        return fail (reason, "The fragment stream kind is unknown.");

    if (!codecMatchesStream (header.stream, header.codec))
        return fail (reason, "The fragment codec is not valid for its stream kind.");

    if (header.totalPayloadBytes == 0
        || header.totalPayloadBytes > maximumPayloadBytesFor (header.stream))
        return fail (reason, "The fragment total payload size is outside the safety bound.");

    if (header.fragmentPayloadBytes == 0
        || header.fragmentPayloadBytes > kMaxFragmentPayloadBytes)
        return fail (reason, "The fragment payload capacity is outside the safety bound.");

    if (header.fragmentCount == 0 || header.fragmentCount > kMaxFragmentsPerStream)
        return fail (reason, "The fragment count is outside the safety bound.");

    if (header.fragmentCount
        != expectedFragmentCount (header.totalPayloadBytes, header.fragmentPayloadBytes))
        return fail (reason, "The fragment count does not match the declared payload capacity.");

    if (header.fragmentIndex >= header.fragmentCount)
        return fail (reason, "The fragment index is outside the declared fragment count.");

    if (actualPayloadBytes > std::numeric_limits<std::uint32_t>::max()
        || header.payloadBytes != actualPayloadBytes
        || header.payloadBytes == 0)
        return fail (reason, "The fragment payload byte count is invalid.");

    const auto offset = static_cast<std::uint64_t> (header.fragmentIndex)
                      * static_cast<std::uint64_t> (header.fragmentPayloadBytes);
    if (offset >= header.totalPayloadBytes)
        return fail (reason, "The fragment index points past the declared payload.");

    const auto remaining = static_cast<std::uint64_t> (header.totalPayloadBytes) - offset;
    const auto expectedBytes = std::min<std::uint64_t> (remaining, header.fragmentPayloadBytes);
    if (header.payloadBytes != expectedBytes)
        return fail (reason, "The fragment payload length is not exact for its index.");

    return true;
}

[[nodiscard]] ReassemblyResult rejectedResult (std::string detail)
{
    ReassemblyResult result;
    result.status = ReassemblyStatus::rejected;
    result.detail = std::move (detail);
    return result;
}

} // namespace

bool makeIntervalStreamManifest (const AvIntervalMetadata& av,
                                 StreamKind stream,
                                 CodecKind codec,
                                 std::size_t encodedPayloadBytes,
                                 std::size_t preferredFragmentPayloadBytes,
                                 IntervalStreamManifest& result,
                                 std::string* reason)
{
    if (encodedPayloadBytes == 0
        || encodedPayloadBytes > std::numeric_limits<std::uint32_t>::max())
        return fail (reason, "The encoded payload byte count is invalid.");

    if (preferredFragmentPayloadBytes == 0
        || preferredFragmentPayloadBytes > kMaxFragmentPayloadBytes)
        return fail (reason, "The requested fragment payload capacity is invalid.");

    IntervalStreamManifest candidate;
    candidate.av = av;
    candidate.stream = stream;
    candidate.codec = codec;
    candidate.encodedPayloadBytes = static_cast<std::uint32_t> (encodedPayloadBytes);
    candidate.fragmentPayloadBytes = static_cast<std::uint32_t> (preferredFragmentPayloadBytes);
    candidate.fragmentCount = expectedFragmentCount (candidate.encodedPayloadBytes,
                                                      candidate.fragmentPayloadBytes);

    if (!validateManifest (candidate, reason))
        return false;

    result = candidate;
    return true;
}

bool validateManifest (const IntervalStreamManifest& manifest, std::string* reason)
{
    if (!isKnownStream (manifest.stream))
        return fail (reason, "The manifest stream kind is unknown.");

    if (!codecMatchesStream (manifest.stream, manifest.codec))
        return fail (reason, "The manifest codec is not valid for its stream kind.");

    if (!validateAvMetadata (manifest.av, manifest.stream, reason))
        return false;

    if (manifest.encodedPayloadBytes == 0
        || manifest.encodedPayloadBytes > maximumPayloadBytesFor (manifest.stream))
        return fail (reason, "The manifest encoded payload size is outside the safety bound.");

    if (manifest.fragmentPayloadBytes == 0
        || manifest.fragmentPayloadBytes > kMaxFragmentPayloadBytes)
        return fail (reason, "The manifest fragment payload capacity is outside the safety bound.");

    if (manifest.fragmentCount == 0 || manifest.fragmentCount > kMaxFragmentsPerStream)
        return fail (reason, "The manifest fragment count is outside the safety bound.");

    if (manifest.fragmentCount
        != expectedFragmentCount (manifest.encodedPayloadBytes,
                                  manifest.fragmentPayloadBytes))
        return fail (reason, "The manifest fragment count is inconsistent with its payload.");

    return true;
}

bool validateManifestAgainstRoomClock (const IntervalStreamManifest& manifest,
                                       const RoomIntervalClock& clock,
                                       const std::int64_t maximumIntervalDurationMicros,
                                       const std::uint32_t maximumVideoFrames,
                                       std::string* reason)
{
    if (maximumIntervalDurationMicros <= 0 || maximumVideoFrames == 0)
        return fail (reason, "The receiver's interval resource limits are invalid.");

    if (! validateManifest (manifest, reason))
        return false;

    if (! clock.isValid() || manifest.av.timingRevision != clock.revision)
        return fail (reason, "The manifest timing revision is not owned by this room clock.");

    RoomIntervalBounds bounds;
    if (! roomIntervalBoundsAt48kHz (clock, manifest.av.intervalId, bounds))
        return fail (reason, "The manifest interval ID is outside the room clock's representable range.");

    const auto durationMicros = bounds.endRoomMicros - bounds.startRoomMicros;
    if (durationMicros <= 0 || durationMicros > maximumIntervalDurationMicros)
        return fail (reason, "The manifest interval exceeds this receiver's BPM/BPI duration limit.");

    if (manifest.av.roomEpochMicros != clock.roomEpochMicros
        || manifest.av.intervalStartRoomMicros != bounds.startRoomMicros)
    {
        return fail (reason, "The manifest room epoch or interval boundary disagrees with the authoritative clock.");
    }

    // A video manifest may repeat audio metadata and vice versa. Validate any
    // populated stream metadata rather than assuming those cross-stream fields
    // are zero, while still requiring the stream being carried to be exact.
    if (manifest.stream == StreamKind::audio || manifest.av.audioSampleCount != 0)
    {
        if (manifest.av.audioSampleRate != kIntervalTimelineSampleRate
            || manifest.av.audioSampleCount != bounds.samplesAt48kHz
            || manifest.av.audioCaptureStartRoomPtsMicros != bounds.startRoomMicros)
        {
            return fail (reason, "The manifest audio timeline does not match the exact 48 kHz room interval.");
        }
    }

    if (manifest.stream == StreamKind::video || manifest.av.videoFrameCount != 0)
    {
        if (manifest.av.videoCaptureStartRoomPtsMicros != bounds.startRoomMicros
            || manifest.av.videoCaptureEndRoomPtsMicros != bounds.endRoomMicros)
        {
            return fail (reason, "The manifest video capture range does not match the room interval boundary.");
        }

        const auto duration = static_cast<std::uint64_t> (durationMicros);
        const auto frameRate = static_cast<std::uint64_t> (manifest.av.videoFrameRate);
        if (frameRate == 0
            || duration > std::numeric_limits<std::uint64_t>::max() / frameRate)
        {
            return fail (reason, "The manifest video frame rate cannot be bounded safely.");
        }

        const auto rateProduct = duration * frameRate;
        const auto frameCeiling = rateProduct / 1'000'000u
                                + (rateProduct % 1'000'000u == 0 ? 0u : 1u);
        // One extra frame accommodates a source timestamp landing immediately
        // before the rounded end boundary. The hard presentation cap still
        // prevents a declared frame rate from becoming an unbounded workload.
        const auto frameLimitByRate = frameCeiling == std::numeric_limits<std::uint64_t>::max()
            ? frameCeiling : frameCeiling + 1u;
        const auto maximumAllowedFrames = std::min<std::uint64_t> (
            frameLimitByRate, maximumVideoFrames);
        if (manifest.av.videoFrameCount == 0
            || manifest.av.videoFrameCount > maximumAllowedFrames)
        {
            char detail[160];
            std::snprintf (detail, sizeof (detail),
                           "The manifest declares %u video frames but the %.3f s interval at %u fps allows at most %llu.",
                           manifest.av.videoFrameCount,
                           static_cast<double> (durationMicros) / 1'000'000.0,
                           manifest.av.videoFrameRate,
                           static_cast<unsigned long long> (maximumAllowedFrames));
            return fail (reason, detail);
        }
    }

    return true;
}

bool validateManifestAgainstPeerTiming (const IntervalStreamManifest& manifest,
                                        const double bpm,
                                        const std::uint32_t beatsPerInterval,
                                        const std::int64_t maximumIntervalDurationMicros,
                                        const std::uint32_t maximumVideoFrames,
                                        std::string* reason)
{
    RoomIntervalClock senderClock;
    senderClock.bpm = bpm;
    senderClock.beatsPerInterval = beatsPerInterval;
    senderClock.revision = manifest.av.timingRevision;
    senderClock.roomEpochMicros = manifest.av.roomEpochMicros;
    if (! senderClock.isValid())
        return fail (reason, "The manifest's sender timeline or the shared BPM/BPI is invalid.");

    const auto durationMicros = senderClock.intervalDurationSeconds() * 1'000'000.0;
    const auto offsetMicros = manifest.av.intervalStartRoomMicros - manifest.av.roomEpochMicros;
    if (! std::isfinite (durationMicros) || durationMicros <= 0.0 || offsetMicros < 0)
        return fail (reason, "The manifest interval boundary precedes its sender's epoch.");

    const auto steps = std::llround (static_cast<double> (offsetMicros) / durationMicros);
    if (steps < 0 || static_cast<std::uint64_t> (steps) > manifest.av.intervalId)
        return fail (reason, "The manifest interval ID is inconsistent with its sender's epoch.");

    senderClock.firstIntervalId = manifest.av.intervalId - static_cast<std::uint64_t> (steps);
    return validateManifestAgainstRoomClock (manifest, senderClock,
                                             maximumIntervalDurationMicros,
                                             maximumVideoFrames, reason);
}

bool serializeManifest (const IntervalStreamManifest& manifest,
                        std::vector<std::uint8_t>& wire,
                        std::string* reason)
{
    if (!validateManifest (manifest, reason))
        return false;

    std::vector<std::uint8_t> candidate (kManifestWireBytes, 0);
    const auto output = std::span<std::uint8_t> (candidate);
    std::copy (kManifestMagic.begin(), kManifestMagic.end(), candidate.begin());
    writeU16 (output, 4, kWireVersion);
    writeU16 (output, 6, static_cast<std::uint16_t> (kManifestWireBytes));
    candidate[8] = static_cast<std::uint8_t> (manifest.stream);
    candidate[9] = static_cast<std::uint8_t> (manifest.codec);
    // v1 intentionally left these six bytes reserved. The established fixed
    // manifest size remains unchanged: use them for H.264 media type data so
    // older readers can still parse the framing fields they understand.
    writeU16 (output, 10, static_cast<std::uint16_t> (manifest.av.videoFrameRate));

    writeU64 (output, 12, manifest.av.intervalId);
    writeI64 (output, 20, manifest.av.intervalStartRoomMicros);
    writeI64 (output, 28, manifest.av.roomEpochMicros);
    writeU64 (output, 36, manifest.av.timingRevision);
    writeU32 (output, 44, manifest.av.audioSampleRate);
    writeU32 (output, 48, manifest.av.audioSampleCount);
    writeI64 (output, 52, manifest.av.audioCaptureStartRoomPtsMicros);
    writeU32 (output, 60, manifest.av.videoFrameCount);
    writeI64 (output, 64, manifest.av.videoCaptureStartRoomPtsMicros);
    writeI64 (output, 72, manifest.av.videoCaptureEndRoomPtsMicros);
    writeU32 (output, 80, manifest.encodedPayloadBytes);
    writeU32 (output, 84, manifest.fragmentPayloadBytes);
    writeU32 (output, 88, manifest.fragmentCount);
    writeU16 (output, 92, static_cast<std::uint16_t> (manifest.av.videoWidth));
    writeU16 (output, 94, static_cast<std::uint16_t> (manifest.av.videoHeight));
    writeU32 (output, kManifestChecksumOffset,
               crc32 (std::span<const std::uint8_t> (candidate.data(),
                                                     kManifestChecksumOffset)));

    wire = std::move (candidate);
    return true;
}

bool deserializeManifest (std::span<const std::uint8_t> wire,
                          IntervalStreamManifest& manifest,
                          std::string* reason)
{
    if (wire.size() != kManifestWireBytes)
        return fail (reason, "The manifest has an unexpected byte length.");

    if (!matchesMagic (wire, kManifestMagic))
        return fail (reason, "The manifest magic is invalid.");

    if (readU16 (wire, 4) != kWireVersion
        || readU16 (wire, 6) != kManifestWireBytes)
        return fail (reason, "The manifest wire version is unsupported.");

    if (crc32 (wire.first (kManifestChecksumOffset))
        != readU32 (wire, kManifestChecksumOffset))
        return fail (reason, "The manifest checksum does not match.");

    IntervalStreamManifest candidate;
    candidate.stream = static_cast<StreamKind> (wire[8]);
    candidate.codec = static_cast<CodecKind> (wire[9]);
    candidate.av.intervalId = readU64 (wire, 12);
    candidate.av.intervalStartRoomMicros = readI64 (wire, 20);
    candidate.av.roomEpochMicros = readI64 (wire, 28);
    candidate.av.timingRevision = readU64 (wire, 36);
    candidate.av.audioSampleRate = readU32 (wire, 44);
    candidate.av.audioSampleCount = readU32 (wire, 48);
    candidate.av.audioCaptureStartRoomPtsMicros = readI64 (wire, 52);
    candidate.av.videoFrameCount = readU32 (wire, 60);
    candidate.av.videoCaptureStartRoomPtsMicros = readI64 (wire, 64);
    candidate.av.videoCaptureEndRoomPtsMicros = readI64 (wire, 72);
    candidate.av.videoFrameRate = readU16 (wire, 10);
    candidate.av.videoWidth = readU16 (wire, 92);
    candidate.av.videoHeight = readU16 (wire, 94);
    candidate.encodedPayloadBytes = readU32 (wire, 80);
    candidate.fragmentPayloadBytes = readU32 (wire, 84);
    candidate.fragmentCount = readU32 (wire, 88);

    // Pre-format manifests were emitted with all three reserved values set
    // to zero. Normalise that exact legacy form to the former documented
    // default, but leave partially populated/malformed combinations to the
    // normal bounded metadata validation below.
    if (candidate.stream == StreamKind::video
        && candidate.av.videoFrameCount != 0
        && candidate.av.videoFrameRate == 0
        && candidate.av.videoWidth == 0
        && candidate.av.videoHeight == 0)
    {
        candidate.av.videoFrameRate = kLegacyDefaultVideoFrameRate;
        candidate.av.videoWidth = kLegacyDefaultVideoWidth;
        candidate.av.videoHeight = kLegacyDefaultVideoHeight;
    }

    if (!validateManifest (candidate, reason))
        return false;

    manifest = candidate;
    return true;
}

bool manifestFingerprint (const IntervalStreamManifest& manifest,
                          std::uint32_t& fingerprint,
                          std::string* reason)
{
    std::vector<std::uint8_t> wire;
    if (!serializeManifest (manifest, wire, reason))
        return false;

    fingerprint = crc32 (wire);
    return true;
}

bool serializeFragment (const FragmentHeader& header,
                        std::span<const std::uint8_t> payload,
                        std::vector<std::uint8_t>& wire,
                        std::string* reason)
{
    if (!validateFragmentHeader (header, payload.size(), reason))
        return false;

    std::vector<std::uint8_t> candidate (kFragmentHeaderWireBytes + payload.size(), 0);
    const auto output = std::span<std::uint8_t> (candidate);
    std::copy (kFragmentMagic.begin(), kFragmentMagic.end(), candidate.begin());
    writeU16 (output, 4, kWireVersion);
    writeU16 (output, 6, static_cast<std::uint16_t> (kFragmentHeaderWireBytes));
    candidate[8] = static_cast<std::uint8_t> (header.stream);
    candidate[9] = static_cast<std::uint8_t> (header.codec);
    writeU16 (output, 10, 0);
    writeU64 (output, 12, header.intervalId);
    writeU64 (output, 20, header.timingRevision);
    writeU32 (output, 28, header.manifestFingerprint);
    writeU32 (output, 32, header.fragmentIndex);
    writeU32 (output, 36, header.fragmentCount);
    writeU32 (output, 40, header.totalPayloadBytes);
    writeU32 (output, 44, header.fragmentPayloadBytes);
    writeU32 (output, 48, header.payloadBytes);
    writeU32 (output, kFragmentPayloadChecksumOffset, crc32 (payload));
    std::copy (payload.begin(), payload.end(), candidate.begin() + kFragmentHeaderWireBytes);

    wire = std::move (candidate);
    return true;
}

bool deserializeFragment (std::span<const std::uint8_t> wire,
                          DecodedFragment& fragment,
                          std::string* reason)
{
    if (wire.size() < kFragmentHeaderWireBytes)
        return fail (reason, "The fragment is shorter than its fixed header.");

    if (!matchesMagic (wire, kFragmentMagic))
        return fail (reason, "The fragment magic is invalid.");

    if (readU16 (wire, 4) != kWireVersion
        || readU16 (wire, 6) != kFragmentHeaderWireBytes)
        return fail (reason, "The fragment wire version is unsupported.");

    if (readU16 (wire, 10) != 0)
        return fail (reason, "The fragment contains unsupported v1 flags.");

    FragmentHeader header;
    header.stream = static_cast<StreamKind> (wire[8]);
    header.codec = static_cast<CodecKind> (wire[9]);
    header.intervalId = readU64 (wire, 12);
    header.timingRevision = readU64 (wire, 20);
    header.manifestFingerprint = readU32 (wire, 28);
    header.fragmentIndex = readU32 (wire, 32);
    header.fragmentCount = readU32 (wire, 36);
    header.totalPayloadBytes = readU32 (wire, 40);
    header.fragmentPayloadBytes = readU32 (wire, 44);
    header.payloadBytes = readU32 (wire, 48);

    const auto payload = wire.subspan (kFragmentHeaderWireBytes);
    if (!validateFragmentHeader (header, payload.size(), reason))
        return false;

    if (crc32 (payload) != readU32 (wire, kFragmentPayloadChecksumOffset))
        return fail (reason, "The fragment payload checksum does not match.");

    DecodedFragment candidate;
    candidate.header = header;
    candidate.payload.assign (payload.begin(), payload.end());
    fragment = std::move (candidate);
    return true;
}

bool makeFragments (const IntervalStreamManifest& manifest,
                    std::span<const std::uint8_t> encodedPayload,
                    std::vector<OutboundFragment>& fragments,
                    std::string* reason)
{
    if (!validateManifest (manifest, reason))
        return false;

    if (encodedPayload.size() != manifest.encodedPayloadBytes)
        return fail (reason, "The encoded payload length does not match the manifest.");

    std::uint32_t fingerprint = 0;
    if (!manifestFingerprint (manifest, fingerprint, reason))
        return false;

    std::vector<OutboundFragment> candidate;
    candidate.reserve (manifest.fragmentCount);

    for (std::uint32_t index = 0; index < manifest.fragmentCount; ++index)
    {
        const auto offset = static_cast<std::size_t> (index)
                          * static_cast<std::size_t> (manifest.fragmentPayloadBytes);
        const auto remaining = encodedPayload.size() - offset;
        const auto payloadBytes = std::min<std::size_t> (remaining,
                                                         manifest.fragmentPayloadBytes);

        FragmentHeader header;
        header.stream = manifest.stream;
        header.codec = manifest.codec;
        header.intervalId = manifest.av.intervalId;
        header.timingRevision = manifest.av.timingRevision;
        header.manifestFingerprint = fingerprint;
        header.fragmentIndex = index;
        header.fragmentCount = manifest.fragmentCount;
        header.totalPayloadBytes = manifest.encodedPayloadBytes;
        header.fragmentPayloadBytes = manifest.fragmentPayloadBytes;
        header.payloadBytes = static_cast<std::uint32_t> (payloadBytes);

        OutboundFragment outbound;
        outbound.stream = manifest.stream;
        outbound.intervalId = manifest.av.intervalId;
        outbound.timingRevision = manifest.av.timingRevision;
        outbound.fragmentIndex = index;
        if (!serializeFragment (header, encodedPayload.subspan (offset, payloadBytes),
                                outbound.wireBytes, reason))
            return false;

        candidate.push_back (std::move (outbound));
    }

    fragments = std::move (candidate);
    return true;
}

void orderForTransmission (std::vector<OutboundFragment>& fragments)
{
    std::stable_sort (fragments.begin(), fragments.end(),
                      [] (const OutboundFragment& left, const OutboundFragment& right)
                      {
                          return priorityFor (left.stream) < priorityFor (right.stream);
                      });
}

IntervalReassembler::IntervalReassembler (ReassemblyLimits limits)
    : limits_ (limits)
{
    limits_.maxActiveStreams = std::max<std::size_t> (limits_.maxActiveStreams, 1);
    limits_.maxBufferedBytes = std::max<std::size_t> (limits_.maxBufferedBytes, 1);
    limits_.staleAfterMicros = std::max<std::int64_t> (limits_.staleAfterMicros, 1);
}

bool IntervalReassembler::ReassemblyKey::operator== (const ReassemblyKey& other) const noexcept
{
    return peerId == other.peerId
        && intervalId == other.intervalId
        && timingRevision == other.timingRevision
        && stream == other.stream;
}

std::size_t IntervalReassembler::ReassemblyKeyHash::operator() (const ReassemblyKey& key) const noexcept
{
    const auto combine = [] (std::size_t seed, std::size_t value)
    {
        return seed ^ (value + 0x9e3779b9u + (seed << 6u) + (seed >> 2u));
    };

    auto seed = std::hash<std::string> {} (key.peerId);
    seed = combine (seed, std::hash<std::uint64_t> {} (key.intervalId));
    seed = combine (seed, std::hash<std::uint64_t> {} (key.timingRevision));
    return combine (seed, std::hash<std::uint8_t> {} (static_cast<std::uint8_t> (key.stream)));
}

bool IntervalReassembler::isPeerIdValid (std::string_view peerId, std::string* reason)
{
    if (peerId.empty() || peerId.size() > kMaximumPeerIdBytes)
        return fail (reason, "The peer id is empty or exceeds the transport safety bound.");

    for (const auto character : peerId)
    {
        const auto byte = static_cast<unsigned char> (character);
        if (byte < 0x20u || byte == 0x7fu)
            return fail (reason, "The peer id contains a control character.");
    }

    return true;
}

IntervalReassembler::ReassemblyKey IntervalReassembler::makeKey (
    std::string_view peerId,
    std::uint64_t intervalId,
    std::uint64_t timingRevision,
    StreamKind stream)
{
    ReassemblyKey key;
    key.peerId = peerId;
    key.intervalId = intervalId;
    key.timingRevision = timingRevision;
    key.stream = stream;
    return key;
}

bool IntervalReassembler::hasExpired (const InflightAssembly& assembly,
                                      std::int64_t nowMonotonicMicros) const noexcept
{
    if (nowMonotonicMicros >= assembly.deadlineMonotonicMicros)
        return true;

    return nowMonotonicMicros >= assembly.lastUpdatedMonotonicMicros
        && nowMonotonicMicros - assembly.lastUpdatedMonotonicMicros
             > limits_.staleAfterMicros;
}

void IntervalReassembler::eraseAssembly (
    std::unordered_map<ReassemblyKey, InflightAssembly, ReassemblyKeyHash>::iterator iterator)
{
    if (iterator == assemblies_.end())
        return;

    const auto receivedBytes = iterator->second.receivedBytes;
    bufferedBytes_ = receivedBytes > bufferedBytes_ ? 0 : bufferedBytes_ - receivedBytes;
    assemblies_.erase (iterator);
}

ReassemblyStatus IntervalReassembler::registerManifest (
    std::string_view peerId,
    const IntervalStreamManifest& manifest,
    std::int64_t nowMonotonicMicros,
    std::int64_t deadlineMonotonicMicros,
    std::string* reason)
{
    if (!isPeerIdValid (peerId, reason)
        || !validateManifest (manifest, reason))
        return ReassemblyStatus::rejected;

    if (deadlineMonotonicMicros <= nowMonotonicMicros)
    {
        fail (reason, "The manifest deadline must be in the future.");
        return ReassemblyStatus::rejected;
    }

    if (manifest.encodedPayloadBytes > limits_.maxBufferedBytes)
    {
        fail (reason, "The manifest cannot fit within this reassembler's buffer budget.");
        return ReassemblyStatus::rejected;
    }

    std::uint32_t fingerprint = 0;
    if (!manifestFingerprint (manifest, fingerprint, reason))
        return ReassemblyStatus::rejected;

    (void) evictExpired (nowMonotonicMicros);
    const auto key = makeKey (peerId, manifest.av.intervalId,
                              manifest.av.timingRevision, manifest.stream);
    if (const auto existing = assemblies_.find (key); existing != assemblies_.end())
    {
        if (existing->second.fingerprint != fingerprint)
        {
            fail (reason, "A conflicting manifest already exists for this peer and interval.");
            return ReassemblyStatus::rejected;
        }

        existing->second.deadlineMonotonicMicros = deadlineMonotonicMicros;
        existing->second.lastUpdatedMonotonicMicros
            = std::max (existing->second.lastUpdatedMonotonicMicros, nowMonotonicMicros);
        return ReassemblyStatus::duplicate;
    }

    if (assemblies_.size() >= limits_.maxActiveStreams)
    {
        fail (reason, "The reassembler has reached its active stream limit.");
        return ReassemblyStatus::rejected;
    }

    InflightAssembly assembly;
    assembly.manifest = manifest;
    assembly.fingerprint = fingerprint;
    assembly.deadlineMonotonicMicros = deadlineMonotonicMicros;
    assembly.lastUpdatedMonotonicMicros = nowMonotonicMicros;
    assembly.fragments.resize (manifest.fragmentCount);
    assemblies_.emplace (key, std::move (assembly));
    return ReassemblyStatus::accepted;
}

ReassemblyResult IntervalReassembler::submitFragment (
    std::string_view peerId,
    std::span<const std::uint8_t> wire,
    std::int64_t nowMonotonicMicros)
{
    std::string reason;
    if (!isPeerIdValid (peerId, &reason))
        return rejectedResult (std::move (reason));

    DecodedFragment fragment;
    if (!deserializeFragment (wire, fragment, &reason))
        return rejectedResult (std::move (reason));

    const auto key = makeKey (peerId, fragment.header.intervalId,
                              fragment.header.timingRevision, fragment.header.stream);
    const auto iterator = assemblies_.find (key);
    if (iterator == assemblies_.end())
        return rejectedResult ("No matching manifest is registered for this fragment.");

    if (hasExpired (iterator->second, nowMonotonicMicros))
    {
        eraseAssembly (iterator);
        ReassemblyResult result;
        result.status = ReassemblyStatus::expired;
        result.detail = "The interval fragment arrived after its assembly deadline.";
        return result;
    }

    auto& assembly = iterator->second;
    const auto& header = fragment.header;
    if (header.codec != assembly.manifest.codec
        || header.manifestFingerprint != assembly.fingerprint
        || header.fragmentCount != assembly.manifest.fragmentCount
        || header.totalPayloadBytes != assembly.manifest.encodedPayloadBytes
        || header.fragmentPayloadBytes != assembly.manifest.fragmentPayloadBytes)
        return rejectedResult ("The fragment does not match its registered manifest.");

    auto& slot = assembly.fragments[header.fragmentIndex];
    if (!slot.empty())
    {
        ReassemblyResult result;
        if (slot == fragment.payload)
        {
            result.status = ReassemblyStatus::duplicate;
            result.detail = "A duplicate fragment was ignored.";
        }
        else
        {
            result.status = ReassemblyStatus::rejected;
            result.detail = "A duplicate fragment conflicts with the bytes already received.";
        }

        return result;
    }

    const auto payloadBytes = fragment.payload.size();
    if (payloadBytes > limits_.maxBufferedBytes - bufferedBytes_)
        return rejectedResult ("The reassembler buffer budget would be exceeded.");

    slot = std::move (fragment.payload);
    assembly.receivedBytes += payloadBytes;
    ++assembly.receivedFragmentCount;
    bufferedBytes_ += payloadBytes;
    assembly.lastUpdatedMonotonicMicros
        = std::max (assembly.lastUpdatedMonotonicMicros, nowMonotonicMicros);

    if (assembly.receivedFragmentCount != assembly.manifest.fragmentCount)
    {
        ReassemblyResult result;
        result.status = ReassemblyStatus::accepted;
        return result;
    }

    if (assembly.receivedBytes != assembly.manifest.encodedPayloadBytes)
    {
        eraseAssembly (iterator);
        return rejectedResult ("The completed fragment set does not match its declared payload size.");
    }

    CompletedIntervalStream completed;
    completed.peerId = key.peerId;
    completed.manifest = assembly.manifest;
    completed.encodedPayload.reserve (assembly.manifest.encodedPayloadBytes);
    for (const auto& part : assembly.fragments)
        completed.encodedPayload.insert (completed.encodedPayload.end(), part.begin(), part.end());

    eraseAssembly (iterator);
    ReassemblyResult result;
    result.status = ReassemblyStatus::completed;
    result.completed = std::move (completed);
    return result;
}

std::size_t IntervalReassembler::evictExpired (std::int64_t nowMonotonicMicros)
{
    std::size_t evicted = 0;
    auto iterator = assemblies_.begin();
    while (iterator != assemblies_.end())
    {
        if (!hasExpired (iterator->second, nowMonotonicMicros))
        {
            ++iterator;
            continue;
        }

        const auto receivedBytes = iterator->second.receivedBytes;
        bufferedBytes_ = receivedBytes > bufferedBytes_ ? 0 : bufferedBytes_ - receivedBytes;
        iterator = assemblies_.erase (iterator);
        ++evicted;
    }

    return evicted;
}

std::size_t IntervalReassembler::activeStreams() const noexcept
{
    return assemblies_.size();
}

std::size_t IntervalReassembler::bufferedBytes() const noexcept
{
    return bufferedBytes_;
}

} // namespace ninjam::transport
