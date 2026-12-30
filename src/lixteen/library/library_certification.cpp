#include "lixteen/library/project_binding.h"
#include "lixteen/library/lcsc_importer.h"
#include "library/stock_part_binding.h"
#include "lixteen/library/naming_standard.h"
#include "library/parts_database_internal.h"
#include "lixteen/library/device_catalog.h"
#include "lixteen/library/library_quality_auditor.h"
#include "lixteen/cloud/cloud_sync.h"
#include "lixteen/util/fs.h"
#include "lixteen/library/datasheet_ai_builder.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include "step_geometry.h"
#include <atomic>
#include <locale>
#include <sstream>
#include <iomanip>
#ifdef LIXTEEN_HAS_SQLITE3
#include <sqlite3.h>
#endif

namespace lixteen::library
{
using namespace db_detail;
namespace
{
namespace fs = std::filesystem;
using lixteen::cloud::ComputeSha256Hex;
using lixteen::util::PathFromUtf8;

std::string contents(const fs::path& f)
{
    std::error_code ec;
    const auto size = fs::file_size(f, ec);
    if (ec || size == 0 || size > 256ULL*1024*1024 || !fs::is_regular_file(f, ec)) return {};
    std::ifstream in(f,std::ios::binary);
    std::string s(static_cast<size_t>(size), '\0');
    if (!in.read(s.data(), static_cast<std::streamsize>(size)) || in.peek() != EOF) return {};
    return s;
}

std::string hashOf(const std::string& s)
{
    if (s.empty()) return {};
    auto h = ComputeSha256Hex(s);
    return h.size() == 64 ? h : std::string{};
}

// Read only top-level definitions, never a unit, quoted comment or a similarly
// named symbol. Adding a neighbour in a combined library must not revoke this one.
std::string definition(std::string_view data, const std::string& name)
{
    const std::string key = "(symbol \"" + EscapeSexprString(name) + "\"";
    int depth = 0;
    bool quoted = false, escaped = false;
    size_t begin = std::string_view::npos;
    std::string result;
    for (size_t i=0; i<data.size(); ++i)
    {
        const char c=data[i];
        if (quoted)
        {
            if (escaped) escaped=false;
            else if (c=='\\') escaped=true;
            else if (c=='"') quoted=false;
            continue;
        }
        if (c=='"') quoted=true;
        if (c=='(' && ++depth==2 && data.substr(i,key.size())==key)
        {
            if (!result.empty()) return {};
            begin=i;
        }
        if (c==')')
        {
            if (--depth<0) return {};
            if (depth==1 && begin!=std::string_view::npos)
            {
                result=data.substr(begin,i-begin+1);
                begin=std::string_view::npos;
            }
        }
    }
    return depth || quoted ? std::string{} : result;
}

struct Files
{
    std::string symbol, mod, model, wrl, digest, boundModelUri;
    fs::path path;
    std::string problem;
};

// A stock part may share a symbol with other packages. Check its exact
// seeded binding independently of the optional default on the drawing.
bool stockBinding(const PartRecord& p,const SymbolRecord& s,const FootprintRecord& f,const std::string& original,const DeviceResources& res)
{
    if (p.sync_source!="builtin" || (s.source_kind!="builtin" && original.empty()) || (!res.active() && f.source_kind!="builtin")) return false;
    const auto& records=BuiltinPartsCatalog();
    const auto it=std::find_if(records.begin(),records.end(),[&](const auto& item){return item.part_id==p.part_id;});
    return it!=records.end() && it->symbol_lib_id==(original.empty()?p.symbol_lib_id:original) && it->footprint_id==(res.active()?res.originalFootprint:p.footprint_id) &&
           it->manufacturer==p.manufacturer && it->mpn==p.mpn &&
           // Match syncPartHeightsFromFootprintsLocked without treating an
           // absent catalog height as an explicit zero millimetre model.
           (it->height_mm==p.height_mm || (it->height_mm<=0 && p.height_mm==(res.active()?res.originalHeight:f.body_z_mm)));
}

bool completeMap(const LibraryAuditReport& a,const SymbolRecord& s,const FootprintRecord& f)
{
    if (!a.passed || a.matched_pin_count<=0 || a.matched_pin_count!=a.symbol_pin_count ||
        a.footprint_pad_count!=a.matched_pin_count || (s.pin_count>0 && s.pin_count!=a.matched_pin_count))
        return false;
    // Pin count in the catalog may describe just the package perimeter.
    // Compare the actual unique numbers, and allow only known extra contacts.
    if (f.source_kind=="builtin")
    {
        const auto n=a.matched_pin_count, copper=a.dimensions.copper_pad_count;
        if (f.footprint_id=="USB_C_Receptacle_PowerOnly") return n==5 && copper==10;
        if (f.footprint_id=="MOD_ESP32-S3-WROOM-1_18x25.5") return n==41 && copper==49;
        if (f.footprint_id=="SOT-223-3" || f.footprint_id=="TO-263-5" || f.footprint_id=="ESOP-8-TP4056")
            return n==f.pin_count && copper==n+1;
        if (f.kicad_fpid.find("_EP")!=std::string::npos && f.package_family=="qfn_qfp")
            return n==f.pin_count+1 && copper==n;
    }
    return a.dimensions.copper_pad_count==a.matched_pin_count &&
           (f.pin_count<=0 || f.pin_count==a.matched_pin_count);
}

Files snapshot(const PartRecord& p, const SymbolRecord* s, const FootprintRecord* f,const std::string& original,const DeviceResources& res)
{
    Files a;
    if (!s || !f || p.symbol_lib_id!=s->symbol_id ||
        (p.footprint_id!=f->footprint_id && p.footprint_id!=f->kicad_fpid))
    {
        a.problem="缺少精确符号或封装绑定";
        return a;
    }
    a.symbol=definition(contents(s->disk_sym_lib_path),s->symbol_name);
    a.mod=contents(f->disk_mod_path);
    if (a.symbol.empty() || a.mod.empty())
    {
        a.problem="符号或封装源文件缺失、重复或不可读";
        return a;
    }
    const auto fp=StripLibPrefix(f->kicad_fpid);
    const bool builtin=stockBinding(p,*s,*f,original,res);
    if (p.sync_source=="builtin" && !builtin)
    {
        a.problem="内置料号与目录中的型号、符号、封装或高度不一致";
        return a;
    }
    auto expected=f->kicad_fpid;
    if (builtin && original.empty())
    {
        expected=s->default_footprint_id;
        if (stock::PlainPassive(s->symbol_id) && !expected.empty())
        {
            a.problem="普通阻容感符号仍携带默认封装";
            return a;
        }
        for (const auto& item:BuiltinFootprintCatalog())
            if (item.footprint_id==expected) { expected=item.kicad_fpid; break; }
    }
    // A reusable drawing can leave its footprint property empty. The concrete
    // device still has to resolve a unique land, model and pin map.
    if ((!original.empty() || p.sync_source=="user") &&
        a.symbol.find("(property \"Footprint\" \"\"")!=std::string::npos) expected.clear();
    // A device may deliberately choose a different land from the symbol's default.
    // Change only the in-memory copy used in this revision, never the shared drawing.
    if (res.active() && res.originalFootprint!=p.footprint_id)
    {
        const std::string key="(property \"Footprint\" \"";
        const auto start=a.symbol.find(key);
        const auto end=start==std::string::npos?start:a.symbol.find('"',start+key.size());
        if (end==std::string::npos || start!=a.symbol.rfind(key))
        {a.problem="符号缺少唯一封装属性";return a;}
        expected=f->kicad_fpid;
        a.symbol.replace(start+key.size(),end-start-key.size(),EscapeSexprString(expected));
    }
    if (fp.empty() || !std::string_view(a.mod).starts_with("(footprint \""+EscapeSexprString(fp)+"\"") ||
        a.symbol.find("(property \"Footprint\" \""+EscapeSexprString(expected)+"\"")==std::string::npos)
    {
        a.problem="文件中的符号默认值或实体封装与目录不一致";
        return a;
    }
    if (res.active())
    {
        if (!res.problem.empty()) {a.problem=res.problem;return a;}
        if (p.footprint_id==res.originalFootprint)
        {
            const auto prior=CachedSupplierModel(p,*f);
            if (prior.file.extension()==".step")
            {
                const auto bound=BindDeviceLand(p,*f,prior);
                if (bound.file.empty()) {a.problem=bound.error;return a;}
                a.mod=bound.text;
            }
        }
        a.path=res.model;
        a.model=hashOf(contents(a.path));
        if (a.model.empty() || (!res.modelHash.empty() && a.model!=res.modelHash))
        {a.problem="个人模型丢失或被修改，请重新选择";return a;}
        if (a.path.extension()!=".wrl")
        {
            auto sibling=a.path;
            a.wrl=hashOf(contents(sibling.replace_extension(".wrl")));
        }
        // All model paths are local library assets, transformed on a per-device copy.
        a.boundModelUri=PathToUtf8String(a.path);
        std::replace(a.boundModelUri.begin(),a.boundModelUri.end(),'\\','/');
        std::ostringstream clause;
        clause.imbue(std::locale::classic());
        clause<<std::setprecision(12)<<"(model \""<<EscapeSexprString(a.boundModelUri)
              <<"\" (offset (xyz "<<res.x<<' '<<res.y<<' '<<res.z
              <<")) (scale (xyz 1 1 1)) (rotate (xyz 0 0 "<<res.clockwise<<")))";
        const auto start=a.mod.find("(model ");
        if (start==std::string::npos)
        {
            const auto close=a.mod.rfind(')');
            if (close==std::string::npos) {a.problem="封装文件不完整";return a;}
            a.mod.insert(close,clause.str()+"\n");
        }
        else
        {
            std::string_view old;
            std::size_t end=0;
            if (start!=a.mod.rfind("(model ") || !TryExtractSubExpr(a.mod,start,old,end))
            {a.problem="封装有多个模型或引用损坏，请先在副本中整理";return a;}
            a.mod.replace(start,old.size(),clause.str());
        }
    }
    else
    {
        const auto supplier=CachedSupplierModel(p,*f);
        if (supplier.file.empty() && HasSupplierRegistration(p,*f))
        {
            a.problem="已绑定的立创原模缺失或不完整，禁止回退通用模型";
            return a;
        }
        // Use the very revision whose metadata we just read, even if a cache sync switches revisions.
        a.path=supplier.file.empty() ? stock::PartModel(&p,*f) : supplier.file;
        if (builtin)
        {
            const auto dir=Model3dShapesDirForFpLib(f->kicad_fpid.substr(0,f->kicad_fpid.find(':')));
            const auto name=stock::HeightVariant(*f,p.height_mm);
            const auto uri="(model \"${KICAD10_3DMODEL_DIR}/"+dir+"/"+fp+".wrl\"";
            const bool bare=stock::BareTestPoint(p);
            const auto root=f->disk_mod_path.parent_path().parent_path().parent_path();
            if (bare ? (!a.path.empty() || a.mod.find("(model ")!=std::string::npos) :
                ((supplier.file.empty() && a.path!=root/"3dmodels"/dir/((name.empty()?fp:name)+".step")) ||
                 a.mod.find(uri)==std::string::npos || a.mod.find("(model ")!=a.mod.rfind("(model ")))
            {
                a.problem="器件封装与模型引用不一致";
                return a;
            }
        }
        if (!a.path.empty())
        {
            a.model=hashOf(contents(a.path));
            auto alt=a.path;
            alt.replace_extension(".wrl");
            if (alt!=a.path)
            {
                std::error_code ec;
                if (fs::exists(alt,ec))
                {
                    a.wrl=hashOf(contents(alt));
                    if (a.wrl.empty()) { a.problem="配套 WRL 无法读取"; return a; }
                }
            }
        }
        if (!supplier.file.empty())
        {
            if (supplier.file.extension()==".wrl")
            {
                a.problem="立创仅提供网格，STEP 和装配位置待核";
                return a;
            }
            if (supplier.stepHash!=a.model || supplier.previewHash!=a.wrl)
            {
                a.problem="立创模型内容已变化，需重新导入并审核";
                return a;
            }
            const auto bound=BindDeviceLand(p,*f,supplier);
            if (bound.file.empty()) {a.problem=bound.error; return a;}
            a.mod=bound.text;
            const auto root=f->disk_mod_path.parent_path().parent_path().parent_path();
            a.boundModelUri="$" "{KICAD10_3DMODEL_DIR}/"+supplier.file.lexically_relative(root/"3dmodels").generic_string();
        }
        if (builtin && !stock::BareTestPoint(p) && (a.model.empty() || a.wrl.empty()))
        {
            a.problem="内置型号缺少配套 STEP 或 WRL";
            return a;
        }
    }
    std::string input="library-review/1";
    auto add=[&](const std::string& field) { input+=std::to_string(field.size())+":"+field; };
    add(p.part_id); add(p.symbol_lib_id); add(p.footprint_id); add(p.mpn); add(p.lcsc_part);
    add(p.manufacturer); add(p.value); add(p.datasheet_url); add(p.specs); add(p.package_code);
    add(p.category); add(s->default_footprint_id);
    add(s->source_kind); add(f->source_kind);
    add(std::to_string(s->pin_count)); add(std::to_string(f->pin_count));
    add(std::to_string(p.revision)); add(std::to_string(s->revision)); add(std::to_string(f->revision));
    add(s->symbol_id); add(f->footprint_id); add(f->kicad_fpid); add(PathToUtf8String(s->disk_sym_lib_path));
    add(PathToUtf8String(f->disk_mod_path)); add(PathToUtf8String(a.path));
    add(a.symbol); add(a.mod); add(a.model); add(a.wrl);
    a.digest=hashOf(input);
    if (a.digest.empty()) a.problem="无法计算文件摘要";
    return a;
}

#ifdef LIXTEEN_HAS_SQLITE3
struct Statement
{
    sqlite3_stmt* st=nullptr;
    Statement(void* db,const char* sql)
    {
        if (db) sqlite3_prepare_v2(static_cast<sqlite3*>(db),sql,-1,&st,nullptr);
    }
    ~Statement(){sqlite3_finalize(st);}
    bool bind(int i, const std::string& v) const
    {
        return st && sqlite3_bind_text(st,i,v.data(),int(v.size()),SQLITE_TRANSIENT)==SQLITE_OK;
    }
    std::string col(int i) const
    {
        auto str=sqlite3_column_text(st,i);
        return str ? std::string(reinterpret_cast<const char*>(str),sqlite3_column_bytes(st,i)) : "";
    }
};

constexpr const char* catalogActor = "LCSC_MATCH_V1";

// A separate receipt at the third ledger step, never a measurement or a grade-4 event.
constexpr const char* humanReference = "LCSC_HUMAN_V1";
std::string humanDigest(const std::string& fingerprint, const std::string& actor, const std::string& notes)
{
    return hashOf(std::string(humanReference) + "/" + fingerprint + "/" +
                  std::to_string(actor.size()) + "/" + actor + "/" + notes);
}

LibraryEvidence catalogExemption(const PartRecord& part)
{
    LibraryEvidence e;
    e.target = 2;
    e.reviewer = catalogActor;
    e.reference = part.lcsc_part + " / " + part.mpn + " / " + part.package_code;
    e.findings = "立创编码、型号、封装匹配，免人工核图";
    return e;
}

bool eligibleForExemption(const PartRecord& p, const FootprintRecord& fp)
{
    if (p.sync_source == "lcsc") return true;
    if (p.sync_source != "builtin" || p.package_code != fp.standard_code) return false;
    // Stock records with a verified LCSC identity only. stockBinding has checked the remaining fields.
    for (const auto& item : BuiltinPartsCatalog())
        if (item.part_id == p.part_id)
            return item.lcsc_part == p.lcsc_part && item.package_code == p.package_code;
    return false;
}

std::string catalogDigest(const PartRecord& p, const std::string& fingerprint)
{
    const auto e = catalogExemption(p);
    return hashOf(e.reviewer + "/" + fingerprint + "/" + p.sync_source + "/" + e.reference + "/" + e.findings);
}

bool record(void* db, const PartRecord& part, const FootprintRecord& fp, const LibraryReview& prior,
            const LibraryEvidence& e, const std::string& docHash)
{
    // Conditional INSERT serializes approvals including separate program instances.
    Statement sql(db,
        "INSERT INTO library_review(pid,sid,fid,digest,grade,actor,ref,notes,doc,doc_hash,created)"
        " SELECT ?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,strftime('%s','now')"
        " WHERE ?11=(SELECT coalesce(max(seq),0) FROM library_review WHERE pid=?1 AND revoked='')");
    return sql.bind(1,part.part_id) && sql.bind(2,part.symbol_lib_id) && sql.bind(3,fp.footprint_id) &&
        sql.bind(4,prior.fingerprint) && sqlite3_bind_int(sql.st,5,e.target)==SQLITE_OK &&
        sql.bind(6,e.reviewer) && sql.bind(7,e.reference) && sql.bind(8,e.findings) &&
        sql.bind(9,PathToUtf8String(e.document)) && sql.bind(10,docHash) &&
        sqlite3_bind_int64(sql.st,11,prior.event)==SQLITE_OK && sqlite3_step(sql.st)==SQLITE_DONE &&
        sqlite3_changes(static_cast<sqlite3*>(db))==1;
}
#endif
} // namespace

ProjectRevisionSource ProjectBinding::capture(PartsDatabase& db, const std::string& id, bool trial)
{
    std::unique_lock lock(db.m_mutex);
    const auto* p = db.findPartLocked(id);
    if (!p || p->part_id != id) throw std::runtime_error("找不到精确的器件 ID");
    const auto review = db.reviewLocked(*p, false, nullptr, false);
    if (!trial && (!review.formal() || p->mpn.empty() || p->manufacturer.empty()))
        throw std::runtime_error("请选择有制造商、完整原厂型号和有效核查记录的器件");
    const auto* s = db.findSymbolLocked(p->symbol_lib_id);
    const auto* f = db.findFootprintLocked(p->footprint_id);
    auto a = snapshot(*p, s, f, db.originalSymbolLocked(*p),db.resourcesLocked(*p));
    if (!s || !f || !a.problem.empty() || a.digest != review.fingerprint || (a.model.empty() && !stock::BareTestPoint(*p)))
        throw std::runtime_error("审核版本与读取的符号、封装或模型不一致");
    const auto audit = AuditBoundLibraryItemLrc(a.symbol, a.mod, f->footprint_id, p->category, {}, f->source_kind, a.boundModelUri);
    if (!completeMap(audit,*s,*f))
        throw std::runtime_error("工程快照逐脚校验不通过");
    ProjectRevisionSource result;
    result.part = *p;
    result.symbol = s->symbol_name;
    result.footprint = StripLibPrefix(f->kicad_fpid);
    result.symbolText = std::move(a.symbol);
    result.footprintText = std::move(a.mod);
    result.model = contents(a.path);
    result.extension = ToLowerAscii(PathToUtf8String(a.path.extension()));
    if (!a.wrl.empty()) result.companion = contents(a.path.replace_extension(".wrl"));
    if (hashOf(result.model) != a.model || hashOf(result.companion) != a.wrl)
        throw std::runtime_error("复制时模型发生变化");
    result.pins = audit.matched_pin_count;
    result.digest = a.digest;
    result.released = !trial;
    result.revision = "D" + std::to_string(p->revision) + " S" + std::to_string(s->revision) +
                      " F" + std::to_string(f->revision);
    return result;
}

bool ProjectBinding::Withdrawn(const PartsDatabase& db, const LockedDevice& item)
{
#ifdef LIXTEEN_HAS_SQLITE3
    std::shared_lock lock(db.m_mutex);
    if (db.m_sqlite)
    {
        Statement q(db.m_sqlite, "SELECT revoked FROM library_review WHERE pid=?1 AND digest=?2 "
                                 "AND (grade=?3 OR (?3=4 AND grade=3 AND ref='LCSC_HUMAN_V1')) ORDER BY seq DESC LIMIT 1");
        if (!q.bind(1, item.part) || !q.bind(2, item.sourceDigest) ||
            sqlite3_bind_int(q.st,3,item.released ? 4 : 1)!=SQLITE_OK)
            throw std::runtime_error("无法查询撤回记录");
        const int rc = sqlite3_step(q.st);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) throw std::runtime_error("无法读取撤回记录");
        return rc == SQLITE_ROW && !q.col(0).empty();
    }
#endif
    return false;
}

