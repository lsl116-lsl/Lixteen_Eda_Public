#pragma once

#include "lcsc_model.h"
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace lixteen::library
{
// The database is confined to the UI thread. The worker only receives copies.
class SupplierSyncPlan
{
public:
    struct Item
    {
        PartRecord part;
        FootprintRecord footprint;
        std::string key;
    };
    struct Result
    {
        enum Kind { Present, Added, Updated, Review, Paused } kind = Review;
        std::string message;
    };

    SupplierSyncPlan(const std::filesystem::path& root, bool refresh) :
        m_marker(root/"3dmodels"/".lcsc-update"),
        m_refresh(refresh)
    {
        if (!m_refresh) return;
        std::ifstream in(m_marker);
        for (std::string key; m_done.size()<100000 && std::getline(in,key);)
            if (key.size()==64) m_done.insert(key);
    }

    void Add(const PartRecord& p,const FootprintRecord& f)
    {
        if (!CanFetchSupplierModel(p,f)) return;
        auto key=SupplierIdentity(p,f);
        if (m_seen.insert(key).second) m_queue.push_back({p,f,std::move(key)});
    }

    std::size_t Size() const { return m_queue.size(); }
    const std::string& Code(std::size_t i) const { return m_queue.at(i).part.lcsc_part; }

    using Fetch = std::function<SupplierModel(const PartRecord&,const FootprintRecord&,bool,SupplierDownloads*)>;

    Result Next(std::size_t i,const Fetch& fetch = FetchSupplierModel)
    {
        const auto& [part,fp,key]=m_queue.at(i);
        const auto prior=CachedSupplierModel(part,fp);
        if (m_refresh && m_done.contains(key) && !prior.file.empty())
            return {Result::Present,"已检查"};
        if (!m_refresh && prior.file.extension()==".step")
            return {Result::Present,"已安装"};

        const auto model=fetch(part,fp,m_refresh || !prior.file.empty(),&m_downloads);
        if (model.status.starts_with("立创 HTTP 403") || model.status.starts_with("立创 HTTP 429") ||
            model.status=="未获取立创资料" || model.status=="立创模型获取失败")
            return {Result::Paused,model.status};
        if (model.file.empty()) return {Result::Review,model.status};
        if (model.file.extension()!=".step") return {Result::Review,model.status};

        // Only a completed refresh needs a checkpoint. Fill mode resumes from disk.
        if (m_refresh)
        {
            std::ofstream out(m_marker,std::ios::app);
            out<<key<<'\n';
            out.close();
            if (!out) return {Result::Paused,"更新进度写入失败"};
            m_done.insert(key);
        }
        if (prior.file.empty()) return {Result::Added,model.status};
        if (prior.file!=model.file) return {Result::Updated,model.status};
        return {Result::Present,model.status};
    }

    void Finish()
    {
        if (!m_refresh) return;
        std::error_code ec;
        std::filesystem::remove(m_marker,ec);
    }

private:
    std::filesystem::path m_marker;
    bool m_refresh;
    std::set<std::string> m_done,m_seen;
    std::vector<Item> m_queue;
    SupplierDownloads m_downloads;
};
}
