#include "AvIntervalPayload.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <utility>

namespace ninjam::transport
{
namespace
{

constexpr std::array<std::uint8_t, 4> kAudioMagic { 'N', 'J', 'A', 'U' };
constexpr std::array<std::uint8_t, 4> kVideoMagic { 'N', 'J', 'V', 'U' };

constexpr std::uint8_t kAudioFlagIndependentlyDecodable = 1u << 0u;
constexpr std::uint8_t kKnownAudioFlags = kAudioFlagIndependentlyDecodable;
constexpr std::uint32_t kVideoFlagIndependentlyDecodable = 1u << 0u;
constexpr std::uint32_t kKnownVideoFlags = kVideoFlagIndependentlyDecodable;
constexpr std::uint32_t kAccessUnitFlagRandomAccess = 1u << 0u;
constexpr std::uint32_t kKnownAccessUnitFlags = kAccessUnitFlagRandomAccess;

constexpr std::size_t kAudioChannelsOffset = 8;
constexpr std::size_t kAudioFlagsOffset = 9;
constexpr std::size_t kAudioSamplesPerPacketOffset = 10;
constexpr std::size_t kAudioPacketCountOffset = 12;
constexpr std::size_t kAudioValidSamplesOffset = 16;
constexpr std::size_t kAudioPreSkipOffset = 20;
constexpr std::size_t kAudioLengthTableBytesOffset = 24;
constexpr std::size_t kAudioPacketDataBytesOffset = 28;

constexpr std::size_t kVideoFlagsOffset = 8;
constexpr std::size_t kVideoAccessUnitCountOffset = 12;
constexpr std::size_t kVideoCodecConfigBytesOffset = 16;
constexpr std::size_t kVideoTableBytesOffset = 20;
constexpr std::size_t kVideoDataBytesOffset = 24;
constexpr std::size_t kVideoReserved32Offset = 28;
constexpr std::size_t kVideoReserved64Offset = 32;

constexpr std::size_t kAccessUnitPtsOffset = 0;
constexpr std::size_t kAccessUnitDurationOffset = 8;
constexpr std::size_t kAccessUnitByteLengthOffset = 12;
constexpr std::size_t kAccessUnitFlagsOffset = 16;
constexpr std::size_t kAccessUnitReservedOffset = 20;

bool fail (std::string* reason, const char* message)
{
    if (reason != nullptr)
        *reason = message;

    return false;
}

bool checkedAdd (std::size_t left, std::size_t right, std::size_t& result) noexcept
{
    if (left > std::numeric_limits<std::size_t>::max() - right)
        return false;

    result = left + right;
    return true;
}

bool checkedMultiply (std::size_t left, std::size_t right, std::size_t& result) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left)
        return false;

    result = left * right;
    return true;
}

