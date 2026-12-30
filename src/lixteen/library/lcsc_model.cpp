#include "lcsc_model.h"
#include "step_geometry.h"
#include "project_model_reference.h"
#include <atomic>
#include "lixteen/library/library_quality_auditor.h"
#include "lixteen/cloud/cloud_sync.h"
#include "lixteen/library/lcsc_importer.h"
#include "lixteen/util/str.h"
#include "lixteen/util/fs.h"
#include "library/lcsc_importer_internal.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <atomic>
#include <iomanip>
#include <sstream>

namespace lixteen::library
{
namespace
{
using Json = nlohmann::json;
namespace fs = std::filesystem;
using lixteen::cloud::ComputeSha256Hex;
using lixteen::util::ToLowerAscii;
using lixteen::util::TrimAscii;

std::string load(const fs::path& path, size_t maxBytes)
{
    std::error_code ec;
    if (!fs::is_regular_file(path,ec)) return {};
    std::ifstream in(path,std::ios::binary);
    const auto n=fs::file_size(path,ec);
    if (ec || !n || n>maxBytes) return {};
    std::string bytes(static_cast<size_t>(n),'\0');
    if (!in.read(bytes.data(),n) || in.peek()!=EOF) return {};
    return bytes;
}

void store(const fs::path& path, std::string_view data)
{
    std::ofstream out(path,std::ios::binary);
    out.write(data.data(),data.size());
    out.close();
    if (!out) throw std::runtime_error("写入立创模型失败");
}

std::string identity(const PartRecord& p, const FootprintRecord& f)
{
    return ComputeSha256Hex(Json::array({p.lcsc_part,p.mpn,p.manufacturer,f.kicad_fpid,
                                         f.footprint_id,p.height_mm,f.revision}).dump());
}

fs::path directory(const PartRecord& p, const FootprintRecord& f)
{
    return f.disk_mod_path.parent_path().parent_path().parent_path()/"3dmodels"/
           "LX_3D_LCSC.3dshapes"/p.lcsc_part/identity(p,f);
}

// A validated, immutable revision is made current with a single file rename.
// Readers and projects that already selected the previous body can finish safely.
fs::path revisionPointer(const fs::path& base)
{
    auto marker=base;
    marker += ".active";
    return marker;
}

fs::path activeRevision(const fs::path& base)
{
    const auto pointer=revisionPointer(base);
    if (!fs::exists(pointer)) return base;
    const auto key=load(pointer,64);
    if (key.size()!=64 || key.find_first_not_of("0123456789abcdef")!=std::string::npos)
        throw std::runtime_error("立创模型版本索引无效");
    return base.parent_path()/("v-"+key);
}

bool validId(const std::string& id)
{
    return id.size()==32 && id.find_first_not_of("0123456789abcdefABCDEF")==std::string::npos;
}

SupplierModel failure(const std::string& reason)
{
    SupplierModel result;
    result.status=reason;
    return result;
}

// Conservative eligibility for a zero-offset substitution. Recessed, asymmetric
// or through-hole bodies require an explicit seating check, even with a valid MPN.
bool centered(const PartRecord& p,const FootprintRecord& f,const StepGeometry& body)
{
    const auto& a=body.low;
    const auto& b=body.high;
    return (f.package_family=="chip" || f.package_family=="power_ind") && f.mount_type=="SMD" &&
        p.height_mm>0 && std::abs(a[2])<=.025 && std::abs(b[2]-p.height_mm)<=.05 &&
        std::abs(a[0]+b[0])<=.04 && std::abs(a[1]+b[1])<=.04 &&
        std::abs(b[0]-a[0]-f.body_w_mm)<=.05 && std::abs(b[1]-a[1]-f.body_h_mm)<=.05;
}
} // namespace

std::string SupplierIdentity(const PartRecord& p, const FootprintRecord& f)
{
    return identity(p,f);
}

bool CanFetchSupplierModel(const PartRecord& p, const FootprintRecord& f)
{
    const auto& code=p.lcsc_part;
    return code.size()>=3 && code.size()<=16 && code[0]=='C' &&
        code.find_first_not_of("0123456789",1)==std::string::npos &&
        !TrimAscii(p.mpn).empty() && (p.footprint_id==f.footprint_id || p.footprint_id==f.kicad_fpid) &&
        !f.footprint_id.empty() && (p.sync_source=="builtin" || p.sync_source=="lcsc") && f.source_kind=="builtin" &&
        f.disk_mod_path.is_absolute() && !lixteen::util::IsUncOrDevicePath(f.disk_mod_path) &&
        f.disk_mod_path.parent_path().parent_path().filename()=="footprints" &&
        f.disk_mod_path.extension()==".kicad_mod";
}

SupplierSeat SupplierSeatFor(const PartRecord& p, const FootprintRecord& f,
                             const SupplierModel& model, std::string_view originalLand)
{
    if (model.file.extension()!=".step" || !CanFetchSupplierModel(p,f)) return {};
    // The geometry and offsets must belong to exactly the same SKU, template,
    // STEP and preview meshes. Never borrow another part's calibration by package.
    static constexpr SupplierSeat seats[] = {
#include "stock_supplier_seats.inc"
    };
    const std::string disk=originalLand.empty() ? load(f.disk_mod_path,4u*1024*1024) : std::string();
    const auto landHash=ComputeSha256Hex(originalLand.empty() ? disk : std::string(originalLand));
    const auto digest=ComputeSha256Hex("seat/1/"+identity(p,f)+model.stepHash+model.previewHash+landHash);
    auto it=std::lower_bound(std::begin(seats),std::end(seats),digest,
            [](const SupplierSeat& row, const std::string& k){ return row.key<k; });
    return it!=std::end(seats) && it->key==digest ? *it : SupplierSeat{};
}

// A catalog value is part of the historical model identity. Keep it unchanged
// when a manufacturer publishes a different mechanical limit for one SKU.
HeightSelection SelectionHeight(const PartRecord& p)
{
    struct Entry {
        std::string_view code, id, mpn, brand, footprint;
        double catalog, limit;
        HeightKind kind;
    };
    static constexpr Entry entries[] = {
#include "stock_height_limits.inc"
    };
    if (p.sync_source=="builtin" && !p.is_user_custom)
    {
        auto it=std::lower_bound(std::begin(entries),std::end(entries),p.lcsc_part,
                [](const Entry& e, std::string_view code){ return e.code<code; });
        if (it!=std::end(entries) && it->code==p.lcsc_part && it->id==p.part_id &&
            it->mpn==p.mpn && it->brand==p.manufacturer && it->footprint==p.footprint_id &&
            (it->catalog==p.height_mm || (p.lcsc_part=="C16581" && p.height_mm==0)))
            return {it->limit,it->kind};
    }
    return {p.height_mm,HeightKind::Catalog};
}

namespace
{
struct ModelRevision
{
    std::string_view original, reference, donor, step, mesh, revised;
};
constexpr ModelRevision revisions[] = {
#include "stock_model_corrections.inc"
};

std::string outlineData(std::string_view ref, std::string_view ext, std::string_view hash)
{
    struct Chunk { std::string_view ref, ext, bytes; };
    static constexpr Chunk chunks[] = {
#include "stock_drawing_models.inc"
    };
    std::string data;
    for (const auto& c : chunks)
        if (c.ref==ref && c.ext==ext) data+=c.bytes;
    return DecodeEmbeddedModel(data,std::string(hash));
}

bool matchesPair(const fs::path& dir, std::string_view step, std::string_view mesh)
{
    return !fs::is_symlink(dir) && !fs::is_symlink(dir/"body.step") && !fs::is_symlink(dir/"body.wrl") &&
           ComputeSha256Hex(load(dir/"body.step",24u*1024*1024))==step &&
           ComputeSha256Hex(load(dir/"body.wrl",32u*1024*1024))==mesh;
}

// Publish a separate, immutable model pair. Do not rewrite a downloaded supplier
// revision, follow another SKU's active pointer or alter an existing project.
SupplierModel correctedModel(const PartRecord& p, const FootprintRecord& f,
                             SupplierModel source, const ModelRevision& rev)
{
    const auto root=f.disk_mod_path.parent_path().parent_path().parent_path()/"3dmodels";
    const auto shapes=root/"LX_3D_Checked.3dshapes";
    const auto dir=shapes/std::string(rev.revised);
    const bool drawing=rev.donor.empty();
    const bool amended=rev.reference=="SDWL" || rev.reference=="ESOP";
    try
    {
        if (fs::is_symlink(root) || fs::is_symlink(shapes) || fs::is_symlink(dir) ||
            !matchesPair(source.file.parent_path(),source.stepHash,source.previewHash))
            return {};
        if (!fs::exists(dir))
        {
            auto bytes=[&](std::string ext, std::string_view digest) {
                if (drawing) return outlineData(rev.reference,ext,digest);
                const auto donor=root/std::string(rev.donor);
                const auto data=load(donor/("body."+ext),32u*1024*1024);
                if (ComputeSha256Hex(data)!=digest)
                    throw std::runtime_error("同规格立创模型缺失或已变更");
                return data;
            };
            const auto step=bytes("step",rev.step);
            const auto mesh=bytes("wrl",rev.mesh);
            fs::create_directories(shapes);
            static std::atomic<unsigned> serial{0};
            const auto stage=shapes/(".stage-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                                     +"-"+std::to_string(++serial));
            if (!fs::create_directory(stage)) return {};
            struct Cleanup {
                fs::path path;
                ~Cleanup() {
                    std::error_code ec;
                    for (auto file : {"body.step","body.wrl","origin.json"}) fs::remove(path/file,ec);
                    fs::remove(path,ec);
                }
            } cleanup{stage};
            store(stage/"body.step",step);
            store(stage/"body.wrl",mesh);
            store(stage/"origin.json",Json{{"code",p.lcsc_part},{"mpn",p.mpn},{"originalSeat",rev.original},
                    {"kind",amended?"corrected-lcsc":drawing?"drawing":"compatible-lcsc"},{"reference",rev.reference},
                    {"stepHash",rev.step},{"wrlHash",rev.mesh}}.dump(2));
            std::error_code ec;
            fs::rename(stage,dir,ec);
            if (ec && !fs::exists(dir)) return {};
        }
        if (!matchesPair(dir,rev.step,rev.mesh)) return {};
        source.file=dir/"body.step";
        source.stepHash=rev.step;
        source.previewHash=rev.mesh;
        source.uuid.clear();
        const auto seat=SupplierSeatFor(p,f,source);
        if (seat.key!=rev.revised || seat.check!=SeatCheck::Aligned) return {};
        source.boardDatum=true;
        source.top=seat.height-seat.z;
        source.status=amended ? "立创原模局部修订 · 待装配" : drawing ? "规格书重建 · 待装配" : "立创同规格复用 · "+std::string(rev.reference);
        return source;
    }
    catch (...) { return {}; }
}
} // namespace

// Only the two proven revisions have the 0805 wound-inductor land pattern.
// A different drawing or pad template invalidates the revision fingerprint.
bool UsesWoundLand(const SupplierSeat& seat)
{
    for (const auto& r : revisions)
        if (r.revised==seat.key) return r.reference=="SDWL" || r.reference=="FHW";
    return false;
}

static SupplierModel readSupplier(const PartRecord& p, const FootprintRecord& f, bool applyCorrections)

{
    if (!CanFetchSupplierModel(p,f)) return {};
    try
    {
        const auto dir=activeRevision(directory(p,f));
        const auto raw=load(dir/"source.json",65536);
        if (raw.empty()) return {};
        const auto meta=Json::parse(raw);
        if (meta.at("identity")!=identity(p,f) || meta.at("code")!=p.lcsc_part ||
            meta.at("mpn")!=p.mpn || !validId(meta.at("uuid").get<std::string>())) return {};
        SupplierModel result;
        result.uuid=meta.at("uuid").get<std::string>();
        const bool meshOnly=meta.value("meshOnly",false);
        result.file=dir/(meshOnly ? "body.wrl" : "body.step");
        result.top=meta.at("top").get<double>();
        // Full contents are rehashed by the certification and snapshot path.
        if ((!meshOnly && fs::file_size(result.file)!=meta.at("size").get<uintmax_t>()) ||
            fs::file_size(dir/"body.wrl")!=meta.at("previewSize").get<uintmax_t>()) return {};
        result.stepHash=meta.at("stepHash").get<std::string>();
        result.previewHash=meta.at("wrlHash").get<std::string>();
        if (meshOnly)
        {
            result.status="立创网格 · 缺 STEP";
            return result;
        }
        const auto seat=SupplierSeatFor(p,f,result);
        if (applyCorrections && seat.known() && seat.check!=SeatCheck::Aligned)
            for (const auto& r : revisions)
                if (r.original==seat.key)
                {
                    auto revised=correctedModel(p,f,result,r);
                    if (revised.file.empty())
                    {
                        result.status="修订模型缺失或已变更 · 待复核";
                        return result;
                    }
                    return revised;
                }
        result.usbAnchor=seat.known() && p.lcsc_part=="C283540";
        result.boardDatum=seat.check==SeatCheck::Aligned;
        switch (seat.check)
        {
        case SeatCheck::Aligned: result.status="立创原模 · 定位已核"; break;
        case SeatCheck::Height: result.status="立创原模 · 高度与目录不符"; break;
        case SeatCheck::ExposedPad: result.status="立创原模 · 散热焊盘待核"; break;
        case SeatCheck::Terminals: result.status="立创原模 · 焊端安装面待核"; break;
        default: result.status="立创原模 · 安装面待核"; break;
        }
        return result;
    }
    catch (...) { return {}; }
}

SupplierModel CachedSupplierModel(const PartRecord& p, const FootprintRecord& f)
{
    return readSupplier(p,f,true);
}

bool HasSupplierRegistration(const PartRecord& p, const FootprintRecord& f)
{
    if (!CanFetchSupplierModel(p,f)) return false;
    std::error_code ec;
    const auto base=directory(p,f);
    return fs::exists(base,ec) || fs::exists(revisionPointer(base),ec);
}

double SupplierSeatingPlane(const FootprintRecord& f, double low, double high)
{
    if (f.source_kind!="builtin" || f.mount_type!="SMD" || !std::isfinite(low) ||
        !std::isfinite(high) || high<=low || std::abs(low)<0.00001)
        return 0;
    // These stock series sit on flat pads. The STEP origin can be at the centre
    // of the moulded body, unrelated to the elevation of the metal contacts.
    // Never lift a connector by the length of a locating post or a solder tail.
    const auto& id=f.footprint_id;
    const bool flat=(f.pin_count==2 && (id.starts_with("R_") || id.starts_with("C_") ||
        id.starts_with("L_") || id.starts_with("CP_Elec_") || id.starts_with("CB_Elec_") ||
        id.starts_with("CP_Tant_") || id.starts_with("LED_") || id=="D_SOD123" ||
        id=="SOD-323" || id=="D_SMA")) || id.starts_with("SOT-") || id.starts_with("SOIC-") ||
        id.starts_with("TSSOP-") || id.starts_with("LQFP-") || id.starts_with("QFN-") ||
        id=="SW_TACT_SMD_4P_5.1x5.1" || id=="ESOP-8-TP4056" || id=="TO-263-5" || id=="Crystal_SMD_3225_4Pin" ||
        id=="MOD_ESP32-S3-WROOM-1_18x25.5";
    return flat ? low : 0;
}

DeviceLand BindDeviceLand(const PartRecord& p, const FootprintRecord& f, const SupplierModel& source)
{
    DeviceLand result;
    try
    {
        // The active model may be a checked derivative of this exact download.
        // Do not accept an arbitrary body.step, an old correction or an uncorrected
        // source once the active pair changed.
        const auto active=CachedSupplierModel(p,f);
        if (source.file.extension()!=".step" || source.file!=active.file ||
            source.stepHash!=active.stepHash || source.previewHash!=active.previewHash)
            throw std::runtime_error("立创原模版本已变化或缺少实体");
        const auto root=f.disk_mod_path.parent_path().parent_path().parent_path();
        auto mod=load(f.disk_mod_path,4u*1024u*1024u);
        const auto start=mod.find("(model \"");
        const auto end=start==std::string::npos ? start : mod.find('"',start+8);
        if (end==std::string::npos || mod.rfind("(model ")!=start)
            throw std::runtime_error("原模绑定需要唯一的封装模型引用");
        const auto rel=source.file.lexically_relative(root/"3dmodels").generic_string();
        if (rel.empty() || rel.starts_with("..")) throw std::runtime_error("模型不在器件库中");
        const auto seat=SupplierSeatFor(p,f,source,mod);
        mod.replace(start+8,end-start-8,"$" "{KICAD10_3DMODEL_DIR}/"+rel);
        auto transform=[&](const std::string& from,const std::string& to) {
            const auto i=mod.find(from,start);
            if (i==std::string::npos) throw std::runtime_error("原封装安装基准已修改，请复核");
            mod.replace(i,from.size(),to);
        };
        if (seat.known())
        {
            if (seat.clockwise)
                transform("(rotate (xyz 0 0 0))","(rotate (xyz 0 0 "+std::to_string(seat.clockwise)+"))");
            if (seat.x || seat.y || seat.z)
            {
                std::ostringstream pose;
                pose.imbue(std::locale::classic());
                pose << "(offset (xyz " << seat.x << ' ' << seat.y << ' ' << std::fixed
                     << std::setprecision(5) << seat.z << "))";
                transform("(offset (xyz 0 0 0))",pose.str());
            }
        }
        else if (f.mount_type=="SMD" && mod.find("thru_hole")==std::string::npos)
        {
            const auto meta=Json::parse(load(source.file.parent_path()/"source.json",65536));
            const double low=SupplierSeatingPlane(f,meta.at("bottom"),meta.at("top"));
            if (low!=0)
            {
                if (mod.find("(rotate (xyz 0 0 0))",start)==std::string::npos ||
                    mod.find("(scale (xyz 1 1 1))",start)==std::string::npos)
                    throw std::runtime_error("封装已自定义旋转或缩放，安装面待核");
                std::ostringstream z;
                z.imbue(std::locale::classic());
                z << std::fixed << std::setprecision(5) << -low;
                transform("(offset (xyz 0 0 0))","(offset (xyz 0 0 "+z.str()+"))");
            }
        }

        if (UsesWoundLand(seat))
        {
            auto replaceOne=[&](std::string_view from, std::string_view to) {
                auto at=mod.find(from);
                if (at==std::string::npos || at!=mod.rfind(from))
                    throw std::runtime_error("绕线电感焊盘模板已变化");
                mod.replace(at,from.size(),to);
            };
            replaceOne("(at -1 0) (size 1 1.3)", "(at -0.89 0) (size 1.02 1.78)");
            replaceOne("(at 1 0) (size 1 1.3)", "(at 0.89 0) (size 1.02 1.78)");
            replaceOne("(start -1.6 -0.75) (end 1.6 0.75)","(start -1.5 -0.99) (end 1.5 0.99)");
            replaceOne("(start -1.75 -0.9) (end 1.75 0.9)","(start -1.65 -1.14) (end 1.65 1.14)");
            replaceOne("(start -1 -0.625) (end 1 0.625)", p.lcsc_part=="C49816" ?
                "(start -1.125 -0.865) (end 1.125 0.865)" : "(start -1.15 -0.85) (end 1.15 0.85)");
        }

        // Each land revision is immutable and is not enumerated as a second generic footprint.
        const auto key=ComputeSha256Hex(mod+source.stepHash+source.previewHash);
        if (key.size()!=64) throw std::runtime_error("器件封装摘要不可用");
        const auto dir=root/"device-footprints"/(p.lcsc_part+"_"+key.substr(0,24)+".pretty");
        const auto path=dir/f.disk_mod_path.filename();
        std::error_code ec;
        if (fs::is_symlink(dir.parent_path(),ec) || fs::is_symlink(dir,ec) || fs::is_symlink(path,ec))
            throw std::runtime_error("器件封装路径指向外部");
        if (!fs::exists(path))
        {
            fs::create_directories(dir);
            static std::atomic<unsigned> serial{0};
            const auto tmp=dir/(".stage-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+
                                "-"+std::to_string(++serial));
            struct Cleanup {fs::path file; ~Cleanup(){std::error_code ec;fs::remove(file,ec);}} cleanup{tmp};
            store(tmp,mod);
            fs::rename(tmp,path,ec);
        }
        result.text=load(path,4u*1024u*1024u);
        if (result.text!=mod) throw std::runtime_error("型号封装已修改或不可写，保留原文件并暂停使用");
        result.file=path;
    }
    catch (const std::exception& e) {result.text.clear(); result.error=e.what();}
    return result;
}

static SupplierModel cacheOriginal(const PartRecord& p,const FootprintRecord& f,const std::string& uuid,
                                   const std::string& step,std::string wrl,const Json& source,
                                   const std::string& license,bool refresh=false)
{
    try
    {
        if (!CanFetchSupplierModel(p,f) || !validId(uuid) || (step.empty() && wrl.empty()) ||
            step.find("VL_DRAWING_")!=std::string::npos) return failure("缺少可核对的立创原模");
        const auto folder=directory(p,f);
        const auto previous=readSupplier(p,f,false);
        const bool updating=refresh && !previous.file.empty();
        if (!updating && (fs::exists(folder) || fs::exists(revisionPointer(folder))))
            return previous.file.empty() ? failure("库内原模异常，需复核") : CachedSupplierModel(p,f);
        if (updating && previous.file.extension()==".step")
        {
            if (step.empty()) return failure("本次未取得 STEP，保留原版本");
            const auto oldMesh=previous.file.parent_path()/"body.wrl";
            if (ComputeSha256Hex(load(previous.file,24u*1024u*1024u))!=previous.stepHash ||
                ComputeSha256Hex(load(oldMesh,32u*1024u*1024u))!=previous.previewHash)
                return failure("本地模型已修改，保留原版本");
            if (previous.uuid==uuid && previous.stepHash==ComputeSha256Hex(step) &&
                (wrl.empty() || previous.previewHash==ComputeSha256Hex(wrl)))
                return CachedSupplierModel(p,f);
        }
        StepGeometry bounds;
        if (!step.empty() && (step.size()>24u*1024u*1024u || !ReadStepGeometry(step,bounds)))
            return failure("立创 STEP 待核");
        // Colour comes from the supplier mesh. An out-of-revision companion
        // must never replace the solid, nor is a scaled fallback acceptable.
        fs::create_directories(folder.parent_path());
        const auto tmp=folder.parent_path()/("pending-"+std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!fs::create_directory(tmp)) return failure("无法创建原模目录");
        struct Cleanup { fs::path dir; ~Cleanup(){std::error_code ec; fs::remove_all(dir,ec);} } cleanup{tmp};
        if (!step.empty()) store(tmp/"body.step",step);
        if (!wrl.empty())
        {
            store(tmp/"body.wrl",wrl);
            const auto mesh=Measure3dModelBoundsMm(tmp/"body.wrl");
            if (step.empty())
            {
                if (!mesh.valid) return failure("立创网格无效");
                bounds.low={mesh.min_x_mm,mesh.min_y_mm,mesh.min_z_mm};
                bounds.high={mesh.max_x_mm,mesh.max_y_mm,mesh.max_z_mm};
            }
            else if (!mesh.valid || std::abs(mesh.min_x_mm-bounds.low[0])>.05 ||
                std::abs(mesh.min_y_mm-bounds.low[1])>.05 || std::abs(mesh.min_z_mm-bounds.low[2])>.05 ||
                std::abs(mesh.max_x_mm-bounds.high[0])>.05 || std::abs(mesh.max_y_mm-bounds.high[1])>.05 ||
                std::abs(mesh.max_z_mm-bounds.high[2])>.05) wrl.clear();
        }
        if (wrl.empty()) wrl=StepPreviewWrl(step);
        if (wrl.empty()) return failure("STEP 预览解析失败");
        store(tmp/"body.wrl",wrl);
        const Json meta={{"code",p.lcsc_part},{"mpn",p.mpn},{"uuid",uuid},{"identity",identity(p,f)},
            {"meshOnly",step.empty()},{"size",step.size()},{"previewSize",wrl.size()},{"stepHash",ComputeSha256Hex(step)},
            {"wrlHash",ComputeSha256Hex(wrl)},{"top",bounds.high[2]},{"bottom",bounds.low[2]},
            {"centered",!step.empty() && centered(p,f,bounds)},{"fpHash",ComputeSha256Hex(load(f.disk_mod_path,4u*1024*1024))},{"placement",source},
            {"source","https://easyeda.com"},{"license",license}};
        store(tmp/"source.json",meta.dump(2));
        if (updating)
        {
            if (previous.uuid==uuid && previous.stepHash==meta.at("stepHash").get<std::string>() &&
                previous.previewHash==meta.at("wrlHash").get<std::string>()) return CachedSupplierModel(p,f);
            const auto revision=ComputeSha256Hex(meta.dump());
            const auto version=folder.parent_path()/("v-"+revision);
            if (fs::exists(version))
            {
                // A supplier may revert to a previous revision. Verify before reactivation.
                if (load(version/"source.json",65536)!=meta.dump(2) ||
                    load(version/"body.wrl",32u*1024u*1024u)!=wrl ||
                    (!step.empty() && load(version/"body.step",24u*1024u*1024u)!=step))
                    return failure("历史版本已修改，保留当前版本");
            }
            else
            {
                fs::rename(tmp,version);
                fs::create_directory(tmp);
            }
            store(tmp/"active",revision);
            fs::rename(tmp/"active",revisionPointer(folder));
        }
        else fs::rename(tmp,folder);
        auto installed=CachedSupplierModel(p,f);
        if (installed.file.extension()==".step" && fs::is_regular_file(f.disk_mod_path))
        {
            const auto bound=BindDeviceLand(p,f,installed);
            if (bound.file.empty()) return failure(bound.error);
        }
        return installed;
    }
    catch (...) { return failure("立创原模入库失败"); }
}

SupplierModel CacheImportedModel(const PartRecord& p, const FootprintRecord& f, const LcscFetchedComponent& data)
{
    if (data.lcsc_part!=p.lcsc_part || data.mpn!=p.mpn) return failure("型号不匹配");
    return cacheOriginal(p,f,data.model_3d_uuid,data.model_3d_step_text,data.model_3d_wrl_text,
                         Json::object(),"");
}

SupplierModel ResolveSupplierModel(const PartRecord& p, const FootprintRecord& f,
                                   const SupplierRequest& component, const SupplierRequest& model,
                                   bool refresh)
{
    if (!CanFetchSupplierModel(p,f)) return failure("无可核对的立创型号");
    try
    {
        static std::mutex mutex;
        std::lock_guard guard(mutex);
        const auto hit=CachedSupplierModel(p,f);
        if (!refresh && !hit.file.empty()) return hit;
        const auto folder=directory(p,f);
        if (hit.file.empty() && (fs::exists(folder) || fs::exists(revisionPointer(folder))))
            return failure("库内原模异常，需复核");
        const auto data=component("/api/products/"+p.lcsc_part+"/components?version=6.4.19.5");
        if (data.empty()) return failure("未获取立创资料");
        auto json=Json::parse(data);
        if (!json.value("success",false)) return failure("未查到立创料号");
        const auto& record=json.at("result");
        const auto& params=record.at("dataStr").at("head").at("c_para");
        if (params.value("Supplier Part","")!=p.lcsc_part ||
            ToLowerAscii(TrimAscii(params.value("Manufacturer Part","")))!=ToLowerAscii(TrimAscii(p.mpn)))
            return failure("立创型号不符");
        const auto& package=record.at("packageDetail").at("dataStr");
        std::string uuid;
        Json source;
        for (const auto& shape:package.at("shape"))
        {
            if (!shape.is_string()) continue;
            const auto& line=shape.get_ref<const std::string&>();
            if (!line.starts_with("SVGNODE~")) continue;
            const auto node=Json::parse(line.substr(8),nullptr,false);
            if (!node.is_object() || !node.contains("attrs")) continue;
            const auto& attrs=node.at("attrs");
            if (attrs.value("c_etype","")!="outline3D") continue;
            if (!uuid.empty()) return failure("多模型待核");
            uuid=attrs.value("uuid","");
            source=attrs;
        }
        if (!validId(uuid)) return failure("立创暂无可用模型");
        const auto step=model("/qAxj6KHrDKw4blvCG8QJPs7Y/"+uuid);
        auto preview=ConvertEasyEdaObjToVrml2(model("/3dmodel/"+uuid),0,0,0);
        return cacheOriginal(p,f,uuid,step,std::move(preview),source,package.at("head").value("license",""),refresh);
    }
    catch (const std::exception&) { return failure("立创模型获取失败"); }
}
} // namespace lixteen::library
