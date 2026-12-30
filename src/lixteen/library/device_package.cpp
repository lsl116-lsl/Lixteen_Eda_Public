#include "lixteen/library/device_catalog.h"
#include "lixteen/cloud/cloud_sync.h"
#include "lixteen/util/fs.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace lixteen::library
{
namespace
{
namespace fs=std::filesystem;
using Row=std::vector<std::string>;

void require(bool ok, const std::string& why)
{
    if (!ok) throw std::runtime_error("候选包无法打开 · "+why);
}

double numeric(const std::string& field)
{
    double v=0;
    const auto* end=field.data()+field.size();
    const auto [ptr,ec]=std::from_chars(field.data(),end,v);
    require(ec==std::errc{} && ptr==end && std::isfinite(v) && std::abs(v)<=100000, "尺寸字段无效");
    return v;
}

// Single-line CSV fields, including escaped quotes. Reject malformed columns
// instead of shifting order codes, pin numbers or geometric coordinates.
std::vector<Row> table(const std::string& content, std::size_t width)
{
    std::istringstream stream(content);
    std::vector<Row> rows;
    std::string line;
    while (std::getline(stream,line))
    {
        if (!line.empty() && line.back()=='\r') line.pop_back();
        if (line.empty()) continue;
        Row cells(1);
        bool quoted=false, closed=false;
        for (std::size_t i=0;i<line.size();++i)
        {
            const auto c=line[i];
            if (quoted && c=='"')
            {
                if (i+1<line.size() && line[i+1]=='"') { cells.back()+='"'; ++i; }
                else { quoted=false; closed=true; }
            }
            else if (!quoted && c==',') { cells.emplace_back(); closed=false; }
            else if (!quoted && !closed && cells.back().empty() && c=='"') quoted=true;
            else
            {
                require(!closed && c!='"' && c!='\0',"CSV 引号异常");
                cells.back()+=c;
            }
        }
        require(!quoted && cells.size()==width,"CSV 列数异常");
        rows.push_back(std::move(cells));
    }
    require(rows.size()>1,"缺少数据行");
    rows.erase(rows.begin());
    return rows;
}

struct Package
{
    fs::path root;
    std::map<std::string,std::string> hashes;
    std::string read(const std::string& relative) const
    {
        std::error_code ec;
        const auto file=fs::canonical(root/util::PathFromUtf8(relative),ec);
        require(!ec && file.lexically_relative(root)==util::PathFromUtf8(relative) &&
                fs::is_regular_file(file,ec),"资源缺失或路径异常 "+relative);
        const auto size=fs::file_size(file,ec);
        require(!ec && size && size<=64*1024*1024,"文件长度异常 "+relative);
        std::ifstream input(file,std::ios::binary);
        std::string bytes(static_cast<std::size_t>(size),'\0');
        require(input.read(bytes.data(),static_cast<std::streamsize>(size)) && input.peek()==EOF,
                "读取失败 "+relative);
        if (relative!="SHA256SUMS.txt")
        {
            auto it=hashes.find(relative);
            require(it!=hashes.end() && cloud::ComputeSha256Hex(bytes)==it->second,
                    "内容摘要不符 "+relative);
        }
        return bytes;
    }
};
} // namespace

DeviceCatalog DeviceCatalog::OpenHeaderPackage(const fs::path& directory)
{
    require(!directory.empty() && !util::IsUncOrDevicePath(directory),"请选择本地候选目录");
    Package pkg{fs::canonical(directory),{}};
    std::istringstream sums(pkg.read("SHA256SUMS.txt"));
    for (std::string line;std::getline(sums,line);)
    {
        if (!line.empty() && line.back()=='\r') line.pop_back();
        require(line.size()>66 && line.substr(64,2)=="  " &&
                pkg.hashes.emplace(line.substr(66),line.substr(0,64)).second,"清单格式或重复路径");
    }
    std::map<std::string,Row> products,series;
    for (auto& cells:table(pkg.read("14-models.csv"),12))
        require(products.emplace(cells[0],cells).second,"料号重复");
    for (auto& cells:table(pkg.read("series.csv"),15))
        require(series.emplace(cells[0],cells).second,"模板重复");
    struct Pins
    {
        std::string lib,sym,sku,fp,mount;
        std::map<int,std::pair<double,double>> points;
    };
    std::map<std::string,Pins> groups;
    std::vector<std::string> order;
    for (const auto& c:table(pkg.read("contacts.csv"),13))
    {
        const auto& lib=c[0];
        require((lib=="VL_Headers" && c[2].empty()) || (lib=="VL_Reviewed" && !c[2].empty()),"来源类型矛盾");
        require(c[3].starts_with(lib+":") && !c[1].empty(),"引用不完整");
        const auto fp=c[3].substr(lib.size()+1);
        require(!fp.empty() && fp.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.")==std::string::npos,"封装名异常");
        const auto key=lib+":"+c[1];
        if (!groups.contains(key))
        {
            order.push_back(key);
            groups.emplace(key,Pins{lib,c[1],c[2],fp,c[11],{}});
        }
        auto& g=groups.at(key);
        const auto pin=numeric(c[4]);
        require(pin>=1 && pin==std::floor(pin) && g.sku==c[2] && g.fp==fp && g.mount==c[11] &&
                (c[11]=="thru_hole" || c[11]=="smd") &&
                g.points.emplace(static_cast<int>(pin),std::make_pair(numeric(c[9]),numeric(c[10]))).second,
                "引脚或焊盘引用矛盾 "+key);
    }
    CatalogSource in;
    std::map<std::string,std::size_t> seen;
    std::map<std::string,const Pins*> layouts;
    std::set<std::string> libs;
    for (const auto& key:order)
    {
        const auto& g=groups.at(key);
        const bool isModel=!g.sku.empty();
        const auto id=isModel ? g.sku : g.sym;
        auto& info=isModel ? products : series;
        require(info.contains(id),"缺少元数据 "+id);
        const auto& row=info.at(id);
        const auto count=static_cast<int>(g.points.size());
        require(count>=4 && count%2==0 && g.points.rbegin()->first==count &&
                numeric(row[isModel ? 5 : 11])==count && row[isModel ? 2 : 1]==g.fp,
                "脚数或封装不一致 "+id);
        auto [x1,y1]=g.points.at(1);
        auto [x3,y3]=g.points.at(3);
        const auto pitch=std::hypot(x1-x3,y1-y3);
        require(pitch>0 && (isModel || std::abs(numeric(row[6])-pitch)<0.01),"间距异常 "+id);
        const auto lib=g.lib+".kicad_sym";
        if (libs.insert(lib).second) (void)pkg.read(lib);
        SymbolRecord s;
        s.symbol_id=key; s.symbol_name=g.sym; s.lib_nick=g.lib; s.source_kind="user";
        s.pin_count=count; s.disk_sym_lib_path=pkg.root/lib; s.category="connector_mech";
        s.default_footprint_id=g.lib+":"+g.fp;
        in.symbols.push_back(s);
        PartRecord p;
        p.part_id=id; p.category=s.category; p.symbol_lib_id=key;
        p.footprint_id=s.default_footprint_id;
        p.value=isModel ? row[1] : g.sym;
        p.height_mm=numeric(row[isModel ? 7 : 9]);
        p.sync_source="header_package";
        if (isModel)
        {
            require(!row[1].empty(),"具体型号为空");
            p.mpn=row[1]; p.lcsc_part=id; p.datasheet_url=row[10]; p.specs=row[9];
        }
        else p.specs=row[2];
        in.parts.push_back(p);
        const auto model=g.lib+".3dshapes/"+g.fp;
        const auto step=pkg.hashes.find(model+".step");
        require(step!=pkg.hashes.end() && row.back()==step->second,"型号与 STEP 摘要不符 "+id);
        info.erase(id);
        if (auto it=seen.find(p.footprint_id);it!=seen.end())
        {
            const auto& f=in.footprints[it->second];
            const auto& first=*layouts.at(p.footprint_id);
            require(first.points==g.points && first.mount==g.mount,"共享封装触点不一致 "+id);
            require(f.pin_count==count && std::abs(f.pitch_mm-pitch)<0.01 &&
                    std::abs(f.body_z_mm-p.height_mm)<0.01,"共享封装参数不一致");
            continue;
        }
        layouts[p.footprint_id]=&g;
        seen[p.footprint_id]=in.footprints.size();
        FootprintRecord f;
        f.footprint_id=g.fp; f.kicad_fpid=p.footprint_id; f.pin_count=count;
        f.pitch_mm=pitch; f.mount_type=g.mount=="smd" ? "SMD" : "THT";
        f.body_z_mm=p.height_mm; f.package_family="connector"; f.source_kind="user";
        const auto mod=g.lib+".pretty/"+g.fp+".kicad_mod";
        for (const auto& name:{mod,model+".step",model+".wrl"}) (void)pkg.read(name);
        f.disk_mod_path=pkg.root/mod;
        f.model_3d_path=pkg.root/(model+".step");
        in.footprints.push_back(std::move(f));
    }
    require(products.empty() && series.empty(),"元数据缺少引脚记录");
    return Candidates(std::move(in));
}
} // namespace lixteen::library