bool checkedAddU64 (std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept
{
    if (left > std::numeric_limits<std::uint64_t>::max() - right)
        return false;

    result = left + right;
    return true;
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
    std::uint32_t result = 0;
    for (std::size_t index = 0; index < sizeof (result); ++index)
        result |= static_cast<std::uint32_t> (wire[offset + index]) << (index * 8u);

    return result;
}

[[nodiscard]] std::uint64_t readU64 (std::span<const std::uint8_t> wire,
                                      std::size_t offset) noexcept
{
    std::uint64_t result = 0;
    for (std::size_t index = 0; index < sizeof (result); ++index)
        result |= static_cast<std::uint64_t> (wire[offset + index]) << (index * 8u);

    return result;
}

[[nodiscard]] std::int64_t readI64 (std::span<const std::uint8_t> wire,
                                    std::size_t offset) noexcept
{
    return std::bit_cast<std::int64_t> (readU64 (wire, offset));
}

template <std::size_t Size>
[[nodiscard]] bool matchesMagic (std::span<const std::uint8_t> wire,
                                 const std::array<std::uint8_t, Size>& magic) noexcept
{
    return wire.size() >= magic.size()
        && std::equal (magic.begin(), magic.end(), wire.begin());
}

bool validateAudioManifest (const IntervalStreamManifest& manifest, std::string* reason)
{
    if (!validateManifest (manifest, reason))
        return false;

    if (manifest.stream != StreamKind::audio || manifest.codec != CodecKind::opus)
        return fail (reason, "The inner audio payload requires an Opus audio manifest.");

    if (manifest.av.audioSampleRate != 48'000 || manifest.av.audioSampleCount == 0
        || manifest.av.audioCaptureStartRoomPtsMicros < manifest.av.intervalStartRoomMicros)
        return fail (reason, "The Opus manifest does not describe a valid 48 kHz interval.");

    return true;
}

bool validateVideoManifest (const IntervalStreamManifest& manifest, std::string* reason)
{
    if (!validateManifest (manifest, reason))
        return false;

    if (manifest.stream != StreamKind::video
        || (manifest.codec != CodecKind::h264 && manifest.codec != CodecKind::vp8))
        return fail (reason, "The inner video payload requires an H.264 or VP8 video manifest.");

    if (manifest.av.videoFrameCount == 0
        || manifest.av.videoCaptureStartRoomPtsMicros < manifest.av.intervalStartRoomMicros
        || manifest.av.videoCaptureEndRoomPtsMicros < manifest.av.videoCaptureStartRoomPtsMicros)
        return fail (reason, "The H.264 manifest does not describe a valid video interval.");

    return true;
}

bool hasAnnexBParameterSets (std::span<const std::uint8_t> bytes) noexcept
{
    bool hasSps = false;
    bool hasPps = false;
    std::size_t position = 0;

    while (position + 3 < bytes.size())
    {
        std::size_t startCodeBytes = 0;
        if (bytes[position] == 0 && bytes[position + 1] == 0 && bytes[position + 2] == 1)
            startCodeBytes = 3;
        else if (position + 4 < bytes.size() && bytes[position] == 0 && bytes[position + 1] == 0
                 && bytes[position + 2] == 0 && bytes[position + 3] == 1)
            startCodeBytes = 4;

        if (startCodeBytes == 0)
        {
            ++position;
            continue;
        }

        const auto nalOffset = position + startCodeBytes;
        if (nalOffset < bytes.size())
        {
            const auto nalType = static_cast<std::uint8_t> (bytes[nalOffset] & 0x1fu);
            hasSps = hasSps || nalType == 7u;
            hasPps = hasPps || nalType == 8u;
            if (hasSps && hasPps)
                return true;
        }

        position = nalOffset;
    }

    return false;
}

bool validateAudioInput (const AudioIntervalPayload& payload,
                         std::size_t& packetDataBytes,
                         std::size_t& lengthTableBytes,
                         std::size_t& totalWireBytes,
                         std::string* reason)
{
    if (payload.channels != 1 && payload.channels != 2)
        return fail (reason, "The audio interval payload must be mono or stereo.");

    if (payload.validSamplesPerChannel == 0)
        return fail (reason, "The audio interval payload has no valid samples.");

    if (payload.packets.empty() || payload.packets.size() > kMaximumAudioPacketsPerInterval)
        return fail (reason, "The audio interval packet count is outside the safety bound.");

    if (!checkedMultiply (payload.packets.size(), sizeof (std::uint16_t), lengthTableBytes))
        return fail (reason, "The audio interval length table overflows its size.");

    packetDataBytes = 0;
    for (const auto& packet : payload.packets)
    {
        if (packet.bytes.empty() || packet.bytes.data() == nullptr
            || packet.bytes.size() > kMaximumOpusPacketBytes)
            return fail (reason, "An Opus packet is empty or exceeds its safety bound.");

        std::size_t nextTotal = 0;
        if (!checkedAdd (packetDataBytes, packet.bytes.size(), nextTotal))
            return fail (reason, "The audio interval packet data overflows its size.");
        packetDataBytes = nextTotal;
    }

    std::size_t headerAndTableBytes = 0;
    if (!checkedAdd (kAudioIntervalPayloadHeaderBytes, lengthTableBytes, headerAndTableBytes)
        || !checkedAdd (headerAndTableBytes, packetDataBytes, totalWireBytes)
        || totalWireBytes > kMaxAudioEncodedBytes
        || totalWireBytes > std::numeric_limits<std::uint32_t>::max())
        return fail (reason, "The audio interval payload exceeds the transport safety bound.");

    const auto decodedSamples = static_cast<std::uint64_t> (payload.preSkipSamples)
                              + static_cast<std::uint64_t> (payload.validSamplesPerChannel);
    const auto expectedPackets = (decodedSamples + kOpusSamplesPerPacket - 1u)
                               / kOpusSamplesPerPacket;
    if (expectedPackets == 0 || expectedPackets != payload.packets.size())
        return fail (reason, "The Opus packet count does not cover pre-skip and valid samples.");

    return true;
}

bool validateVideoInput (const VideoIntervalPayload& payload,
                         std::size_t& accessUnitDataBytes,
                         std::size_t& accessUnitTableBytes,
                         std::size_t& totalWireBytes,
                         std::string* reason)
{
    if (payload.accessUnits.empty()
        || payload.accessUnits.size() > kMaximumVideoAccessUnitsPerInterval)
        return fail (reason, "The video interval access-unit count is outside the safety bound.");

    if (payload.codecConfig.size() > kMaximumVideoCodecConfigBytes
        || (payload.codecConfig.empty() && payload.independentlyDecodable
            && !hasAnnexBParameterSets (payload.accessUnits.front().bytes)))
        return fail (reason, "An independently decodable H.264 interval needs codec config or Annex-B SPS/PPS.");

    if (payload.independentlyDecodable && !payload.accessUnits.front().randomAccess)
        return fail (reason, "An independently decodable H.264 interval must begin with a random-access frame.");

    if (!checkedMultiply (payload.accessUnits.size(), kVideoAccessUnitTableEntryBytes,
                          accessUnitTableBytes))
        return fail (reason, "The video access-unit table overflows its size.");

    accessUnitDataBytes = 0;
    auto previousPts = std::int64_t { -1 };
    for (const auto& accessUnit : payload.accessUnits)
    {
        if (accessUnit.ptsDeltaMicros < 0 || accessUnit.durationMicros == 0
            || accessUnit.bytes.empty() || accessUnit.bytes.data() == nullptr)
            return fail (reason, "A video access unit has invalid timing or bytes.");

        if (previousPts > accessUnit.ptsDeltaMicros)
            return fail (reason, "Video access-unit PTS values are not monotonic.");
        previousPts = accessUnit.ptsDeltaMicros;

        std::uint64_t relativeEnd = 0;
        if (!checkedAddU64 (static_cast<std::uint64_t> (accessUnit.ptsDeltaMicros),
                            accessUnit.durationMicros, relativeEnd))
            return fail (reason, "A video access-unit PTS and duration overflow.");

        std::size_t nextTotal = 0;
        if (!checkedAdd (accessUnitDataBytes, accessUnit.bytes.size(), nextTotal))
            return fail (reason, "The video access-unit data overflows its size.");
        accessUnitDataBytes = nextTotal;
    }

    std::size_t headerAndConfigBytes = 0;
    std::size_t headerConfigAndTableBytes = 0;
    if (!checkedAdd (kVideoIntervalPayloadHeaderBytes, payload.codecConfig.size(), headerAndConfigBytes)
        || !checkedAdd (headerAndConfigBytes, accessUnitTableBytes, headerConfigAndTableBytes)
        || !checkedAdd (headerConfigAndTableBytes, accessUnitDataBytes, totalWireBytes)
        || totalWireBytes > kMaxVideoEncodedBytes
        || totalWireBytes > std::numeric_limits<std::uint32_t>::max())
        return fail (reason, "The video interval payload exceeds the transport safety bound.");

    return true;
}

bool validateWireLength (std::span<const std::uint8_t> wire,
                         const IntervalStreamManifest& manifest,
                         std::string* reason)
{
    if (wire.size() != manifest.encodedPayloadBytes)
        return fail (reason, "The inner payload length does not match its manifest.");

    return true;
}

} // namespace

