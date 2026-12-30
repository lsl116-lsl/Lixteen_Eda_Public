#pragma once
#include "lixteen/library/device_catalog.h"
#include "kicad_wb/lixteen_parts_preview_widgets.h"
#include "kicad_wb/lixteen_mac_widgets.h"
#include <wx/timer.h>
#include <wx/panel.h>
#include <functional>

class wxVListBox;
class wxStaticText;
class wxTextCtrl;

namespace lixteen::wb
{
class DeviceCenterPanel final : public wxPanel
{
public:
    DeviceCenterPanel(wxWindow* parent, library::PartsDatabase& database, bool dark);
    void RefreshCatalog();
    void Filter(const std::string& category, const std::string& query);
    bool OpenPackage(const std::filesystem::path& directory);
    void SetTheme(bool dark);
    void Search(const std::string& text, library::CatalogScope scope);
    void SelectResult(int position);
    void SelectDetail(int view);
    void SelectLine(int position);
    const library::DeviceCatalog& Directory() const { return m_catalog; }
    const library::CatalogDetail& Detail() const { return m_detail; }
    std::optional<std::size_t> Selected() const { return m_current; }
    std::size_t ResultCount() const { return m_results.size(); }
    PartSymbolPreviewCanvas* SymbolView() const { return m_symbol; }
    FootprintPreviewCanvas* BoardView() const { return m_board; }
    FootprintPreviewCanvas* ModelView() const { return m_model; }
    std::function<void(const std::string&)> locatePart;

private:
    void applySearch(const std::string& keepKey = {});
    void fillDetails();
    void showPin(int position);
    void setEmpty();
    void updateSource();
    void showBinding(std::size_t index);

    library::PartsDatabase& m_database;
    library::DeviceCatalog m_catalog;
    library::CatalogDetail m_detail;
    std::filesystem::path m_package;
    std::string m_category;
    library::DeviceCatalog::Rows m_results, m_links;
    std::optional<std::size_t> m_current;
    wxTimer m_timer;
    bool m_dark;
    int m_pin=0, m_view=0;
    library::CatalogScope m_scope=library::CatalogScope::Formal;
    wxVListBox* m_list=nullptr;
    wxVListBox* m_lines=nullptr;
    wxTextCtrl* m_search=nullptr;
    wxStaticText *m_title=nullptr, *m_info=nullptr, *m_hint=nullptr, *m_mesh=nullptr;
    MacStatusBadge *m_status=nullptr, *m_count=nullptr;
    MacSegmentedControl *m_scopes=nullptr, *m_views=nullptr;
    MacToolbarButton *m_locate=nullptr, *m_open=nullptr;
    PartSymbolPreviewCanvas* m_symbol=nullptr;
    FootprintPreviewCanvas *m_board=nullptr, *m_model=nullptr;
    std::vector<std::pair<wxString,wxString>> m_fields;
};
} // namespace lixteen::wb