CatalogDetail DeviceCatalog::inspect(Index row) const
{
    CatalogDetail d;
    const auto& binding=bindings().at(row);
    const auto* p=part(row);
    const auto* s=symbol(row);
    const auto* f=footprint(row);
    const auto* m=model(row);
    d.problem=binding.issue;
    auto report=[&](const std::string& message) {
        if (!d.problem.empty()) d.problem+=" · ";
        d.problem+=message;
    };
    auto local=[](const fs::path& path) {
        std::error_code ec;
        return !path.empty() && !util::IsUncOrDevicePath(path) && fs::is_regular_file(path,ec)
            && fs::file_size(path,ec)>0 && !ec;
    };
    std::string symbolText, modText;
    if (s)
    {
        if (local(s->disk_sym_lib_path))
            symbolText=definition(contents(s->disk_sym_lib_path),s->symbol_name);
        d.symbolFile=!symbolText.empty();
        if (!d.symbolFile) report("缺少可读取的符号定义");
    }
    if (f)
    {
        if (local(f->disk_mod_path)) modText=contents(f->disk_mod_path);
        bool smd=false, tht=false;
        const auto name=StripLibPrefix(f->kicad_fpid);
        d.footprintFile=!name.empty() &&
            util::TrimAsciiView(modText).starts_with("(footprint \""+EscapeSexprString(name)+"\"") &&
            ParseKicadModFilePreview(f->disk_mod_path,d.geometry,smd,tht);
        if (!d.footprintFile) report("封装文件缺失或名称不符");
    }
    if (m)
    {
        d.modelFile=local(m->file);
        d.companionFile=local(m->companion);
        if (!d.modelFile) report("模型文件缺失");
        if (p && p->sync_source=="builtin" && !d.companionFile && m->file.parent_path().parent_path().filename()!="LX_3D_User.3dshapes") report("配套 WRL 缺失");
    }
    if (d.symbolFile && d.footprintFile)
    {
        if ((s->lib_nick=="VL_Headers" || s->lib_nick=="VL_Reviewed") &&
            symbolText.find("(property \"Footprint\" \""+EscapeSexprString(f->kicad_fpid)+"\"")==std::string::npos)
            report("连接器符号的默认封装与器件不一致");
        d.audit=AuditLibraryItemLrc(symbolText,modText,f->footprint_id,p?p->category:s->category,
                                     {},f->source_kind);
        if (!d.audit.passed) report(d.audit.summary);
    }
    return d;
}

