#pragma once

#include "lixteen/library/parts_database.h"
#include "lixteen/library/library_quality_auditor.h"
#include <map>
#include <set>

namespace lixteen::library
{
// Read model over one coherent database snapshot. Nothing here owns a pointer
// into PartsDatabase; row numbers are local to a snapshot, never persisted.
enum class CatalogScope { Formal, Models, Templates, Unbound, All };
enum class CatalogAsset { Symbol, LandPattern, Model, Device };

struct CatalogOffer
{
    std::string provider, sku, binding;
};

struct CatalogDevice
{
    std::string identity, manufacturer, mpn;
    std::vector<CatalogOffer> offers;
};

struct CatalogModel
{
    std::filesystem::path file;
    std::filesystem::path companion;
};

struct CatalogBinding
{
    std::string key, label, description, issue;
    std::optional<std::size_t> part, symbol, footprint, model, device;
    bool formal = false;
    std::string revision;
};

struct CatalogDetail
{
    FootprintPreviewGeometry geometry;
    LibraryAuditReport audit;
    bool symbolFile = false, footprintFile = false, modelFile = false, companionFile = false;
    std::string problem;
    bool mapped() const
    {
        return problem.empty() && symbolFile && footprintFile && audit.passed &&
               audit.symbol_pin_count > 0 && audit.matched_pin_count == audit.symbol_pin_count;
    }
};

struct CatalogSource
{
    std::vector<PartRecord> parts;
    std::vector<SymbolRecord> symbols;
    std::vector<FootprintRecord> footprints;
    std::vector<PartCategoryRecord> categories;
};

class DeviceCatalog
{
public:
    using Index = std::size_t;
    using Rows = std::vector<Index>;
    static DeviceCatalog Read(const PartsDatabase& db);
    // Offline catalog shows candidates only. It cannot supply reviewed IDs.
    static DeviceCatalog Candidates(CatalogSource source);
    static DeviceCatalog OpenHeaderPackage(const std::filesystem::path& directory);
    const std::vector<CatalogBinding>& bindings() const { return m_bindings; }
    const PartRecord* part(Index row) const;
    const FootprintRecord* footprint(Index row) const;
    const SymbolRecord* symbol(Index row) const;
    const CatalogModel* model(Index row) const;
    const CatalogDevice* device(Index row) const;
    std::optional<Index> find(std::string_view bindingKey) const;
    Rows search(std::string_view query, CatalogScope scope = CatalogScope::Formal,
                std::string_view category = {}) const;
    const Rows& references(Index row, CatalogAsset asset) const;
    CatalogDetail inspect(Index row) const;
    static std::vector<std::pair<std::string,std::string>> Parameters(const PartRecord& part);

private:
    static DeviceCatalog Build(CatalogSource source, const std::set<std::string>& formal,
                               const std::map<std::string,std::filesystem::path>& choices={});
    CatalogSource m_source;
    std::vector<CatalogBinding> m_bindings;
    std::vector<CatalogDevice> m_devices;
    std::vector<CatalogModel> m_models;
    std::vector<std::string> m_search;
    std::map<std::string,Index,std::less<>> m_keys;
    std::map<std::pair<CatalogAsset,Index>,Rows> m_refs;
};
} // namespace lixteen::library