bool audioPacketAt (const AudioIntervalPayloadView& payload,
                    std::uint32_t packetIndex,
                    std::span<const std::uint8_t>& packet) noexcept
{
    packet = {};
    if (packetIndex >= payload.packetCount
        || payload.packetLengthTable.size()
               != static_cast<std::size_t> (payload.packetCount) * sizeof (std::uint16_t))
        return false;

    std::size_t dataOffset = 0;
    for (std::uint32_t index = 0; index <= packetIndex; ++index)
    {
        const auto packetBytes = readU16 (payload.packetLengthTable,
                                          static_cast<std::size_t> (index) * sizeof (std::uint16_t));
        if (packetBytes == 0 || dataOffset > payload.packetData.size()
            || packetBytes > payload.packetData.size() - dataOffset)
            return false;

        if (index == packetIndex)
        {
            packet = payload.packetData.subspan (dataOffset, packetBytes);
            return true;
        }

        dataOffset += packetBytes;
    }

    return false;
}

bool serializeAudioIntervalPayload (const AudioIntervalPayload& payload,
                                    std::vector<std::uint8_t>& wire,
                                    std::string* reason)
{
    std::size_t packetDataBytes = 0;
    std::size_t lengthTableBytes = 0;
    std::size_t totalWireBytes = 0;
    if (!validateAudioInput (payload, packetDataBytes, lengthTableBytes, totalWireBytes, reason))
        return false;

    std::vector<std::uint8_t> candidate (totalWireBytes, 0);
    std::copy (kAudioMagic.begin(), kAudioMagic.end(), candidate.begin());
    writeU16 (candidate, 4, kIntervalPayloadWireVersion);
    writeU16 (candidate, 6, static_cast<std::uint16_t> (kAudioIntervalPayloadHeaderBytes));
    candidate[kAudioChannelsOffset] = payload.channels;
    candidate[kAudioFlagsOffset] = payload.independentlyDecodable
        ? kAudioFlagIndependentlyDecodable : 0;
    writeU16 (candidate, kAudioSamplesPerPacketOffset, kOpusSamplesPerPacket);
    writeU32 (candidate, kAudioPacketCountOffset,
              static_cast<std::uint32_t> (payload.packets.size()));
    writeU32 (candidate, kAudioValidSamplesOffset, payload.validSamplesPerChannel);
    writeU32 (candidate, kAudioPreSkipOffset, payload.preSkipSamples);
    writeU32 (candidate, kAudioLengthTableBytesOffset,
              static_cast<std::uint32_t> (lengthTableBytes));
    writeU32 (candidate, kAudioPacketDataBytesOffset,
              static_cast<std::uint32_t> (packetDataBytes));

    auto dataOffset = kAudioIntervalPayloadHeaderBytes + lengthTableBytes;
    for (std::size_t index = 0; index < payload.packets.size(); ++index)
    {
        const auto& packet = payload.packets[index].bytes;
        writeU16 (candidate, kAudioIntervalPayloadHeaderBytes + index * sizeof (std::uint16_t),
                  static_cast<std::uint16_t> (packet.size()));
        std::copy (packet.begin(), packet.end(), candidate.begin() + static_cast<std::ptrdiff_t> (dataOffset));
        dataOffset += packet.size();
    }

    wire = std::move (candidate);
    return true;
}