// Symbol preferences are a user overlay, never a second part or a replacement
// for an original catalog record. A changed SKU or footprint invalidates it.
std::string PartsDatabase::originalSymbolLocked(const PartRecord& part) const
{
#ifdef LIXTEEN_HAS_SQLITE3
    Statement q(m_sqlite,"SELECT original FROM symbol_preferences WHERE pid=?1 AND preferred=?2 AND fid=?3 AND mpn=?4 AND maker=?5 AND code=?6");
    if (q.bind(1,part.part_id) && q.bind(2,part.symbol_lib_id) && q.bind(3,part.footprint_id) &&
        q.bind(4,part.mpn) && q.bind(5,part.manufacturer) && q.bind(6,part.lcsc_part) &&
        sqlite3_step(q.st)==SQLITE_ROW) return q.col(0);
#endif
    return {};
}

void PartsDatabase::loadSymbolPreferencesLocked()
{
#ifdef LIXTEEN_HAS_SQLITE3
    Statement lands(m_sqlite,"SELECT pid,original,preferred,mpn,maker,code FROM device_resources");
    while (lands.st && sqlite3_step(lands.st)==SQLITE_ROW)
        for (auto& p:m_parts)
            if (p.part_id==lands.col(0) && p.footprint_id==lands.col(1) &&
                p.mpn==lands.col(3) && p.manufacturer==lands.col(4) && p.lcsc_part==lands.col(5))
            {
                p.footprint_id=lands.col(2);
                break;
            }
    Statement q(m_sqlite,"SELECT pid,original,preferred,fid,mpn,maker,code FROM symbol_preferences");
    while (q.st && sqlite3_step(q.st)==SQLITE_ROW)
    {
        for (auto& p : m_parts)
            if (p.part_id==q.col(0) && p.symbol_lib_id==q.col(1) && p.footprint_id==q.col(3) &&
                p.mpn==q.col(4) && p.manufacturer==q.col(5) && p.lcsc_part==q.col(6))
            {
                p.symbol_lib_id=q.col(2);
                break;
            }
    }
    invalidateReuseCacheLocked();
#endif
}

