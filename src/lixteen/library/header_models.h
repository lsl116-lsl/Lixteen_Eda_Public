#pragma once
#include "lixteen/library/lcsc_importer.h"
#include <array>
#include <vector>

namespace lixteen::library
{
// Ordered lower/upper loops of a six-sided solid in right-handed CAD coordinates.
struct HeaderCell
{
    std::array<std::array<double, 3>, 8> points;
    bool metal;
};
std::string WriteHeaderStep(std::string_view name, const std::vector<HeaderCell>& cells);

// Only for converted LCSC imports. Validate every pad before changing any drill.
// An unknown catalogue code has no override. A changed drawing match needs review.
struct HeaderDrillReview
{
    std::string error;
    std::string note;
};
HeaderDrillReview ReviewHeaderDrills(const LcscFetchedComponent& part, std::string& mod);

// Nominal 2.54 mm assemblies for isolated engineering candidates. N is
// positions per row, never total pins. No supplier code is assigned.
enum class HeaderProfile { Pin, Socket, LowSocket, ElbowSocket, ShortBodyPin, ShortTailSocket };
struct HeaderSeriesDimensions
{
    double span, length, above, below;
};
HeaderSeriesDimensions HeaderDimensions(HeaderProfile profile, int positions);
bool BuildHeaderAssembly(HeaderProfile profile, int positions, std::string_view name,
                         std::string& step, std::string& wrl);

// Keyed by exact catalogue identity. Only calibrated pad patterns are accepted.
bool ApplyHeaderModel(LcscFetchedComponent& part, std::string_view rawMod);
}
