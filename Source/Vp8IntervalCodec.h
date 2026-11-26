#pragma once

// libvpx wrapper for interval video (M4). Like OpusIntervalCodec this is a
// codec-worker object: configure/encode/decode may allocate inside libvpx and
// must never run on an audio or capture callback thread. The header stays
// dependency-free; CMake only defines NINJAM_HAS_VPX when a libvpx include
// dir and library are supplied, and the implementation degrades to a
// notCompiled status otherwise.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ninjam
{

// VP8 has no out-of-band decoder configuration record. The interval payload's
// codecConfig slot carries this small marker instead so the independently
// decodable invariant stays uniform across video codecs.
inline constexpr char kVp8IntervalCodecConfigTag[] = "VP80";
inline constexpr std::size_t kVp8IntervalCodecConfigBytes = 4;

enum class Vp8CodecError
{
    none,
    notCompiled,
    invalidDimensions,
    invalidBitrate,
    notConfigured,
    frameMetadataInvalid,
    imageBufferInvalid,
    packetBufferTooSmall,
    outputBufferTooSmall,
    encoderCreationFailed,
    decoderCreationFailed,
    encoderConfigurationFailed,
    encoderControlFailed,
    encodeFailed,
    encodeNoOutput,
    decodeFailed,
    decodeNoOutput,
    decodedImageInvalid,
    selfTestFailed,
};

struct Vp8CodecStatus
{
    Vp8CodecError error = Vp8CodecError::none;
    std::string message;

    [[nodiscard]] bool succeeded() const noexcept { return error == Vp8CodecError::none; }
    [[nodiscard]] explicit operator bool() const noexcept { return succeeded(); }
    [[nodiscard]] static Vp8CodecStatus ok() noexcept;
    [[nodiscard]] static Vp8CodecStatus failure (Vp8CodecError error,
                                                 std::string message = {});
};

struct Vp8IntervalCodecSettings
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double frameRate = 30.0;
    int bitrateBps = 700'000;
    unsigned int cpuUsed = 8;      // 0 (best quality) .. 16 (fastest)
    bool errorResilient = true;    // no temporal dependency on previous frames

    [[nodiscard]] bool isValid() const noexcept;
};

// One I420 access unit to compress. Strides are in bytes; planes are
// caller-owned and must stay alive only for the encode() call.
struct Vp8SourceFrame
{
    std::uint32_t pts = 0;
    std::uint32_t duration = 0;    // in timebase units (1/frameRate seconds)
    bool forceKeyframe = false;
    const std::uint8_t* y = nullptr;
    const std::uint8_t* u = nullptr;
    const std::uint8_t* v = nullptr;
    int strideY = 0;
    int strideU = 0;
    int strideV = 0;
};

struct Vp8EncodedFrame
{
    std::uint32_t pts = 0;
    std::uint32_t duration = 0;
    bool keyframe = false;
    std::span<const std::uint8_t> payload;
};

// Decoded I420 output copied into caller storage so no libvpx image buffer
// outlives decode(). `strideY` is the destination luma stride.
struct Vp8DecodedFrame
{
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool keyframe = false;
    std::uint8_t* y = nullptr;
    std::uint8_t* u = nullptr;
    std::uint8_t* v = nullptr;
    int strideY = 0;
    int strideU = 0;
    int strideV = 0;
};

class Vp8IntervalEncoder final
{
public:
    Vp8IntervalEncoder();
    ~Vp8IntervalEncoder();

    Vp8IntervalEncoder (const Vp8IntervalEncoder&) = delete;
    Vp8IntervalEncoder& operator= (const Vp8IntervalEncoder&) = delete;

    [[nodiscard]] Vp8CodecStatus configure (const Vp8IntervalCodecSettings& settings);
    void requestKeyframe();
    void close() noexcept;

    [[nodiscard]] bool isConfigured() const noexcept;

    // Two overloads: the vector form allocates internally (convenience/tests),
    // the span form writes into caller storage and reports bytes used — the
    // interval worker uses the span form to stay off the allocation path.
    [[nodiscard]] Vp8CodecStatus encode (const Vp8SourceFrame& frame,
                                         std::vector<std::uint8_t>& output,
                                         Vp8EncodedFrame& encoded);
    [[nodiscard]] Vp8CodecStatus encode (const Vp8SourceFrame& frame,
                                         std::span<std::uint8_t> storage,
                                         std::size_t& usedBytes,
                                         Vp8EncodedFrame& encoded);

private:
    struct Impl;
    Impl* impl = nullptr;
};

class Vp8IntervalDecoder final
{
public:
    Vp8IntervalDecoder();
    ~Vp8IntervalDecoder();

    Vp8IntervalDecoder (const Vp8IntervalDecoder&) = delete;
    Vp8IntervalDecoder& operator= (const Vp8IntervalDecoder&) = delete;

    [[nodiscard]] Vp8CodecStatus configure();
    void close() noexcept;
    [[nodiscard]] bool isConfigured() const noexcept;

    // `frame` is one complete VP8 frame (the NJVU access-unit payload).
    // `decoded` describes caller-owned I420 planes that must be at least
    // width*height*3/2 bytes arranged with the given strides.
    [[nodiscard]] Vp8CodecStatus decode (std::span<const std::uint8_t> frame,
                                         const Vp8DecodedFrame& decoded);

private:
    struct Impl;
    Impl* impl = nullptr;
};

// Reports whether this build actually contains libvpx.
[[nodiscard]] bool vp8IntervalCodecAvailable() noexcept;

} // namespace ninjam