std::string PartsDatabase::OriginalSymbol(const std::string& id) const
{
    std::shared_lock lock(m_mutex);
    const auto* p=findPartLocked(id);
    return p && p->part_id==id ? originalSymbolLocked(*p) : std::string{};
}

namespace
{
std::string checkLink(const SymbolRecord* s, const FootprintRecord* f, const std::string& category,
                      const std::string& boundLand={})
{
    if (!s || !f) return "请选择可读取的符号和封装";
    const auto text=definition(contents(s->disk_sym_lib_path),s->symbol_name);
    const auto mod=boundLand.empty()?contents(f->disk_mod_path):boundLand;
    if (text.empty() || mod.empty()) return "找不到符号或封装源文件";
    if (boundLand.empty() && text.find("(property \"Footprint\" \"\"")==std::string::npos &&
        text.find("(property \"Footprint\" \""+EscapeSexprString(f->kicad_fpid)+"\"")==std::string::npos)
        return "符号已有其他默认封装，请先清空默认封装或选择一致的封装";
    const auto report=AuditLibraryItemLrc(text,mod,f->footprint_id,category,{},f->source_kind);
    for (const auto& row : report.pin_pad_table)
        if (!row.has_symbol || !row.has_pad || row.status=="duplicate_pin")
            return row.pin_number+" 号"+(!row.has_pad ? "缺焊盘" : !row.has_symbol ? "缺引脚" : "引脚重复");
    if (!report.matched_pin_count || report.matched_pin_count!=report.symbol_pin_count ||
        report.matched_pin_count!=report.footprint_pad_count || (s->pin_count>0 && s->pin_count!=report.matched_pin_count))
        return "引脚与焊盘编号不完整，请逐脚核对";
    return {};
}
}

std::string PartsDatabase::CheckSymbolLink(const std::string& sid,const std::string& fid) const
{
    std::shared_lock lock(m_mutex);
    const auto* s=findSymbolLocked(sid);
    const auto* f=findFootprintLocked(fid);
    if (!s || s->symbol_id!=sid || !f || (f->footprint_id!=fid && f->kicad_fpid!=fid))
        return "符号或封装的完整名称未匹配";
    return checkLink(s,f,s->category);
}

#include "personal_resources.inc"