bool parseAudioIntervalPayload (std::span<const std::uint8_t> wire,
                                const IntervalStreamManifest& manifest,
                                AudioIntervalPayloadView& payload,
                                std::string* reason)
{
    payload = {};
    if (!validateAudioManifest (manifest, reason) || !validateWireLength (wire, manifest, reason))
        return false;

    if (wire.size() < kAudioIntervalPayloadHeaderBytes || !matchesMagic (wire, kAudioMagic)
        || readU16 (wire, 4) != kIntervalPayloadWireVersion
        || readU16 (wire, 6) != kAudioIntervalPayloadHeaderBytes)
        return fail (reason, "The audio interval payload header is invalid.");

    const auto channels = wire[kAudioChannelsOffset];
    const auto flags = wire[kAudioFlagsOffset];
    const auto samplesPerPacket = readU16 (wire, kAudioSamplesPerPacketOffset);
    const auto packetCount = readU32 (wire, kAudioPacketCountOffset);
    const auto validSamples = readU32 (wire, kAudioValidSamplesOffset);
    const auto preSkipSamples = readU32 (wire, kAudioPreSkipOffset);
    const auto lengthTableBytes = readU32 (wire, kAudioLengthTableBytesOffset);
    const auto packetDataBytes = readU32 (wire, kAudioPacketDataBytesOffset);

    if ((channels != 1 && channels != 2) || (flags & ~kKnownAudioFlags) != 0
        || samplesPerPacket != kOpusSamplesPerPacket || packetCount == 0
        || packetCount > kMaximumAudioPacketsPerInterval || validSamples == 0
        || validSamples != manifest.av.audioSampleCount)
        return fail (reason, "The audio interval payload metadata conflicts with its manifest.");

    std::size_t expectedLengthTableBytes = 0;
    if (!checkedMultiply (packetCount, sizeof (std::uint16_t), expectedLengthTableBytes)
        || lengthTableBytes != expectedLengthTableBytes)
        return fail (reason, "The audio packet-length table is malformed.");

    std::size_t headerAndTableBytes = 0;
    std::size_t expectedWireBytes = 0;
    if (!checkedAdd (kAudioIntervalPayloadHeaderBytes, lengthTableBytes, headerAndTableBytes)
        || !checkedAdd (headerAndTableBytes, packetDataBytes, expectedWireBytes)
        || expectedWireBytes != wire.size()
        || expectedWireBytes > kMaxAudioEncodedBytes)
        return fail (reason, "The audio interval payload lengths are inconsistent.");

    std::size_t observedPacketDataBytes = 0;
    for (std::uint32_t index = 0; index < packetCount; ++index)
    {
        const auto packetBytes = readU16 (wire,
                                          kAudioIntervalPayloadHeaderBytes
                                              + static_cast<std::size_t> (index) * sizeof (std::uint16_t));
        if (packetBytes == 0 || packetBytes > kMaximumOpusPacketBytes
            || !checkedAdd (observedPacketDataBytes, packetBytes, observedPacketDataBytes))
            return fail (reason, "The audio packet-length table contains an invalid Opus packet.");
    }

    if (observedPacketDataBytes != packetDataBytes)
        return fail (reason, "The audio packet lengths do not sum to the declared packet data size.");

    const auto decodedSamples = static_cast<std::uint64_t> (preSkipSamples)
                              + static_cast<std::uint64_t> (validSamples);
    const auto expectedPacketCount = (decodedSamples + kOpusSamplesPerPacket - 1u)
                                   / kOpusSamplesPerPacket;
    if (expectedPacketCount != packetCount)
        return fail (reason, "The audio packet count does not cover pre-skip and valid samples.");

    AudioIntervalPayloadView candidate;
    candidate.channels = channels;
    candidate.independentlyDecodable = (flags & kAudioFlagIndependentlyDecodable) != 0;
    candidate.validSamplesPerChannel = validSamples;
    candidate.preSkipSamples = preSkipSamples;
    candidate.packetCount = packetCount;
    candidate.packetLengthTable = wire.subspan (kAudioIntervalPayloadHeaderBytes, lengthTableBytes);
    candidate.packetData = wire.subspan (headerAndTableBytes, packetDataBytes);
    payload = candidate;
    return true;
}

