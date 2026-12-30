#pragma once

#include "lixteen/library/ipc7351_wizard.h"
#include "lixteen/library/lcsc_importer.h"
#include "lixteen/library/library_quality_auditor.h"
#include "lixteen/library/symbol_table_wizard.h"

#include <optional>

namespace lixteen::library
{
enum class HeaderNumbering { RequireReview, KeepManufacturer, OddEven };

struct HeaderReview
{
    bool dual = false;
    bool needs_mapping = false;
    int clockwise_degrees = 0; // component-side viewing transform only, never mirror the source model
    std::vector<PinPadMappingRow> contacts; // top to bottom, left then right
    std::string error;
    std::string electrical_note; // applied on serialization, source pins remain available for comparison
    std::string Mapping() const;
};

bool IsHeaderPackage(const LcscFetchedComponent& part);
HeaderReview InspectHeader(const LcscFetchedComponent& part);
SymbolTableSpec MakeHeaderSymbol(const IpcFootprintResult& footprint, const std::string& fpid);

struct ImportPlan
{
    std::string error;
    std::string stem;
    std::string symbol;
    std::string footprint;
    std::string mapping;
    std::optional<FootprintRecord> reuse;
    std::string drill_note;
    std::string electrical_note;
};

// Interactive desktop and unattended queues both commit L0 candidates.
LcscCommitResult CommitLcscCandidate(const LcscFetchedComponent&,PartsDatabase&,
    const std::filesystem::path&,const LcscImportOptions&,
    HeaderNumbering numbering=HeaderNumbering::RequireReview);

ImportPlan PlanLibraryImport(const LcscFetchedComponent& part, const PartsDatabase& db,
                             const std::filesystem::path& root, const LcscImportOptions& options,
                             HeaderNumbering numbering = HeaderNumbering::RequireReview);

LcscCommitResult CommitReviewedLcscImport(const LcscFetchedComponent& part, PartsDatabase& db,
                                          const std::filesystem::path& root,
                                          const LcscImportOptions& options, HeaderNumbering numbering);
} // namespace lixteen::library