bool PartsDatabase::SetPreferredSymbol(const std::string& id,const std::string& expected,
                                       const std::string& selected,std::string& error)
{
    std::unique_lock lock(m_mutex);
    error.clear();
    auto fail=[&](std::string msg){ error=std::move(msg); return false; };
#ifdef LIXTEEN_HAS_SQLITE3
    auto it=std::find_if(m_parts.begin(),m_parts.end(),[&](const PartRecord& p){return p.part_id==id;});
    if (it==m_parts.end() || it->symbol_lib_id!=expected) return fail("器件已变化，请重新选择");
    auto original=originalSymbolLocked(*it);
    if (original.empty()) original=expected;
    const bool restore=selected.empty() || selected==original;
    const auto next=restore ? original : selected;
    if (next==expected) return true;
    const auto* s=findSymbolLocked(next);
    const auto* f=findFootprintLocked(it->footprint_id);
    if (!s || s->symbol_id!=next || !f ||
        (f->footprint_id!=it->footprint_id && f->kicad_fpid!=it->footprint_id))
        return fail("原符号或封装缺失，未更改引用");
    if (!restore)
    {
        if (s->source_kind=="builtin" || s->reference_prefix=="#PWR")
            return fail("请选择自己的非电源网络符号");
        auto proposed=*it;
        proposed.symbol_lib_id=next;
        const auto resource=snapshot(proposed,s,f,original,resourcesLocked(proposed));
        if (!resource.problem.empty()) return fail(resource.problem);
        error=checkLink(s,f,it->category,resource.mod);
        if (!error.empty()) return false;
        const auto audit=AuditBoundLibraryItemLrc(resource.symbol,resource.mod,f->footprint_id,it->category,{},f->source_kind,resource.boundModelUri);
        if (!completeMap(audit,*s,*f))
            return fail(audit.issues.empty() ? "编号或焊盘未通过核对" : audit.issues.front().message);
    }
    auto* db=static_cast<sqlite3*>(m_sqlite);
    if (!db || sqlite3_exec(db,"SAVEPOINT prefer_symbol",nullptr,nullptr,nullptr)!=SQLITE_OK)
        return fail("无法开始保存");
    Statement q(db,restore?"DELETE FROM symbol_preferences WHERE pid=?1":
        "INSERT OR REPLACE INTO symbol_preferences(pid,original,preferred,fid,mpn,maker,code) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!q.bind(1,id) || (!restore && (!q.bind(2,original) || !q.bind(3,next) || !q.bind(4,it->footprint_id) ||
        !q.bind(5,it->mpn) || !q.bind(6,it->manufacturer) || !q.bind(7,it->lcsc_part))) ||
        sqlite3_step(q.st)!=SQLITE_DONE || !revokeReviewLocked('p',id,"更换器件符号") ||
        sqlite3_exec(db,"RELEASE prefer_symbol",nullptr,nullptr,nullptr)!=SQLITE_OK)
    {
        sqlite3_exec(db,"ROLLBACK TO prefer_symbol; RELEASE prefer_symbol",nullptr,nullptr,nullptr);
        return fail("符号关联保存失败");
    }
    it->symbol_lib_id=next;
    it->verify_status="unverified";
    it->verified_note="符号已变更，待核查";
    invalidateReuseCacheLocked();
    return true;
#else
    return fail("本构建缺少 SQLite");
#endif
}

bool PartsDatabase::CreateLinkedPart(PartRecord rec,std::string& error)
{
    std::unique_lock lock(m_mutex);
    const auto* s=findSymbolLocked(rec.symbol_lib_id);
    const auto* f=findFootprintLocked(rec.footprint_id);
    if (!s || s->symbol_id!=rec.symbol_lib_id || !f ||
        (f->footprint_id!=rec.footprint_id && f->kicad_fpid!=rec.footprint_id))
    {
        error="请选择精确的符号、封装"; return false;
    }
    if (rec.mpn.empty() || rec.manufacturer.empty()) { error="请填写型号和厂商"; return false; }
    error=checkLink(s,f,rec.category);
    if (!error.empty()) return false;
    rec.part_id="USR_"+hashOf(util::ToLowerAscii(rec.manufacturer)+"\n"+util::ToLowerAscii(rec.mpn)).substr(0,20);
    for (const auto& p : m_parts)
        if (p.part_id==rec.part_id || (!rec.lcsc_part.empty() && util::ToLowerAscii(rec.lcsc_part)==util::ToLowerAscii(p.lcsc_part)) ||
            (util::ToLowerAscii(rec.mpn)==util::ToLowerAscii(p.mpn) && util::ToLowerAscii(rec.manufacturer)==util::ToLowerAscii(p.manufacturer)))
        {
            error="型号已存在，请在该器件上更换符号"; return false;
        }
    rec.footprint_id=f->footprint_id;
    rec.package_code=f->standard_code;
    rec.sync_source="user";
    rec.value=rec.mpn;
    rec.title=rec.mpn+" · "+rec.manufacturer;
    rec.keywords=rec.title+" "+rec.specs+" "+rec.lcsc_part;
    return upsertCustomPartLocked(rec,&error);
}

bool PartsDatabase::initLibraryReviewLocked()
{
#ifdef LIXTEEN_HAS_SQLITE3
    auto* db=static_cast<sqlite3*>(m_sqlite);
    return db && sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS device_resources("
        "pid TEXT PRIMARY KEY COLLATE NOCASE,original TEXT NOT NULL,preferred TEXT NOT NULL,"
        "mpn TEXT NOT NULL,maker TEXT NOT NULL,code TEXT NOT NULL,"
        "hash TEXT NOT NULL,filename TEXT NOT NULL,x REAL NOT NULL,y REAL NOT NULL,z REAL NOT NULL,rz INTEGER NOT NULL);"
        "CREATE TRIGGER IF NOT EXISTS remove_device_resources AFTER DELETE ON parts "
        "BEGIN DELETE FROM device_resources WHERE pid=OLD.part_id; END;"
        "CREATE TABLE IF NOT EXISTS symbol_preferences("
        "pid TEXT PRIMARY KEY COLLATE NOCASE,original TEXT NOT NULL,preferred TEXT NOT NULL,"
        "fid TEXT NOT NULL,mpn TEXT NOT NULL,maker TEXT NOT NULL,code TEXT NOT NULL);"
        "CREATE TRIGGER IF NOT EXISTS remove_symbol_preference AFTER DELETE ON parts "
        "BEGIN DELETE FROM symbol_preferences WHERE pid=OLD.part_id; END;"
        "CREATE TABLE IF NOT EXISTS library_review("
        "seq INTEGER PRIMARY KEY AUTOINCREMENT,pid TEXT NOT NULL COLLATE NOCASE,sid TEXT NOT NULL COLLATE NOCASE,"
        "fid TEXT NOT NULL COLLATE NOCASE,digest TEXT NOT NULL,grade INTEGER NOT NULL CHECK(grade BETWEEN 1 AND 4),"
        "actor TEXT NOT NULL,ref TEXT NOT NULL,notes TEXT NOT NULL,doc TEXT NOT NULL,doc_hash TEXT NOT NULL,"
        "created INTEGER NOT NULL,revoked TEXT NOT NULL DEFAULT '');"
        "CREATE UNIQUE INDEX IF NOT EXISTS current_review ON library_review(pid,grade) WHERE revoked='';"
        "CREATE INDEX IF NOT EXISTS live_review ON library_review(grade,pid) WHERE revoked='';",
        nullptr,nullptr,nullptr)==SQLITE_OK;
#else
    return false;
#endif
}

bool PartsDatabase::revokeReviewLocked(char kind,const std::string& key,const std::string& why) const
{
#ifdef LIXTEEN_HAS_SQLITE3
    if (!m_sqlite) return true;
    Statement sql(m_sqlite,kind=='p' ? "UPDATE library_review SET revoked=?2 WHERE pid=?1 AND revoked=''" :
                           kind=='s' ? "UPDATE library_review SET revoked=?2 WHERE sid=?1 AND revoked=''" :
                                       "UPDATE library_review SET revoked=?2 WHERE fid=?1 AND revoked=''");
    return sql.bind(1,key) && sql.bind(2,std::to_string(NowUnixSeconds())+" "+why) &&
           sqlite3_step(sql.st)==SQLITE_DONE;
#else
    return true;
#endif
}

LibraryReview PartsDatabase::reviewLocked(const PartRecord& p,bool audit,const LibraryEvidence* evidence) const
{
    return reviewLocked(p,audit,evidence,true);
}

