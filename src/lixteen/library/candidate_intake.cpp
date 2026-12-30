#include "project_model_reference.h"
#include "library/stock_part_binding.h"
#include "lixteen/agent/sch_synthesis.h"
#include "lixteen/library/project_binding.h"
#include "lixteen/library/candidate_intake.h"
#include "lixteen/library/naming_standard.h"
#include "lixteen/cloud/cloud_sync.h"
#include "library/parts_database_internal.h"
#include "lixteen/util/fs.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>
#ifdef LIXTEEN_HAS_SQLITE3
#include <sqlite3.h>
#endif

namespace lixteen::library
{
namespace
{
namespace fs=std::filesystem;
using namespace db_detail;
using util::PathFromUtf8;
using util::PathToUtf8;
using Str=std::string;

void check(bool pass,const Str& why)
{
    if (!pass) throw std::runtime_error(why);
}
Str hash(const Str& bytes)
{
    const auto digest=cloud::ComputeSha256Hex(bytes);
    check(digest.size()==64,"无法计算资源摘要");
    return digest;
}
Str key(std::initializer_list<Str> parts)
{
    Str s;
    for (const auto& p:parts) s+=std::to_string(p.size())+":"+p;
    return hash(s);
}
Str file(const fs::path& p)
{
    std::error_code ec;
    check(!p.empty() && !util::IsUncOrDevicePath(p) && fs::is_regular_file(p,ec),"缺少本地文件 "+PathToUtf8(p.filename()));
    auto n=fs::file_size(p,ec);
    check(!ec && n && n<=128*1024*1024,"文件为空或超过 128 MB");
    std::ifstream in(p,std::ios::binary);
    Str bytes(static_cast<size_t>(n),'\0');
    check(in.read(bytes.data(),static_cast<std::streamsize>(n)) && in.peek()==EOF,"来源文件已变化");
    return bytes;
}
Str snapshot(IntakeDraft& d,const fs::path& p)
{
    auto s=file(p);
    d.inputs[fs::absolute(p)]=hash(s);
    return s;
}
Str quotedText(const Str& s){return "\""+EscapeSexprString(s)+"\"";}
Str unquote(const Str& s)
{
    if (!s.starts_with('"')) return s;
    Str t;
    for (size_t i=1;i+1<s.size();++i)
    {
        if (s[i]=='\\' && i+2<s.size()) ++i;
        t+=s[i];
    }
    return t;
}

// Read only balanced top-level children, preserving unknown KiCad subtrees.
// Quoted parentheses, escapes and a nested property must not change identity.
struct Expr
{
    Str tag;
    std::vector<Str> atoms;
    std::vector<Expr> children;
    Str val(size_t n=0) const { return n<atoms.size()?unquote(atoms[n]):Str{}; }
    const Expr* one(const Str& what) const
    {
        const Expr* found=nullptr;
        for (auto& c:children) if (c.tag==what)
        {
            check(!found,"重复字段 "+what);
            found=&c;
        }
        return found;
    }
    Str get(const Str& name) const { auto p=one(name);return p?p->val():Str{}; }
    Str prop(const Str& name) const
    {
        Str result;
        for (const auto& c:children) if (c.tag=="property" && ToLowerAscii(c.val())==ToLowerAscii(name))
        {
            check(result.empty() || result==c.val(1),"属性值冲突 "+name);
            result=c.val(1);
        }
        return result;
    }
    void set(const Str& name,const Str& value)
    {
        for (auto& c:children) if (c.tag=="property" && c.val()==name)
        {
            check(c.atoms.size()>=2,"属性不完整");
            c.atoms[1]=quotedText(value);return;
        }
        children.push_back({"property",{quotedText(name),quotedText(value)},{}});
    }
    Str text(int depth=0) const
    {
        Str s="("+tag;
        for (auto& a:atoms) s+=" "+a;
        for (auto& c:children) s+=(depth<1?"\n\t":" ")+c.text(depth+1);
        return s+")";
    }
};
struct Reader
{
    std::string_view s;
    size_t pos=0, count=0;
    char next()
    {
        while (pos<s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
        return pos<s.size()?s[pos]:'\0';
    }
    Str token()
    {
        size_t start=pos;
        if (s[pos]=='"')
        {
            ++pos;
            while (pos<s.size())
            {
                char c=s[pos++];
                if (c=='"') return Str(s.substr(start,pos-start));
                if (c=='\\') ++pos;
            }
            throw std::runtime_error("图纸字段缺少引号");
        }
        while (pos<s.size() && s[pos]!='(' && s[pos]!=')' &&
               !std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
        check(pos!=start,"空节点");
        return Str(s.substr(start,pos-start));
    }
    Expr read(int depth=0)
    {
        check(depth<96 && ++count<1900000 && next()=='(',"无效或过大的 KiCad 对象");
        ++pos;
        check(next()!=0,"缺少节点名");
        Expr e; e.tag=token();
        for (;;)
        {
            const char c=next();
            check(c!=0,"图纸节点没有闭合");
            if (c==')') { ++pos;return e; }
            if (c=='(') e.children.push_back(read(depth+1));
            else
            {
                auto atom=token();
                // Older symbol writers use (font (size ...) bold). Normalize
                // only the two known flags, preserving all other ordering checks.
                if (e.tag=="font" && (atom=="bold" || atom=="italic"))
                {
                    check(!e.one(atom),"重复字体标志 "+atom);
                    e.children.push_back({atom,{"yes"},{}});
                    continue;
                }
                check(e.children.empty(),"无法无损保留混合节点 "+e.tag);
                e.atoms.push_back(std::move(atom));
            }
        }
    }
};
Expr parse(std::string_view s)
{
    if (s.starts_with("\xef\xbb\xbf")) s.remove_prefix(3);
    Reader r{s};
    auto a=r.read();
    check(!r.next() && r.pos==s.size(),"资源含多个根节点或尾部内容");
    return a;
}
Expr symbolFrom(const Expr& lib,const Str& name)
{
    const Expr* hit=nullptr;
    for (auto& s:lib.children) if (s.tag=="symbol" && (name.empty() || s.val()==name))
    {
        check(!hit,"需要指定唯一的符号名");
        hit=&s;
    }
    check(hit && !hit->one("extends"),"符号不存在或尚未展开继承");
    return *hit;
}
void renameSymbol(Expr& s,const Str& name)
{
    const auto before=s.val();
    check(!before.empty(),"符号缺名");
    s.atoms[0]=quotedText(name);
    for (auto& c:s.children) if (c.tag=="symbol")
    {
        auto suffix=c.val();const auto end=suffix.rfind('_');
        const auto begin=end==Str::npos || !end ? Str::npos : suffix.rfind('_',end-1);
        check(begin!=Str::npos && suffix.find_first_not_of("_0123456789",begin)==Str::npos,
              "子单元名称无法解析");
        c.atoms[0]=quotedText(name+suffix.substr(begin));
    }
}
void metadata(IntakeDraft& d,const Expr& sym)
{
    auto first=[&](Str& dst,std::initializer_list<Str> names){
        if (!dst.empty()) return;
        for (auto& n:names) if (auto v=TrimAscii(sym.prop(n)); !v.empty() && v!="~")
        { dst=v;return; }
    };
    first(d.mpn,{"MPN","Manufacturer Part Number","制造商料号","原厂型号","型号"});
    first(d.manufacturer,{"Manufacturer","MFR","制造商","品牌"});
    first(d.sku,{"LCSC","LCSC Part","LCSC Part #","立创编号","供应商编号"});
    first(d.datasheet,{"Datasheet","规格书"});
    first(d.specs,{"Description","描述","规格"});
    first(d.category,{"Category","分类"});
}
bool inside(const fs::path& dir,const fs::path& filePath)
{
    std::error_code ec;
    auto root=fs::weakly_canonical(dir,ec);
    if (ec) return false;
    auto target=fs::weakly_canonical(filePath,ec);
    if (ec) return false;
    auto rel=target.lexically_relative(root);
    return !rel.empty() && !rel.is_absolute() && *rel.begin()!="..";
}
// An explicit model takes precedence over any same-stem file. Constrain every
// candidate (including symlinks) to the imported project.
fs::path resolveProjectFile(const fs::path& root, const fs::path& owner, Str raw)
{
    std::replace(raw.begin(),raw.end(),'\\','/');
    const bool project=raw.starts_with("${KIPRJMOD}/");
    if (project) raw.erase(0,12);
    bool bundle=false;
    for (const char* prefix:{"${KICAD10_3DMODEL_DIR}/","${KICAD9_3DMODEL_DIR}/",
                             "${KICAD8_3DMODEL_DIR}/","${KISYS3DMOD}/"})
        if (raw.starts_with(prefix))
        {
            bundle=true;raw.erase(0,Str(prefix).size());break;
        }
    const auto sub=PathFromUtf8(raw);
    const auto ext=ToLowerAscii(PathToUtf8(sub.extension()));
    if (raw.find('$')!=Str::npos || raw.find(':')!=Str::npos || sub.has_root_path() ||
        (ext!=".step" && ext!=".stp" && ext!=".wrl")) return {};
    std::vector<fs::path> bases{root};
    if (bundle) bases={root/"3dmodels",root/"models",root};
    else if (!project && !owner.empty()) bases.push_back(owner.parent_path());
    fs::path result;
    for (const auto& base:bases)
    {
        const auto path=base/sub;
        std::error_code ec;
        if (!inside(root,path) || !fs::is_regular_file(path,ec)) continue;
        auto canonical=fs::canonical(path,ec);
        if (ec || (!result.empty() && result!=canonical)) return {};
        result=canonical;
    }
    return result;
}

// Board files keep the payload at board level. A footprint can also carry
// a metadata-only entry for the same name. Never look up a basename on disk.
void attachEmbedded(IntakeDraft& d,const Expr& fp,const Expr* board,const Str& name)
{
    const auto ext=ToLowerAscii(PathToUtf8(PathFromUtf8(name).extension()));
    check(name.find_first_of("/\\:")==Str::npos &&
          (ext==".step" || ext==".stp" || ext==".wrl"),"内嵌模型名称或格式无效");
    const Expr* data=nullptr;
    Str checksum;
    auto scan=[&](const Expr& parent){
        const auto* files=parent.one("embedded_files");
        if (!files) return;
        bool seen=false;
        for (const auto& entry:files->children)
        {
            if (entry.tag!="file" || entry.get("name")!=name) continue;
            check(!seen && entry.get("type")=="model","内嵌模型同名或类型冲突");
            seen=true;
            const auto digest=entry.get("checksum");
            check(!digest.empty() && (checksum.empty() || digest==checksum),"内嵌模型校验信息不一致");
            checksum=digest;
            if (auto part=entry.one("data"))
            {
                check(!data,"内嵌模型对应多份数据");
                data=part;
            }
        }
    };
    scan(fp);
    if (board) scan(*board);
    check(data && data->children.empty(),"工程只包含内嵌模型引用，未找到对应数据");
    Str encoded;
    for (auto& a:data->atoms) encoded+=a;
    check(encoded.size()>2 && encoded.front()=='|' && encoded.back()=='|',"内嵌模型编码不完整");
    d.model=DecodeEmbeddedModel(encoded.substr(1,encoded.size()-2),checksum);
    d.extension=ext;
}

void attachModel(IntakeDraft& d,const Expr& fp,const fs::path& base,fs::path p={},
                 const fs::path& owner={},const Expr* board=nullptr)
{
    const auto* m=fp.one("model");
    if (p.empty() && m)
    {
        constexpr std::string_view embedded="kicad-embed://";
        if (m->val().starts_with(embedded))
        {
            try { attachEmbedded(d,fp,board,m->val().substr(embedded.size())); }
            catch (const std::exception& e)
            {
                d.model.clear();d.extension.clear();
                d.notes=Str(e.what())+"，请补选原始模型或明确忽略";
            }
            return;
        }
        p=resolveProjectFile(base,owner,m->val());
        if (p.empty())
        { d.notes="模型引用无法在工程内唯一解析，请补选文件或明确忽略模型";return; }
    }
    if (p.empty()) return;
    d.extension=ToLowerAscii(PathToUtf8(p.extension()));
    d.model=snapshot(d,p);
    auto alt=p;alt.replace_extension(".wrl");
    if (d.extension!=".wrl" && fs::is_regular_file(alt) && inside(p.parent_path(),alt))
        d.preview=snapshot(d,alt);
}
} // namespace

ProjectModelRef ResolveProjectModel(const fs::path& root,const fs::path& owner,const Str& text)
{
    try
    {
        const auto fp=parse(text);
        const auto* model=fp.one("model");
        if (!model) return {};
        if (model->val().starts_with("kicad-embed://"))
            return {{},"内嵌模型请从图纸选中对应器件，使用自定义入库读取并校验"};
        const auto path=resolveProjectFile(root,owner,model->val());
        return {path,path.empty()?"模型引用需要手工确认 "+model->val():Str{}};
    }
    catch (const std::exception& e) { return {{},e.what()}; }
}

Str RetargetProjectModel(const Str& text,const Str& uri)
{
    auto fp=parse(text);
    if (!fp.one("model")) return text;
    for (auto& c:fp.children)
        if (c.tag=="model") c.atoms.at(0)=quotedText(uri);
    return fp.text()+"\n";
}

void CandidateIntake::SetModel(IntakeDraft& d,const fs::path& filePath)
{
    IntakeDraft next=d;
    next.model.clear();next.preview.clear();next.notes.clear();
    attachModel(next,parse(d.footprint),filePath.parent_path(),filePath);
    d=std::move(next);
}

IntakeDraft CandidateIntake::FromFiles(const fs::path& mod,const fs::path& sym,const Str& symbolName,
                                        const fs::path& model)
{
    IntakeDraft d;
    d.source=IntakeSource::Eda; d.origin=PathToUtf8(mod.filename());
    const auto fp=parse(snapshot(d,mod));
    check(fp.tag=="footprint","请选择 KiCad 封装文件");
    d.originalFp=fp.val();d.footprint=fp.text();d.footprintOnly=sym.empty();
    if (!sym.empty())
    {
        auto lib=parse(snapshot(d,sym));
        check(lib.tag=="kicad_symbol_lib","无效符号库");
        auto s=symbolFrom(lib,symbolName);
        d.originalSymbol=s.val(); d.symbol=s.text();metadata(d,s);
    }
    const auto dir=mod.parent_path();
    attachModel(d,fp,dir.extension()==".pretty"?dir.parent_path():dir,model,mod);
    return d;
}

Str BoardInstanceForCandidate(std::string_view,std::string_view);

IntakeDraft CandidateIntake::Capture(const DrawingSelection& sel)
{
    check(!sel.uuid.empty() && !sel.reference.empty(),"请先在图纸上选中一个器件");
    check(!sel.root.empty() && !util::IsUncOrDevicePath(sel.root),"需要本地已导入的工程");
    const auto root=fs::canonical(sel.root);
    std::set<fs::path> paths;
    for (auto& p:sel.sheets)
        if (inside(root,p)) paths.insert(fs::canonical(p));
    for (auto& entry:fs::directory_iterator(root))
    {
        auto ext=entry.path().extension();
        if ((ext==".kicad_pcb" || (sel.sheets.empty() && ext==".kicad_sch")) &&
            inside(root,entry.path()) && !PathToUtf8(entry.path().filename()).starts_with("~"))
            paths.insert(fs::canonical(entry.path()));
    }
    IntakeDraft d;
    d.uuid=sel.uuid; d.reference=sel.reference; d.source=IntakeSource::Drawing;
    Str fpId=sel.footprint, link, symId;
    bool selected=false, fromBoard=false;
    Expr fp;
    for (int pass=0;pass<2;++pass)
    {
        bool pcb=pass==0?sel.pcb:!sel.pcb;
        for (auto& path:paths)
        {
            if (path.extension()!=(pcb?".kicad_pcb":".kicad_sch")) continue;
            auto bytes=file(path);
            const auto& search=pass==0?sel.uuid:(pcb?sel.uuid:link);
            if (search.empty() || bytes.find(search)==Str::npos) continue;
            auto doc=parse(bytes);
            check(doc.tag==(pcb?"kicad_pcb":"kicad_sch"),"图纸格式与内容不符");
            for (auto& node:doc.children)
            {
                if (node.tag!=(pcb?"footprint":"symbol")) continue;
                auto uuid=node.get("uuid");
                if (uuid.empty()) uuid=node.get("tstamp");
                if (!pass && uuid!=sel.uuid) continue;
                if (pass && (pcb?!node.get("path").ends_with("/"+sel.uuid):uuid!=link)) continue;
                if (pass && node.prop("Reference")!=sel.reference) continue;
                check(node.prop("Reference")==sel.reference,"位号已变化，请保存图纸后重新选择");
                check(pass || sel.value.empty() || node.prop("Value")==sel.value,"当前值与已保存图纸不同，请保存后重试");
                const auto id=pcb?node.val():node.prop("Footprint");
                if (!id.empty() && !fpId.empty()) check(fpId==id,"图纸与 PCB 封装标识不一致");
                if (!id.empty()) fpId=id;
                if (!pass)
                {
                    check(!selected,"选中 UUID 不唯一");
                    d.origin=PathToUtf8(path.filename());selected=true;
                    metadata(d,node);
                }
                if (pcb)
                {
                    check(fp.tag.empty(),"图纸实例对应多个 PCB 封装");
                    const auto p=node.get("path"); link=p.substr(p.rfind('/')+1);
                    check(node.get("layer")!="B.Cu","背面实例需要先确认镜像方向，请使用原始封装文件");
                    fp=parse(BoardInstanceForCandidate(node.text(),StripLibPrefix(id)));
                    attachModel(d,fp,root,{},path,&doc);
                    fromBoard=true;

                }
                else
                {
                    check(d.symbol.empty(),"选中符号的关联不唯一");
                    auto* lib=doc.one("lib_symbols");
                    check(lib,"图纸缺少内嵌符号定义");
                    symId=node.get("lib_id");
                    check(sel.symbol.empty() || pcb || sel.pcb || symId==sel.symbol,"图纸符号已变化，请重新选择");
                    auto s=symbolFrom(*lib,symId);
                    d.originalSymbol=symId;d.symbol=s.text();
                    metadata(d,s);
                }
                d.inputs[path]=hash(bytes);
            }
        }
        check(selected,"没有找到已保存的选中 UUID，请先保存导入工程再试");
    }
    fs::path modPath;
    if (fp.tag.empty())
    {
        check(!fpId.empty(),"图纸没有封装绑定");
        const auto split=fpId.find(':');
        check(split!=Str::npos && fpId.find_first_of("/\\")==Str::npos,"封装库标识需要确认");
        auto nick=fpId.substr(0,split);
        auto sub=PathFromUtf8(nick+".pretty")/PathFromUtf8(StripLibPrefix(fpId)+".kicad_mod");
        for (auto& base:{root,root/"footprints",root/"libraries",root/"libs"})
        {
            const auto p=base/sub;
            if (!inside(root,p) || !fs::is_regular_file(p)) continue;
            check(fp.tag.empty(),"工程中存在多个同名封装，请从文件选择");
            modPath=p;
            fp=parse(snapshot(d,p));
        }
        check(fp.tag=="footprint" && fp.val()==StripLibPrefix(fpId),"缺少精确的工程封装，不能按名称近似配对");
    }
    d.originalFp=fpId;d.footprint=fp.text();d.footprintOnly=d.symbol.empty();
    if (!fromBoard) attachModel(d,fp,root,{},modPath);
    return d;
}

namespace
{
void scrub(Expr& e)
{
    std::erase_if(e.children,[](const Expr& c){
        return c.tag=="uuid" || c.tag=="tstamp" || c.tag=="net" || c.tag=="pinfunction" ||
               c.tag=="pintype" || c.tag=="path" || c.tag=="sheetname" || c.tag=="sheetfile";
    });
    for (auto& c:e.children) scrub(c);
}
Str shortName(Str value,Str fallback)
{
    value=TrimAscii(value);
    if (value.empty()) value=fallback;
    check(value.size()<=90 && value.find_first_of("\\/:\"<>|?*;\r\n\t")==Str::npos &&
          value.find("..")==Str::npos && !value.ends_with('.') && !value.ends_with("_HD"),
          "名称不能包含路径、特殊字符、高密后缀或超过 90 字节");
    return value;
}
void normalizeFp(Expr& fp,const Str& name,const Str& model,bool omit=false)
{
    check(fp.tag=="footprint" && !fp.val().empty(),"需要完整的封装定义");
    check(!fp.one("at") && fp.get("layer")!="B.Cu","封装仍含板上坐标或镜像");
    scrub(fp);fp.atoms[0]=quotedText(name);
    // The approved model is externalized by content. Never publish a second,
    // stale embedded copy, including on the explicit footprint-only path.
    for (auto& section:fp.children)
        if (section.tag=="embedded_files")
            std::erase_if(section.children,[](const Expr& e){return e.tag=="file" && e.get("type")=="model";});
    std::erase_if(fp.children,[](const Expr& e){return e.tag=="embedded_files" && e.children.empty();});
    if (omit) std::erase_if(fp.children,[](auto& c){return c.tag=="model";});
    if (!model.empty() && !fp.one("model")) fp.children.push_back({"model",{quotedText(model)},{}});
    for (auto& c:fp.children)
    {
        if (c.tag=="model")
        {
            check(!model.empty() && !c.atoms.empty(),"模型引用缺失，请重新选择或明确忽略模型");
            c.atoms[0]=quotedText(model);
            for (auto& prop:c.children)
                if (prop.tag=="scale" || prop.tag=="rotate")
                {
                    auto* xyz=prop.one("xyz");
                    check(xyz && xyz->atoms.size()==3,"模型姿态字段不完整");
                    for (auto& v:xyz->atoms)
                    {
                        size_t used=0; double x=std::stod(v,&used);
                        check(used==v.size() && std::isfinite(x) && (prop.tag!="scale" || x>0),"镜像或非法模型比例");
                    }
                }
        }
        if (c.tag=="property" && (c.val()=="Reference" || c.val()=="Value"))
        {
            check(c.atoms.size()>1,"封装属性不完整");
            c.atoms[1]=quotedText(c.val()=="Value"?name:"REF**");
        }
    }
}
Str fingerprint(Expr fp,const Str& model)
{
    normalizeFp(fp,"FP",model);
    std::erase_if(fp.children,[](auto& c){
        return c.tag=="version" || c.tag=="generator" || c.tag=="generator_version" ||
               c.tag=="descr" || c.tag=="tags";
    });
    return hash(fp.text());
}
Str symbolKey(Expr s,const Str& fpId)
{
    renameSymbol(s,"SYM");scrub(s);s.set("Footprint",fpId);
    return hash(s.text());
}
Str classify(const IntakeDraft& d,const Expr& sym,IntakePlan& p)
{
    if (!d.category.empty() && d.category!="auto")
    {
        p.reason="来源字段或手工指定";
        check(d.category.find_first_of("\t\r\n")==Str::npos,"分类无效");
        return TrimAscii(d.category);
    }
    auto ref=sym.prop("Reference");
    if (ref.empty()) ref=d.reference;
    auto prefix=ref.substr(0,ref.find_first_of("0123456789?"));
    auto hints=d.specs+" "+d.mpn+" "+d.originalSymbol;
    p.reason="来源说明、原厂型号和参考前缀 "+prefix;
    if (prefix=="J" || prefix=="CN" || prefix=="P" || hints.find("排针")!=Str::npos ||
        hints.find("排母")!=Str::npos) return "connector_mech";
    if (prefix=="R") return "resistor";
    if (prefix=="C") return "capacitor";
    if (prefix=="L") return "inductor";
    auto cat=NormalizePartCategory({},prefix,hints);
    if (cat.empty() || cat=="other" || cat=="others" || cat=="analog_logic" || hints=="  ")
    {
        p.reason="资料不足，等待手工分类";return "pending";
    }
    return cat;
}
Str joined(const Str& a,const Str& b){return a.empty()?b:b.empty()?a:a+" · "+b;}

#ifdef LIXTEEN_HAS_SQLITE3
struct Tx
{
    sqlite3* db;
    bool open=false;
    void exec(const char* sql)
    {
        if (sqlite3_exec(db,sql,nullptr,nullptr,nullptr)!=SQLITE_OK)
            throw std::runtime_error(sqlite3_errmsg(db));
    }
    void begin()
    {
        exec("BEGIN IMMEDIATE");open=true;
        exec("CREATE TABLE IF NOT EXISTS candidate_events("
             "job TEXT PRIMARY KEY,pid TEXT,sid TEXT,fid TEXT,source TEXT,original TEXT,uuid TEXT,"
             "identity_key TEXT,source_hash TEXT,layout TEXT,model TEXT,notes TEXT,"
             "grade INTEGER NOT NULL CHECK(grade=0),created INTEGER NOT NULL);"
             "CREATE INDEX IF NOT EXISTS candidate_pid ON candidate_events(pid);"
             "CREATE INDEX IF NOT EXISTS candidate_fid ON candidate_events(fid);");
    }
    ~Tx(){if(open) sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr);}
};
struct Query
{
    sqlite3_stmt* st=nullptr;
    Query(sqlite3* db,const char* sql)
    {
        check(sqlite3_prepare_v2(db,sql,-1,&st,nullptr)==SQLITE_OK,sqlite3_errmsg(db));
    }
    ~Query(){sqlite3_finalize(st);}
    void bind(std::initializer_list<Str> values)
    {
        int n=0;
        for (auto& s:values) check(sqlite3_bind_text(st,++n,s.c_str(),static_cast<int>(s.size()),SQLITE_TRANSIENT)==SQLITE_OK,"无法绑定导入记录");
    }
    bool row()
    {
        int rc=sqlite3_step(st);
        if (rc!=SQLITE_DONE && rc!=SQLITE_ROW)
            throw std::runtime_error(sqlite3_errmsg(sqlite3_db_handle(st)));
        return rc==SQLITE_ROW;
    }
    Str get(int i=0)
    {
        auto p=sqlite3_column_text(st,i);
        return p?reinterpret_cast<const char*>(p):Str{};
    }
};
bool existsRow(sqlite3* db,const char* sql,const Str& id)
{
    Query q(db,sql);q.bind({id});return q.row();
}
struct Staging
{
    fs::path root,dir;
    std::vector<fs::path> created;
    bool committed=false;
    explicit Staging(const fs::path& base):root(base)
    {
        check(!root.empty() && !util::IsUncOrDevicePath(root),"候选目录必须在本机");
        dir=root/(".pending-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        check(fs::create_directories(dir),"无法创建独立的临时目录");
    }
    void publish(const fs::path& dst,const Str& bytes)
    {
        check(!bytes.empty() && inside(root,dst),"候选路径或内容无效");
        fs::create_directories(dst.parent_path());
        if (fs::exists(dst))
        {
            check(hash(file(dst))==hash(bytes),"同名文件内容冲突，原件已保留");
            return;
        }
        const auto tmp=dir/dst.filename();
        std::ofstream out(tmp,std::ios::binary);
        out.write(bytes.data(),static_cast<std::streamsize>(bytes.size()));out.close();
        check(out.good() && hash(file(tmp))==hash(bytes),"候选文件回读失败");
        // Serialize publishers under BEGIN IMMEDIATE. A hard link is atomic and
        // create-only, so even a concurrent external file cannot be replaced.
        fs::create_hard_link(tmp,dst);
        created.push_back(dst);
        fs::remove(tmp);
    }
    ~Staging()
    {
        std::error_code ec;
        if (!committed) for (auto& p:created) fs::remove(p,ec);
        fs::remove_all(dir,ec);
    }
};
Str modelHash(const Str& content,const Str& preview,const Str& ext)
{
    return content.empty()?Str{}:key({hash(content),hash(preview),ext});
}
Str existingModel(const fs::path& path)
{
    if (path.empty()) return {};
    auto alt=path;alt.replace_extension(".wrl");
    auto ext=ToLowerAscii(PathToUtf8(path.extension()));
    return modelHash(file(path),ext!=".wrl" && fs::is_regular_file(alt)?file(alt):Str{},ext);
}
Str pads(const Expr& fp,bool withNumbers)
{
    std::vector<Str> points;
    for (auto& p:fp.children) if (p.tag=="pad" && !p.val().empty())
    {
        auto at=p.one("at");check(at && at->atoms.size()>=2,"焊盘缺少坐标");
        points.push_back(at->val()+" "+at->val(1)+(withNumbers?" "+p.val():""));
    }
    std::sort(points.begin(),points.end());
    Str s;for (auto& a:points) s+=a+"\n";
    return hash(s);
}
Str sourceLabel(IntakeSource s)
{
    switch(s)
    {
    case IntakeSource::Drawing:return "图纸";
    case IntakeSource::Eda:return "外部 EDA";
    case IntakeSource::Lcsc:return "嘉立创";
    default:return "手建";
    }
}
#endif
} // namespace

IntakePlan CandidateIntake::Preview(PartsDatabase& db,const IntakeDraft& d)
{
    return run(db,d,nullptr);
}
IntakePlan CandidateIntake::Commit(PartsDatabase& db,const IntakeDraft& d,const Str& token)
{
    return run(db,d,&token);
}
Str CandidateIntake::Review(const PartsDatabase& db,const Str& id)
{
#ifdef LIXTEEN_HAS_SQLITE3
    std::shared_lock lock(db.m_mutex);
    auto sql=static_cast<sqlite3*>(db.m_sqlite);
    if (!sql || !existsRow(sql,"SELECT 1 FROM sqlite_master WHERE type='table' AND name=?","candidate_events")) return {};
    Query q(sql,"SELECT source,original,notes FROM candidate_events WHERE pid=? OR fid=? ORDER BY rowid DESC LIMIT 1");
    q.bind({id,id});
    if (q.row()) return "L0 入库 · "+q.get()+" · "+q.get(1)+" · "+q.get(2);
#endif
    return {};
}
IntakePlan CandidateIntake::run(PartsDatabase& db,const IntakeDraft& d,const Str* confirm)
{
    IntakePlan p;
#ifdef LIXTEEN_HAS_SQLITE3
    try
    {
        using namespace db_detail;
        auto fp=parse(d.footprint);
        check(!fp.val().empty(),"封装缺少原名");
        Expr sym;
        if (!d.footprintOnly)
        {
            sym=parse(d.symbol);
            check(sym.tag=="symbol" && !sym.val().empty() && !sym.one("extends"),"缺少展开后的符号，请改用仅封装");
            check(!sym.one("lib_id"),"图纸实例不能代替库符号");
        }
        const bool model=!d.omitModel && !d.model.empty();
        const auto ext=ToLowerAscii(d.extension);
        if (model)
        {
            check(((ext==".step" || ext==".stp") && d.model.find("ISO-10303-21")<128 &&
                d.model.rfind("END-ISO-10303-21")!=Str::npos) || (ext==".wrl" && d.model.starts_with("#VRML")),
                "模型格式与文件内容不符");
            check(d.preview.empty() || d.preview.starts_with("#VRML"),"模型预览格式无效");
            p.modelKey=modelHash(d.model,d.preview,ext);
        }
        if (d.omitModel) normalizeFp(fp,"FP",{},true);
        p.category=classify(d,sym,p);
        const Str rawName=d.originalFp.empty()?parse(d.footprint).val():d.originalFp;
        const Str rawSym=d.originalSymbol.empty()?sym.val():d.originalSymbol;
        const Str maker=TrimAscii(d.manufacturer),mpn=TrimAscii(d.mpn),sku=TrimAscii(d.sku);
        for (const auto& s:{maker,mpn,sku,p.category,d.name,d.symbolName})
            check(s.find_first_of("\r\n\t")==Str::npos && s.find('\0')==Str::npos && s.size()<256,"型号或名称无效");
        p.identity=(!maker.empty() && !mpn.empty())?key({"maker",maker,mpn}):
            !sku.empty()?key({"lcsc",sku,mpn,maker}):key({"unknown",maker,mpn,d.origin,d.uuid});
        if (d.footprintOnly) p.identity="footprint";
        p.fpKey=fingerprint(fp,p.modelKey);
        p.layoutKey=pads(fp,false);
        const auto numbering=pads(fp,true);
        p.sourceKey=key({d.origin,d.uuid,hash(d.symbol),hash(d.footprint),p.modelKey,d.reference,
                         rawName,rawSym,sourceLabel(d.source)});
        const auto& audit=p.audit=AuditLibraryItemLrc(d.footprintOnly?Str{}:sym.text(),fp.text(),
                                                       StripLibPrefix(rawName),p.category,{},"user");
        const auto& dims=audit.dimensions;
        check(dims.copper_pad_count>0,"封装没有可用的电气焊盘");
        check(audit.passed && (d.footprintOnly ||
              (audit.symbol_pin_count>0 && audit.matched_pin_count==audit.symbol_pin_count)),
              "引脚或封装审核未通过 · "+audit.summary);
        const int count=dims.copper_pad_count;
        auto family=p.category=="connector_mech"?"CONN":p.category=="capacitor"?"C":
                    p.category=="resistor"?"R":p.category=="inductor"?"L":"FP";
        const Str suffix=std::to_string(count)+"P_"+(dims.typical_drill_mm>0?"THT":"SMD");
        const auto stem=StripLibPrefix(rawName);
        const bool standard=(stem.starts_with("HDR_2x") || stem.starts_with("SKT_2x")) &&
            stem.size()<55 && stem.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.")==Str::npos;
        const Str label=shortName(d.name,standard?stem:Str(family)+"_"+suffix);
        p.name=label+"_"+p.fpKey.substr(0,10);
        p.fpId="VL_Candidate:"+p.name;
        if (!model) p.conflict="无模型，装配待核";
        if (!d.footprintOnly && (maker.empty() || mpn.empty())) p.conflict=joined(p.conflict,"原厂身份待补");
        if (p.category=="pending") p.conflict=joined(p.conflict,"类别待核");
        if (audit.warning_count) p.conflict=joined(p.conflict,audit.summary);
        if (!d.notes.empty() && !d.omitModel) p.conflict=joined(p.conflict,d.notes);
        std::unique_lock lock(db.m_mutex);
        auto sql=static_cast<sqlite3*>(db.m_sqlite);
        check(db.m_open && sql && !db.m_dbPath.empty(),"需要已打开的本地 SQLite 器件库");
        if (!d.category.empty() && d.category!="auto" && d.category!="pending")
        {
            auto it=std::find_if(db.m_categories.begin(),db.m_categories.end(),[&](const auto& c){
                return c.code==p.category || c.display_name==p.category;
            });
            if (it!=db.m_categories.end()) p.category=it->code;
            else
            {
                p.category="pending";p.reason="来源分类未匹配，请选择本地分类";
                p.conflict=joined(p.conflict,"分类待确认");
            }
        }
        Tx tx{sql};
        if (confirm) tx.begin();
        Query version(sql,"PRAGMA data_version");check(version.row(),"无法取得库版本");
        auto stamp=version.get()+"."+std::to_string(sqlite3_total_changes64(sql));
        const auto root=db.m_dbPath.parent_path()/"candidate-files";
        check(inside(db.m_dbPath.parent_path(),root),"候选目录越界");
        auto modelPath=model?root/"models"/p.modelKey.substr(0,24)/("body"+ext):fs::path{};
        const auto fpPath=root/"VL_Candidate.pretty"/(p.name+".kicad_mod");
        const FootprintRecord* shared=nullptr;
        for (auto& old:db.m_footprints)
        {
            if (old.disk_mod_path.empty() || old.density_tier=="HD") continue;
            const bool sameName=old.footprint_id==StripLibPrefix(rawName) || old.display_name==label;
            if (!sameName && old.pin_count>0 && old.pin_count!=count) continue;
            if (old.geom_fingerprint.starts_with("candidate/") && old.geom_fingerprint!="candidate/"+p.fpKey &&
                !sameName && old.keywords.find(p.layoutKey)==Str::npos) continue;
            try
            {
                auto prev=parse(file(old.disk_mod_path));
                if (prev.tag!="footprint") continue;
                const bool similar=pads(prev,false)==p.layoutKey;
                if (similar && pads(prev,true)!=numbering && p.conflict.find("编号或方向")==Str::npos)
                    p.conflict=joined(p.conflict,"焊盘编号或方向不同，隔离复核");
                if (!similar || fingerprint(prev,p.modelKey)!=p.fpKey || existingModel(old.model_3d_path)!=p.modelKey)
                {
                    if ((sameName || similar) && p.conflict.find("近似封装")==Str::npos)
                        p.conflict=joined(p.conflict,"同名或近似封装有差异，保留独立候选");
                    continue;
                }
                if (!old.kicad_fpid.empty()) { shared=&old;break; }
            }
            catch (const std::exception&) { continue; }
        }
        if (shared)
        {
            p.reuseFp=true;p.fpId=shared->kicad_fpid;p.name=shared->footprint_id;
            modelPath=shared->model_3d_path;
        }
        p.reuseModel=model && (shared || (fs::is_regular_file(modelPath) && existingModel(modelPath)==p.modelKey));
        Str symFile;
        if (!d.footprintOnly)
        {
            p.symbolKey=symbolKey(sym,p.fpId);
            p.symbolName=shortName(d.symbolName,Str(family)+"_"+std::to_string(audit.symbol_pin_count)+"P")
                +"_"+p.symbolKey.substr(0,10);
            p.symbolId="VL_S_"+p.symbolKey.substr(0,12)+":"+p.symbolName;
            for (auto& old:db.m_symbols)
            {
                if (old.default_footprint_id!=p.fpId || old.disk_sym_lib_path.empty()) continue;
                try
                {
                    auto prev=symbolFrom(parse(file(old.disk_sym_lib_path)),old.symbol_name);
                    if (prev.prop("Footprint")==p.fpId && symbolKey(prev,p.fpId)==p.symbolKey)
                    {
                        p.symbolName=old.symbol_name;p.symbolId=old.symbol_id;p.reuseSymbol=true;break;
                    }
                }
                catch (const std::exception&){continue;}
            }
            renameSymbol(sym,p.symbolName);scrub(sym);
            sym.set("Footprint",p.fpId);
            symFile="(kicad_symbol_lib\n\t(version 20251024)\n\t(generator \"lixteen\")\n\t"+sym.text()+"\n)\n";
        }
        const auto job=key({"candidate/v2",p.identity,p.fpKey,p.symbolKey,p.category,
                            d.footprintOnly?"":sku,d.footprintOnly?"":d.specs,d.footprintOnly?"":d.datasheet,d.footprintOnly?"":d.params});
        if (!d.footprintOnly)
        {
            p.partId="INT_"+job.substr(0,24);
            for (auto& old:db.m_parts)
            {
                if (old.part_id==p.partId)
                {
                    check(p.reuseFp && p.reuseSymbol && old.symbol_lib_id==p.symbolId &&
                        old.footprint_id==p.fpId && old.mpn==mpn && old.manufacturer==maker &&
                        old.lcsc_part==sku && old.category==p.category && old.specs==d.specs &&
                        old.datasheet_url==d.datasheet,"已入库内容发生变更，请重新复核");
                    p.duplicate=true;break;
                }
                if ((!mpn.empty() && !maker.empty() && old.manufacturer==maker && old.mpn==mpn) ||
                    (!sku.empty() && old.lcsc_part==sku))
                {
                    if (old.symbol_lib_id==p.symbolId && old.footprint_id==p.fpId && old.mpn==mpn &&
                        old.manufacturer==maker && old.lcsc_part==sku && old.category==p.category &&
                        old.specs==d.specs && old.datasheet_url==d.datasheet)
                    { p.partId=old.part_id;p.duplicate=true;break; }
                    p.conflict=joined(p.conflict,"同型号或渠道已有不同记录，请并列复审");
                }
            }
        }
        else p.duplicate=p.reuseFp;
        p.token=key({stamp,p.sourceKey,job,p.name,p.symbolName,p.fpId,p.symbolId,p.partId,
                     d.name,d.symbolName,d.purchase,d.notes,d.imageUrl,d.tiers,std::to_string(d.stock),
                     std::to_string(d.price),p.conflict,p.duplicate?"duplicate":"new"});
        if (!confirm) return p;
        check(*confirm==p.token,"草稿、资源或数据库版本已变化，请重新预审");
        for (auto& [path,digest]:d.inputs) check(hash(file(path))==digest,"图纸或来源文件已变化，请重新提取");
        if (p.duplicate) return p;

        if (!shared) check(!existsRow(sql,"SELECT 1 FROM footprints WHERE footprint_id=? COLLATE NOCASE",p.name),
                          "封装名冲突或资源已被修改");
        if (!d.footprintOnly && !p.reuseSymbol)
            check(!existsRow(sql,"SELECT 1 FROM symbols WHERE symbol_id=? COLLATE NOCASE",p.symbolId),
                  "符号名冲突或资源已被修改");
        if (!p.partId.empty())
            check(!existsRow(sql,"SELECT 1 FROM parts WHERE part_id=? COLLATE NOCASE",p.partId),
                  "另一个窗口已经写入，请刷新目录");
        FootprintRecord f;
        SymbolRecord s;
        PartRecord a;
        const auto now=NowUnixSeconds();
        if (!shared)
        {
            f.footprint_id=p.name;f.kicad_fpid=p.fpId;f.standard_code=label;f.display_name=label;
            f.source_kind="user";f.pin_count=count;f.pitch_mm=dims.pitch_mm;
            f.body_w_mm=dims.body_w_mm;f.body_h_mm=dims.body_h_mm;
            f.mount_type=dims.typical_drill_mm>0?"THT":"SMD";
            f.package_family=p.category=="connector_mech"?"connector":"pending";
            f.disk_mod_path=fpPath;f.model_3d_path=modelPath;f.updated_at_epoch=now;
            f.geom_fingerprint="candidate/"+p.fpKey;f.keywords=rawName+" "+p.layoutKey;
            f.aliases_json="["+quotedText(rawName)+"]";
            f.verified_note="L0 · "+p.conflict;
            auto uri=PathToUtf8(modelPath);
            std::replace(uri.begin(),uri.end(),'\\','/');
            normalizeFp(fp,p.name,uri);
        }
        if (!d.footprintOnly)
        {
            s.symbol_id=p.symbolId;s.symbol_name=p.symbolName;s.lib_nick=p.symbolId.substr(0,p.symbolId.find(':'));
            s.default_footprint_id=p.fpId;s.display_name=p.symbolName;s.category=p.category;s.source_kind="user";
            s.pin_count=audit.symbol_pin_count;s.updated_at_epoch=now;s.keywords=rawSym;
            s.reference_prefix=sym.prop("Reference");s.unit_count=1;
            for (auto& c:sym.children) if (c.tag=="symbol")
            {
                auto unitSuffix=c.val().substr(p.symbolName.size()+1);
                s.unit_count=std::max(s.unit_count,std::stoi(unitSuffix));
            }
            s.disk_sym_lib_path=root/"symbols"/(s.lib_nick+".kicad_sym");
            a.part_id=p.partId;a.symbol_lib_id=p.symbolId;a.footprint_id=p.fpId;a.category=p.category;
            a.package_code=p.name;a.title=mpn.empty()?label:mpn;a.value=mpn;a.manufacturer=maker;a.mpn=mpn;
            a.specs=d.specs;a.lcsc_part=sku;a.datasheet_url=d.datasheet;a.is_user_custom=true;
            a.params_json=d.params;a.lcsc_stock=d.stock;a.lcsc_price_cny=d.price;
            a.price_tiers_json=d.tiers;a.purchase_url=d.purchase;a.image_url=d.imageUrl;
            if (!d.supplierClass.empty()) a.jlcpcb_class=d.supplierClass;
            if (d.stock>=0 || d.price>0) a.market_updated_at=now;
            a.sync_source="candidate";a.keywords=rawSym+" "+rawName+" "+d.reference+" "+d.origin;
            a.updated_at_epoch=now;a.verified_note="L0 · "+p.conflict;
        }
        // Reserve before publishing. No allocation is allowed between a durable
        // COMMIT and moving the already constructed records into the live view.
        if (!p.reuseFp) db.m_footprints.reserve(db.m_footprints.size()+1);
        if (!p.reuseSymbol && !d.footprintOnly) db.m_symbols.reserve(db.m_symbols.size()+1);
        if (!d.footprintOnly) db.m_parts.reserve(db.m_parts.size()+1);
        Staging stage(root);
        Str err;
        if (!p.reuseFp)
        {
            if (model)
            {
                stage.publish(modelPath,d.model);
                if (!d.preview.empty())
                {
                    auto wrl=modelPath;wrl.replace_extension(".wrl");stage.publish(wrl,d.preview);
                }
            }
            stage.publish(fpPath,fp.text()+"\n");
            if (!db.persistFootprintRow(f,&err)) throw std::runtime_error("封装事务失败 "+err);
        }
        if (!d.footprintOnly)
        {
            if (!p.reuseSymbol)
            {
                stage.publish(s.disk_sym_lib_path,symFile);
                if (!db.persistSymbolRow(s,&err)) throw std::runtime_error("符号事务失败 "+err);
            }
            if (!db.persistPartRow(a,&err)) throw std::runtime_error("器件事务失败 "+err);
        }
        Query insert(sql,"INSERT INTO candidate_events VALUES(?,?,?,?,?,?,?,?,?,?,?,?,0,strftime('%s','now'))");
        insert.bind({job,p.partId,p.symbolId,p.fpId,sourceLabel(d.source)+" "+d.origin,
                     rawSym+" / "+rawName,d.uuid,p.identity,p.sourceKey,p.layoutKey,p.modelKey,
                     joined(p.conflict,"符号 "+p.symbolId+" · 封装 "+p.fpId)});
        insert.row();
        tx.exec("COMMIT");tx.open=false;stage.committed=true;
        if (!p.reuseFp) db.m_footprints.push_back(std::move(f));
        if (!p.reuseSymbol && !d.footprintOnly) db.m_symbols.push_back(std::move(s));
        if (!d.footprintOnly) db.m_parts.push_back(std::move(a));
        db.invalidateReuseCacheLocked();
    }
    catch (const std::exception& e){p.error=e.what();p.token.clear();}
#else
    p.error="此构建不支持 SQLite 候选事务";
#endif
    return p;
}


// Candidate-only conversion. Keep the source drawing and its connected endpoints intact.
// Only known 1xN and 2xN layouts are eligible. Reuse the template by pin number.
Str CandidateIntake::CompactHeader(const Str& original, bool* singleRow)
{
    if (singleRow) *singleRow=false;
    try
    {
        auto sym=parse(original);
        auto ref=sym.prop("Reference");
        if (ref!="J" || sym.tag!="symbol") return {};
        Expr *body=nullptr,*pins=nullptr;
        for (auto& c:sym.children) if (c.tag=="symbol")
        {
            if (c.val().ends_with("_0_1") && !body) body=&c;
            else if (c.val().ends_with("_1_1") && !pins) pins=&c;
            else return {};
        }
        if (!body || !pins) return {};
        // Match the full graphics and pin list of an unchanged 100 mil single row.
        // Preserve all other properties, including the MPN and footprint binding.
        if (body->children.size()==1 && !pins->children.empty() && !sym.one("pin_numbers"))
        {
            if (!sym.one("pin_names") || sym.one("pin_names")->text(1)!="(pin_names (offset 0.65))")
                return {};
            agent::SynthSymbolSpec input;
            input.name="J_Header";
            input.reference_prefix="J";
            input.archetype="connector";
            const auto* first=pins->children.front().one("at");
            if (!first) return {};
            const bool right=first->val(2)=="180";
            for (size_t i=0;i<pins->children.size();++i)
            {
                const auto id=std::to_string(i+1);
                const auto name=pins->children[i].get("name");
                if (name!="Pin_"+id && name!=id) return {};
                input.pins.push_back({id,name,"passive",right?"right":"left"});
            }
            const auto old=parse(agent::PreviousStockSymbolEntry(input,agent::StockSymbolLayout::V11));
            for (const auto& unit:old.children)
            {
                if (unit.tag!="symbol") continue;
                const auto& actual=unit.val().ends_with("_0_1") ? body->children : pins->children;
                if (unit.children.size()!=actual.size()) return {};
                for (size_t k=0;k<actual.size();++k)
                    if (actual[k].text()!=unit.children[k].text()) return {};
            }
            const auto clean=parse(agent::SynthesizeKiCadSymbolEntry(input));
            if (!clean.one("pin_names") || !clean.one("pin_numbers")) return {};
            for (const auto& unit:clean.children)
                if (unit.tag=="symbol" && unit.val().ends_with("_1_1"))
                    pins->children=unit.children;
            std::erase_if(sym.children,[](const Expr& c){return c.tag=="pin_names";});
            sym.children.insert(sym.children.begin(),{*clean.one("pin_numbers"),*clean.one("pin_names")});
            if (singleRow) *singleRow=true;
            return sym.text();
        }
        const bool previousNarrow = body->children.size()==2*pins->children.size()+1;
        if (!previousNarrow && body->children.size()!=pins->children.size()+3) return {};
        const int n=int(pins->children.size());
        if (n<2 || n>160 || n%2) return {};
        const auto length = pins->children.front().get("length");
        if (length!="2.54" && (!previousNarrow || (length!="5.08" && length!="7.62"))) return {};
        const double tip = previousNarrow ? 2.54 + std::stod(length) : 10.16;
        if (previousNarrow && (!sym.one("pin_names") || sym.one("pin_names")->get("hide")!="yes" ||
                              sym.one("pin_numbers"))) return {};
        for (const auto& g:body->children)
            if (g.tag!="rectangle" && g.tag!="circle" && g.tag!="polyline") return {};
        agent::SynthSymbolSpec input;
        input.name="J_Header";
        input.reference_prefix="J";
        input.archetype="connector";
        std::set<int> used;
        for (const auto& pin:pins->children)
        {
            auto num=pin.get("number"),name=pin.get("name");
            if (pin.tag!="pin" || pin.val()!="passive" || pin.val(1)!="line" ||
                (name!="Pin_"+num && name!=num)) return {};
            const int i=std::stoi(num);
            const auto* at=pin.one("at");
            if (!at || i<1 || i>n || std::to_string(i)!=num || !used.insert(i).second ||
                std::abs(std::stod(at->val())-(i%2?-tip:tip))>0.00001 ||
                std::abs(std::stod(at->val(1))-((n/2-1)*1.27-((i-1)/2)*2.54))>0.00001 ||
                std::stod(at->val(2))!=(i%2?0:180) || pin.get("length")!=length) return {};
            input.pins.push_back({num,name,"passive",i%2?"left":"right"});
        }
        if (previousNarrow)
        {
            // Match the old square, circles, stubs and frame exactly, including edited graphics.
            const auto legacy=parse(agent::PreviousStockSymbolEntry(input, true));
            const auto oldBody=std::find_if(legacy.children.begin(),legacy.children.end(),[](const Expr& e) {
                return e.tag=="symbol" && e.val().ends_with("_0_1");
            });
            if (oldBody==legacy.children.end() || oldBody->children.size()!=body->children.size()) return {};
            for (size_t k=0;k<body->children.size();++k)
                if (body->children[k].text()!=oldBody->children[k].text()) return {};
        }
        auto updated=parse(agent::SynthesizeKiCadSymbolEntry(input));
        std::map<Str,const Expr*> locations;
        for (const auto& unit:updated.children)
        {
            if (unit.tag!="symbol") continue;
            if (unit.val().ends_with("_0_1"))
            {
                body->children=unit.children;
            }
            if (unit.val().ends_with("_1_1"))
                for (const auto& pin:unit.children) locations.emplace(pin.get("number"),&pin);
        }
        for (auto& pin:pins->children)
        {
            const auto* generated=locations.at(pin.get("number"));
            const auto* at=generated->one("at");
            if (!at) return {};
            for (auto& c:pin.children)
            {
                if (c.tag=="at") c.atoms.at(0)=at->atoms.at(0);
                if (c.tag=="length") c.atoms.at(0)=generated->get("length");
                if (c.tag=="name") c=*generated->one("name");
            }
        }
        std::erase_if(sym.children,[](const Expr& c){return c.tag=="pin_names" || c.tag=="pin_numbers";});
        const auto* names=updated.one("pin_names");
        const auto* numbers=updated.one("pin_numbers");
        if (!names || !numbers || numbers->get("hide")!="yes") return {};
        sym.children.insert(sym.children.begin(),{*numbers,*names});
        const auto val=sym.prop("Value");
        if (val.starts_with("HDR_2x") || val.starts_with("SKT_2x"))
            sym.set("Value",(val.starts_with("SKT_")?"Socket 2x":"Header 2x")+std::to_string(n/2));
        return sym.text();
    }
    catch (const std::exception&){ return {}; }
}

Str ProjectBinding::padChanges(const Str& from, const Str& to)
{
    auto land=[](const Str& data){
        std::map<Str,Str> result;
        for (const auto& p:parse(data).children)
            if (p.tag=="pad") result[p.val()]+=p.text();
        return result;
    };
    const auto a=land(from), b=land(to);
    std::set<Str> ids;
    for (const auto& [id,p]:a) if (!b.contains(id) || b.at(id)!=p) ids.insert(id);
    for (const auto& [id,p]:b) if (!a.contains(id)) ids.insert(id);
    if (ids.empty()) return "焊盘一致，轮廓或模型有变化";
    Str message="焊盘差异 "+std::to_string(ids.size())+" 处";
    for (const auto& id:ids) message+=" "+(id.empty()?Str("机械孔"):id);
    return message;
}

// Use the same parser as intake. The model URI and display name do not
// contribute to physical interchangeability. All pad attributes do.
void ProjectBinding::prepare(ProjectRevisionSource& source)
{
    auto sym = parse(source.symbolText);
    auto fp = parse(source.footprintText);
    check(sym.tag=="symbol" && sym.val()==source.symbol && fp.tag=="footprint" &&
          fp.val()==source.footprint, "快照资源标识不匹配");
    if (stock::BareTestPoint(source.part))
        check(!fp.one("model") && source.model.empty() && source.extension.empty(), "裸铜测试点不得绑定模型");
    else
        check(fp.one("model") && !fp.get("model").empty(), "封装需要唯一的模型引用");
    for (auto& c : fp.children)
        if (c.tag=="model") c.atoms[0] = quotedText("@VL_MODEL@");
    source.footprintText = fp.text() + "\n";
    source.pads = fingerprint(fp, "MODEL");
    // Swapping a compatible device retains the placed graphic, including
    // multi-unit geometry. Reject changes to pin function, units or position.
    auto shape = sym;
    renameSymbol(shape, "SYM");
    std::erase_if(shape.children, [](const Expr& e){return e.tag=="property" && e.val()!="Reference";});
    source.interfaceId = hash(shape.text());
    sym.set("Footprint", "@VL_FP@");
    if (!source.part.mpn.empty()) sym.set("Value", source.part.mpn);
    source.symbolText = "(kicad_symbol_lib (version 20251024) (generator \"vialeap\")\n" + sym.text() + "\n)\n";
}
} // namespace lixteen::library
