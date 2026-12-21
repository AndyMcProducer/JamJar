#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ninjam::video
{

// Encodes 8-bit, 3-bytes-per-pixel RGB (or BGR when `bgrOrder` is true) into a
// JPEG with Apple's ImageIO. macOS only; the Windows paths use WIC instead.
// `quality` uses the same 1..100 scale as the Windows encoder.
[[nodiscard]] bool encodeJpegWithImageIO (const std::uint8_t* pixels,
                                          std::uint32_t width,
                                          std::uint32_t height,
                                          std::size_t bytesPerRow,
                                          bool bgrOrder,
                                          std::uint32_t quality,
                                          std::vector<std::uint8_t>& jpeg);

} // namespace ninjam::video
