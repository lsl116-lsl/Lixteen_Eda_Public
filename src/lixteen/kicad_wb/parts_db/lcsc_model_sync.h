#pragma once

#include "kicad_wb/lixteen_sequoia_confirm.h"
#include "kicad_wb/lixteen_parts_preview_widgets.h"
#include "library/lcsc_model_sync.h"
#include <future>
#include <wx/timer.h>

namespace lixteen::wb::parts_db_detail
{
// Submit one part at a time so an interactive 3D preview can run between requests.
// Destroying the window drops the future, never a pointer used by the worker.
class ModelSyncControl
{
    using Plan = library::SupplierSyncPlan;
    using Report = std::function<void(const wxString&,bool,bool)>;
    LIXTEEN_WORKBENCH_HOST& m_host;
    MacToolbarButton& m_button;
    Report m_report;
    std::function<void()> m_refresh;
    wxTimer m_poll;
    std::shared_ptr<Plan> m_run;
    std::future<Plan::Result> m_result;
    std::filesystem::path m_root;
    std::size_t m_count=0, m_added=0, m_changed=0, m_review=0;
    bool m_pause=false, m_update=false;
    std::string m_lastIssue;

    static std::weak_ptr<Plan>& running()
    {
        static std::weak_ptr<Plan> active;
        return active;
    }

    void finish(const std::string& message,bool paused)
    {
        if (!paused) m_run->Finish();
        m_poll.Stop();
        m_button.SetLabel(Wx("Vialeap 3D 库"));
        m_button.Enable();
        const auto report=message+" · 新增 "+std::to_string(m_added)+" · 更新 "+
                std::to_string(m_changed)+" · 待核 "+std::to_string(m_review);
        m_button.SetToolTip(Wx(report+(m_lastIssue.empty() ? "" : "\n最近待核  "+m_lastIssue)));
        m_run.reset();
        if ((m_added || m_changed) && m_root==m_host.GetUserLibraryRoot()) m_refresh();
        m_report(Wx(report),paused || m_review,!paused && !m_review);
        m_button.GetParent()->Layout();
    }

    void schedule()
    {
        if (m_count==m_run->Size()) { finish("3D 库检查完成",false); return; }
        if (m_pause || m_root!=m_host.GetUserLibraryRoot())
        {
            finish("已暂停，重新选择同一操作可继续",true);
            return;
        }
        m_report(Wx(std::string(m_update ? "同步更新 " : "在线补装 ")+
                    std::to_string(m_count+1)+"/"+std::to_string(m_run->Size())+"   "+
                    m_run->Code(m_count)+"   新增 "+std::to_string(m_added)+"   更新 "+
                    std::to_string(m_changed)+"   待核 "+std::to_string(m_review)),false,false);
        auto task=std::make_shared<std::packaged_task<Plan::Result()>>(
            [owner=std::weak_ptr<Plan>(m_run),i=m_count]{
                auto run=owner.lock();
                return run ? run->Next(i) : Plan::Result{};
            });
        m_result=task->get_future();
        FootprintPreviewCanvas::QueueModelTask([task]{(*task)();});
        m_poll.StartOnce(35);
    }

public:
    ModelSyncControl(LIXTEEN_WORKBENCH_HOST& host, MacToolbarButton& button,
                     Report report,std::function<void()> refresh) :
        m_host(host),m_button(button),m_report(std::move(report)),m_refresh(std::move(refresh)),m_poll(&button) {}

    int TimerId() const { return m_poll.GetId(); }

    void toggle()
    {
        if (m_run)
        {
            m_pause=true;
            m_button.Disable();
            m_report(Wx("当前型号处理完后暂停，已完成的模型会保留"),false,false);
            return;
        }
        if (!running().expired())
        {
            m_report(Wx("已有 3D 库任务，请等待当前型号处理完成"),true,false);
            return;
        }
        SequoiaActionDialogSpec spec;
        spec.title="Vialeap 3D 库";
        spec.icon=SequoiaDialogIcon::Info;
        spec.message="在线补装只获取本地缺少的模型。\n同步更新也会检查已有模型，保留工程锁定的版本。\n\n按立创编码和型号逐项核对，首次全库检查可能需要数小时。可暂停后继续。";
        spec.primary_label="在线补装";
        spec.secondary_label="同步更新";
        spec.secondary_variant=MacButtonVariant::Capsule;
        const auto choice=ShowSequoiaActionDialog(m_button.GetParent(),spec).action;
        if (choice==SequoiaDialogAction::Cancel) return;
        m_count=m_added=m_changed=m_review=0;
        m_pause=false;
        m_lastIssue.clear();
        m_update=choice==SequoiaDialogAction::Secondary;
        m_root=m_host.GetUserLibraryRoot();
        m_run=std::make_shared<Plan>(m_root,m_update);
        auto& db=m_host.GetPartsDatabase();
        for (const auto& part:db.QueryParts({}))
            if (auto f=db.FindExactFootprint(part.footprint_id)) m_run->Add(part,*f);
        running()=m_run;
        m_button.SetLabel(Wx("暂停任务"));
        m_button.SetToolTip(Wx("当前型号完成后暂停，下次选择相同操作可继续"));
        m_button.GetParent()->Layout();
        schedule();
    }

    void tick()
    {
        if (!m_run || !m_result.valid()) return;
        if (m_result.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready)
        {
            m_poll.StartOnce(200);
            return;
        }
        Plan::Result result;
        try { result=m_result.get(); }
        catch (...) { finish("处理失败，已暂停",true); return; }
        switch (result.kind)
        {
        case Plan::Result::Added: ++m_added; break;
        case Plan::Result::Updated: ++m_changed; break;
        case Plan::Result::Review:
            m_lastIssue=m_run->Code(m_count)+" "+result.message;
            ++m_review;
            break;
        case Plan::Result::Paused:
            finish(m_run->Code(m_count)+" "+result.message,true);
            return;
        case Plan::Result::Present: break;
        }
        ++m_count;
        schedule();
    }
};
}
