#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace lixteen::library
{
// A certificate belongs to one exact part/symbol/land-pattern/model combination.
// Raw catalogue rows are always candidates. Only a live L4 can join the formal view.
struct LibraryReview
{
    int level = 0;
    std::int64_t event = 0;
    std::string fingerprint;
    std::string problem;
    std::string history;
    int pins = 0;
    double pitch = 0, drill = 0, height = 0;
    bool formal() const { return level == 4 && problem.empty(); }
};

struct LibraryEvidence
{
    int target = 0;
    std::int64_t previous = 0;
    std::string fingerprint;
    std::filesystem::path document;
    std::string reviewer;
    std::string reference; // drawing revision/page, assembly ID or physical sample/lot
    std::string findings;
    bool confirmed = false;
    int pins = 0;                              // L2: entered independently from drawing
    double pitch = 0, drill = 0, height = 0;    // millimetres
    bool orientation = false, tolerances = false;
    bool seating = false, clearance = false;
    bool solder = false, mating = false, continuity = false;
};
} // namespace lixteen::library
