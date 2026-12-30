#pragma once

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <limits>
#include <sstream>

namespace lixteen::library::stock
{
// All dimensions in mm. Start at the edge of the copper or larger mask opening.
// Power inductors can hide the silk if their body is wider than the lands.
struct ChipSilkFrame
{
    static constexpr double offset = 0.05 + 0.10 / 2; // clear gap + half the stroke
    double x = 0.0;
    double y = 0.0;
    double radius = std::numeric_limits<double>::max();

    void IncludeBody(double w, double h)
    {
        x = std::max(x, w / 2 + offset);
        y = std::max(y, h / 2 + offset);
    }

    void IncludePad(double cx, double cy, double w, double h, double ratio,
                    double mask = 0.0, double centreOffset = offset)
    {
        const double margin = centreOffset + std::max(0.0, mask);
        x = std::max(x, std::abs(cx) + w / 2 + margin);
        y = std::max(y, std::abs(cy) + h / 2 + margin);
        radius = std::min(radius, margin + std::min(w, h) * std::clamp(ratio, 0.0, 0.5));
    }
};

// Centreline of a closed box offset from the rounded copper corners.
// Keep full precision here. The normal two-decimal formatter flattens small radii.
inline void EmitCapacitorSilk(std::ostream& output, double x, double y, double radius)
{
    const double r = std::min({x, y, radius});
    const double dx = x - r, dy = y - r;
    const double diagonal = std::ceil(r * std::sqrt(0.5) * 1e6) / 1e6;
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    ss << std::fixed << std::setprecision(6);
    constexpr auto stroke = ") (stroke (width 0.10) (type solid)) (layer \"F.SilkS\"))\n";
    for (int sign : {1, -1})
    {
        ss << "\t(fp_line (start " << -dx << ' ' << sign * y << ") (end " << dx << ' ' << sign * y << stroke;
        if (dy > 0.0000005)
            ss << "\t(fp_line (start " << sign * x << ' ' << -dy << ") (end " << sign * x << ' ' << dy << stroke;
        for (int side : {1, -1})
            ss << "\t(fp_arc (start " << sign * dx << ' ' << side * y
               << ") (mid " << sign * (dx + diagonal) << ' ' << side * (dy + diagonal)
               << ") (end " << sign * x << ' ' << side * dy << stroke;
    }
    output << ss.str();
}
} // namespace lixteen::library::stock