bool videoAccessUnitAt (const VideoIntervalPayloadView& payload,
                        std::uint32_t accessUnitIndex,
                        VideoAccessUnitView& accessUnit) noexcept
{
    accessUnit = {};
    if (accessUnitIndex >= payload.accessUnitCount
        || payload.accessUnitTable.size()
               != static_cast<std::size_t> (payload.accessUnitCount) * kVideoAccessUnitTableEntryBytes)
        return false;

    std::size_t dataOffset = 0;
    for (std::uint32_t index = 0; index <= accessUnitIndex; ++index)
    {
        const auto entryOffset = static_cast<std::size_t> (index) * kVideoAccessUnitTableEntryBytes;
        const auto byteLength = readU32 (payload.accessUnitTable,
                                         entryOffset + kAccessUnitByteLengthOffset);
        if (byteLength == 0 || dataOffset > payload.accessUnitData.size()
            || byteLength > payload.accessUnitData.size() - dataOffset)
            return false;

        if (index == accessUnitIndex)
        {
            const auto flags = readU32 (payload.accessUnitTable, entryOffset + kAccessUnitFlagsOffset);
            accessUnit.ptsDeltaMicros = readI64 (payload.accessUnitTable,
                                                 entryOffset + kAccessUnitPtsOffset);
            accessUnit.durationMicros = readU32 (payload.accessUnitTable,
                                                 entryOffset + kAccessUnitDurationOffset);
            accessUnit.randomAccess = (flags & kAccessUnitFlagRandomAccess) != 0;
            accessUnit.bytes = payload.accessUnitData.subspan (dataOffset, byteLength);
            return true;
        }

        dataOffset += byteLength;
    }

    return false;
}