LibraryReview PartsDatabase::reviewLocked(const PartRecord& p, bool audit, const LibraryEvidence* request, bool allowRevoke) const
{
    LibraryReview r;
    auto fail=[&](const std::string& reason){ r.problem=reason; return r; };
#ifdef LIXTEEN_HAS_SQLITE3
    if (!m_sqlite) return fail("认证需要 SQLite 审核记录");
    const auto* sym=findSymbolLocked(p.symbol_lib_id);
    const auto* fp=findFootprintLocked(p.footprint_id);
    const auto a=snapshot(p,sym,fp,originalSymbolLocked(p),resourcesLocked(p));
    r.fingerprint=a.digest;
    bool changed=!a.problem.empty();
    std::set<std::string> docs;
    {
        Statement rows(m_sqlite,"SELECT seq,grade,digest,actor,ref,notes,doc,doc_hash,created "
            "FROM library_review WHERE pid=?1 AND revoked='' ORDER BY seq");
        if (!rows.bind(1,p.part_id)) return fail("无法读取审核记录");
        int rc;
        while ((rc=sqlite3_step(rows.st))==SQLITE_ROW)
        {
            const int level=sqlite3_column_int(rows.st,1);
            changed |= rows.col(2)!=a.digest || level!=r.level+1;
            const bool exempt = level == 2 && rows.col(3) == catalogActor && rows.col(6).empty();
            const bool human = level == 3 && rows.col(4) == humanReference && rows.col(6).empty();
            if (human)
            {
                changed |= !r.catalogMatched || TrimAscii(rows.col(3)).empty() || rows.col(5).empty() ||
                           rows.col(7).empty() || rows.col(7) != humanDigest(a.digest, rows.col(3), rows.col(5));
                r.catalogConfirmed = !changed;
            }
            else if (exempt)
            {
                r.catalogMatched = true;
                const auto e = catalogExemption(p);
                changed |= !fp || resourcesLocked(p,false).active() || !eligibleForExemption(p, *fp) || rows.col(4) != e.reference ||
                           rows.col(5) != e.findings || rows.col(7).empty() || rows.col(7) != catalogDigest(p, a.digest);
            }
            else if (level>1)
            {
                const auto digest=hashOf(contents(PathFromUtf8(rows.col(6))));
                changed |= digest.empty() || digest!=rows.col(7) || !docs.insert(digest).second;
            }
            r.event=sqlite3_column_int64(rows.st,0);
            r.level=level;
            if (human)
                r.history += "联网＋人工确认 · " + rows.col(3) + " · " + rows.col(5) + "\n";
            else if (level == 1)
                r.history += "结构核查 · " + rows.col(5).substr(0, rows.col(5).find("（待人工签核）")) + "\n";
            else
                r.history += (exempt ? "立创联网核查 · " : "L"+std::to_string(level)+" · "+rows.col(3)+" · ")+
                             rows.col(4)+" · "+rows.col(5)+"\n";
        }
        if (rc!=SQLITE_DONE) return fail("无法完成审核记录检查");
    }
    if (changed)
    {
        if (allowRevoke && r.event && !revokeReviewLocked('p',p.part_id,"文件、绑定或证据已变化"))
            return fail("无法撤销旧审核，已停止放行");
        r.level=0; r.event=0; r.history.clear(); r.catalogMatched=r.catalogConfirmed=false;
        if (!a.problem.empty()) return fail(a.problem);
        if (request || !audit) return fail(allowRevoke ? "内容或证据已变更，原审核已撤销" : "文件或凭证不再匹配");
    }
    if (!audit) return r;
    const bool assembly=request && request->target>=3;
    if (assembly && !resourcesLocked(p,false).active())
    {
        const auto model=CachedSupplierModel(p,*fp);
        if (!model.file.empty() && !model.boardDatum)
            return fail(model.status+"，禁止直接装配");
    }
    const auto report=AuditBoundLibraryItemLrc(a.symbol,a.mod,fp->footprint_id,p.category,
                                          assembly ? a.path : fs::path{},fp->source_kind,a.boundModelUri);
    r.pins=report.matched_pin_count;
    r.pitch=report.dimensions.pitch_mm;
    r.drill=report.dimensions.typical_drill_mm;
    r.height=report.dimensions.height_mm;
    if (!completeMap(report,*sym,*fp))
    {
        revokeReviewLocked('p',p.part_id,"结构复核失败");
        r.level=0;
        return fail("逐脚结构检查未通过 · "+report.summary);
    }
    if (!r.level)
    {
        if (request) return fail("请先执行 L1 结构复核");
        LibraryEvidence l1;
        l1.target=1; l1.reviewer="LRC"; l1.reference="自动结构核对";
        l1.findings = std::to_string(r.pins) + " 脚 · 逐脚映射通过" +
                      (report.warning_count ? " · " + std::to_string(report.warning_count) + " 条提醒" : "");
        if (!record(m_sqlite,p,*fp,r,l1,{})) return fail("结构记录写入失败，请重新审核");
        r.level=1; r.event=sqlite3_last_insert_rowid(static_cast<sqlite3*>(m_sqlite));
        r.history="L1 · "+l1.findings+"\n";
        return r;
    }
    if (!request) return r;
    const auto& e=*request;
    if (r.catalogConfirmed || e.reference == humanReference || e.target<2 || e.target>4 || e.target!=r.level+1 ||
        e.previous!=r.event || e.fingerprint!=r.fingerprint)
        return fail("审核版本已变化或级别不连续，不能跳级");
    if (!e.confirmed || TrimAscii(e.reviewer).empty() || TrimAscii(e.reference).empty() ||
        TrimAscii(e.findings).empty() || !e.document.is_absolute())
        return fail("缺少审核人、凭证、版本或逐项检查结论");
    auto file=contents(e.document);
    auto hash=hashOf(file);
    if (hash.empty() || docs.count(hash) || hash==a.model || hash==a.wrl ||
        hash==hashOf(a.symbol) || hash==hashOf(a.mod))
        return fail("证据不可读、重复或使用了待审文件");
    auto nearMm=[](double v,double m){return std::isfinite(v) && v>=0 && std::abs(v-m)<=.015;};
    LibraryEvidence entry=e;
    const auto ext=ToLowerAscii(PathToUtf8String(e.document.extension()));
    const bool pdf=file.starts_with("%PDF-") && file.rfind("%%EOF")!=std::string::npos;
    if (e.target==2)
    {
        if (!p.lcsc_part.empty() && (p.mpn.empty() || e.reference.find(p.mpn)==std::string::npos))
            return fail("原厂型号缺失或与立创料号绑定的型号不一致");
        entry.findings+=" · "+p.lcsc_part+" "+p.mpn;
        if (!pdf ||
            !e.orientation || !e.tolerances || e.pins!=r.pins ||
            !nearMm(e.pitch,r.pitch) || !nearMm(e.drill,r.drill))
            return fail("请核对原厂 PDF、脚数、标称节距、设计孔径、方向及公差");
        entry.findings+=" · 脚数/节距/孔径 "+std::to_string(e.pins)+"/"+
                         std::to_string(e.pitch)+"/"+std::to_string(e.drill);
    }
    if (e.target>=3)
    {
        const bool csv=ext==".csv" && file.find(',')!=std::string::npos &&
                       file.find('\n')!=std::string::npos && file.size()>20;
        const bool image=(ext==".png" && file.starts_with("\x89PNG\r\n\x1a\n")) ||
                         ((ext==".jpeg" || ext==".jpg") && file.starts_with("\xff\xd8\xff"));
        const bool json=ext==".json" && file.size()>20 && file.starts_with("{") &&
                        file.find(':')!=std::string::npos && file.find('}')!=std::string::npos;
        if (!(pdf || image || csv || json)) return fail("缺少可识别的独立测量记录");
        if (e.target==4 && p.sync_source=="candidate" &&
            (TrimAscii(p.manufacturer).empty() || p.category=="pending" || p.category.empty()))
            return fail("请补充制造商并确认分类，重新审核候选器件");
        if (e.target==4 && TrimAscii(p.mpn).empty())
            return fail("首件认证需先绑定具体原厂型号，通用模板不得直接签核");
        auto pos=a.mod.find("(model \"");
        const auto end=pos==std::string::npos ? pos : a.mod.find('"',pos+8);
        if (a.model.empty() || end==std::string::npos || a.mod.find("(model ",end)!=std::string::npos)
            return fail("缺少唯一可解析的 3D 模型");
        const auto ref=a.mod.substr(pos+8,end-pos-8);
        auto folder=fp->disk_mod_path.parent_path();
        fs::path path;
        if (ref.starts_with("${KIPRJMOD}/"))
            path=folder.parent_path()/PathFromUtf8(ref.substr(12));
        else if (ref.starts_with("${KICAD10_3DMODEL_DIR}/"))
            path=folder.parent_path().parent_path()/"3dmodels"/PathFromUtf8(ref.substr(ref.find('/')+1));
        else if (!ref.starts_with("$"))
            path=folder/PathFromUtf8(ref);
        std::error_code ec;
        if (path.empty() || !fs::equivalent(path,a.path,ec) || ec || !(r.height>0) || report.warning_count)
            return fail("3D 文件、装配高度、引用路径或 LRC 提醒待复核");
        const auto x=Measure3dModelBoundsMm(a.path);
        if (!x.valid) return fail("模型不具备有效外形");
        if (!a.wrl.empty())
        {
            auto other=a.path;
            const auto y=Measure3dModelBoundsMm(other.replace_extension(".wrl"));
            if (!y.valid || std::abs(x.min_x_mm-y.min_x_mm)>.05 || std::abs(x.max_x_mm-y.max_x_mm)>.05 ||
                std::abs(x.min_y_mm-y.min_y_mm)>.05 || std::abs(x.max_y_mm-y.max_y_mm)>.05 ||
                std::abs(x.min_z_mm-y.min_z_mm)>.05 || std::abs(x.max_z_mm-y.max_z_mm)>.05 ||
                std::abs(x.size_x_mm-y.size_x_mm)>.05 ||
                std::abs(x.size_y_mm-y.size_y_mm)>.05 || std::abs(x.size_z_mm-y.size_z_mm)>.05)
                return fail("STEP 和 WRL 尺寸不一致");
        }
        if (e.target==3 && (!e.seating || !e.clearance || !nearMm(e.height,r.height)))
            return fail("装配高度、就位或净空核实未完成");
        if (e.target==3) entry.findings+=" · 装配高度 "+std::to_string(e.height)+" mm";
        if (e.target==4 && (!e.solder || !e.mating || !e.continuity))
            return fail("缺少首件焊接、安装配合或实测通断证据");
    }
    if (snapshot(p,sym,fp,originalSymbolLocked(p),resourcesLocked(p)).digest!=a.digest || hashOf(contents(e.document))!=hash)
        return fail("核验时文件已变动");
    if (!record(m_sqlite,p,*fp,r,entry,hash)) return fail("写入审核记录失败，可能已被其他窗口修改");
    auto saved=reviewLocked(p,false,nullptr);
    saved.pins=r.pins; saved.pitch=r.pitch; saved.drill=r.drill; saved.height=r.height;
    return saved;
#else
    return fail("本构建无 SQLite，无法保存核查结果");
#endif
}

