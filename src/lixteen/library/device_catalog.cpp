#include "lixteen/library/device_catalog.h"
#include "library/stock_part_binding.h"
#include "lixteen/library/stock_envelopes.h"
#include "library/parts_database_internal.h"
#include "lixteen/library/naming_standard.h"
#include <algorithm>
#include <charconv>
#include <sstream>
#ifdef LIXTEEN_USE_KICAD_JSON_COMMON
#include <json_common.h>
#else
#include <nlohmann/json.hpp>
#endif

namespace lixteen::library
{
namespace
{
using util::PathToUtf8;
using util::TrimAscii;
using Id = std::size_t;
using Ids = std::map<std::string,std::optional<Id>>;

void indexId(Ids& index, const std::string& id, Id value)
{
    if (id.empty()) return;
    auto [it, fresh] = index.emplace(id,value);
    if (!fresh && it->second != value) it->second.reset();
}

std::optional<Id> resolve(const Ids& index, const std::string& id, std::string& issue,
                          const std::string& resource)
{
    auto it = index.find(id);
    if (it != index.end() && it->second) return it->second;
    if (!issue.empty()) issue += " · ";
    issue += resource + (it == index.end() ? "未绑定" : "有重名冲突");
    return {};
}

std::string folded(std::string_view text)
{
    // Search only. Never use this transformation to join identities.
    std::string s = util::ToLowerAscii(text);
    for (std::size_t pos = 0; (pos = s.find("×",pos)) != std::string::npos;)
        s.replace(pos,2,"x");
    return s;
}

std::string mm(double n)
{
    char bytes[48];
    auto end=std::to_chars(bytes,bytes+sizeof(bytes),n,std::chars_format::general,5);
    return std::string(bytes,end.ptr);
}

std::string describe(const FootprintRecord& f)
{
    auto id=f.footprint_id;
    if (const auto colon=id.find(':'); colon!=std::string::npos) id.erase(0,colon+1);
    if ((id.starts_with("SKT_2x") || id.starts_with("HDR_2x")) &&
        f.pin_count > 0 && f.pin_count%2 == 0)
    {
        std::string title=id.starts_with("SKT") ? "双排排母 " : "双排排针 ";
        title += "2×"+std::to_string(f.pin_count/2);
        if (f.pitch_mm>0) title += " · "+mm(f.pitch_mm)+" mm";
        if (id.find("_SMD")!=std::string::npos) title += " · 贴片";
        else if (id.ends_with("_H") || id.find("_H_")!=std::string::npos) title += " · 弯插";
        else if (id.find("_V")!=std::string::npos) title += " · 直插";
        if (id.find("_V_H5_")!=std::string::npos) title="低型 5 mm · "+title;
        if (id.find("_V_T3_")!=std::string::npos) title="短尾 3 mm · "+title;
        if (id.find("_V_B-0.2_")!=std::string::npos) title="短壳 · "+title;
        return title;
    }
    return f.display_name.empty() ? id : f.display_name;
}

std::optional<Id> assetIndex(const CatalogBinding& b, CatalogAsset asset)
{
    if (asset==CatalogAsset::Symbol) return b.symbol;
    if (asset==CatalogAsset::LandPattern) return b.footprint;
    if (asset==CatalogAsset::Model) return b.model;
    return b.device;
}

template<typename T>
const T* item(const std::vector<T>& items, std::optional<Id> index)
{
    return index ? &items.at(*index) : nullptr;
}
} // namespace

std::vector<std::pair<std::string,std::string>> DeviceCatalog::Parameters(const PartRecord& part)
{
    std::vector<std::pair<std::string,std::string>> rows;
    if (part.params_json.empty()) return rows;
    const auto data=nlohmann::json::parse(part.params_json,nullptr,false);
    if (!data.is_object()) return rows;
    std::set<std::string> used;
    auto add=[&](const char* label,std::initializer_list<const char*> aliases) {
        for (const auto* key:aliases)
        {
            const auto it=data.find(key);
            if (it==data.end() || (!it->is_string() && !it->is_number())) continue;
            auto val=it->is_number()?it->dump():TrimAscii(it->get<std::string>());
            if (val.empty() || val=="-" || val=="N/A" || val=="--") continue;
            if (used.emplace(key).second) rows.emplace_back(label,val);
            return;
        }
    };
    // Use only recorded attributes. Pad count can include shields and anchors.
    add("阻值",{"Resistance"});
    add("容量",{"Capacitance"});
    add("电感量",{"Inductance"});
    add("精度",{"Tolerance"});
    add("功率",{"Power(Watts)","Power Rating","Rated Power"});
    add("温度系数 / 介质",{"Temperature Coefficient","Dielectric"});
    add("饱和电流",{"Saturation Current","Current - Saturation (Isat)"});
    add("直流电阻",{"DC Resistance (DCR)","DC Resistance"});
    add("接口",{"Connector Type"});
    add("公母",{"Gender"});
    add("触点数",{"Number of Contacts","Number of Positions or Pins","Number of Pins","Number of PINs","Number of Positions"});
    add("触点间距",{"Pitch","Contact Pitch"});
    add("排数",{"Number of Rows"});
    add("接触面",{"Contact Type"});
    add("排线厚度",{"FFC, FCB Thickness","FFC, FPC Thickness","FFC/FPC Thickness"});
    add("锁扣",{"Locking Feature"});
    add("安装方式",{"Mounting Type"});
    add("端口",{"Number of Ports"});
    add("传输标准",{"Protocol Standard","Standard"});
    add("速率",{"Data Rate","Speed"});
    add("内置磁性器件",{"Integrated Magnetics","Magnetics"});
    add("阻抗",{"Impedance","Characteristic Impedance"});
    add("频率",{"Frequency range","Frequency Range","Frequency"});
    add("额定电压",{"Voltage Rating","Rated Voltage","Rated Voltage (Max)","Voltage Rating (Max)"});
    add("额定电流",{"Current Rating","Current Rating (Max)","Rated Current"});
    add("屏蔽",{"Shielding"});
    for (const auto& [key,v]:data.items())
    {
        if (rows.size()>=40) break;
        if (!used.count(key)) add(key.c_str(),{key.c_str()});
    }
    return rows;
}

DeviceCatalog DeviceCatalog::Read(const PartsDatabase& db)
{
    CatalogSource source;
    std::map<std::string,std::filesystem::path> choices;
    std::set<std::string> approved;
    {
        std::shared_lock lock(db.m_mutex);
        if (!db.m_open) return {};
        source={db.m_parts,db.m_symbols,db.m_footprints,db.m_categories};
        for (const auto& p:source.parts)
        {
            const auto r=db.resourcesLocked(p);
            if (r.active()) choices.emplace(p.part_id,r.model);
        }
        approved=db.formalIdsLocked('p',false);
    }
    return Build(std::move(source),approved,choices);
}

DeviceCatalog DeviceCatalog::Candidates(CatalogSource source)
{
    return Build(std::move(source),{});
}

DeviceCatalog DeviceCatalog::Build(CatalogSource source, const std::set<std::string>& formal,
                                   const std::map<std::string,std::filesystem::path>& choices)
{
    DeviceCatalog result;
    result.m_source=std::move(source);
    const auto& in=result.m_source;
    Ids symbols, footprints;
    std::set<Id> usedSymbols, usedFootprints;
    std::map<std::string,Id> models, devices;
    std::map<std::string,std::string> categories;
    for (const auto& c:in.categories) categories[c.code]=c.display_name;
    for (Id i=0; i<in.symbols.size(); ++i) indexId(symbols,in.symbols[i].symbol_id,i);
    for (Id i=0; i<in.footprints.size(); ++i)
    {
        const auto& f=in.footprints[i];
        indexId(footprints,f.footprint_id,i);
        indexId(footprints,f.kicad_fpid,i);
    }
    auto add = [&](CatalogBinding b) {
        const auto* p=item(in.parts,b.part);
        const auto* s=item(in.symbols,b.symbol);
        const auto* f=item(in.footprints,b.footprint);
        std::string words;
        if (s)
        {
            usedSymbols.insert(*b.symbol);
            words+=" "+s->symbol_id+" "+s->symbol_name+" "+s->display_name+" "+s->keywords+" "+s->category;
            b.revision+=" S"+std::to_string(s->revision);
            b.label=s->display_name.empty() ? s->symbol_name : s->display_name;
        }
        if (f)
        {
            usedFootprints.insert(*b.footprint);
            b.description=describe(*f);
            words+=" "+f->footprint_id+" "+f->kicad_fpid+" "+f->standard_code+" "+f->display_name+
                   " "+f->keywords+" "+f->mount_type+" "+std::to_string(f->pin_count)+"P";
            if (!f->aliases_json.empty())
            {
                const auto aliases=nlohmann::json::parse(f->aliases_json,nullptr,false);
                if (aliases.is_array())
                    for (const auto& alias:aliases) if (alias.is_string()) words+=" "+alias.get<std::string>();
            }
            b.revision+=" F"+std::to_string(f->revision);
            if (!s) b.label=b.description;
            const auto choice=p?choices.find(p->part_id):choices.end();
            if (choice!=choices.end() || !f->model_3d_path.empty())
            {
                const auto path=choice==choices.end()?stock::PartModel(p,*f):choice->second;
                const auto key=PathToUtf8(path);
                auto [it,fresh]=models.emplace(key,result.m_models.size());
                if (fresh)
                {
                    auto alt=path;
                    const auto ext=folded(PathToUtf8(path.extension()));
                    if (ext==".step" || ext==".stp") alt.replace_extension(".wrl");
                    else alt.clear();
                    result.m_models.push_back({path,alt});
                }
                b.model=it->second;
                words+=" "+PathToUtf8(path.filename())+" "+PathToUtf8(result.m_models[*b.model].companion.filename());
            }
        }
        if (p)
        {
            const auto maker=TrimAscii(p->manufacturer), mpn=TrimAscii(p->mpn);
            b.revision="D"+std::to_string(p->revision)+b.revision;
            words+=" "+p->part_id+" "+p->title+" "+p->value+" "+mpn+" "+p->lcsc_part+" "+maker+
                " "+p->category+" "+categories[p->category]+" "+p->subcategory+" "+p->specs+
                " "+p->package_code+" "+p->keywords+" "+p->params_json+" "+p->symbol_lib_id+" "+p->footprint_id;
            for (const auto& [label,value]:Parameters(*p)) words+=" "+label+" "+value;
            if (!mpn.empty())
            {
                // Never collapse suppliers' records by MPN alone. Preserve every
                // old binding even when its orderable device is shared.
                const auto identity=maker.empty() ? "source/"+p->part_id :
                    "manufacturer/"+std::to_string(maker.size())+"/"+maker+"/"+mpn;
                auto [it,fresh]=devices.emplace(identity,result.m_devices.size());
                if (fresh) result.m_devices.push_back({identity,maker,mpn,{}});
                b.device=it->second;
                if (!p->lcsc_part.empty())
                    result.m_devices[*b.device].offers.push_back({"LCSC",p->lcsc_part,b.key});
                b.label=mpn;
                b.formal=formal.contains(p->part_id) && b.issue.empty() && s && f && b.model.has_value();
            }
            else if (s && s->lib_nick=="VL_Headers" && !b.description.empty()) b.label=b.description;
            else if (!p->title.empty()) b.label=p->title;
            else if (!b.description.empty()) b.label=b.description;
            if (b.description.empty()) b.description=p->specs;
        }
        if (b.label.empty()) b.label=b.key;
        const Id row=result.m_bindings.size();
        for (auto kind:{CatalogAsset::Device,CatalogAsset::Symbol,CatalogAsset::LandPattern,CatalogAsset::Model})
            if (auto id=assetIndex(b,kind)) result.m_refs[{kind,*id}].push_back(row);
        if (!result.m_keys.emplace(b.key,row).second)
            throw std::runtime_error("重复的目录记录 "+b.key);
        result.m_search.push_back(folded(b.key+" "+b.label+" "+b.description+" "+words));
        result.m_bindings.push_back(std::move(b));
    };
    for (Id i=0; i<in.parts.size(); ++i)
    {
        const auto& p=in.parts[i];
        CatalogBinding b;
        b.part=i;
        b.key="p/"+p.part_id;
        b.symbol=resolve(symbols,p.symbol_lib_id,b.issue,"符号");
        b.footprint=resolve(footprints,p.footprint_id,b.issue,"封装");
        add(std::move(b));
    }
    for (Id i=0; i<in.symbols.size(); ++i)
    {
        if (usedSymbols.contains(i)) continue;
        const auto& s=in.symbols[i];
        CatalogBinding b;
        b.symbol=i;
        b.key="s/"+s.symbol_id;
        if (!s.default_footprint_id.empty())
            b.footprint=resolve(footprints,s.default_footprint_id,b.issue,"默认封装");
        add(std::move(b));
    }
    for (Id i=0; i<in.footprints.size(); ++i)
    {
        const auto& f=in.footprints[i];
        if (usedFootprints.contains(i) || f.density_tier=="HD" ||
            ExtractFootprintDensityTier(f.kicad_fpid)=="HD") continue;
        CatalogBinding b;
        b.footprint=i;
        b.key="f/"+f.footprint_id;
        add(std::move(b));
    }
    return result;
}

const PartRecord* DeviceCatalog::part(Index r) const { return item(m_source.parts,m_bindings.at(r).part); }
const SymbolRecord* DeviceCatalog::symbol(Index r) const { return item(m_source.symbols,m_bindings.at(r).symbol); }
const FootprintRecord* DeviceCatalog::footprint(Index r) const { return item(m_source.footprints,m_bindings.at(r).footprint); }
const CatalogModel* DeviceCatalog::model(Index r) const { return item(m_models,m_bindings.at(r).model); }
const CatalogDevice* DeviceCatalog::device(Index r) const { return item(m_devices,m_bindings.at(r).device); }

std::optional<DeviceCatalog::Index> DeviceCatalog::find(std::string_view key) const
{
    if (auto it=m_keys.find(key); it!=m_keys.end()) return it->second;
    return {};
}

const DeviceCatalog::Rows& DeviceCatalog::references(Index row, CatalogAsset asset) const
{
    static const Rows empty;
    auto key=assetIndex(m_bindings.at(row),asset);
    return key ? m_refs.at({asset,*key}) : empty;
}

DeviceCatalog::Rows DeviceCatalog::search(std::string_view query, CatalogScope scope,
                                           std::string_view category) const
{
    Rows exact, partial;
    const auto text=folded(TrimAscii(query));
    std::istringstream tokens(text);
    std::vector<std::string> terms;
    for (std::string term; tokens>>term;) terms.push_back(term);
    for (Index i=0; i<m_bindings.size(); ++i)
    {
        const auto& b=m_bindings[i];
        const auto* p=part(i);
        if ((scope==CatalogScope::Formal && !b.formal) ||
            (scope==CatalogScope::Models && !b.device) ||
            (scope==CatalogScope::Templates && (!p || b.device)) ||
            (scope==CatalogScope::Unbound && p) ||
            (!category.empty() && (!p || (p->category!=category && p->subcategory!=category)))) continue;
        if (!std::all_of(terms.begin(),terms.end(),[&](const auto& term) {
            return m_search[i].find(term)!=std::string::npos;
        })) continue;
        const auto* s=symbol(i);
        const auto* f=footprint(i);
        bool hit=!text.empty() && ((p && (folded(p->part_id)==text || folded(p->lcsc_part)==text ||
            folded(p->mpn)==text)) || (s && (folded(s->symbol_id)==text || folded(s->symbol_name)==text)) ||
            (f && (folded(f->footprint_id)==text || folded(f->kicad_fpid)==text)));
        (hit ? exact : partial).push_back(i);
    }
    exact.insert(exact.end(),partial.begin(),partial.end());
    return exact;
}
} // namespace lixteen::library
