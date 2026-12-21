#include "CountryFlags.h"

#include <cmath>
#include <initializer_list>
#include <locale>
#include <sstream>

namespace ninjam
{
namespace
{

constexpr double pi = 3.14159265358979323846;

template <typename... Parts>
std::string text (const Parts&... parts)
{
    std::ostringstream stream;
    stream.imbue (std::locale::classic());
    (stream << ... << parts);
    return stream.str();
}

std::string rect (double x, double y, double w, double h, const char* colour)
{
    return text ("<rect x='", x, "' y='", y, "' width='", w, "' height='", h,
                 "' fill='", colour, "'/>");
}

std::string circle (double x, double y, double r, const char* colour)
{
    return text ("<circle cx='", x, "' cy='", y, "' r='", r, "' fill='", colour, "'/>");
}

std::string ring (double x, double y, double r, double width, const char* colour)
{
    return text ("<circle cx='", x, "' cy='", y, "' r='", r, "' fill='none' stroke='",
                 colour, "' stroke-width='", width, "'/>");
}

std::string polygon (const std::string& points, const char* colour)
{
    return text ("<polygon points='", points, "' fill='", colour, "'/>");
}

std::string line (double x1, double y1, double x2, double y2, double width, const char* colour)
{
    return text ("<path d='M", x1, " ", y1, " L", x2, " ", y2, "' fill='none' stroke='",
                 colour, "' stroke-width='", width, "'/>");
}

// A star with the first point at `degrees` clockwise from straight up.
std::string star (double x, double y, double r, const char* colour,
                  int points = 5, double inner = 0.382, double degrees = 0.0)
{
    std::string list;
    for (int i = 0; i < points * 2; ++i)
    {
        const auto angle = degrees * pi / 180.0 + i * pi / points;
        const auto radius = i % 2 == 0 ? r : r * inner;
        list += text (x + radius * std::sin (angle), ",", y - radius * std::cos (angle), " ");
    }
    return polygon (list, colour);
}

struct Band { double size; const char* colour; };

std::string bands (bool horizontal, std::initializer_list<Band> list)
{
    double total = 0.0;
    for (const auto& band : list)
        total += band.size;
    std::string out;
    double at = 0.0;
    for (const auto& band : list)
    {
        const auto size = band.size / total * (horizontal ? 40.0 : 60.0);
        out += horizontal ? rect (0, at, 60, size, band.colour)
                          : rect (at, 0, size, 40, band.colour);
        at += size;
    }
    return out;
}

std::string rows (std::initializer_list<Band> list)    { return bands (true, list); }
std::string columns (std::initializer_list<Band> list) { return bands (false, list); }

std::string stripes (int count, const char* first, const char* second)
{
    std::string out;
    for (int i = 0; i < count; ++i)
        out += rect (0, i * 40.0 / count, 60, 40.0 / count, i % 2 == 0 ? first : second);
    return out;
}

std::string nordic (const char* field, const char* cross, const char* inner = nullptr)
{
    auto out = rect (0, 0, 60, 40, field) + rect (17, 0, 9, 40, cross) + rect (0, 15.5, 60, 9, cross);
    if (inner != nullptr)
        out += rect (19.25, 0, 4.5, 40, inner) + rect (0, 17.75, 60, 4.5, inner);
    return out;
}

std::string crescent (double x, double y, double r, double cutX, double cutR,
                      const char* colour, const char* field)
{
    return circle (x, y, r, colour) + circle (cutX, y, cutR, field);
}

// The Union Jack drawn into the top-left w x h rectangle. The diagonals are
// polygons that stay inside it, so nothing needs clipping.
std::string unionJack (double w, double h)
{
    const auto diagonal = [&] (double t, const char* colour)
    {
        const auto dx = t * w / 60.0, dy = t * h / 40.0;
        return polygon (text ("0,0 ", dx, ",0 ", w, ",", h - dy, " ", w, ",", h, " ",
                              w - dx, ",", h, " 0,", dy), colour)
             + polygon (text (w, ",0 ", w, ",", dy, " ", dx, ",", h, " 0,", h, " 0,",
                              h - dy, " ", w - dx, ",0"), colour);
    };
    const auto sx = w / 60.0, sy = h / 40.0;
    return rect (0, 0, w, h, "#012169") + diagonal (6.0, "#ffffff") + diagonal (2.4, "#c8102e")
         + rect (0, 13.3 * sy, w, 13.4 * sy, "#ffffff") + rect (23.3 * sx, 0, 13.4 * sx, h, "#ffffff")
         + rect (0, 16 * sy, w, 8 * sy, "#c8102e") + rect (26 * sx, 0, 8 * sx, h, "#c8102e");
}

std::string unitedStates()
{
    auto out = stripes (13, "#b22234", "#ffffff") + rect (0, 0, 24, 40.0 * 7 / 13, "#3c3b6e");
    for (int row = 0; row < 9; ++row)
        for (int column = 0; column < (row % 2 == 0 ? 6 : 5); ++column)
            out += star ((row % 2 == 0 ? 2.0 : 4.0) + column * 4.0, 2.15 + row * 2.15, 0.95, "#ffffff");
    return out;
}

std::string southKorea()
{
    auto out = rect (0, 0, 60, 40, "#ffffff")
             + "<g transform='rotate(33.7 30 20)'>"
             + circle (30, 20, 10, "#0047a0")
             + "<path d='M20 20 A10 10 0 0 1 40 20 Z' fill='#cd2e3a'/>"
             + circle (25, 20, 5, "#cd2e3a") + circle (35, 20, 5, "#0047a0") + "</g>";
    // Trigrams: 1 = whole bar, 0 = broken bar, listed from the outside in.
    struct Trigram { double x, y, degrees; int bars[3]; };
    for (const auto& t : { Trigram { 13, 8.7, -56.3, { 1, 1, 1 } }, Trigram { 47, 8.7, 56.3, { 0, 1, 0 } },
                           Trigram { 13, 31.3, 56.3, { 1, 0, 1 } }, Trigram { 47, 31.3, -56.3, { 0, 0, 0 } } })
    {
        out += text ("<g transform='translate(", t.x, " ", t.y, ") rotate(", t.degrees, ")'>");
        const auto outward = t.y < 20 ? -1.0 : 1.0;
        for (int i = 0; i < 3; ++i)
        {
            const auto y = outward * (1 - i) * 2.5 - 0.85;
            out += t.bars[i] == 1 ? rect (-5, y, 10, 1.7, "#000000")
                                  : rect (-5, y, 4.6, 1.7, "#000000") + rect (0.4, y, 4.6, 1.7, "#000000");
        }
        out += "</g>";
    }
    return out;
}

std::string hongKong()
{
    auto out = rect (0, 0, 60, 40, "#de2910");
    for (int i = 0; i < 5; ++i)
        out += text ("<g transform='rotate(", i * 72, " 30 20)'>",
                     "<path d='M30 19 C23 15 25 8 31 7 C35 10 35 15 30 19 Z' fill='#ffffff'/></g>");
    return out;
}

std::string india()
{
    auto out = rows ({ { 1, "#ff9933" }, { 1, "#ffffff" }, { 1, "#138808" } })
             + ring (30, 20, 5.2, 0.9, "#000080") + circle (30, 20, 1.1, "#000080");
    for (int i = 0; i < 12; ++i)
    {
        const auto dx = 5.0 * std::cos (i * pi / 12), dy = 5.0 * std::sin (i * pi / 12);
        out += line (30 - dx, 20 - dy, 30 + dx, 20 + dy, 0.35, "#000080");
    }
    return out;
}

std::string southAfrica()
{
    return rows ({ { 1, "#e03c31" }, { 1, "#001489" } })
         + polygon ("0,0 7,0 31,13.3 60,13.3 60,26.7 31,26.7 7,40 0,40", "#ffffff")
         + polygon ("0,0 2,0 29,16 60,16 60,24 29,24 2,40 0,40", "#007749")
         + polygon ("0,5.5 21.5,20 0,34.5", "#ffb81c") + polygon ("0,9 16,20 0,31", "#000000");
}

std::string artwork (const std::string& c)
{
    // Plain bands.
    if (c == "DE") return rows ({ { 1, "#000000" }, { 1, "#dd0000" }, { 1, "#ffce00" } });
    if (c == "NL") return rows ({ { 1, "#ae1c28" }, { 1, "#ffffff" }, { 1, "#21468b" } });
    if (c == "AT") return rows ({ { 1, "#ed2939" }, { 1, "#ffffff" }, { 1, "#ed2939" } });
    if (c == "PL") return rows ({ { 1, "#ffffff" }, { 1, "#dc143c" } });
    if (c == "ID") return rows ({ { 1, "#ce1126" }, { 1, "#ffffff" } });
    if (c == "RU") return rows ({ { 1, "#ffffff" }, { 1, "#0039a6" }, { 1, "#d52b1e" } });
    if (c == "UA") return rows ({ { 1, "#0057b7" }, { 1, "#ffd700" } });
    if (c == "CO") return rows ({ { 2, "#fcd116" }, { 1, "#003893" }, { 1, "#ce1126" } });
    if (c == "TH") return rows ({ { 1, "#a51931" }, { 1, "#f4f5f8" }, { 2, "#2d2a4a" },
                                  { 1, "#f4f5f8" }, { 1, "#a51931" } });
    if (c == "FR") return columns ({ { 1, "#0055a4" }, { 1, "#ffffff" }, { 1, "#ef4135" } });
    if (c == "BE") return columns ({ { 1, "#000000" }, { 1, "#fdda24" }, { 1, "#ef3340" } });
    if (c == "IE") return columns ({ { 1, "#169b62" }, { 1, "#ffffff" }, { 1, "#ff883e" } });
    if (c == "IT") return columns ({ { 1, "#009246" }, { 1, "#ffffff" }, { 1, "#ce2b37" } });
    if (c == "PE") return columns ({ { 1, "#d91023" }, { 1, "#ffffff" }, { 1, "#d91023" } });
    if (c == "NG") return columns ({ { 1, "#008751" }, { 1, "#ffffff" }, { 1, "#008751" } });

    // Nordic crosses.
    if (c == "SE") return nordic ("#006aa7", "#fecc00");
    if (c == "DK") return nordic ("#c8102e", "#ffffff");
    if (c == "FI") return nordic ("#ffffff", "#003580");
    if (c == "NO") return nordic ("#ba0c2f", "#ffffff", "#00205b");
    if (c == "IS") return nordic ("#02529c", "#ffffff", "#dc1e35");

    // Everything else.
    if (c == "US") return unitedStates();
    if (c == "GB") return unionJack (60, 40);
    if (c == "KR") return southKorea();
    if (c == "HK") return hongKong();
    if (c == "IN") return india();
    if (c == "ZA") return southAfrica();
    if (c == "AU")
        return rect (0, 0, 60, 40, "#012169") + unionJack (30, 20)
             + star (15, 30, 5, "#ffffff", 7, 0.45) + star (45, 33, 2.6, "#ffffff", 7, 0.45)
             + star (38, 18, 2.6, "#ffffff", 7, 0.45) + star (45, 7, 2.6, "#ffffff", 7, 0.45)
             + star (52, 15, 2.6, "#ffffff", 7, 0.45) + star (48.5, 21.5, 1.5, "#ffffff");
    if (c == "NZ")
    {
        auto out = rect (0, 0, 60, 40, "#012169") + unionJack (30, 20);
        struct Spot { double x, y; };
        for (const auto& s : { Spot { 45, 8 }, Spot { 38.5, 17 }, Spot { 51.5, 15.5 }, Spot { 45, 32 } })
            out += star (s.x, s.y, 3.4, "#ffffff") + star (s.x, s.y, 2.4, "#c8102e");
        return out;
    }
    if (c == "CA")
        return columns ({ { 1, "#d80621" }, { 2, "#ffffff" }, { 1, "#d80621" } })
             + polygon ("30,6 32.6,11 35.6,9.4 34.3,16.2 38.2,12.6 39,14.9 43.2,14.2 41.6,18.6 "
                        "43.6,19.8 36.6,25.4 37.4,28 30.6,27.2 30.8,34 29.2,34 29.4,27.2 22.6,28 "
                        "23.4,25.4 16.4,19.8 18.4,18.6 16.8,14.2 21,14.9 21.8,12.6 25.7,16.2 "
                        "24.4,9.4 27.4,11", "#d80621");
    if (c == "ES")
        return rows ({ { 1, "#aa151b" }, { 2, "#f1bf00" }, { 1, "#aa151b" } })
             + rect (14, 15, 8, 8, "#aa151b") + circle (18, 23, 4, "#aa151b")
             + rect (15.5, 16.5, 5, 3, "#f1bf00") + rect (11, 14.5, 1.6, 12.5, "#c8b1a0")
             + rect (23.4, 14.5, 1.6, 12.5, "#c8b1a0") + rect (14, 12.4, 8, 2, "#c8840a");
    if (c == "PT")
        return columns ({ { 2, "#006600" }, { 3, "#ff0000" } }) + circle (24, 20, 8, "#ffe000")
             + rect (19.5, 14.5, 9, 7, "#d00000") + circle (24, 21.5, 4.5, "#d00000")
             + rect (21, 16, 6, 5.5, "#ffffff") + circle (24, 21.5, 3, "#ffffff")
             + circle (24, 18, 0.9, "#003399") + circle (24, 22.6, 0.9, "#003399")
             + circle (22.2, 20.2, 0.9, "#003399") + circle (24, 20.2, 0.9, "#003399")
             + circle (25.8, 20.2, 0.9, "#003399");
    if (c == "CH")
        return rect (0, 0, 60, 40, "#da291c") + rect (26, 8, 8, 24, "#ffffff")
             + rect (18, 16, 24, 8, "#ffffff");
    if (c == "CZ")
        return rows ({ { 1, "#ffffff" }, { 1, "#d7141a" } }) + polygon ("0,0 30,20 0,40", "#11457e");
    if (c == "JP")
        return rect (0, 0, 60, 40, "#ffffff") + circle (30, 20, 12, "#bc002d");
    if (c == "CN")
        return rect (0, 0, 60, 40, "#ee1c25") + star (10, 10, 6, "#ffde00")
             + star (20, 4, 2, "#ffde00", 5, 0.382, 23) + star (24, 8, 2, "#ffde00", 5, 0.382, 46)
             + star (24, 14, 2, "#ffde00") + star (20, 18, 2, "#ffde00", 5, 0.382, 20);
    if (c == "TW")
        return rect (0, 0, 60, 40, "#fe0000") + rect (0, 0, 30, 20, "#000095")
             + star (15, 10, 8, "#ffffff", 12, 0.6) + circle (15, 10, 4.8, "#000095")
             + circle (15, 10, 4, "#ffffff");
    if (c == "SG")
    {
        auto out = rows ({ { 1, "#ef3340" }, { 1, "#ffffff" } })
                 + crescent (11.5, 10, 7.2, 14.2, 7.2, "#ffffff", "#ef3340");
        for (int i = 0; i < 5; ++i)
            out += star (18.5 + 4 * std::sin (i * 2 * pi / 5), 10 - 4 * std::cos (i * 2 * pi / 5),
                         1.6, "#ffffff");
        return out;
    }
    if (c == "MY")
        return stripes (14, "#cc0001", "#ffffff") + rect (0, 0, 30, 40.0 * 8 / 14, "#010066")
             + crescent (11.5, 11.4, 7.8, 13.6, 6.9, "#ffcc00", "#010066")
             + star (19.5, 11.4, 5.6, "#ffcc00", 14, 0.5);
    if (c == "PH")
        return rows ({ { 1, "#0038a8" }, { 1, "#ce1126" } }) + polygon ("0,0 34.6,20 0,40", "#ffffff")
             + star (11.5, 20, 6.5, "#fcd116", 8, 0.55) + star (3, 6, 2, "#fcd116", 5, 0.382, 30)
             + star (3, 34, 2, "#fcd116", 5, 0.382, 30) + star (29, 20, 2, "#fcd116", 5, 0.382, 90);
    if (c == "VN")
        return rect (0, 0, 60, 40, "#da251d") + star (30, 20.5, 12, "#ffff00");
    if (c == "BR")
        return rect (0, 0, 60, 40, "#009739") + polygon ("30,4 55,20 30,36 5,20", "#fedd00")
             + circle (30, 20, 9, "#012169")
             + "<path d='M21.6 17.6 Q31 15.6 38.2 23.4' fill='none' stroke='#ffffff' stroke-width='1.6'/>";
    if (c == "AR")
        return rows ({ { 1, "#74acdf" }, { 1, "#ffffff" }, { 1, "#74acdf" } })
             + star (30, 20, 5.8, "#f6b40e", 16, 0.55) + circle (30, 20, 2.9, "#f6b40e")
             + ring (30, 20, 2.9, 0.4, "#85340a");
    if (c == "MX")
        return columns ({ { 1, "#006847" }, { 1, "#ffffff" }, { 1, "#ce1126" } })
             + "<path d='M24.5 21 A5.8 5.8 0 0 0 35.5 21' fill='none' stroke='#006847' stroke-width='1.5'/>"
             + polygon ("26,17 29,13.5 32,13.5 33.5,15.5 31.8,16 33.5,20 31,23.5 28.5,23.5 28,20", "#8c5a2b")
             + rect (28, 23.5, 4.5, 1.4, "#30a0a8");
    if (c == "CL")
        return rows ({ { 1, "#ffffff" }, { 1, "#d52b1e" } }) + rect (0, 0, 20, 20, "#0039a6")
             + star (10, 10, 5.5, "#ffffff");
    if (c == "EG")
        return rows ({ { 1, "#ce1126" }, { 1, "#ffffff" }, { 1, "#000000" } })
             + polygon ("30,14.6 31.2,16.2 34.6,15.6 33.8,23 31.4,22.4 32.6,25.4 27.4,25.4 28.6,22.4 "
                        "26.2,23 25.4,15.6 28.8,16.2", "#c09300");
    if (c == "IL")
        return rect (0, 0, 60, 40, "#ffffff") + rect (0, 4, 60, 6, "#0038b8") + rect (0, 30, 60, 6, "#0038b8")
             + "<path d='M30 12.4 L36.6 23.8 L23.4 23.8 Z M30 27.6 L23.4 16.2 L36.6 16.2 Z' "
               "fill='none' stroke='#0038b8' stroke-width='1.3'/>";
    if (c == "TR")
        return rect (0, 0, 60, 40, "#e30a17") + crescent (21, 20, 10, 23.5, 8, "#ffffff", "#e30a17")
             + star (34.5, 20, 5, "#ffffff", 5, 0.382, -90);
    if (c == "GR")
        return stripes (9, "#0d5eaf", "#ffffff") + rect (0, 0, 22.2, 22.22, "#0d5eaf")
             + rect (8.9, 0, 4.44, 22.22, "#ffffff") + rect (0, 8.89, 22.2, 4.44, "#ffffff");
    return {};
}

} // namespace

std::string countryFlagSvg (const std::string& countryCode)
{
    const auto body = artwork (countryCode);
    if (body.empty())
        return {};
    return "<svg xmlns='http://www.w3.org/2000/svg' width='60' height='40' viewBox='0 0 60 40'>"
         + body + "</svg>";
}

} // namespace ninjam
