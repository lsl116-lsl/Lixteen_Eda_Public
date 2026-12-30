#include "lixteen/library/connector_import.h"
#include "header_models.h"
#include "lixteen/util/fs.h"
#include "lixteen/util/sexpr.h"
#include "lixteen/util/str.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <fstream>
#include <map>
#include <set>

namespace lixteen::library
{
namespace
{
namespace fs = std::filesystem;
using lixteen::util::ToLowerAscii;
using lixteen::util::EscapeSexprString;

bool OrientGrid(HeaderReview& review)
{
    // Rotate the component-side view only. Never mirror the part or move its 3D model.
    constexpr double tol = 0.02; // EasyEDA coordinate rounding, mm
    for (int turn = 0; turn < 4; ++turn)
    {
        auto view = review.contacts;
        for (auto& p : view)
        {
            for (int n = 0; n < turn; ++n)
            {
                const double x = p.pad_x_mm;
                p.pad_x_mm = -p.pad_y_mm;
                p.pad_y_mm = x;
            }
        }
        std::sort(view.begin(), view.end(), [](const auto& a, const auto& b) { return a.pad_y_mm < b.pad_y_mm; });
        bool valid = true;
        for (size_t i = 0; i < view.size(); i += 2)
        {
            auto& left = view[i];
            auto& right = view[i + 1];
            if (left.pad_x_mm > right.pad_x_mm) std::swap(left, right);
            if (std::abs(left.pad_y_mm - right.pad_y_mm) > tol || right.pad_x_mm - left.pad_x_mm <= tol ||
                std::abs(left.pad_x_mm - view[0].pad_x_mm) > tol ||
                std::abs(right.pad_x_mm - view[1].pad_x_mm) > tol ||
                (i && left.pad_y_mm - view[i - 2].pad_y_mm <= tol) ||
                (i >= 4 && std::abs(left.pad_y_mm - view[i - 2].pad_y_mm -
                                    (view[2].pad_y_mm - view[0].pad_y_mm)) > tol))
            {
                valid = false;
                break;
            }
        }
        if (valid && view.front().pin_number == "1")
        {
            review.contacts = std::move(view);
            review.clockwise_degrees = turn * 90;
            return true;
        }
    }
    return false;
}

// Operate on quoted fields emitted by our converters, never replace arbitrary digits.
bool SetField(std::string& text, std::string_view prefix, std::string_view value)
{
    const auto pos = text.find(prefix);
    if (pos == std::string::npos) return false;
    const auto start = pos + prefix.size();
    for (auto end = start; end < text.size(); ++end)
    {
        if (text[end] == '\\') { ++end; continue; }
        if (text[end] != '"') continue;
        text.replace(start, end - start, EscapeSexprString(value));
        return true;
    }
    return false;
}

bool RelabelPads(std::string& text, const HeaderReview& review, bool remap)
{
    // Single pass so a permutation such as 2 -> 3 -> 5 -> 2 cannot cascade.
    std::map<std::string, std::string> numbers;
    for (size_t i = 0; i < review.contacts.size(); ++i)
    {
        const auto& id = review.contacts[i].pin_number;
        numbers.emplace(id, remap ? std::to_string(i + 1) : id);
    }
    size_t pos = 0;
    while ((pos = text.find("(pad \"", pos)) != std::string::npos)
    {
        pos += 6;
        const auto end = text.find('"', pos);
        if (end == std::string::npos) return false;
        if (pos == end && text.compare(end + 1, 14, " np_thru_hole ") == 0) continue;
        const auto it = numbers.find(text.substr(pos, end - pos));
        if (it == numbers.end()) return false;
        text.replace(pos, end - pos, it->second);
        pos += it->second.size();
        numbers.erase(it);
    }
    return numbers.empty();
}

std::string ReadBytes(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Ignore names only. Compare every layer, slot, aperture, pad number and model transform.
std::string ComparableMod(std::string text)
{
    if (!SetField(text, "(footprint \"", "")) return {};
    SetField(text, "(property \"Value\" \"", "");
    if (const auto model = text.find("(model \""); model != std::string::npos)
    {
        if (text.find("(model \"", model + 1) != std::string::npos) return {};
        if (!SetField(text, "(model \"", "")) return {};
    }
    return text;
}

constexpr std::string_view kModelPrefix = "${KICAD10_3DMODEL_DIR}/LX_3D_User.3dshapes/";

bool SameModels(const fs::path& shapes, const std::string& stem,
                const LcscFetchedComponent& part, const std::string& existing)
{
    std::error_code ec;
    for (const auto& [ext, data] : {std::pair{".step", &part.model_3d_step_text},
                                    std::pair{".wrl", &part.model_3d_wrl_text}})
    {
        const auto path = shapes / lixteen::util::PathFromUtf8(stem + ext);
        if (fs::exists(path, ec) != !data->empty() || ec) return false;
        if (!data->empty() && ReadBytes(path) != *data) return false;
    }
    if (part.model_3d_step_text.empty() && part.model_3d_wrl_text.empty())
        return existing.find("(model \"") == std::string::npos;
    const auto ext = part.model_3d_step_text.empty() ? ".wrl" : ".step";
    return existing.find("(model \"" + std::string(kModelPrefix) + stem + ext + "\"") != std::string::npos;
}

bool OnlyContactNumbers(const HeaderReview& review)
{
    return std::all_of(review.contacts.begin(), review.contacts.end(), [](const auto& p) {
        return p.pin_name == p.pin_number || p.pin_name == "Pin_" + p.pin_number;
    });
}

std::string RenderConnector(const LcscFetchedComponent& part, const HeaderReview& review,
                            const std::string& fpid, bool remap)
{
    agent::SynthSymbolSpec sym;
    sym.name = part.standardized_symbol_name;
    sym.archetype = "connector";
    sym.reference_prefix = "J";
    sym.default_footprint = fpid;
    sym.default_value = part.value.empty() ? part.mpn : part.value;
    sym.mpn = part.mpn;
    sym.manufacturer = part.manufacturer;
    sym.lcsc_part = part.lcsc_part;
    sym.datasheet_url = part.datasheet_url;
    sym.description = part.title;
    sym.specs = part.specs;
    const bool numbered = OnlyContactNumbers(review);
    if (remap) sym.specs += " | 原脚号→新脚号 " + review.Mapping();
    for (size_t i = 0; i < review.contacts.size(); ++i)
    {
        const auto& p = review.contacts[i];
        const auto id = remap ? std::to_string(i + 1) : p.pin_number;
        sym.pins.push_back({id, numbered || p.pin_name == p.pin_number ? id : p.pin_name,
                            p.electrical_type, i % 2 ? "right" : "left"});
    }
    return agent::SynthesizeKiCadSymbolEntry(sym);
}
} // namespace

SymbolTableSpec MakeHeaderSymbol(const IpcFootprintResult& footprint, const std::string& fpid)
{
    SymbolTableSpec sym;
    sym.symbol_name = "J_" + footprint.resolved_name;
    sym.reference_prefix = "J";
    sym.default_value = footprint.resolved_name;
    sym.category = "connector_mech";
    sym.auto_partition_units = false;
    sym.footprint_fpid = fpid;
    sym.description = "双排连接器 · 元件面左奇右偶";
    std::set<std::string> seen;
    for (const auto& p : footprint.pads)
    {
        if (p.pad_type == "np_thru_hole" || p.paste_only_aperture || !seen.insert(p.number).second) continue;
        const bool shield = p.number == "SH" || p.number == "MP";
        sym.pins.push_back({p.number, shield ? p.number : "Pin_" + p.number, "passive",
                            shield ? "bottom" : (p.x_mm < 0.0 ? "left" : "right")});
    }
    if (!sym.pins.empty() && sym.pins.size() % 2 == 0 &&
        (footprint.resolved_name.starts_with("HDR_2x") || footprint.resolved_name.starts_with("SKT_2x")))
    {
        const auto rows = std::count_if(sym.pins.begin(), sym.pins.end(),
                                        [](const auto& pin){return pin.name.starts_with("Pin_");}) / 2;
        sym.default_value = (footprint.resolved_name.starts_with("SKT_") ? "Socket 2x" : "Header 2x") +
                            std::to_string(rows);
    }
    return sym;
}

std::string HeaderReview::Mapping() const
{
    std::string result;
    for (size_t i = 0; i < contacts.size(); ++i)
    {
        if (i) result += "  ";
        result += contacts[i].pin_number + "→" + std::to_string(i + 1);
    }
    return result;
}

bool IsHeaderPackage(const LcscFetchedComponent& part)
{
    const auto raw = ToLowerAscii(part.raw_footprint_name);
    const auto mpn = ToLowerAscii(part.mpn);
    return part.lcsc_part == "C92271" || (raw.starts_with("conn-") && (mpn.starts_with("pz") || mpn.starts_with("pm"))) ||
           raw.starts_with("hdr") || raw.starts_with("femaleheader") ||
           raw.starts_with("pinheader") || raw.starts_with("pinsocket") ||
           raw.starts_with("conn_02x") || raw.starts_with("conn_2x");
}

HeaderReview InspectHeader(const LcscFetchedComponent& part)
{
    HeaderReview review;
    if (!IsHeaderPackage(part)) return review;
    const auto raw = ToLowerAscii(part.raw_footprint_name);
    const auto desc = raw + " " + ToLowerAscii(part.mpn);
    bool declared = part.lcsc_part == "C92271" || part.standardized_fp.fp_name.starts_with("HDR_2x") ||
                    part.standardized_fp.fp_name.starts_with("SKT_2x") ||
                    raw.find("-r2-c") != std::string::npos || raw.starts_with("conn_02x");
    for (size_t i = 0; i + 2 < desc.size(); ++i)
        if (desc[i] == '2' && (desc[i+1] == 'x' || desc[i+1] == '*') &&
            std::isdigit(static_cast<unsigned char>(desc[i+2])) &&
            (!i || !std::isdigit(static_cast<unsigned char>(desc[i-1]))))
            declared = true;
    const auto audit = AuditLibraryItemLrc(part.kicad_sym_entry, part.kicad_mod_text, {}, "connector", {}, "lcsc");
    auto& pins = review.contacts;
    pins = audit.pin_pad_table;
    review.dual = declared;
    const auto n = static_cast<int>(pins.size());
    if (n < 4 || n % 2 || audit.symbol_pin_count != n || audit.footprint_pad_count != n ||
        audit.matched_pin_count != n)
    {
        if (declared) review.error = "双排连接器的符号与焊盘缺脚、重号或存在未识别的机械脚，请逐脚核对";
        return review;
    }
    const auto rc = raw.find("-r2-c");
    const auto firstDigit = rc == std::string::npos ? rc : raw.find_first_not_of('0', rc + 5);
    if (rc != std::string::npos && (firstDigit == std::string::npos ||
        std::to_string(n / 2) != raw.substr(firstDigit, raw.find_first_not_of("0123456789", firstDigit) - firstDigit)))
    {
        review.error = "来源标称行列数与实际脚数不符，请核对原厂图";
        return review;
    }
    if (!OrientGrid(review))
    {
        if (declared) review.error = "双排焊盘未形成完整两列，或无法确定 1 脚方向，请核对原厂图";
        return review;
    }
    review.dual = true;
    std::set<std::string> remaining;
    for (int i = 1; i <= n; ++i) remaining.insert(std::to_string(i));
    for (int i = 0; i < n; ++i)
    {
        const auto& pin = pins[i];
        if (pin.unit != 1 || pin.status != "ok" || !remaining.erase(pin.pin_number))
        {
            review.error = "引脚 " + pin.pin_number + " 非唯一连续编号、存在间距错误或属于分单元符号，请人工复核";
            break;
        }
        if (pin.pin_number != std::to_string(i + 1)) review.needs_mapping = true;
    }
    if (!review.error.empty()) return review;
    if (part.reuse_builtin_symbol)
    {
        review.error = "双排连接器不能跳过逐脚核对复用内置符号";
        return review;
    }

    // DS1023 Rev C specifies eight independent metal contacts, not an input
    // circuit. Only allow the previously inspected, uniform source signature.
    // A different raw package, pin function, grid or hole needs a new review.
    if (part.lcsc_part == "C92271")
    {
        auto mod = part.kicad_mod_text;
        const auto& firstType = pins.front().electrical_type;
        if (raw != "hdr-th_8p-p2.54-v-f-r2-c4-s2.54" || n != 8 || review.needs_mapping ||
            !ReviewHeaderDrills(part, mod).error.empty() ||
            (firstType != "input" && firstType != "passive") ||
            std::any_of(pins.begin(), pins.end(), [&](const auto& p) {
                return p.electrical_type != firstType || p.pin_name != p.pin_number ||
                       std::abs(p.pad_w_mm-1.6) > .001 || std::abs(p.pad_h_mm-1.6) > .001;
            }))
        {
            review.error = "C92271 型号、孔阵、脚名或电气类型已变化，请按 DS1023 原图重新审核";
            return review;
        }
        if (firstType == "input")
        {
            review.electrical_note = "C92271 · DS1023 Rev C · 1–8 脚 input → passive（无源触点）";
            for (auto& p : pins) p.electrical_type = "passive";
        }
    }
    for (const auto& p : pins)
    {
        if (p.electrical_type != "passive")
        {
            review.error = "双排连接器 " + p.pin_number + " 脚类型为 " + p.electrical_type +
                           "，与无源触点不符，请核对原厂图后再导入";
            break;
        }
    }
    return review;
}

ImportPlan PlanLibraryImport(const LcscFetchedComponent& part, const PartsDatabase& db,
                             const fs::path& root, const LcscImportOptions& options, HeaderNumbering numbering)
{
    ImportPlan plan;
    const auto review = InspectHeader(part);
    auto fail = [&](const std::string& reason) { plan.error = reason; return plan; };
    if (part.kicad_mod_text.empty() || (part.kicad_sym_entry.empty() && !part.reuse_builtin_symbol))
        return fail("缺少有效的符号或封装，未写入库");
    if (!review.error.empty()) return fail(review.error);
    if (review.needs_mapping && numbering == HeaderNumbering::RequireReview)
        return fail("双排连接器原脚号与左奇右偶不同，请单独导入并核对：" + review.Mapping());

    const bool remap = review.needs_mapping && numbering == HeaderNumbering::OddEven;
    plan.footprint = part.kicad_mod_text;
    // Previously fetched components may predate the drawing correction.
    auto drill = ReviewHeaderDrills(part, plan.footprint);
    if (!drill.error.empty()) return fail(drill.error);
    plan.drill_note = std::move(drill.note);
    plan.symbol = part.kicad_sym_entry;
    const bool custom = !options.override_fp_name.empty();
    plan.stem = lixteen::util::SanitizeSafeFileStem(custom ? options.override_fp_name : part.standardized_fp.fp_name,
                                                   "LX_FP_Component");
    if (review.dual)
    {
        if (!RelabelPads(plan.footprint, review, remap))
            return fail("焊盘重复或包含未识别的孔，不能建立一一对应关系");
        if (remap)
        {
            plan.mapping = review.Mapping();
            if (!plan.stem.ends_with("_OE")) plan.stem += "_OE";
        }
        if (review.needs_mapping && !remap && !custom) plan.stem += "_OEM";
    }
    const auto pretty = root / "footprints/LX_FP_User.pretty";
    const auto shapes = root / "3dmodels/LX_3D_User.3dshapes";
    const auto canonical = ComparableMod(plan.footprint);
    if (options.reuse_existing_footprint && !custom && !canonical.empty())
    {
        FootprintFilterQuery q;
        q.density_tier = "ALL";
        q.global_only = true;
        for (const auto& candidate : db.QueryFootprints(q))
        {
            if (candidate.source_kind != "lcsc" || !candidate.kicad_fpid.starts_with("LX_FP_User:") ||
                candidate.pin_count != part.dfm_audit.pad_count) continue;
            const auto stem = candidate.kicad_fpid.substr(11);
            if (lixteen::util::SanitizeSafeFileStem(stem, "") != stem || candidate.verify_status == "error") continue;
            if (review.dual && ((stem.starts_with("SKT_") && plan.stem.starts_with("HDR_")) ||
                                (stem.starts_with("HDR_") && plan.stem.starts_with("SKT_")))) continue;
            const auto file = pretty / lixteen::util::PathFromUtf8(stem + ".kicad_mod");
            if (file != candidate.disk_mod_path || !lixteen::util::IsPathWithinDir(file, pretty)) continue;
            const auto existing = ReadBytes(file);
            if (ComparableMod(existing) != canonical ||
                !SameModels(shapes, StripFootprintDensitySuffix(stem), part, existing)) continue;
            plan.reuse = candidate;
            plan.stem = stem;
            break;
        }
    }
    auto occupied = [&](const std::string& stem) {
        const auto base = StripFootprintDensitySuffix(stem);
        std::error_code ec;
        return db.FindExactFootprint(stem) || db.FindExactFootprint("LX_FP_User:" + stem) ||
               fs::exists(pretty / lixteen::util::PathFromUtf8(stem + ".kicad_mod"), ec) || ec ||
               fs::exists(shapes / lixteen::util::PathFromUtf8(base + ".step"), ec) || ec ||
               fs::exists(shapes / lixteen::util::PathFromUtf8(base + ".wrl"), ec) || ec;
    };
    if (!plan.reuse && occupied(plan.stem))
    {
        const auto suffix = "_" + lixteen::util::SanitizeSafeFileStem(part.lcsc_part, "");
        if (custom || part.lcsc_part.empty() || plan.stem.ends_with(suffix) || occupied(plan.stem + suffix))
            return fail("同名封装或模型已存在且未通过完全一致校验，请另取名称：" + plan.stem);
        plan.stem += suffix;
    }
    const std::string fpid = "LX_FP_User:" + plan.stem;
    if (!plan.footprint.empty() && !SetField(plan.footprint, "(footprint \"", plan.stem))
        return fail("无法识别封装文件头");
    if (!part.model_3d_step_text.empty() || !part.model_3d_wrl_text.empty())
    {
        const auto model = std::string(kModelPrefix) + StripFootprintDensitySuffix(plan.stem) +
                           (part.model_3d_step_text.empty() ? ".wrl" : ".step");
        if (!SetField(plan.footprint, "(model \"", model))
            return fail("封装缺少可绑定的 3D 引用");
    }
    if (review.dual)
    {
        plan.electrical_note = review.electrical_note;
        plan.symbol = RenderConnector(part, review, fpid, remap);
        const auto audit = AuditLibraryItemLrc(plan.symbol, plan.footprint, {}, "connector", {}, "lcsc");
        if (audit.matched_pin_count != static_cast<int>(review.contacts.size()) ||
            audit.symbol_pin_count != audit.matched_pin_count || audit.footprint_pad_count != audit.matched_pin_count)
            return fail("入库前符号与焊盘逐脚复核失败");
        // Read back the actual symbol and relabelled pads. Equal counts alone
        // cannot detect a swapped contact or a changed electrical type.
        HeaderReview saved;
        saved.contacts = audit.pin_pad_table;
        if (saved.contacts.size() != review.contacts.size() || !OrientGrid(saved) ||
            saved.clockwise_degrees != review.clockwise_degrees)
            return fail("写入前的双排连接器方向或孔阵发生变化");
        const bool numbered = OnlyContactNumbers(review);
        for (std::size_t i = 0; i < saved.contacts.size(); ++i)
        {
            const auto& src = review.contacts[i];
            const auto& dst = saved.contacts[i];
            const auto number = remap ? std::to_string(i+1) : src.pin_number;
            const auto name = numbered || src.pin_name == src.pin_number ? number : src.pin_name;
            if (dst.status != "ok" || dst.pin_number != number || dst.pin_name != name ||
                dst.electrical_type != "passive" || std::abs(dst.pad_x_mm-src.pad_x_mm) > .001 ||
                std::abs(dst.pad_y_mm-src.pad_y_mm) > .001)
                return fail("双排连接器 " + number + " 脚功能、类型或焊盘位置复核失败");
        }
    }
    else if (!part.reuse_builtin_symbol && !plan.symbol.empty())
    {
        if (!SetField(plan.symbol, "(property \"Footprint\" \"", fpid))
            return fail("导入的符号缺少默认封装字段");
    }
    // A rejected import must leave no symbol, model, alias or database row behind.
    const auto audit = AuditLibraryItemLrc(plan.symbol, plan.footprint, plan.stem,
                                           part.category, {}, "lcsc");
    for (const auto& issue : audit.issues)
    {
        if (issue.severity == LrcSeverity::Error)
            return fail("导入前复核未通过 [" + issue.code + "] " + issue.message + " " + issue.detail);
    }
    return plan;
}
} // namespace lixteen::library
