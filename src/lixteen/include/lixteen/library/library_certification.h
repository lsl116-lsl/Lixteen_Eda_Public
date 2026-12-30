#pragma once
#include <cstdint>
#include <filesystem>
#include <string>

namespace lixteen::library
{
// A certificate belongs to one exact part/symbol/land-pattern/model combination.
// Catalogue confirmation and physical first-article sign-off are distinct evidence.
struct LibraryReview
{
    int level = 0;
    bool catalogMatched = false;
    bool catalogConfirmed = false;
    std::int64_t event = 0;
    std::string fingerprint;
    std::string problem;
    std::string history;
    int pins = 0;
    double pitch = 0, drill = 0, height = 0;
    bool formal() const
    {
        return problem.empty() && (level == 4 || (level == 3 && catalogMatched && catalogConfirmed));
    }
};

struct ReviewDatasheet
{
    std::filesystem::path path;
    std::string digest, summary;
    bool matched = false;
};

ReviewDatasheet CompareReviewDatasheet(const struct PartRecord&, const std::filesystem::path&);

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