LibraryReview PartsDatabase::AcceptLcscMatch(const std::string& id, const LibraryReview& expected,
                                             const LcscVerification& receipt)
{
    LibraryReview result;
    auto fail = [&](const char* why) { result.problem = why; return result; };
#ifdef LIXTEEN_HAS_SQLITE3
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    const auto* p = findPartLocked(id);
    if (!p || p->part_id != id || !LcscVerification::Matches(*p, receipt.item()))
        return fail("编码、型号或封装不匹配，保留人工核图");
    const auto* fp = findFootprintLocked(p->footprint_id);
    if (!fp || resourcesLocked(*p,false).active() || !eligibleForExemption(*p, *fp)) return fail("当前来源或绑定需人工核图");
    result = reviewLocked(*p, false, nullptr, false);
    if (expected.level != 1 || result.level != 1 || !result.problem.empty() ||
        expected.fingerprint != result.fingerprint || expected.event != result.event)
        return fail("审核版本已变化，请重新核查");
    const auto digest = catalogDigest(*p, result.fingerprint);
    if (digest.empty() || !record(m_sqlite, *p, *fp, result, catalogExemption(*p), digest))
        return fail("无法保存立创匹配记录，请重新核查");
    return reviewLocked(*p, false, nullptr);
#else
    return fail("认证需要 SQLite 审核记录");
#endif
}

ReviewDatasheet CompareReviewDatasheet(const PartRecord& part, const fs::path& path)
{
    ReviewDatasheet result;
    result.path = path;
    result.summary = "无法读取规格书，请换用可复制文本的 PDF 或文本文件";
    const auto ext = ToLowerAscii(PathToUtf8String(path.extension()));
    if (!path.is_absolute() || (ext != ".pdf" && ext != ".txt" && ext != ".csv")) return result;
    const auto data = contents(path);
    if (data.empty() || (ext == ".pdf" && !data.starts_with("%PDF-"))) return result;
    result.digest = hashOf(data);
    if (result.digest.empty()) return result;
    // Local text extraction only. Never send the file to a catalogue or an AI service.
    const auto doc = LoadDatasheetSourceForAi(PathToUtf8String(path), 32000);
    if (!doc.ok || TrimAscii(doc.raw_text).empty() || result.digest != hashOf(contents(path))) return result;
    const auto text = ToLowerAscii(doc.raw_text);
    const auto word = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-'; };
    const auto contains = [&](const std::string& value) {
        const auto key = ToLowerAscii(TrimAscii(value));
        if (key.empty()) return false;
        for (size_t i = text.find(key); i != std::string::npos; i = text.find(key, i + 1))
        {
            const auto end = i + key.size();
            if ((!i || !word(text[i - 1])) && (end == text.size() || !word(text[end]))) return true;
        }
        return false;
    };
    const bool mpn = contains(part.mpn), package = contains(part.package_code);
    result.matched = mpn && package;
    result.summary = std::string("规格书文本 · 型号") + (mpn ? "命中" : "未找到") +
                     " · 封装" + (package ? "命中" : "未找到") + (doc.truncated ? "（节选）" : "");
    return result;
}