bool serializeVideoIntervalPayload (const VideoIntervalPayload& payload,
                                    std::vector<std::uint8_t>& wire,
                                    std::string* reason)
{
    std::size_t accessUnitDataBytes = 0;
    std::size_t accessUnitTableBytes = 0;
    std::size_t totalWireBytes = 0;
    if (!validateVideoInput (payload, accessUnitDataBytes, accessUnitTableBytes, totalWireBytes, reason))
        return false;

    std::vector<std::uint8_t> candidate (totalWireBytes, 0);
    std::copy (kVideoMagic.begin(), kVideoMagic.end(), candidate.begin());
    writeU16 (candidate, 4, kIntervalPayloadWireVersion);
    writeU16 (candidate, 6, static_cast<std::uint16_t> (kVideoIntervalPayloadHeaderBytes));
    writeU32 (candidate, kVideoFlagsOffset, payload.independentlyDecodable
        ? kVideoFlagIndependentlyDecodable : 0);
    writeU32 (candidate, kVideoAccessUnitCountOffset,
              static_cast<std::uint32_t> (payload.accessUnits.size()));
    writeU32 (candidate, kVideoCodecConfigBytesOffset,
              static_cast<std::uint32_t> (payload.codecConfig.size()));
    writeU32 (candidate, kVideoTableBytesOffset,
              static_cast<std::uint32_t> (accessUnitTableBytes));
    writeU32 (candidate, kVideoDataBytesOffset,
              static_cast<std::uint32_t> (accessUnitDataBytes));

    auto tableOffset = kVideoIntervalPayloadHeaderBytes + payload.codecConfig.size();
    auto dataOffset = tableOffset + accessUnitTableBytes;
    std::copy (payload.codecConfig.begin(), payload.codecConfig.end(),
               candidate.begin() + static_cast<std::ptrdiff_t> (kVideoIntervalPayloadHeaderBytes));

    for (std::size_t index = 0; index < payload.accessUnits.size(); ++index)
    {
        const auto& accessUnit = payload.accessUnits[index];
        const auto entryOffset = tableOffset + index * kVideoAccessUnitTableEntryBytes;
        writeI64 (candidate, entryOffset + kAccessUnitPtsOffset, accessUnit.ptsDeltaMicros);
        writeU32 (candidate, entryOffset + kAccessUnitDurationOffset, accessUnit.durationMicros);
        writeU32 (candidate, entryOffset + kAccessUnitByteLengthOffset,
                  static_cast<std::uint32_t> (accessUnit.bytes.size()));
        writeU32 (candidate, entryOffset + kAccessUnitFlagsOffset,
                  accessUnit.randomAccess ? kAccessUnitFlagRandomAccess : 0);
        std::copy (accessUnit.bytes.begin(), accessUnit.bytes.end(),
                   candidate.begin() + static_cast<std::ptrdiff_t> (dataOffset));
        dataOffset += accessUnit.bytes.size();
    }

    wire = std::move (candidate);
    return true;
}

