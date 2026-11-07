#pragma once

#include "AvIntervalTransport.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ninjam::transport
{

// The outer transport deliberately treats every encoded stream as opaque. This
// layer supplies the codec framing that is needed *inside* that opaque stream:
// individual 20 ms Opus packet lengths and individual H.264 access-unit PTSs.
// It is used only after an interval has been encoded and before it is fragmented,
// or after it has been reassembled and before it reaches a codec worker.
inline constexpr std::uint16_t kIntervalPayloadWireVersion = 1;
inline constexpr std::uint16_t kOpusSamplesPerPacket = 960;
inline constexpr std::size_t kAudioIntervalPayloadHeaderBytes = 32;
inline constexpr std::size_t kVideoIntervalPayloadHeaderBytes = 40;
inline constexpr std::size_t kVideoAccessUnitTableEntryBytes = 24;
inline constexpr std::uint32_t kMaximumAudioPacketsPerInterval = 65'536;
inline constexpr std::uint32_t kMaximumOpusPacketBytes = 1'275;
inline constexpr std::uint32_t kMaximumVideoAccessUnitsPerInterval = 65'536;
inline constexpr std::uint32_t kMaximumVideoCodecConfigBytes = 4 * 1024;

struct EncodedAudioPacket
{
    std::span<const std::uint8_t> bytes;
};

// The packet data itself remains caller-owned until serialization completes.
// `preSkipSamples` is decoded then discarded before the resulting PCM is
// placed on the interval's audio timeline.
struct AudioIntervalPayload
{
    std::uint8_t channels = 0;
    bool independentlyDecodable = true;
    std::uint32_t validSamplesPerChannel = 0;
    std::uint32_t preSkipSamples = 0;
    std::span<const EncodedAudioPacket> packets;
};

// A zero-copy view into the completed outer reassembly vector. The table and
// packet data spans become invalid when that backing vector is released.
struct AudioIntervalPayloadView
{
    std::uint8_t channels = 0;
    bool independentlyDecodable = false;
    std::uint32_t validSamplesPerChannel = 0;
    std::uint32_t preSkipSamples = 0;
    std::uint32_t packetCount = 0;
    std::span<const std::uint8_t> packetLengthTable;
    std::span<const std::uint8_t> packetData;
};

// Returns a view of one Opus packet without allocating or copying. Parsing the
// parent payload first is mandatory; it establishes all the table bounds.
[[nodiscard]] bool audioPacketAt (const AudioIntervalPayloadView& payload,
                                  std::uint32_t packetIndex,
                                  std::span<const std::uint8_t>& packet) noexcept;

// Serializes `NJAU` v1. The outer manifest is deliberately not an argument:
// the manifest's encodedPayloadBytes cannot be known until this has completed.
// parseAudioIntervalPayload() subsequently requires that manifest and verifies
// its exact shared interval metadata and byte count.
[[nodiscard]] bool serializeAudioIntervalPayload (const AudioIntervalPayload& payload,
                                                   std::vector<std::uint8_t>& wire,
                                                   std::string* reason = nullptr);
[[nodiscard]] bool parseAudioIntervalPayload (std::span<const std::uint8_t> wire,
                                               const IntervalStreamManifest& manifest,
                                               AudioIntervalPayloadView& payload,
                                               std::string* reason = nullptr);

struct H264AccessUnit
{
    // Relative to AvIntervalMetadata::videoCaptureStartRoomPtsMicros.
    std::int64_t ptsDeltaMicros = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    std::span<const std::uint8_t> bytes;
};

struct VideoIntervalPayload
{
    bool independentlyDecodable = true;
    // AVCDecoderConfigurationRecord or Annex-B parameter sets, capped at 4 KiB.
    std::span<const std::uint8_t> codecConfig;
    std::span<const H264AccessUnit> accessUnits;
};

struct VideoAccessUnitView
{
    std::int64_t ptsDeltaMicros = 0;
    std::uint32_t durationMicros = 0;
    bool randomAccess = false;
    std::span<const std::uint8_t> bytes;
};

// Another zero-copy view, with one table entry per H.264 access unit.
struct VideoIntervalPayloadView
{
    bool independentlyDecodable = false;
    std::uint32_t accessUnitCount = 0;
    std::span<const std::uint8_t> codecConfig;
    std::span<const std::uint8_t> accessUnitTable;
    std::span<const std::uint8_t> accessUnitData;
};

[[nodiscard]] bool videoAccessUnitAt (const VideoIntervalPayloadView& payload,
                                      std::uint32_t accessUnitIndex,
                                      VideoAccessUnitView& accessUnit) noexcept;

// Serializes `NJVU` v1. It requires an independently decodable first H.264
// access unit when that flag is requested. parseVideoIntervalPayload() then
// binds all PTSs and counts to the received shared A/V interval manifest.
[[nodiscard]] bool serializeVideoIntervalPayload (const VideoIntervalPayload& payload,
                                                   std::vector<std::uint8_t>& wire,
                                                   std::string* reason = nullptr);
[[nodiscard]] bool parseVideoIntervalPayload (std::span<const std::uint8_t> wire,
                                               const IntervalStreamManifest& manifest,
                                               VideoIntervalPayloadView& payload,
                                               std::string* reason = nullptr);

} // namespace ninjam::transport