LibraryReview PartsDatabase::ConfirmLcscReview(const std::string& id, const LibraryReview& expected,
                                              const LcscVerification& receipt, std::string reviewer,
                                              bool confirmed, const ReviewDatasheet* optionalSheet)
{
    LibraryReview result;
    auto fail = [&](const std::string& why) { result.problem = why; return result; };
#ifdef LIXTEEN_HAS_SQLITE3
    reviewer = TrimAscii(reviewer);
    if (!confirmed || reviewer.empty()) return fail("请由核查人确认符号、焊盘和 3D 模型");
    std::unique_lock lock(m_mutex);
    const auto* p = findPartLocked(id);
    if (!p || p->part_id != id || !LcscVerification::Matches(*p, receipt.item()))
        return fail("立创编码、型号和封装必须与当前器件一致");
    result = reviewLocked(*p, true, nullptr);
    if (!result.problem.empty()) return result;
    if (!result.catalogMatched || result.level != 2 || !expected.problem.empty() || expected.event != result.event ||
        expected.fingerprint != result.fingerprint)
        return fail("器件或核查记录已变化，请重新联网核查");
    if (TrimAscii(p->manufacturer).empty() || p->category.empty() || p->category == "pending")
        return fail("请先补全厂商和分类");
    const auto* fp = findFootprintLocked(p->footprint_id);
    const auto* sym = findSymbolLocked(p->symbol_lib_id);
    const auto model = CachedSupplierModel(*p, *fp);
    if (!model.file.empty() && !model.boardDatum) return fail(model.status + "，需复核模型定位");
    const auto current = [&]() { return snapshot(*p, sym, fp, originalSymbolLocked(*p), resourcesLocked(*p)); };
    const auto a = current();
    if (!a.problem.empty() || a.digest != result.fingerprint || a.model.empty() ||
        !Measure3dModelBoundsMm(a.path).valid)
        return fail("请检查当前型号绑定的 3D 模型与外形");
    LibraryEvidence entry;
    entry.target = 3;
    entry.reviewer = reviewer;
    entry.reference = humanReference;
    entry.findings = "已查看符号、焊盘和 3D · " + catalogExemption(*p).reference;
    if (optionalSheet)
    {
        const auto checked = CompareReviewDatasheet(*p, optionalSheet->path);
        if (!checked.matched || checked.digest != optionalSheet->digest || !optionalSheet->matched)
            return fail("规格书已变化或未命中，请重新选择或移除");
        entry.findings += " · " + checked.summary + " · SHA-256 " + checked.digest;
    }
    const auto digest = humanDigest(a.digest, reviewer, entry.findings);
    if (digest.empty() || current().digest != a.digest || !record(m_sqlite, *p, *fp, result, entry, digest))
        return fail("核查期间内容已变化或记录未保存，请重试");
    return reviewLocked(*p, false, nullptr);
#else
    return fail("认证需要 SQLite 审核记录");
#endif
}

LibraryReview PartsDatabase::CheckLibraryPart(const std::string& id,const LibraryEvidence* submission)
{
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    if (const auto* p=findPartLocked(id); p && p->part_id==id)
        return reviewLocked(*p,true,submission);
    LibraryReview r;
    r.problem="请从带有完整绑定的器件开始审核";
    return r;
}

bool PartsDatabase::CanUseCandidate(const std::string& part,const std::string& symbol,
                                    const std::string& footprint) const
{
    std::shared_lock lock(m_mutex);
    if (!part.empty())
    {
        const auto* p=findPartLocked(part);
        if (part.starts_with("INT_") || (p && p->sync_source=="candidate"))
        {
            if (!p || !formalIdsLocked('p',false).contains(p->part_id)) return false;
            if (!symbol.empty() && p->symbol_lib_id!=symbol) return false;
            if (!footprint.empty() && p->footprint_id!=footprint) return false;
            return true;
        }
    }
    if (!symbol.empty())
    {
        const auto* s=findSymbolLocked(symbol);
        if ((symbol.starts_with("VL_S_") || (s && s->lib_nick.starts_with("VL_S_"))) &&
            (!s || !formalIdsLocked('s',false).contains(s->symbol_id))) return false;
    }
    if (!footprint.empty())
    {
        const auto* f=findFootprintLocked(footprint);
        if ((footprint.starts_with("VL_Candidate:") ||
             (f && f->kicad_fpid.starts_with("VL_Candidate:"))) &&
            (!f || !formalIdsLocked('f',false).contains(f->footprint_id))) return false;
    }
    return true;
}

bool PartsDatabase::WithdrawLibraryPart(const std::string& id,const std::string& reason)
{
    std::unique_lock<std::shared_mutex> lock(m_mutex);
    return !TrimAscii(reason).empty() && findPartLocked(id) && revokeReviewLocked('p',id,reason);
}

void PartsDatabase::reviewBindingsLocked(char kind,const std::string& id) const
{
    for (const auto& p:m_parts)
    {
        const bool linked=kind=='s' ? p.symbol_lib_id==id : p.footprint_id==id;
        if (linked && !p.symbol_lib_id.empty() && !p.footprint_id.empty())
            (void)reviewLocked(p,true,nullptr);
    }
}

void PartsDatabase::recheckReviewsLocked() const
{
#ifdef LIXTEEN_HAS_SQLITE3
    std::vector<std::string> pending;
    {
        Statement rows(m_sqlite,"SELECT DISTINCT pid FROM library_review WHERE revoked=''");
        if (!rows.st) return;
        while (sqlite3_step(rows.st)==SQLITE_ROW) pending.push_back(rows.col(0));
    }
    for (const auto& key:pending)
    {
        if (const auto* p=findPartLocked(key))
        {
            auto live=reviewLocked(*p,false,nullptr);
            if (!live.problem.empty()) (void)reviewLocked(*p,true,nullptr);
        }
        else revokeReviewLocked('p',key,"绑定已删除");
    }
#endif
}

std::set<std::string> PartsDatabase::formalIdsLocked(char kind) const
{
    return formalIdsLocked(kind,true);
}

std::set<std::string> PartsDatabase::formalIdsLocked(char kind, bool allowRevoke) const
{
    std::set<std::string> ids;
#ifdef LIXTEEN_HAS_SQLITE3
    std::vector<std::string> candidates;
    {
        Statement rows(m_sqlite,"SELECT DISTINCT pid FROM library_review WHERE (grade=4 OR (grade=3 AND ref='LCSC_HUMAN_V1')) AND revoked=''");
        if (!rows.st) return ids;
        int rc;
        while ((rc=sqlite3_step(rows.st))==SQLITE_ROW) candidates.push_back(rows.col(0));
        if (rc!=SQLITE_DONE) return {};
    }
    for (const auto& key : candidates)
    {
        const auto* p=findPartLocked(key);
        if (!p || !reviewLocked(*p,false,nullptr,allowRevoke).formal()) continue;
        if (kind=='p') ids.insert(p->part_id);
        else if (kind=='s') ids.insert(p->symbol_lib_id);
        else if (const auto* f=findFootprintLocked(p->footprint_id)) ids.insert(f->footprint_id);
    }
#endif
    return ids;
}
} // namespace lixteen::library
