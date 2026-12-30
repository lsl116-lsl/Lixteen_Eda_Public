#pragma once
#include <array>
#include <string_view>
#include <string>
#include <vector>

namespace lixteen::library
{
struct StepGeometry
{
    // xyz in model coordinates, millimetres. Includes assembly placement.
    std::array<double, 3> low{}, high{};
    std::vector<std::array<double, 3>> vertices;
};

std::string StepPreviewWrl(std::string_view bytes);

// Returns false when no transferable solid exists or OpenCascade is unavailable.
bool ReadStepGeometry(std::string_view bytes, StepGeometry& result);
}
