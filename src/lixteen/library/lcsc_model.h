#pragma once

#include "lixteen/library/parts_database.h"
#include <functional>
#include <string_view>

namespace lixteen::library
{
// Original CAD files are indexed by the orderable part, never by the shared footprint alone.
struct SupplierModel
{
    std::filesystem::path file;
    std::string uuid;
    std::string status;
    bool boardDatum = false;
    double top = 0;
    std::string stepHash, previewHash;
    bool usbAnchor = false;
};

enum class SeatCheck { Unknown, Aligned, Height, ExposedPad, Terminals };
struct SupplierSeat
{
    std::string_view key;
    int clockwise = 0;
    double x = 0, y = 0, z = 0, height = 0;
    SeatCheck check = SeatCheck::Unknown;
    bool known() const { return check!=SeatCheck::Unknown; }
};
SupplierSeat SupplierSeatFor(const PartRecord&, const FootprintRecord&, const SupplierModel&,
                             std::string_view originalLand = {});

enum class HeightKind { Catalog, Limit, Reference, Conflict };
struct HeightSelection { double mm; HeightKind kind; };
HeightSelection SelectionHeight(const PartRecord& part);
bool UsesWoundLand(const SupplierSeat& seat);

struct LcscFetchedComponent;
SupplierModel CacheImportedModel(const PartRecord& p, const FootprintRecord& f, const LcscFetchedComponent& data);
bool CanFetchSupplierModel(const PartRecord& p, const FootprintRecord& f);
SupplierModel CachedSupplierModel(const PartRecord& p, const FootprintRecord& f);
// Return the seating plane in supplier coordinates. Not an assembly approval.
double SupplierSeatingPlane(const FootprintRecord& f, double low, double high);
// A native footprint for an exact SKU, land pattern and model revision.
struct DeviceLand
{
    std::filesystem::path file;
    std::string text;
    std::string error;
};
DeviceLand BindDeviceLand(const PartRecord&, const FootprintRecord&, const SupplierModel&);
bool HasSupplierRegistration(const PartRecord&, const FootprintRecord&);
// Batch-local response reuse. Never carry a previous run's body into a new update.
struct SupplierDownloads
{
    std::string componentPath, component;
    std::string solidPath, solid;
    std::string meshPath, mesh;
};
SupplierModel FetchSupplierModel(const PartRecord& p, const FootprintRecord& f,
                                bool refresh = false, SupplierDownloads* batch = nullptr);
std::string SupplierIdentity(const PartRecord& p, const FootprintRecord& f);
// Used by the live importer and deterministic offline tests. The callback takes a
// relative endpoint, with an empty string indicating no file at that endpoint.
using SupplierRequest = std::function<std::string(const std::string&)>;
SupplierModel ResolveSupplierModel(const PartRecord& p, const FootprintRecord& f,
                                   const SupplierRequest& component, const SupplierRequest& model,
                                   bool refresh = false);
}
