#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace lixteen::agent { struct SynthFootprintPadInfo; }

namespace lixteen::library::stock
{
// Nominal top above the seating plane, in mm. Not a tolerance maximum.
// C_0603 uses the fitted C14663 / CC0603KRX7R9BB104 as representative.
// Connector dimensions describe the built-in WRL, not a vendor-certified part.
// Used only to identify unmodified v7 stock files.
inline constexpr double BodyRailHalfLength(double length) { return (length - 0.10) / 2; }
inline constexpr double ceramic0603 = 0.80;
inline constexpr double ChipHeight(std::string_view name, double length)
{
    if (name == "R_0201" || name == "R_Jumper_0201") return 0.23;
    if (name == "C_0603") return ceramic0603;
    return length <= 0.7 ? 0.30 : length <= 1.1 ? 0.45 : length <= 2.1 ? 0.65 : 1.20;
}

// Same lands, different heights. Only stock part bindings select these companions.
inline constexpr std::string_view TallChipModel(std::string_view fp, double height)
{
    if (fp == "C_0201" && height == 0.50) return "C_0201_H0.50";
    if (fp == "L_0201" && height == 0.40) return "L_0201_H0.40";
    return {};
}
inline constexpr double usbShell = 3.16;
inline constexpr double postTop = 6.20;
inline constexpr double postBottom = -2.40;
inline constexpr double postWidth = 0.64;
inline constexpr double headerBase = 2.54;

struct ModelPair
{
    std::string wrl;
    std::string step;
};

// Nominal preview only. Both renderers use the same catalog body and actual land positions.
ModelPair PackagePreview(std::string_view stem, double width, double depth, double height,
                         const std::vector<agent::SynthFootprintPadInfo>& pads);
std::string ConnectorStep(std::string_view stem, bool usb, int pins, double pitch);
}
