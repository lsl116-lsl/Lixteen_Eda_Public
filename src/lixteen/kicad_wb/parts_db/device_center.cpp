#include "library/lcsc_model.h"
#include "lixteen/library/candidate_intake.h"
#include "kicad_wb/parts_db/device_center.h"
#include "kicad_wb/parts_db/parts_db_internal.h"
#include "kicad_wb/lixteen_settings_widgets.h"
#include <wx/dirdlg.h>
#include <wx/busyinfo.h>
#include <wx/clipbrd.h>

namespace lixteen::wb
{
using namespace parts_db_detail;
using library::CatalogAsset;
using library::CatalogScope;
using library::DeviceCatalog;

namespace
{
using Lines = std::pair<wxString,wxString>;
class CatalogList final : public wxVListBox
{
public:
    CatalogList(wxWindow* parent, bool dark, bool twoLines, std::function<Lines(std::size_t)> content) :
        wxVListBox(parent,wxID_ANY,wxDefaultPosition,wxDefaultSize,wxBORDER_NONE),
        m_dark(dark),m_double(twoLines),m_content(std::move(content))
    {
        SetMinSize(FromDIP(wxSize(120,66)));
        Theme(dark);
    }
    void Theme(bool dark)
    {
        m_dark=dark;
        const auto& colors=GetMacPalette(dark);
        SetBackgroundColour(colors.cardBg);
        SetSelectionBackground(colors.accentSoftBg);
        Refresh();
    }
protected:
    wxCoord OnMeasureItem(std::size_t) const override
    {
        return FromDIP(LixteenScaleUiDip(m_double ? 57 : 32));
    }
    void OnDrawItem(wxDC& dc,const wxRect& rect,std::size_t n) const override
    {
        const auto& colors=GetMacPalette(m_dark);
        const auto data=m_content(n);
        const int margin=FromDIP(10);
        const auto draw=[&](const wxString& text,bool small,int left,int top,int width,int height) {
            auto font=LixteenMakeRoleFont(small?LIXTEEN_FONT_ROLE::BODY_SECONDARY:LIXTEEN_FONT_ROLE::BODY_PRIMARY);
            dc.SetFont(font);
            dc.SetTextForeground(IsSelected(n) ? colors.accentSoftFg :
                (small?colors.textSecondary:colors.textPrimary));
            dc.DrawLabel(wxControl::Ellipsize(text,dc,wxELLIPSIZE_END,std::max(1,width)),
                         wxRect(left,top,width,height),wxALIGN_LEFT|wxALIGN_CENTER_VERTICAL);
        };
        const int left=rect.x+margin, width=rect.width-2*margin;
        if (m_double)
        {
            const int mid=rect.y+rect.height/2;
            draw(data.first,false,left,rect.y+FromDIP(4),width,rect.height/2-FromDIP(4));
            draw(data.second,true,left,mid+FromDIP(1),width,rect.height/2-FromDIP(4));
        }
        else
        {
            const int col=std::min(FromDIP(144),width/3);
            draw(data.first,true,left,rect.y,col-FromDIP(6),rect.height);
            draw(data.second,false,left+col,rect.y,width-col,rect.height);
        }
    }
private:
    bool m_dark, m_double;
    std::function<Lines(std::size_t)> m_content;
};

void label(wxStaticText* control,const std::string& value)
{
    control->SetLabelText(Wx(value));
    control->SetToolTip(Wx(value));
}
}

DeviceCenterPanel::DeviceCenterPanel(wxWindow* parent,library::PartsDatabase& database,bool dark) :
    wxPanel(parent,wxID_ANY,wxDefaultPosition,wxDefaultSize,wxNO_BORDER|wxCLIP_CHILDREN),
    m_database(database),m_timer(this),m_dark(dark)
{
    auto* outer=new wxBoxSizer(wxVERTICAL);
    const int gap=FromDIP(9);
    auto text=[](wxWindow* parent,const std::string& s,LIXTEEN_FONT_ROLE role) {
        auto* t=new wxStaticText(parent,wxID_ANY,Wx(s),wxDefaultPosition,wxDefaultSize,
                                 wxST_ELLIPSIZE_END|wxST_NO_AUTORESIZE);
        LixteenSetWindowFontRole(t,role);
        t->SetMinSize(parent->FromDIP(wxSize(30,role==LIXTEEN_FONT_ROLE::DIALOG_TITLE ? 32 : 23)));
        return t;
    };
    auto button=[&](wxWindow* p,const char* s,MacIconId icon) {
        auto* b=new MacToolbarButton(p,wxID_ANY,Wx(s),icon,MacButtonVariant::Capsule);
        b->SetMinHeightDip(28);
        return b;
    };
    auto* toolbar=new wxBoxSizer(wxHORIZONTAL);
    m_search=MakeSequoiaTextInput(this,wxEmptyString,Wx("搜索型号、料号、规格、符号、封装或模型文件名"),200,wxTE_PROCESS_ENTER);
    m_search->SetName("DeviceCatalogSearch");
    toolbar->Add(m_search,1,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    auto* clear=button(this,"清空",MacIconId::None);
    toolbar->Add(clear,0,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    m_open=button(this,"打开候选包",MacIconId::OpenFolder);
    m_open->SetToolTip(Wx("只读打开解压后的 ViaLeap 双排连接器候选目录，保留在当前会话"));
    toolbar->Add(m_open,0,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    auto* refresh=button(this,"刷新",MacIconId::None);
    toolbar->Add(refresh,0,wxALIGN_CENTER_VERTICAL);
    outer->Add(toolbar,0,wxEXPAND|wxBOTTOM,gap);
    auto* body=new wxBoxSizer(wxHORIZONTAL);
    auto* left=new MacCardPanel(this,12);
    auto* listing=new wxBoxSizer(wxVERTICAL);
    m_scopes=new MacSegmentedControl(left,wxID_ANY,{
        {MacIconId::None,Wx("正式"),Wx("通过 L4 的具体器件")},
        {MacIconId::None,Wx("型号"),Wx("包含尚待审核的原厂型号")},
        {MacIconId::None,Wx("模板"),Wx("没有具体型号的记录")},
        {MacIconId::None,Wx("资源"),Wx("没有器件引用的符号或封装")},
        {MacIconId::None,Wx("全部"),Wx("全部目录记录")}});
    m_scopes->SetSegmentMetricsDip(56,27);
    listing->Add(m_scopes,0,wxEXPAND|wxALL,gap);
    m_count=new MacStatusBadge(left,wxEmptyString,MacBadgeTone::Accent,false);
    listing->Add(m_count,0,wxLEFT|wxRIGHT|wxBOTTOM,gap);
    m_list=new CatalogList(left,dark,true,[this](std::size_t n)->Lines {
        if (n>=m_results.size()) return {};
        const auto i=m_results[n];
        const auto& b=m_catalog.bindings()[i];
        const auto* p=m_catalog.part(i);
        std::string info=p ? (p->lcsc_part.empty()? p->value : p->lcsc_part) : "未绑定器件";
        if (!b.description.empty() && b.description!=b.label) info+=" · "+b.description;
        if (!b.issue.empty()) info=b.issue;
        return {Wx(b.label),Wx(info)};
    });
    m_list->SetName("DeviceCatalogResults");
    listing->Add(m_list,1,wxEXPAND|wxLEFT|wxBOTTOM|wxRIGHT,FromDIP(6));
    left->SetSizer(listing);
    left->SetMinSize(FromDIP(wxSize(316,180)));
    body->Add(left,0,wxEXPAND|wxRIGHT,gap);
    auto* right=new wxBoxSizer(wxVERTICAL);
    auto* head=new MacCardPanel(this,12);
    auto* hs=new wxBoxSizer(wxVERTICAL);
    auto* titleRow=new wxBoxSizer(wxHORIZONTAL);
    m_title=text(head,"",LIXTEEN_FONT_ROLE::DIALOG_TITLE);
    titleRow->Add(m_title,1,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    m_status=new MacStatusBadge(head);
    titleRow->Add(m_status,0,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    m_locate=button(head,"定位器件",MacIconId::ChipIc);
    titleRow->Add(m_locate,0,wxALIGN_CENTER_VERTICAL);
    hs->Add(titleRow,0,wxEXPAND|wxLEFT|wxRIGHT|wxTOP,gap);
    m_info=text(head,"",LIXTEEN_FONT_ROLE::BODY_PRIMARY);
    hs->Add(m_info,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    head->SetSizer(hs);
    right->Add(head,0,wxEXPAND|wxBOTTOM,gap);

    auto* previews=new wxBoxSizer(wxHORIZONTAL);
    auto preview=[&](const char* title,int which) {
        auto* card=new MacCardPanel(this,12);
        auto* col=new wxBoxSizer(wxVERTICAL);
        auto* caption=text(card,title,LIXTEEN_FONT_ROLE::SECTION_TITLE);
        col->Add(caption,0,wxEXPAND|wxALL,FromDIP(7));
        wxWindow* w=nullptr;
        if (which==0) w=m_symbol=new PartSymbolPreviewCanvas(card,118,dark,true);
        else if (which==1) w=m_board=new FootprintPreviewCanvas(card,118,dark,true);
        else
        {
            m_mesh=caption;
            w=m_model=new FootprintPreviewCanvas(card,118,dark,true);
            m_model->SetView3D(true);
        }
        w->SetMinSize(FromDIP(wxSize(110,98)));
        col->Add(w,1,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,FromDIP(6));
        card->SetSizer(col);
        previews->Add(card,1,wxEXPAND|(which<2 ? wxRIGHT:0),gap);
    };
    preview("原理图符号",0);
    preview("PCB 封装",1);
    preview("3D 模型",2);
    right->Add(previews,5,wxEXPAND|wxBOTTOM,gap);
    auto* details=new MacCardPanel(this,12);
    auto* ds=new wxBoxSizer(wxVERTICAL);
    m_views=new MacSegmentedControl(details,wxID_ANY,{
        {MacIconId::None,Wx("资料"),{}},{MacIconId::None,Wx("引脚对应"),{}},
        {MacIconId::None,Wx("共用符号"),{}},{MacIconId::None,Wx("共用封装"),{}},
        {MacIconId::None,Wx("共用模型"),{}},{MacIconId::None,Wx("渠道"),{}}});
    m_views->SetSegmentMetricsDip(84,27);
    ds->Add(m_views,0,wxEXPAND|wxALL,gap);
    m_lines=new CatalogList(details,dark,false,[this](std::size_t n)->Lines {
        return n<m_fields.size()?m_fields[n]:Lines{};
    });
    m_lines->SetName("DeviceCatalogFields");
    ds->Add(m_lines,1,wxEXPAND|wxLEFT|wxRIGHT,gap);
    m_hint=text(details,"",LIXTEEN_FONT_ROLE::BODY_SECONDARY);
    ds->Add(m_hint,0,wxEXPAND|wxALL,FromDIP(7));
    details->SetSizer(ds);
    right->Add(details,5,wxEXPAND);
    body->Add(right,1,wxEXPAND);
    outer->Add(body,1,wxEXPAND);
    SetSizer(outer);
    m_timer.SetOwner(this);
    Bind(wxEVT_TIMER,[this](wxTimerEvent&){ applySearch(); },m_timer.GetId());
    m_search->Bind(wxEVT_TEXT,[this](wxCommandEvent&){m_timer.StartOnce(160);});
    m_search->Bind(wxEVT_TEXT_ENTER,[this](wxCommandEvent&){applySearch();});
    m_scopes->SetOnChanged([this](int i){Search(SafeUtf8(m_search->GetValue()),static_cast<CatalogScope>(i));});
    m_views->SetOnChanged([this](int i){ SelectDetail(i); });
    m_list->Bind(wxEVT_LISTBOX,[this](wxCommandEvent& e){SelectResult(e.GetSelection());});
    m_lines->Bind(wxEVT_LISTBOX,[this](wxCommandEvent& e){SelectLine(e.GetSelection());});
    m_lines->Bind(wxEVT_LISTBOX_DCLICK,[this](wxCommandEvent& e){
        const int i=e.GetSelection();
        if ((m_view==0 || m_view==5) && i>=0 && static_cast<std::size_t>(i)<m_fields.size() &&
            wxTheClipboard && wxTheClipboard->Open())
        {
            const bool copied=wxTheClipboard->SetData(new wxTextDataObject(m_fields[i].second));
            wxTheClipboard->Close();
            label(m_hint,copied ? "已复制完整字段" : "无法复制");
        }
    });
    clear->Bind(wxEVT_BUTTON,[this](wxCommandEvent&) {
        m_category.clear();
        Search("",m_scope);
        m_search->SetFocus();
    });
    refresh->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){RefreshCatalog();});
    m_open->Bind(wxEVT_BUTTON,[this](wxCommandEvent&) {
        if (!m_package.empty()) { Filter({},{}); return; }
        wxDirDialog dialog(this,Wx("选择包含 SHA256SUMS.txt 的双排连接器目录"),
                           wxEmptyString,wxDD_DIR_MUST_EXIST|wxDD_DEFAULT_STYLE);
        if (dialog.ShowModal()==wxID_OK) OpenPackage(PathFromUtf8(SafeUtf8(dialog.GetPath())));
    });
    m_locate->Bind(wxEVT_BUTTON,[this](wxCommandEvent&) {
        if (!locatePart || !m_current || !m_package.empty()) return;
        if (const auto* p=m_catalog.part(*m_current))
            locatePart(p->part_id);
    });
}

void DeviceCenterPanel::SetTheme(bool dark)
{
    m_dark=dark;
    static_cast<CatalogList*>(m_list)->Theme(dark);
    static_cast<CatalogList*>(m_lines)->Theme(dark);
}

void DeviceCenterPanel::updateSource()
{
    m_open->SetLabel(Wx(m_package.empty() ? "打开候选包" : "返回本地库"));
    m_open->SetToolTip(Wx(m_package.empty() ? "选择已解压的双排连接器包，仅浏览" : PathToUtf8(m_package)));
    Layout();
}

bool DeviceCenterPanel::OpenPackage(const std::filesystem::path& directory)
{
    wxBusyCursor busy;
    try
    {
        auto data=DeviceCatalog::OpenHeaderPackage(directory);
        m_catalog=std::move(data);
        m_package=directory;
        m_category.clear();
        m_view=0;
        updateSource();
        Search("",CatalogScope::Models);
        return true;
    }
    catch (const std::exception& error)
    {
        m_timer.Stop();
        label(m_hint,error.what());
        return false;
    }
}

void DeviceCenterPanel::RefreshCatalog()
{
    const auto key=m_current ? m_catalog.bindings().at(*m_current).key : std::string{};
    try
    {
        m_catalog=m_package.empty() ? DeviceCatalog::Read(m_database) :
                                         DeviceCatalog::OpenHeaderPackage(m_package);
        applySearch(key);
    }
    catch (const std::exception& error)
    {
        m_catalog={};
        applySearch();
        label(m_hint,error.what());
    }
}

void DeviceCenterPanel::Filter(const std::string& category,const std::string& query)
{
    if (!m_package.empty())
    {
        m_package.clear();
        m_catalog=DeviceCatalog::Read(m_database);
        updateSource();
    }
    m_category=category;
    m_view=0;
    m_scope=CatalogScope::All;
    m_search->ChangeValue(Wx(query));
    applySearch(query.empty() ? std::string{} : "p/"+query);
}

void DeviceCenterPanel::Search(const std::string& text,CatalogScope scope)
{
    m_scope=scope;
    m_search->ChangeValue(Wx(text));
    applySearch();
}

void DeviceCenterPanel::applySearch(const std::string& keepKey)
{
    m_timer.Stop();
    m_scopes->SetSelectedIndex(static_cast<int>(m_scope));
    m_results=m_catalog.search(SafeUtf8(m_search->GetValue()),m_scope,m_category);
    std::erase_if(m_results, [this](size_t row) {
        const auto* symbol = m_catalog.symbol(row);
        return symbol && IsPowerNetwork(*symbol);
    });
    const auto id=m_catalog.find(keepKey);
    int selected=0;
    if (id)
    {
        const auto it=std::find(m_results.begin(),m_results.end(),*id);
        if (it!=m_results.end()) selected=static_cast<int>(it-m_results.begin());
    }
    m_list->SetItemCount(m_results.size());
    m_count->SetBadge(Wx((m_package.empty()?std::string("本地库"):std::string("候选包 · 只读"))+
        (m_category.empty()?"":" · "+m_category)+" · "+std::to_string(m_results.size())+" 条"),
        MacBadgeTone::Accent,false);
    m_count->GetParent()->Layout();
    m_list->Refresh();
    SelectResult(m_results.empty() ? wxNOT_FOUND : selected);
}

void DeviceCenterPanel::setEmpty()
{
    m_current.reset();
    m_detail={};
    m_fields.clear();
    m_links.clear();
    m_lines->SetItemCount(0);
    m_lines->Refresh();
    m_symbol->SetPartSymbol(nullptr);
    m_board->SetData(nullptr,{});
    m_model->SetData(nullptr,{});
    m_locate->Enable(false);
    m_views->Enable(false);
    m_status->SetBadge(Wx("未选中"),MacBadgeTone::Neutral,false);
    const bool formal=m_scope==CatalogScope::Formal && m_search->IsEmpty();
    label(m_title,formal ? "暂无完成首件审核的器件" : "没有匹配的目录记录");
    label(m_info,formal ? "切换到「型号」或「模板」查看待审核器件，也可以打开双排连接器候选包。" :
                         "请更换关键词，或切换到「全部」查看其他类型。");
    label(m_mesh,"3D 模型");
    label(m_hint,"正式库仅显示当前通过 L4 的具体器件。");
    m_title->GetParent()->Layout();
}

void DeviceCenterPanel::SelectResult(int position)
{
    if (position<0 || static_cast<std::size_t>(position)>=m_results.size())
    {
        setEmpty();
        return;
    }
    m_list->SetSelection(position);
    showBinding(m_results[position]);
}

void DeviceCenterPanel::showBinding(std::size_t row)
{
    const auto& b=m_catalog.bindings().at(row);
    const auto* p=m_catalog.part(row);
    const auto* s=m_catalog.symbol(row);
    const auto* f=m_catalog.footprint(row);
    const auto* model=m_catalog.model(row);
    m_current=row;
    m_pin=0;
    m_detail=m_catalog.inspect(row);
    label(m_title,b.label);
    m_status->SetBadge(Wx(!p ? "资源" : !b.device ? "模板 · 不可采购" :
        b.formal ? "L4 正式" : "待审核"),b.formal ? MacBadgeTone::Success : MacBadgeTone::Warning,true);
    m_views->Enable(true);
    m_locate->Enable(p && m_package.empty());
    m_title->GetParent()->Layout();
    auto info=b.label==b.description ? std::string{} : b.description;
    if (info.empty() && f) info=f->kicad_fpid;
    if (p && !p->lcsc_part.empty()) info=p->lcsc_part+"　"+info;
    if (f) info+="　焊盘 "+std::to_string(m_detail.geometry.pads.empty()
        ? static_cast<std::size_t>(f->pin_count) : m_detail.geometry.pads.size());
    if (p)
    {
        const auto height=library::SelectionHeight(*p);
        if (height.mm>0) info+=(height.kind==library::HeightKind::Limit ? "　限高 " :
                               height.kind==library::HeightKind::Catalog ? "　目录高 " : "　参考高 ")+FormatMm(height.mm)+" mm";
    }
    if (!m_detail.audit.pin_pad_table.empty())
    {
        const auto drill=m_detail.audit.pin_pad_table.front().pad_drill_mm;
        if (drill>0 && std::all_of(m_detail.audit.pin_pad_table.begin(),m_detail.audit.pin_pad_table.end(),
            [drill](const auto& line){ return line.has_pad && line.pad_drill_mm==drill; }))
            info+="　孔径 "+FormatMm(drill)+" mm";
    }
    if (!m_detail.problem.empty()) info=m_detail.problem;
    label(m_info,info);
    if (s && m_detail.symbolFile)
        m_symbol->SetSymbolById(s->symbol_id,p ? library::PlacementValue(*p) : s->symbol_name,
                                1,PathToUtf8(s->disk_sym_lib_path));
    else m_symbol->SetPartSymbol(nullptr);
    m_board->SetView3D(false);
    m_board->SetPartContext(p,&m_database);
    m_board->SetData(m_detail.footprintFile ? f : nullptr,m_detail.geometry);
    m_model->SetView3D(true);
    m_model->SetPartContext(p,&m_database);
    if (f && model && m_detail.modelFile)
    {
        auto scene=*f;
        if (p && scene.model_3d_path != model->file)
        {
            scene.model_3d_path=model->file;
            if (p->height_mm>0) scene.body_z_mm=p->height_mm;
        }
        if (scene.body_z_mm<=0 && m_detail.companionFile &&
            (f->kicad_fpid.starts_with("VL_Reviewed:") || f->kicad_fpid.starts_with("VL_Headers:") ||
             f->kicad_fpid.starts_with("VL_Candidate:")))
        {
            // The older SQLite snapshot has no body height. Use actual extrema
            // only to display the mesh, never as independent assembly evidence.
            const auto bounds=library::Measure3dModelBoundsMm(model->companion);
            if (bounds.valid) scene.body_z_mm=bounds.max_z_mm;
        }
        m_model->SetData(&scene,m_detail.geometry);
        // Clear the procedural placeholder if no real mesh could be built.
        if (!m_model->HasModelMesh()) m_model->SetData(nullptr,{});
    }
    else m_model->SetData(nullptr,{});
    label(m_mesh,m_model->HasModelMesh() ? "3D 模型 · 拖动旋转" :
        (m_detail.modelFile ? "模型已绑定 · 无可用网格" : "未找到 3D 模型"));
    m_model->Reset3DView();
    SelectDetail(m_view);
}

void DeviceCenterPanel::SelectDetail(int view)
{
    m_view=std::clamp(view,0,5);
    m_views->SetSelectedIndex(m_view);
    m_board->SetHighlightedPadNumber({});
    m_symbol->SetHighlightedPinNumber({});
    fillDetails();
}

void DeviceCenterPanel::fillDetails()
{
    m_fields.clear();
    m_links.clear();
    if (!m_current) return;
    const auto row=*m_current;
    const auto& b=m_catalog.bindings().at(row);
    const auto* p=m_catalog.part(row);
    const auto* s=m_catalog.symbol(row);
    const auto* f=m_catalog.footprint(row);
    const auto* m=m_catalog.model(row);
    const auto* dev=m_catalog.device(row);
    auto field=[&](const std::string& k,const std::string& v){
        m_fields.emplace_back(Wx(k),Wx(v.empty() ? "未提供" : v));
    };
    auto refs=[&](CatalogAsset a) {return std::to_string(m_catalog.references(row,a).size());};
    std::string message;
    if (m_view==0)
    {
        field("型号 / Value",dev ? dev->mpn : "未绑定具体型号");
        const auto params=p ? DeviceCatalog::Parameters(*p) : std::vector<std::pair<std::string,std::string>>{};
        size_t shown=0;
        for (;shown<params.size() && shown<3;++shown)
            field(params[shown].first,params[shown].second);
        field("符号 · "+refs(CatalogAsset::Symbol)+" 条",s?s->symbol_id:"");
        field("封装 · "+refs(CatalogAsset::LandPattern)+" 条",f?f->kicad_fpid:"");
        field("模型 · "+refs(CatalogAsset::Model)+" 条",m?PathToUtf8(m->file.filename())+
            (m_detail.companionFile?"  +  "+PathToUtf8(m->companion.filename()):""):"");
        field("引脚对应",std::to_string(m_detail.audit.matched_pin_count)+" / "+
              std::to_string(m_detail.audit.symbol_pin_count)+(m_detail.mapped() ? "　结构匹配" : "　待核对"));
        if (m_package.empty() && (p || f))
        {
            auto trace=library::CandidateIntake::Review(m_database,p?p->part_id:f->kicad_fpid);
            if (!trace.empty()) field("入库记录",trace);
        }
        if (p)
        {
            field("制造商",p->manufacturer);
            field("分类",p->category+(p->subcategory.empty()?"":" / "+p->subcategory));
            field("规格",p->specs.empty()?p->value:p->specs);
            for (;shown<params.size();++shown) field(params[shown].first,params[shown].second);
            field("来源编号",p->part_id);
            field("规格书",p->datasheet_url);
        }
        if (f)
        {
            field("间距 / 安装方式",(f->pitch_mm>0 ? FormatMm(f->pitch_mm)+" mm · " : "")+f->mount_type);
            field("版本 D / S / F",b.revision);
            field("来源别名",f->aliases_json);
            field("封装路径",PathToUtf8(f->disk_mod_path));
        }
        if (s) field("符号路径",PathToUtf8(s->disk_sym_lib_path));
        if (m) field("模型路径",PathToUtf8(m->file));
        message=m_detail.problem.empty() ? "选择引脚查看联动，选择共用资源查看引用。双击资料行复制内容。" : m_detail.problem;
    }
    else if (m_view==1)
    {
        for (const auto& line:m_detail.audit.pin_pad_table)
            field("引脚 "+line.pin_number+" → "+(line.has_pad?line.pin_number:"—"),
                  line.pin_name+" · "+(line.electrical_type=="passive" ? "无源" : line.electrical_type)+" · "+
                  (line.has_pad ? "("+FormatMm(line.pad_x_mm)+", "+FormatMm(line.pad_y_mm)+") mm" : "")+
                  (line.status=="ok" ? "" : " · "+line.status));
        message=m_fields.empty() ? "无可核对的引脚数据" : "选择一行同时高亮符号引脚与封装焊盘";
    }
    else if (m_view<=4)
    {
        auto asset=m_view==2 ? CatalogAsset::Symbol :
            (m_view==3?CatalogAsset::LandPattern:CatalogAsset::Model);
        m_links=m_catalog.references(row,asset);
        for (auto i:m_links)
        {
            const auto* other=m_catalog.part(i);
            const auto& v=m_catalog.bindings()[i];
            field(i==row ? "当前记录" : (other&&!other->lcsc_part.empty()?other->lcsc_part:"查看关联"),
                  v.label+(i!=row && other && other->lcsc_part==v.key.substr(2) ? "" : " · "+v.key.substr(2)));
        }
        message="当前目录共 "+std::to_string(m_links.size())+" 条引用。选择其他记录可跳转，共用资源不代表可替换。";
    }
    else
    {
        if (dev)
        {
            field("原厂型号",dev->mpn);
            field("制造商",dev->manufacturer);
            for (const auto& offer:dev->offers)
                field(offer.provider,offer.sku+(offer.binding.substr(2)==offer.sku ? "" : " · "+offer.binding.substr(2)));
        }
        if (p) field("资料地址",p->datasheet_url);
        message=dev ? "渠道编号单独保存。未确定制造商的同名记录不自动合并。" : "模板和独立资源不能生成采购行。";
    }
    m_lines->SetSelection(wxNOT_FOUND);
    m_lines->SetItemCount(m_fields.size());
    if (!m_fields.empty()) m_lines->ScrollToRow(0);
    m_lines->Refresh();
    label(m_hint,message);
    if (m_view==1 && !m_fields.empty()) showPin(m_pin);
}

void DeviceCenterPanel::showPin(int position)
{
    const auto& table=m_detail.audit.pin_pad_table;
    if (position<0 || static_cast<std::size_t>(position)>=table.size() || !m_current) return;
    const auto& pin=table[position];
    const auto* s=m_catalog.symbol(*m_current);
    if (s && s->unit_count>1)
        m_symbol->SetSymbolById(s->symbol_id,m_catalog.bindings()[*m_current].label,
                                 std::max(1,pin.unit),PathToUtf8(s->disk_sym_lib_path));
    m_pin=position;
    m_lines->SetSelection(position);
    m_symbol->SetHighlightedPinNumber(pin.has_symbol ? pin.pin_number : "");
    m_board->SetHighlightedPadNumber(pin.has_pad ? pin.pin_number : "");
    label(m_hint,"引脚 "+pin.pin_number+" · "+pin.pin_name+" · "+
        (pin.electrical_type=="passive"?"无源":pin.electrical_type)+" · "+
        (pin.has_pad ? "焊盘 "+pin.pin_number+(pin.pad_drill_mm>0 ? "　钻孔 "+FormatMm(pin.pad_drill_mm)+" mm" : "") : "无对应焊盘"));
}

void DeviceCenterPanel::SelectLine(int position)
{
    if (position<0 || static_cast<std::size_t>(position)>=m_fields.size()) return;
    if (m_view==1) { showPin(position); return; }
    if (m_view>=2 && m_view<=4)
    {
        const auto next=m_links.at(position);
        if (next==m_current) return;
        const auto key=m_catalog.bindings()[next].key;
        m_scope=CatalogScope::All;
        m_category.clear();
        m_search->ChangeValue({});
        applySearch(key);
    }
    else label(m_hint,SafeUtf8(m_fields[position].second));
}
} // namespace lixteen::wb
