#include "kicad_wb/lixteen_candidate_dialog.h"
#include "kicad_wb/parts_db/parts_db_internal.h"
#include "kicad_wb/lixteen_settings_widgets.h"
#include "kicad_wb/lixteen_sequoia_confirm.h"
#include <wx/filedlg.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <sstream>

namespace lixteen::wb
{
using namespace parts_db_detail;
using library::CandidateIntake;

CandidateDialog::CandidateDialog(wxWindow* parent,library::PartsDatabase& db,library::IntakeDraft draft):
    wxDialog(parent,wxID_ANY,Wx("器件中心 · 自定义入库"),wxDefaultPosition,wxDefaultSize,
             wxDEFAULT_DIALOG_STYLE|wxRESIZE_BORDER),m_db(db),m_draft(std::move(draft))
{
    const auto& pal=GetMacPalette(LixteenGetActiveThemeMode());
    const auto gap=FromDIP(12);
    SetBackgroundColour(pal.chromeBg);
    auto* root=new wxBoxSizer(wxVERTICAL);
    auto text=[&](wxWindow* w,const std::string& value,LIXTEEN_FONT_ROLE role=LIXTEEN_FONT_ROLE::BODY_PRIMARY) {
        auto* t=new wxStaticText(w,wxID_ANY,Wx(value),wxDefaultPosition,wxDefaultSize,
                                  wxST_ELLIPSIZE_END|wxST_NO_AUTORESIZE);
        t->SetMinSize(FromDIP(wxSize(40,24)));
        t->SetToolTip(Wx(value));t->SetForegroundColour(pal.textPrimary);
        LixteenSetWindowFontRole(t,role);return t;
    };
    auto* title=text(this,m_draft.reference.empty()?"自定义入库":"选中器件  "+m_draft.reference,
                     LIXTEEN_FONT_ROLE::DIALOG_TITLE);
    title->SetMinSize(FromDIP(wxSize(100,32)));
    root->Add(title,0,wxEXPAND|wxLEFT|wxRIGHT|wxTOP,gap);
    auto* source=text(this,m_draft.origin+"   /   "+m_draft.originalSymbol+"   /   "+m_draft.originalFp);
    root->Add(source,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    auto* scope=new MacSegmentedControl(this,wxID_ANY,{
        {MacIconId::None,Wx("器件及配套资源"),Wx("包含符号、封装及关联模型")},
        {MacIconId::None,Wx("仅封装和模型"),Wx("保留模型，不新增器件")},
        {MacIconId::None,Wx("仅 PCB 封装"),Wx("明确去掉模型引用")}});
    scope->SetSegmentMetricsDip(160,29);
    scope->SetSelectedIndex(m_draft.footprintOnly?1:0);
    root->Add(scope,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    auto* body=new wxBoxSizer(wxHORIZONTAL);
    auto* info=new MacCardPanel(this,12);
    auto* review=new MacCardPanel(this,12);
    auto* fields=new wxBoxSizer(wxVERTICAL);
    auto* results=new wxBoxSizer(wxVERTICAL);
    fields->Add(text(info,"器件资料",LIXTEEN_FONT_ROLE::SECTION_TITLE),0,wxEXPAND|wxALL,gap);
    auto input=[&](const char* label,const std::string& value,const char* hint,const char* name) {
        auto* line=new wxBoxSizer(wxHORIZONTAL);
        auto* l=text(info,label);
        l->SetMinSize(FromDIP(wxSize(87,23)));
        if (std::string(name)=="IntakeCategory")
        {
            l->Hide();
            auto* select=new MacToolbarButton(info,wxID_ANY,Wx("分类…"),MacIconId::None,MacButtonVariant::Capsule);
            select->SetMinSize(FromDIP(wxSize(76,26)));
            line->Add(select,0,wxALIGN_CENTER_VERTICAL|wxRIGHT,FromDIP(11));
            select->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){
                const auto options=m_db.ListCategories();
                std::vector<std::string> choices{"自动判断","待分类"};
                for (const auto& cat:options) choices.push_back(cat.display_name+" · "+cat.code);
                int i=ShowSequoiaChoicePrompt(this,"功能分类","选择已有分类，或留待资料齐全后复核。",choices);
                if (i<0) return;
                m_category->SetValue(Wx(i==0?"":i==1?"pending":options.at(i-2).code));Recheck();
            });
        }
        else line->Add(l,0,wxALIGN_CENTER_VERTICAL);
        auto* edit=MakeSequoiaTextInput(info,Wx(value),Wx(hint),155);
        edit->SetName(name);
        edit->Bind(wxEVT_TEXT,[this](wxCommandEvent&){invalidate();});
        line->Add(edit,1,wxALIGN_CENTER_VERTICAL);
        fields->Add(line,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
        return edit;
    };
    m_mpn=input("原厂型号",m_draft.mpn,"保留完整订货后缀","IntakeMpn");
    m_maker=input("制造商",m_draft.manufacturer,"未知时留空","IntakeMaker");
    m_sku=input("立创料号",m_draft.sku,"可留空","IntakeSku");
    m_specs=input("规格",m_draft.specs,"不从 Value 推断型号","IntakeSpecs");
    m_category=input("分类",m_draft.category,"留空自动判断，或输入分类键","IntakeCategory");
    m_fp=input("封装名称",m_draft.name,"留空自动命名","IntakeFootprint");
    m_symbol=input("符号名称",m_draft.symbolName,"留空自动命名","IntakeSymbol");
    auto* choose=new MacToolbarButton(info,wxID_ANY,Wx("选择配套 3D 文件…"),MacIconId::OpenFolder,MacButtonVariant::Capsule);
    choose->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){
        wxFileDialog picker(this,Wx("选择模型"),"","","STEP / WRL|*.step;*.stp;*.wrl",wxFD_OPEN|wxFD_FILE_MUST_EXIST);
        if (picker.ShowModal()!=wxID_OK) return;
        try
        {
            CandidateIntake::SetModel(m_draft,std::filesystem::path(picker.GetPath().wc_str()));
            Recheck();
        }
        catch (const std::exception& e){ invalidate();ShowSequoiaNotice(this,"无法读取模型",e.what()); }
    });
    auto* tools=new wxBoxSizer(wxHORIZONTAL);
    tools->Add(choose,0,wxRIGHT,gap);
    bool singleRow=false;
    if (auto clean=CandidateIntake::CompactHeader(m_draft.symbol,&singleRow); !clean.empty())
    {
        const auto caption=Wx(singleRow?"单排框内编号":"简洁双排符号");
        auto* style=new MacToolbarButton(info,wxID_ANY,caption,MacIconId::None,MacButtonVariant::Capsule);
        style->SetName("CompactHeader");
        style->SetToolTip(Wx(singleRow ?
            "框内从上到下只显示脚号，保留 100 mil 引脚。只修改本次候选，保留原工程。" :
            "框内左奇右偶显示脚号，去掉触点和框外重复编号。引脚 100 mil，只修改本次候选，保留原工程。"));
        style->Bind(wxEVT_BUTTON,[this,style,caption,other=std::move(clean),compact=false](wxCommandEvent&) mutable {
            m_draft.symbol.swap(other);
            compact=!compact;
            style->SetLabel(compact?Wx("恢复原符号"):caption);
            Recheck();
        });
        tools->Add(style);
    }
    fields->Add(tools,0,wxLEFT|wxRIGHT|wxBOTTOM,gap);
    info->SetSizer(fields);
    m_state=text(review,"导入预审",LIXTEEN_FONT_ROLE::SECTION_TITLE);
    results->Add(m_state,0,wxEXPAND|wxALL,gap);
    m_report=text(review,"");
    m_report->SetMinSize(FromDIP(wxSize(270,310)));
    results->Add(m_report,1,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    review->SetSizer(results);
    body->Add(info,10,wxEXPAND|wxRIGHT,gap);body->Add(review,11,wxEXPAND);
    root->Add(body,1,wxEXPAND|wxBOTTOM|wxLEFT|wxRIGHT,gap);
    auto* footer=new wxBoxSizer(wxHORIZONTAL);
    footer->Add(text(this,"仅写入候选区，保留原图纸和已有版本"),1,wxALIGN_CENTER_VERTICAL|wxRIGHT,gap);
    auto button=[&](int id,const char* title,MacButtonVariant style) {
        auto* b=new MacToolbarButton(this,id,Wx(title),MacIconId::None,style);
        b->SetMinHeightDip(30);
        footer->Add(b,0,wxALIGN_CENTER_VERTICAL|wxLEFT,gap);return b;
    };
    button(wxID_CANCEL,"取消",MacButtonVariant::Capsule)->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){EndModal(wxID_CANCEL);});
    auto* check=button(wxID_ANY,"重新预审",MacButtonVariant::TintedAccent);
    check->SetName("IntakeReview");
    check->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){Recheck();});
    m_save=button(wxID_ANY,"保存候选",MacButtonVariant::PrimaryAccent);
    m_save->SetName("IntakeCommit");
    m_save->Bind(wxEVT_BUTTON,[this](wxCommandEvent&){if(Submit()) EndModal(wxID_OK);});
    root->Add(footer,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    scope->SetOnChanged([this](int item){
        m_draft.footprintOnly=item!=0;m_draft.omitModel=item==2;Recheck();
    });
    SetSizer(root);
    ApplyMacWindowTitlebarTheme(this,pal.dark);
    SyncWindowSubtreeExplorerTheme(this,pal.dark);
    LixteenApplyUiFontToWindowTree(this);
    SetMinClientSize(FromDIP(wxSize(730,555)));
    SetClientSize(FromDIP(wxSize(830,575)));
    CentreOnParent();Recheck();
}

