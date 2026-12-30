#pragma once
#include "lixteen/library/parts_database.h"
#include "lixteen/library/stock_envelopes.h"
#include <cmath>
#include "lcsc_model.h"

namespace lixteen::library::stock
{
inline bool PlainPassive(std::string_view id)
{
    return id == "LX_SYM_Passive:R" || id == "LX_SYM_Passive:C" || id == "LX_SYM_Passive:L";
}

// Quick placement may use a project-local copy of a drawing symbol.
inline bool PassiveDrawing(std::string_view id)
{
    return PlainPassive(id) || id.ends_with("_agent:R") || id.ends_with("_agent:C") || id.ends_with("_agent:L");
}

// Height is a property of the ordered component, not of its copper lands.
// Keep existing short model names for the nominal envelope. Never derive a
// filename from free-form user text or redirect an imported model.
inline std::string HeightVariant(const FootprintRecord& f, double z)
{
    if (f.source_kind != "builtin" || !std::isfinite(z) || z <= 0 || z >= 100 ||
        std::abs(f.body_z_mm - z) < 0.0001 ||
        !(f.package_family == "chip" || f.package_family == "power_ind") ||
        !(f.footprint_id.starts_with("R_") || f.footprint_id.starts_with("C_") ||
          f.footprint_id.starts_with("L_"))) return {};
    const auto v = std::lround(z * 100);
    if (v <= 0 || std::abs(v - z * 100) > 0.0001) return {};
    return f.footprint_id + "_H" + std::to_string(v / 100) + "." +
           (v % 100 < 10 ? "0" : "") + std::to_string(v % 100);
}

inline std::filesystem::path PartModel(const PartRecord* p, const FootprintRecord& f)
{
    if (p)
    {
        const auto source=CachedSupplierModel(*p,f);
        if (!source.file.empty()) return source.file;
    }
    auto path = f.model_3d_path.lexically_normal();
    if (!p || p->sync_source != "builtin" || f.source_kind != "builtin" || path.empty()) return path;
    const auto colon = f.kicad_fpid.rfind(':');
    if (colon == std::string::npos || path.stem() != f.kicad_fpid.substr(colon + 1)) return path;
    // A personal drawing changes neither the ordered height nor the stock model.
    // HeightVariant restricts this to the built-in R/C/L lands.
    if (path.parent_path().filename() == "LX_3D_Chip.3dshapes" ||
        path.parent_path().filename() == "LX_3D_Power_Ind.3dshapes")
    {
        const auto stem = HeightVariant(f, p->height_mm);
        if (!stem.empty()) return path.replace_filename(stem + ".step");
    }
    if (path.extension() == ".wrl") path.replace_extension(".step");
    return path;
}

inline bool BareTestPoint(const PartRecord& p)
{
    return p.sync_source == "builtin" && p.part_id == "TP_D15MM" &&
           p.symbol_lib_id == "LX_SYM_Conn_Mech:TestPoint" &&
           p.footprint_id == "TestPoint_Pad_D1.5mm" && p.mpn.empty() && p.manufacturer.empty();
}
} // namespace lixteen::library::stock
