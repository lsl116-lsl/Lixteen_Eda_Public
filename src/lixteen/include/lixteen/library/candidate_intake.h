#pragma once

#include "lixteen/library/parts_database.h"
#include "lixteen/library/library_quality_auditor.h"
#include <map>

namespace lixteen::library
{
enum class IntakeSource { Drawing, Eda, Lcsc, Manual };
struct DrawingSelection
{
    std::filesystem::path root;
    std::string uuid, reference, value, footprint, symbol;
    bool pcb=false;
    std::vector<std::filesystem::path> sheets;
};

// Own the exact selection. Do not keep KiCad object pointers across a modal loop.
struct IntakeDraft
{
    IntakeSource source=IntakeSource::Manual;
    std::string origin, uuid, reference, symbol, footprint, model, preview, extension;
    std::string manufacturer, mpn, sku, category, specs, datasheet, name, symbolName;
    std::string originalFp, originalSymbol, notes;
    std::string params, tiers, purchase, imageUrl, supplierClass;
    int stock=-1;
    double price=0;
    bool footprintOnly=false, omitModel=false;
    std::map<std::filesystem::path,std::string> inputs;
};

struct IntakePlan
{
    std::string token, category, reason, name, symbolName, conflict, error, identity;
    std::string fpId, symbolId, partId, modelKey, fpKey, symbolKey, sourceKey, layoutKey;
    bool reuseFp=false, reuseSymbol=false, reuseModel=false, duplicate=false;
    LibraryAuditReport audit;
};

// A plan is a preview. Commit computes it again under the database lock,
// using only the opaque token from the preview, never caller-supplied IDs.
class CandidateIntake
{
public:
    static std::string CompactHeader(const std::string& original, bool* singleRow = nullptr);
    static void SetModel(IntakeDraft&,const std::filesystem::path&);
    static IntakeDraft Capture(const DrawingSelection& selected);
    static IntakeDraft FromFiles(const std::filesystem::path& mod,
                                 const std::filesystem::path& sym={},const std::string& symbolName={},
                                 const std::filesystem::path& model={});
    static IntakePlan Preview(PartsDatabase& db,const IntakeDraft& draft);
    static IntakePlan Commit(PartsDatabase& db,const IntakeDraft& draft,const std::string& token);
    static std::string Review(const PartsDatabase& db,const std::string& id);
private:
    static IntakePlan run(PartsDatabase&,const IntakeDraft&,const std::string*);
};
} // namespace lixteen::library
