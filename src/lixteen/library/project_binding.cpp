#include "lixteen/library/project_binding.h"
#include "library/stock_part_binding.h"
#include "lixteen/cloud/cloud_sync.h"
#include "lixteen/util/fs.h"
#ifdef LIXTEEN_USE_KICAD_JSON_COMMON
#include <json_common.h>
#else
#include <nlohmann/json.hpp>
#endif
#include <atomic>
#include <fstream>
#include <map>
#include <stdexcept>

namespace lixteen::library
{
namespace
{
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Str = std::string;
void require(bool ok, const Str& error)
{
    if (!ok) throw std::runtime_error(error);
}
Str digest(const Str& data)
{
    auto h=cloud::ComputeSha256Hex(data);
    require(h.size()==64,"快照校验失败");
    return h;
}
Str bytes(const fs::path& file)
{
    std::error_code ec;
    const auto n=fs::file_size(file,ec);
    require(!ec && n && n<=256ull*1024*1024 && !fs::is_symlink(file),"工程快照文件缺失或路径异常");
    Str data(size_t(n),'\0');
    std::ifstream in(file,std::ios::binary);
    require(in.read(data.data(),std::streamsize(n)) && in.peek()==EOF,"工程快照读取失败");
    return data;
}
Str replaceOne(Str s,const Str& token,const Str& next)
{
    auto i=s.find(token);
    require(i!=Str::npos && s.find(token,i+token.size())==Str::npos,"工程封装或模型引用不唯一");
    s.replace(i,token.size(),next);
    return s;
}
fs::path directory(const fs::path& project,const Str& key)
{
    require(!project.empty() && fs::is_directory(project) && !util::IsUncOrDevicePath(project),"请打开本地工程");
    require(key.size()==68 && key.starts_with("VL3_") && key.find_first_not_of("0123456789abcdefABCDEF",4)==Str::npos,
            "无效的工程版本号");
    auto path=fs::canonical(project)/".vialeap"/"bindings"/key;
    require(fs::weakly_canonical(path/"land.pretty")==path/"land.pretty","快照路径越过工程目录");
    return path;
}
void validName(const Str& name)
{
    require(!name.empty() && name!="." && name!=".." && name.find_first_of("\\/:\"<>|?*\r\n\t")==Str::npos &&
            name.find('\0')==Str::npos,"不安全的库资源名称");
}
Str modelUri(const Str& key,const Str& ext)
{
    require(ext==".step" || ext==".stp" || ext==".wrl","不支持的模型扩展名");
    return "$" "{KIPRJMOD}/.vialeap/bindings/"+key+"/body"+ext;
}
void saveFile(const fs::path& path,const Str& data)
{
    std::ofstream f(path,std::ios::binary);
    f.write(data.data(),std::streamsize(data.size()));
    f.close();
    require(f.good() && bytes(path)==data,"快照文件写入失败");
}
struct Pending
{
    fs::path dir;
    ~Pending(){ if (!dir.empty()){ std::error_code ec; fs::remove_all(dir,ec); } }
};
void checkInstance(const ProjectUse& use,const LockedDevice& d)
{
    require(use.footprint==d.footprintId() && (use.partId.empty() || use.partId==d.key) &&
            (d.mpn.empty() || use.value==d.mpn) && (use.mpn.empty() || use.mpn==d.mpn) &&
            (use.manufacturer.empty() || use.manufacturer==d.manufacturer),
            use.ref+" 的型号或封装与工程锁定版本不符，请核对绑定");
}
}

bool ProjectBinding::managed(std::string_view id) { return id.starts_with("VL3_"); }

LockedDevice ProjectBinding::Place(PartsDatabase& db,const fs::path& root,const Str& id)
{
    auto device=publish(root,capture(db,id,false));
    require(device.released && !Withdrawn(db,device),"器件版本已撤回");
    return device;
}

LockedDevice ProjectBinding::publish(const fs::path& root,ProjectRevisionSource s)
{
    prepare(s);
    validName(s.footprint);
    validName(s.symbol);
    const auto& p=s.part;
    const bool bare=stock::BareTestPoint(p);
    const Str modelHash=bare?Str{}:digest(s.model);
    const Str wrlHash=s.companion.empty()?Str{}:digest(s.companion);
    Json meta={{"format",1},{"part",p.part_id},{"maker",p.manufacturer},{"mpn",p.mpn},
        {"specs",p.specs},{"sku",p.lcsc_part},{"sheet",p.datasheet_url},{"symbol",s.symbol},
        {"footprint",s.footprint},{"pins",s.pins},{"revision",s.revision},{"approved",s.released},
        {"review",s.digest},{"model",modelHash},{"wrl",wrlHash},{"ext",s.extension},
        {"interface",s.interfaceId},{"assembly",digest(s.pads+modelHash+wrlHash)},
        {"symHash",digest(s.symbolText)},{"modHash",digest(s.footprintText)}};
    const auto key="VL3_"+digest(meta.dump());
    auto path=directory(root,key);
    const auto id=key+":"+s.footprint;
    if (fs::exists(path)) return Read(root,id);
    fs::create_directories(path.parent_path());
    static std::atomic<unsigned> serial{0};
    auto tmp=path.parent_path()/(".stage-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
                                  +"-"+std::to_string(++serial));
    require(fs::create_directory(tmp),"无法新建快照暂存区");
    Pending cleanup{tmp};
    fs::create_directory(tmp/"land.pretty");
    saveFile(tmp/"binding.json",meta.dump());
    saveFile(tmp/"symbols.kicad_sym",replaceOne(s.symbolText,"@VL_FP@",id));
    saveFile(tmp/"land.pretty"/util::PathFromUtf8(s.footprint+".kicad_mod"),
             bare ? s.footprintText : replaceOne(s.footprintText,"@VL_MODEL@",modelUri(key,s.extension)));
    if (!bare) saveFile(tmp/("body"+s.extension),s.model);
    if (!s.companion.empty()) saveFile(tmp/"body.wrl",s.companion);
    std::error_code ec;
    fs::rename(tmp,path,ec);
    if (!ec) cleanup.dir.clear();
    else require(fs::is_directory(path),"工程快照提交失败");
    return Read(root,id);
}

LockedDevice ProjectBinding::Read(const fs::path& root,const Str& footprint)
{
    LockedDevice d;
    d.key=footprint.substr(0,footprint.find(':'));
    const auto path=directory(root,d.key);
    const auto raw=bytes(path/"binding.json");
    require("VL3_"+digest(raw)==d.key,"工程版本清单摘要不符");
    const auto m=Json::parse(raw);
    require(m.at("format")==1,"无法识别工程快照");
    d.part=m.at("part"); d.symbol=m.at("symbol"); d.footprint=m.at("footprint");
    d.manufacturer=m.at("maker"); d.mpn=m.at("mpn"); d.sku=m.at("sku");
    d.assembly=m.at("assembly"); d.interfaceId=m.at("interface"); d.sourceDigest=m.at("review");
    d.specs=m.at("specs"); d.datasheet=m.at("sheet"); d.pins=m.at("pins");
    d.revision=m.at("revision"); d.released=m.at("approved");
    validName(d.symbol);
    validName(d.footprint);
    require(footprint==d.footprintId(),"锁定版本与封装名不匹配");
    const Str ext=m.at("ext");
    // Original locks (including all locks with a model) are read verbatim.
    // An absent model is legal only for this exact non-purchasable test pad.
    const bool bare=ext.empty() && d.part=="TP_D15MM" && d.symbol=="TestPoint" &&
        d.footprint=="TP_D1.5_SMD" && d.mpn.empty() && d.manufacturer.empty() &&
        m.at("model")=="" && m.at("wrl")=="";
    const auto uri=bare?Str{}:modelUri(d.key,ext);
    const auto fp=bytes(path/"land.pretty"/util::PathFromUtf8(d.footprint+".kicad_mod"));
    require(digest(bare ? fp : replaceOne(fp,uri,"@VL_MODEL@"))==m.at("modHash").get<Str>() &&
            digest(replaceOne(bytes(path/"symbols.kicad_sym"),footprint,"@VL_FP@"))==m.at("symHash").get<Str>() &&
            (bare ? fp.find("(model ")==Str::npos : digest(bytes(path/("body"+ext)))==m.at("model").get<Str>()) &&
            (m.at("wrl")=="" || digest(bytes(path/"body.wrl"))==m.at("wrl").get<Str>()),"符号、封装或模型已被修改");
    return d;
}

std::vector<ReplacementImpact> ProjectBinding::Plan(const fs::path& root,const std::vector<ProjectUse>& uses,
        const LockedDevice& target,const Str& channel,const PartsDatabase* db)
{
    return plan(root,uses,target,channel,db,false);
}

std::vector<ReplacementImpact> ProjectBinding::plan(const fs::path& root,const std::vector<ProjectUse>& uses,
        const LockedDevice& target,const Str& channel,const PartsDatabase* db,bool trial)
{
    const auto to=Read(root,target.footprintId());
    require(!uses.empty() && (trial || to.released) && (!db || !Withdrawn(*db,to)),"替换目标未批准或已撤回");
    require(channel.find_first_of("\r\n\t")==Str::npos && channel.size()<128,"渠道料号无效");
    std::set<Str> ids;
    std::vector<ReplacementImpact> result;
    auto mod=[&](const LockedDevice& d) {
        return bytes(directory(root,d.key)/"land.pretty"/util::PathFromUtf8(d.footprint+".kicad_mod"));
    };
    for (const auto& use:uses)
    {
        require(!use.uuid.empty() && ids.insert(use.uuid).second,"请按唯一实例选择替换范围");
        const auto old=Read(root,use.footprint);
        checkInstance(use,old);
        require(old.interfaceId==to.interfaceId && old.pins==to.pins,
                use.ref+" 的符号几何、引脚位置或电气功能不同，不能原位替换");
        ReplacementImpact change{use,to,channel};
        change.assemblyChanged=old.assembly!=to.assembly;
        change.channelOnly=old.key==to.key && channel!=use.sku;
        change.change=use.ref+"  "+old.mpn+" → "+to.mpn+"  "+old.footprint+" → "+to.footprint+
            (change.assemblyChanged?" · "+padChanges(mod(old),mod(to))+"，需同步 PCB 并复核走线和 DRC":
             change.channelOnly?" · 仅渠道 "+use.sku+" → "+channel:" · 焊盘与模型一致");
        result.push_back(std::move(change));
    }
    return result;
}

void ProjectBinding::ResolveBom(const fs::path& root,std::vector<fab::FabComponentInput>& rows,const PartsDatabase* db)
{
    resolve(root,rows,db,false);
}

void ProjectBinding::resolve(const fs::path& root,std::vector<fab::FabComponentInput>& rows,
                              const PartsDatabase* db,bool trial)
{
    std::map<Str,LockedDevice> cache;
    for (auto& row:rows)
    {
        require(!row.binding_mismatch,row.ref+" 的 PCB 与原理图版本不一致，请先同步 PCB");
        if (!managed(row.footprint) && !managed(row.part_id) && !managed(row.symbol_id))
        {
            if (stock::PassiveDrawing(row.symbol_id) && !row.dnp && !row.exclude_from_bom &&
                row.footprint.empty() && row.mpn.empty() && row.lcsc_part.empty())
                throw std::runtime_error(row.ref+" 尚未选型，请先在器件中心选择具体型号");
            continue;
        }
        auto [it,inserted]=cache.try_emplace(row.footprint);
        if (inserted) it->second=Read(root,row.footprint);
        const auto& d=it->second;
        checkInstance({{},row.ref,row.part_id,row.symbol_id,row.footprint,row.value,row.mpn,row.manufacturer},d);
        if (!row.symbol_id.empty() && row.symbol_id!=d.symbolId())
        {
            // A compatible swap keeps the placed schematic graphic. Resolve
            // its previous revision too, not just the new footprint ID.
            auto symbolKey=row.symbol_id.substr(0,row.symbol_id.find(':'));
            auto dir=directory(root,symbolKey);
            auto raw=bytes(dir/"binding.json");
            require("VL3_"+digest(raw)==symbolKey,"原符号快照清单不符");
            auto previous=Read(root,symbolKey+":"+Json::parse(raw).at("footprint").get<Str>());
            require(previous.symbolId()==row.symbol_id && previous.interfaceId==d.interfaceId,
                    row.ref+" 的已放置符号与锁定版本不兼容");
        }
        require(trial || d.released,row.ref+" 是验证快照，不能用于生产");
        require(!db || !Withdrawn(*db,d),row.ref+" 所用版本已撤回，请明确替换后再导出");
        if (d.mpn.empty() || d.manufacturer.empty()) { row.exclude_from_bom=true; continue; }
        if (row.symbol_id.empty() && row.part_id.empty() && row.lcsc_part.empty())
            row.lcsc_part=d.sku;
        row.value=row.mpn=d.mpn;
        row.manufacturer=d.manufacturer;
        row.assembly_revision=d.assembly;
        row.binding_id=d.key;
        row.specs=d.specs;
        row.datasheet_url=d.datasheet;
    }
}
} // namespace lixteen::library