void CandidateDialog::invalidate()
{
    if (!m_save) return;
    m_plan.token.clear();m_save->Enable(false);
    m_state->SetLabelText(Wx("草稿已修改 · 请重新预审"));
    m_report->SetLabelText(Wx("重新预审后显示资源复用结果与风险。"));
}

void CandidateDialog::Recheck()
{
    for (auto* ctl:{m_mpn,m_maker,m_sku,m_specs,m_symbol}) ctl->Enable(!m_draft.footprintOnly);
    auto get=[](wxTextCtrl* c){return util::TrimAscii(SafeUtf8(c->GetValue()));};
    m_draft.mpn=get(m_mpn);m_draft.manufacturer=get(m_maker);m_draft.sku=get(m_sku);
    m_draft.category=get(m_category);m_draft.specs=get(m_specs);m_draft.name=get(m_fp);
    m_draft.symbolName=get(m_symbol);
    m_plan=CandidateIntake::Preview(m_db,m_draft);
    auto& p=m_plan;
    std::ostringstream msg;
    const auto cat=m_db.FindCategory(p.category);
    msg<<"分类    "<<(cat?cat->display_name:(p.category=="pending"?"待分类":p.category))<<"\n"<<p.reason<<"\n\n";
    if (!p.error.empty()) msg<<p.error<<"\n"<<m_draft.notes;
    else
    {
        if (p.category=="connector_mech" && p.audit.dimensions.pitch_mm>0)
            msg<<"实测焊盘间距    "<<p.audit.dimensions.pitch_mm<<" mm\n";
        if (!m_draft.footprintOnly) msg<<(p.reuseSymbol?"复用符号    ":"新建符号    ")<<p.symbolName<<"\n";
        msg<<(p.reuseFp?"复用封装    ":"新建封装    ")<<p.name<<"\n";
        msg<<"3D 模型    "<<(p.modelKey.empty()?"未绑定":p.reuseModel?"复用已有文件":"新增模型")
           <<(p.modelKey.empty()?"":"  "+m_draft.extension+(m_draft.preview.empty()?"":" + WRL"))<<"\n\n";
        msg<<"焊盘    "<<p.audit.dimensions.copper_pad_count;
        if (!m_draft.footprintOnly) msg<<"     引脚匹配    "<<p.audit.matched_pin_count<<" / "<<p.audit.symbol_pin_count;
        msg<<"\n";
        if (p.audit.dimensions.typical_drill_mm>0) msg<<"典型孔径    "<<p.audit.dimensions.typical_drill_mm<<" mm\n";
        msg<<"\n"<<(p.duplicate?"内容相同，将打开现有记录":p.conflict.empty()?"入库后从 L0 开始审核":p.conflict);
    }
    m_state->SetLabelText(Wx(!p.error.empty()?"预审未通过":p.duplicate?"已存在 · 不重复写入":"导入预审 · L0 候选"));
    m_save->SetLabel(Wx(p.duplicate?"查看已有记录":"保存候选"));
    m_report->SetLabelText(Wx(msg.str()));m_report->SetToolTip(Wx(msg.str()));
    m_report->Wrap(std::max(FromDIP(241),m_report->GetClientSize().x-FromDIP(6)));
    m_save->Enable(!p.token.empty());Layout();
}

