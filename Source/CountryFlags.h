#pragma once

#include <string>

namespace ninjam
{

// Simplified national flags as SVG text on a 60 x 40 canvas. They are drawn
// here because Windows' emoji font has no flag glyphs. Returns an empty string
// for a country without artwork; the code is ISO 3166-1 alpha-2, upper case.
[[nodiscard]] std::string countryFlagSvg (const std::string& countryCode);

} // namespace ninjam
