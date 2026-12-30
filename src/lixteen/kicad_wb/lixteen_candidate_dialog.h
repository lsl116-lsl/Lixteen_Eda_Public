#pragma once
#include "lixteen/library/candidate_intake.h"
#include <wx/dialog.h>
#include <functional>

class wxTextCtrl;
class wxStaticText;
namespace lixteen::wb
{
class MacToolbarButton;

class CandidateDialog final : public wxDialog
{
public:
    CandidateDialog(wxWindow*,library::PartsDatabase&,library::IntakeDraft);
    void Recheck();
    bool Submit();
    const library::IntakePlan& Result() const { return m_plan; }
    std::function<bool()> sameSelection;
private:
    library::PartsDatabase& m_db;
    library::IntakeDraft m_draft;
    library::IntakePlan m_plan;
    wxTextCtrl *m_mpn{}, *m_maker{}, *m_sku{}, *m_category{}, *m_fp{}, *m_symbol{}, *m_specs{};
    wxStaticText *m_state{}, *m_report{};
    MacToolbarButton* m_save{};
    void invalidate();
};

std::string ImportCandidateFiles(wxWindow*,library::PartsDatabase&,bool full);
} // namespace lixteen::wb
