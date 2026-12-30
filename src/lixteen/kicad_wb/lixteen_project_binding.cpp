#include "lixteen/library/device_catalog.h"
#include "kicad_wb/lixteen_workbench_host_internal.h"
#include "kicad_wb/lixteen_project_binding.h"
#include "kicad_wb/lixteen_sequoia_confirm.h"
#include <map>
#include <stdexcept>

namespace lixteen::wb::bound
{
using namespace lixteen::library;
using Json = nlohmann::json;
using Str = std::string;
namespace fs = std::filesystem;

void Register(const fs::path& root, const LockedDevice& d)
{
    auto& mgr=Pgm().GetLibraryManager();
    auto nick=wxString::FromUTF8(d.key);
    auto install=[&](LIBRARY_TABLE_TYPE type,const char* filename,const Str& leaf) {
        auto opt=mgr.Table(type,LIBRARY_TABLE_SCOPE::PROJECT);
        if (!opt || !*opt) throw std::runtime_error("当前工程库表未加载");
        auto* table=*opt;
        const auto path=root/filename;
        if (!table->Path().empty() && fs::weakly_canonical(fs::path(table->Path().wc_str()))!=fs::weakly_canonical(path))
            throw std::runtime_error("工程切换后库表路径不匹配");
        const auto uri=wxString::FromUTF8("$" "{KIPRJMOD}/"+d.directory()+"/"+leaf);
        if (table->HasRow(nick))
        {
            auto* row=table->Row(nick).value_or(nullptr);
            if (!row || row->Disabled() || row->URI()!=uri)
                throw std::runtime_error("快照库名冲突或已停用");
            return;
        }
        table->SetType(type);
        table->SetScope(LIBRARY_TABLE_SCOPE::PROJECT);
        table->SetPath(wxString(path.wstring()));
        table->SetOk();
        auto& row=table->InsertRow();
        row.SetNickname(nick);
        row.SetURI(uri);
        row.SetType(wxS("KiCad"));
        row.SetScope(LIBRARY_TABLE_SCOPE::PROJECT);
        row.SetDescription(wxString::FromUTF8(d.mpn+" · "+d.revision));
        row.SetOk();
        if (!table->Save()) throw std::runtime_error("写入工程库表失败");
        mgr.ReloadLibraryEntry(type,nick,LIBRARY_TABLE_SCOPE::PROJECT);
    };
    install(LIBRARY_TABLE_TYPE::SYMBOL,"sym-lib-table","symbols.kicad_sym");
    install(LIBRARY_TABLE_TYPE::FOOTPRINT,"fp-lib-table","land.pretty");
}

Json Fields(const LockedDevice& d, const Str& sku)
{
    return {{"value",d.mpn},{"footprint",d.footprintId()},{"lcsc_part",sku},{"mpn",d.mpn},
            {"manufacturer",d.manufacturer},{"specs",d.specs},{"part_id",d.key},
            {"package_code",d.footprint},{"datasheet",d.datasheet}};
}

ProjectUse Instance(const Json& v)
{
    auto get=[&](const char* key){return v.value(key,Str{});};
    return {get("uuid"),get("ref"),get("part_id"),get("lib_id"),get("footprint"),
            get("value"),get("mpn"),get("manufacturer"),get("lcsc_part"),v.value("dnp",false)};
}

bool Confirm(wxWindow* parent,const std::vector<ReplacementImpact>& changes)
{
    SequoiaActionDialogSpec dialog;
    dialog.title="替换前核对 · "+std::to_string(changes.size())+" 个实例";
    if (changes.size()>6)
    {
        std::vector<Str> items;
        for (auto& change:changes) items.push_back(change.change);
        if (ShowSequoiaChoicePrompt(parent,dialog.title,"逐行查看影响。继续后需再次确认。",items)<0) return false;
        dialog.message=changes.front().change+" 等 "+std::to_string(changes.size())+" 个实例。";
    }
    else for (const auto& change:changes) dialog.message+=change.change+"\n";
    dialog.message+="\n保留位号、连线与实装状态。旧快照可供撤销和离线重开。";
    dialog.primary_label="确认替换";
    return ShowSequoiaActionDialog(parent,dialog).action==SequoiaDialogAction::Primary;
}

bool PrepareUpdates(LIXTEEN_WORKBENCH_HOST& host,wxWindow* parent,const fs::path& root,Json& edits)
{
    Json current;
    if (!host.ListActiveSchematicComponentsJson(current)) throw std::runtime_error("无法读取原理图实例");
    std::map<Str,ProjectUse> live;
    std::map<Str,const Json*> multi;
    std::map<Str,Str> refs;
    for (const auto& v:current)
    {
        auto item=Instance(v);
        if (refs.contains(item.ref)) refs[item.ref].clear();
        else refs[item.ref]=item.uuid;
        live[item.uuid]=item;
        if (v.contains("unit_uuids")) multi.emplace(item.uuid,&v);
    }
    auto& db=host.GetPartsDatabase();
    std::vector<ReplacementImpact> changes;
    std::set<Str> seen;
    std::map<Str,LockedDevice> targets;
    Json extra=Json::array();
    for (auto& edit:edits)
    {
        auto id=edit.value("uuid",Str{});
        const auto ref=edit.value("ref",Str{});
        if (id.empty()) id=refs[ref];
        if (id.empty() || !seen.insert(id).second || !live.contains(id))
            throw std::runtime_error(ref+" 的选中实例已变化或不唯一");
        auto& old=live.at(id);
        const auto part=edit.value("part_id",old.partId);
        const auto fp=edit.value("footprint",old.footprint);
        const auto sku=edit.value("lcsc_part",old.sku);
        const bool locked=ProjectBinding::managed(old.footprint) || ProjectBinding::managed(old.partId);
        if (!locked)
        {
            if (part.starts_with("INT_") || ProjectBinding::managed(fp) || ProjectBinding::managed(part) ||
                !db.CanUseCandidate(part,{},fp))
                throw std::runtime_error(old.ref+" 未锁定符号，禁止直接附加候选或覆盖绑定");
            continue;
        }
        if (!ref.empty() && ref!=old.ref) throw std::runtime_error("位号已改变，请刷新");
        // UUID alone is authoritative. Never fall back to another instance with the same reference.
        edit["uuid"]=id;
        edit.erase("ref");
        const bool keep=part==old.partId;
        if (keep && (fp!=old.footprint || edit.value("mpn",old.mpn)!=old.mpn ||
            edit.value("manufacturer",old.manufacturer)!=old.manufacturer || edit.value("value",old.value)!=old.value))
            throw std::runtime_error(old.ref+" 已锁定，请从目录选择替换型号");
        auto [it,added]=targets.try_emplace(part);
        if (added) it->second=keep ? ProjectBinding::Read(root,old.footprint) : ProjectBinding::Place(db,root,part);
        const auto& to=it->second;
        if (keep && (edit.value("specs",to.specs)!=to.specs || edit.value("datasheet",to.datasheet)!=to.datasheet))
            throw std::runtime_error(old.ref+" 的规格与资料已锁定，请先创建候选版本");
        auto impact=ProjectBinding::Plan(root,{old},to,keep ? sku : to.sku,&db).front();
        if (!keep || impact.channelOnly) changes.push_back(impact);
        edit.update(Fields(to,impact.channel));
        // All units of the locked component must move in one undo transaction.
        // Use the UUIDs from the current editor, never an unverified reference.
        if (const auto units=multi.find(id); units!=multi.end())
        {
            const auto& row=*units->second;
            if (row.value("unit_conflict",false))
                throw std::runtime_error(old.ref+" 的各单元绑定不一致，请先核实");
            for (const auto& member:row.at("unit_uuids"))
            {
                const auto uid=member.get<Str>();
                if (uid==id) continue;
                if (uid.empty() || !seen.insert(uid).second)
                    throw std::runtime_error(old.ref+" 的单元标识重复，请刷新");
                auto copy=edit;
                copy["uuid"]=uid;
                extra.push_back(std::move(copy));
            }
        }
    }
    for (auto& member:extra) edits.push_back(std::move(member));
    if (changes.empty()) return true;
    if (!Confirm(parent,changes)) return false;
    Json again;
    if (!host.ListActiveSchematicComponentsJson(again) || current!=again || !host.ActiveWorkspaceProject() ||
        fs::weakly_canonical(host.ActiveWorkspaceProject()->project_dir)!=fs::weakly_canonical(root))
        throw std::runtime_error("工程或选中实例有变化，请重新核对");
    for (const auto& [id,d]:targets)
    {
        auto verified=ProjectBinding::Read(root,d.footprintId());
        if (ProjectBinding::Withdrawn(db,verified)) throw std::runtime_error("目标版本已撤回");
        Register(root,verified);
    }
    return true;
}


static int ChooseRevisionAction(wxWindow* parent,const Str& title,const Str& summary,size_t count)
{
    const auto& pal=GetMacPalette(LixteenGetActiveThemeMode());
    wxDialog dlg(parent,wxID_ANY,wxString::FromUTF8("工程器件 · 版本与替换"));
    dlg.SetBackgroundColour(pal.chromeBg);
    auto* root=new wxBoxSizer(wxVERTICAL);
    auto* card=new MacCardPanel(&dlg,12);
    auto* info=new wxBoxSizer(wxVERTICAL);
    const int gap=dlg.FromDIP(12);
    auto text=[&](const Str& label,bool strong){
        auto* value=new wxStaticText(card,wxID_ANY,wxString::FromUTF8(label));
        LixteenSetWindowFontRole(value,strong ? LIXTEEN_FONT_ROLE::SECTION_TITLE : LIXTEEN_FONT_ROLE::BODY_PRIMARY,
                                 strong ? wxFONTWEIGHT_BOLD : wxFONTWEIGHT_NORMAL);
        value->SetForegroundColour(strong ? pal.textPrimary : pal.textSecondary);
        value->Wrap(dlg.FromDIP(455));
        info->Add(value,0,wxEXPAND|wxLEFT|wxRIGHT|wxTOP,gap);
    };
    text(title,true);
    text(summary,false);
    info->AddSpacer(gap);
    card->SetSizer(info);
    card->SetMinSize(wxSize(dlg.FromDIP(472),-1));
    root->Add(card,0,wxEXPAND|wxALL,gap);
    int choice=-1;
    auto action=[&](int index,const Str& label){
        auto* b=new MacToolbarButton(&dlg,wxID_ANY,wxString::FromUTF8(label),MacIconId::None,
                                     index==1?MacButtonVariant::TintedAccent:MacButtonVariant::Capsule);
        b->SetMinHeightDip(33);
        b->Bind(wxEVT_BUTTON,[&dlg,&choice,index](wxCommandEvent&){choice=index;dlg.EndModal(wxID_OK);});
        root->Add(b,0,wxEXPAND|wxLEFT|wxRIGHT,gap);
        root->AddSpacer(dlg.FromDIP(7));
    };
    action(0,"仅更改当前实例的采购料号");
    action(1,"替换当前实例的型号或装配版本…");
    action(2,"升级同一锁定版本的 "+std::to_string(count)+" 个实例…");
    action(3,"打开 PCB 同步预览");
    root->AddSpacer(dlg.FromDIP(5));
    dlg.SetSizerAndFit(root);
    ApplyMacWindowTitlebarTheme(&dlg,pal.dark);
    SyncWindowSubtreeExplorerTheme(&dlg,pal.dark);
    LixteenApplyUiFontToWindowTree(&dlg);
    dlg.Fit();
    dlg.CentreOnParent();
    return dlg.ShowModal()==wxID_OK?choice:-1;
}

void Inspect(LIXTEEN_WORKBENCH_HOST& host, wxWindow* parent, const Str& uuid, const Str& ref,
             const Str& fp, bool pcb)
{
    try
    {
        const auto* project=host.ActiveWorkspaceProject();
        if (!project) throw std::runtime_error("请先打开工程");
        const auto root=project->project_dir;
        const auto d=ProjectBinding::Read(root,fp);
        auto& db=host.GetPartsDatabase();
        const auto status=ProjectBinding::Withdrawn(db,d) ? "已撤回，禁止导出" :
            d.released ? "已锁定" : "验证快照，禁止生产";
        const Str title=ref+"  ·  "+d.mpn;
        const auto summary=d.manufacturer+"   "+d.revision+"   "+d.key.substr(4,12)+
                "\n"+d.footprint+"   ·   "+std::to_string(d.pins)+" 脚   ·   "+status;
        if (pcb)
            return ShowSequoiaNotice(parent,title,summary+"\n请从原理图替换，再同步 PCB。");
        Json current;
        if (!host.ListActiveSchematicComponentsJson(current)) throw std::runtime_error("原理图不可用");
        std::vector<ProjectUse> siblings;
        ProjectUse selected;
        for (const auto& row:current)
        {
            auto u=Instance(row);
            if (u.footprint!=fp) continue;
            siblings.push_back(u);
            if (u.uuid==uuid && u.ref==ref) selected=u;
        }
        if (selected.uuid.empty()) throw std::runtime_error("原理图选中项已变化，请重新选择");
        auto index=ChooseRevisionAction(parent,title,summary,siblings.size());
        if (index<0) return;
        if (index==3) { host.OpenInteractiveEcoSyncDialog(); return; }
        Str target=d.key,sku=selected.sku;
        if (index==0)
        {
            if (!ShowSequoiaTextPrompt(parent,"更换采购渠道","立创料号，仅修改工程实例。请确认制造商和型号相同。",sku,sku))
                return;
            if (sku==selected.sku) return;
        }
        else
        {
            Str query;
            if (!ShowSequoiaTextPrompt(parent,"选择正式器件","按原厂型号、制造商或料号查找",d.mpn,query,"搜索")) return;
            auto catalog=DeviceCatalog::Read(db);
            std::vector<Str> names,keys;
            for (auto i:catalog.search(query,CatalogScope::Formal))
            {
                const auto* p=catalog.part(i);
                if (!p || p->mpn.empty() || (index==2 && (p->manufacturer!=d.manufacturer || p->mpn!=d.mpn))) continue;
                names.push_back(p->manufacturer+" · "+p->mpn+" · "+catalog.bindings()[i].revision+
                                " · "+p->footprint_id+" · "+p->lcsc_part);
                keys.push_back(p->part_id);
            }
            if (names.empty()) return ShowSequoiaNotice(parent,"无可用版本","没有符合条件的正式器件，原绑定保持不变。");
            auto pick=ShowSequoiaChoicePrompt(parent,"选取装配版本","仅显示已批准的具体型号",names);
            if (pick<0) return;
            target=keys.at(pick);
        }
        Json live;
        if (!host.ActiveWorkspaceProject() || host.ActiveWorkspaceProject()->project_dir!=root ||
            !host.ListActiveSchematicComponentsJson(live) || live!=current)
            throw std::runtime_error("实例已变化，请重新选择");
        Json updates=Json::array();
        for (auto& u:siblings)
        {
            if (index!=2 && u.uuid!=uuid) continue;
            updates.push_back({{"uuid",u.uuid},{"part_id",target},{"lcsc_part",sku}});
        }
        int n=0;
        if (host.BatchUpdateActiveSchematicComponentsJson(updates,"工程锁定器件替换",&n))
        {
            if (n!=int(updates.size())) throw std::runtime_error("更新数量不符，请撤销并核对多单元与层次引用");
            if (index!=0)
                ShowSequoiaNotice(parent,"已更新 "+std::to_string(n)+" 个实例","请同步 PCB 并复查走线、间距和 DRC，确认前不会修改 PCB。");
        }
    }
    catch (const std::exception& e){ ShowSequoiaNotice(parent,"工程版本",e.what()); }
}
} // namespace lixteen::wb::bound
