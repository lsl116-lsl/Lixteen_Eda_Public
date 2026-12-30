#pragma once

#include "kicad_wb/lixteen_sequoia_confirm.h"
#include "lixteen/library/connector_import.h"

namespace lixteen::wb
{
// Keep the audit of the committed pair and its actual model. Do not overwrite it
// with a second audit of the source component, which may have different numbering.
inline void ShowLcscReviewStatus(wxWindow* label, const library::PartsDatabase& db,
                                 const library::LcscCommitResult& result)
{
    if (const auto part = db.FindPartCopy(result.part_id); label && part)
        label->SetToolTip(wxString::FromUTF8(result.footprint_fpid + "\n" + part->verified_note));
}

struct LcscBatchReview
{
    std::string reasons;
    int reused = 0;

    void Reject(const std::string& code, const std::string& reason)
    {
        if (!reasons.empty()) reasons += "\n";
        reasons += code + "  " + (reason.empty() ? "未取得有效数据" : reason);
    }

    std::string Summary(int ok, int failed) const
    {
        auto msg = "已导入 " + std::to_string(ok) + " 项待核查 · 复用 " + std::to_string(reused) + " 项";
        if (failed) msg += " · 保留勾选 " + std::to_string(failed) + " 项，悬停查看原因";
        return msg;
    }
};

// Interactive imports may request a new mapping. Unattended queues use RequireReview.
inline library::LcscCommitResult CommitSingleLcscItem(
    wxWindow* parent, const library::LcscFetchedComponent& part, library::PartsDatabase& db,
    const std::filesystem::path& root, const library::LcscImportOptions& options)
{
    const auto review = library::InspectHeader(part);
    auto policy = library::HeaderNumbering::RequireReview;
    if (review.needs_mapping && review.error.empty())
    {
        const int choice = ShowSequoiaChoicePrompt(
            parent, "双排连接器 · 逐脚核对",
            part.lcsc_part + "  " + part.mpn + "\n元件面顺时针旋转 " +
            std::to_string(review.clockwise_degrees) +
            "° 后，1 脚位于左上。原脚号 → 左奇右偶\n" + review.Mapping() +
            "\n请核对原厂图、功能名和插合方向。仅改变符号与焊盘编号，不移动孔位或 3D。",
            {"保留原厂编号，符号按焊盘位置排列", "已逐脚核对，另存左奇右偶的符号和封装"}, 0);
        if (choice != 0 && choice != 1)
        {
            library::LcscCommitResult cancelled;
            cancelled.error = "已取消引脚映射，未写入库";
            return cancelled;
        }
        policy = choice == 1 ? library::HeaderNumbering::OddEven : library::HeaderNumbering::KeepManufacturer;
    }
    return library::CommitLcscCandidate(part, db, root, options, policy);
}
} // namespace lixteen::wb