bool parseVideoIntervalPayload (std::span<const std::uint8_t> wire,
                                const IntervalStreamManifest& manifest,
                                VideoIntervalPayloadView& payload,
                                std::string* reason)
{
    payload = {};
    if (!validateVideoManifest (manifest, reason) || !validateWireLength (wire, manifest, reason))
        return false;

    if (wire.size() < kVideoIntervalPayloadHeaderBytes || !matchesMagic (wire, kVideoMagic)
        || readU16 (wire, 4) != kIntervalPayloadWireVersion
        || readU16 (wire, 6) != kVideoIntervalPayloadHeaderBytes
        || readU32 (wire, kVideoReserved32Offset) != 0
        || readU64 (wire, kVideoReserved64Offset) != 0)
        return fail (reason, "The video interval payload header is invalid.");

    const auto flags = readU32 (wire, kVideoFlagsOffset);
    const auto accessUnitCount = readU32 (wire, kVideoAccessUnitCountOffset);
    const auto codecConfigBytes = readU32 (wire, kVideoCodecConfigBytesOffset);
    const auto tableBytes = readU32 (wire, kVideoTableBytesOffset);
    const auto dataBytes = readU32 (wire, kVideoDataBytesOffset);
    const auto independentlyDecodable = (flags & kVideoFlagIndependentlyDecodable) != 0;

    if ((flags & ~kKnownVideoFlags) != 0 || accessUnitCount == 0
        || accessUnitCount > kMaximumVideoAccessUnitsPerInterval
        || accessUnitCount != manifest.av.videoFrameCount
        || codecConfigBytes > kMaximumVideoCodecConfigBytes)
        return fail (reason, "The video interval payload metadata conflicts with its manifest.");

    std::size_t expectedTableBytes = 0;
    if (!checkedMultiply (accessUnitCount, kVideoAccessUnitTableEntryBytes, expectedTableBytes)
        || tableBytes != expectedTableBytes)
        return fail (reason, "The video access-unit table is malformed.");

    std::size_t headerAndConfigBytes = 0;
    std::size_t headerConfigAndTableBytes = 0;
    std::size_t expectedWireBytes = 0;
    if (!checkedAdd (kVideoIntervalPayloadHeaderBytes, codecConfigBytes, headerAndConfigBytes)
        || !checkedAdd (headerAndConfigBytes, tableBytes, headerConfigAndTableBytes)
        || !checkedAdd (headerConfigAndTableBytes, dataBytes, expectedWireBytes)
        || expectedWireBytes != wire.size()
        || expectedWireBytes > kMaxVideoEncodedBytes)
        return fail (reason, "The video interval payload lengths are inconsistent.");

    const auto codecConfig = wire.subspan (kVideoIntervalPayloadHeaderBytes, codecConfigBytes);
    const auto accessUnitTable = wire.subspan (headerAndConfigBytes, tableBytes);
    const auto accessUnitData = wire.subspan (headerConfigAndTableBytes, dataBytes);

    std::size_t observedDataBytes = 0;
    auto previousPts = std::int64_t { -1 };
    for (std::uint32_t index = 0; index < accessUnitCount; ++index)
    {
        const auto entryOffset = static_cast<std::size_t> (index) * kVideoAccessUnitTableEntryBytes;
        const auto ptsDelta = readI64 (accessUnitTable, entryOffset + kAccessUnitPtsOffset);
        const auto duration = readU32 (accessUnitTable, entryOffset + kAccessUnitDurationOffset);
        const auto byteLength = readU32 (accessUnitTable, entryOffset + kAccessUnitByteLengthOffset);
        const auto entryFlags = readU32 (accessUnitTable, entryOffset + kAccessUnitFlagsOffset);

        if (ptsDelta < 0 || duration == 0 || byteLength == 0
            || (entryFlags & ~kKnownAccessUnitFlags) != 0
            || readU32 (accessUnitTable, entryOffset + kAccessUnitReservedOffset) != 0
            || previousPts > ptsDelta
            || !checkedAdd (observedDataBytes, byteLength, observedDataBytes))
            return fail (reason, "A video access-unit entry is invalid.");
        previousPts = ptsDelta;

        std::uint64_t start = 0;
        std::uint64_t end = 0;
        if (!checkedAddU64 (static_cast<std::uint64_t> (manifest.av.videoCaptureStartRoomPtsMicros),
                            static_cast<std::uint64_t> (ptsDelta), start)
            || !checkedAddU64 (start, duration, end)
            || end > static_cast<std::uint64_t> (manifest.av.videoCaptureEndRoomPtsMicros))
            return fail (reason, "A video access-unit falls outside the manifest capture window.");
    }

    if (observedDataBytes != dataBytes)
        return fail (reason, "The video access-unit lengths do not sum to the declared data size.");

    VideoAccessUnitView firstAccessUnit;
    VideoIntervalPayloadView candidate;
    candidate.independentlyDecodable = independentlyDecodable;
    candidate.accessUnitCount = accessUnitCount;
    candidate.codecConfig = codecConfig;
    candidate.accessUnitTable = accessUnitTable;
    candidate.accessUnitData = accessUnitData;
    if (!videoAccessUnitAt (candidate, 0, firstAccessUnit))
        return fail (reason, "The first video access unit could not be recovered.");

    if (independentlyDecodable && (!firstAccessUnit.randomAccess
        || (codecConfig.empty() && !hasAnnexBParameterSets (firstAccessUnit.bytes))))
        return fail (reason, "The independently decodable H.264 interval lacks a keyframe or decoder configuration.");

    payload = candidate;
    return true;
}

} // namespace ninjam::transport