bool CandidateDialog::Submit()
{
    if (m_plan.token.empty()) return false;
    if (sameSelection && !sameSelection())
    {
        invalidate();m_state->SetLabelText(Wx("图纸选中项已变化，请重新打开"));return false;
    }
    m_plan=CandidateIntake::Commit(m_db,m_draft,m_plan.token);
    if (!m_plan.error.empty())
    {
        m_save->Enable(false);m_state->SetLabelText(Wx("未写入 · 请重新预审"));
        m_report->SetLabelText(Wx(m_plan.error));m_report->SetToolTip(Wx(m_plan.error));return false;
    }
    return true;
}

std::string ImportCandidateFiles(wxWindow* parent,library::PartsDatabase& db,bool full)
{
    wxFileDialog mod(parent,Wx("选择已转换的 PCB 封装"),"","","KiCad|*.kicad_mod",wxFD_OPEN|wxFD_FILE_MUST_EXIST);
    if (mod.ShowModal()!=wxID_OK) return {};
    std::filesystem::path sym;
    std::string name;
    if (full)
    {
        wxFileDialog pick(parent,Wx("选择符号库"),"","","KiCad|*.kicad_sym",wxFD_OPEN|wxFD_FILE_MUST_EXIST);
        if (pick.ShowModal()!=wxID_OK) return {};
        sym=std::filesystem::path(pick.GetPath().wc_str());
        if (!ShowSequoiaTextPrompt(parent,"选择符号","多个符号时填写库中的精确名称。单符号可留空。","",name)) return {};
    }
    try
    {
        CandidateDialog dlg(parent,db,CandidateIntake::FromFiles(std::filesystem::path(mod.GetPath().wc_str()),sym,name));
        if (dlg.ShowModal()!=wxID_OK) return {};
        return dlg.Result().partId.empty()?dlg.Result().fpId:dlg.Result().partId;
    }
    catch(const std::exception& e){ShowSequoiaNotice(parent,"导入未完成",e.what());return {};}
}
} // namespace lixteen::wb
