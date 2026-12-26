#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 拜访星球失败原因公共词表分类（好友列表拜访、星空码拜访与海岸巡逻深度脱卡共用）。
enum class VisitFailureReason {
    None,
    ClientVersionMismatch,
    PlanetUnderConstruction,
    PermissionClosed,
    HostNoResponse,
    HostOffline,
    StarCodeNotFound,
};

struct VisitFailureMatch {
    VisitFailureReason reason = VisitFailureReason::None;
    std::string code;
    std::string label;
    std::string matched_text;

    bool matched() const noexcept { return reason != VisitFailureReason::None; }
};

// 去除空白与常见中英文标点，提升 OCR 分段/标点偏差容错。
std::string normalize_visit_failure_text(std::string_view raw);

// 分类单段文本中的拜访失败提示。
VisitFailureMatch classify_visit_failure_text(std::string_view raw_text);

// 分类多条 OCR 命中（兼容「联机玩家客户端版本不一致，」与「无法进行多人游戏」被拆分为多框的情况）。
VisitFailureMatch classify_visit_failure_hits(const std::vector<OcrHit>& hits);

// 在当前画面（优先 center_toast，兜底 center_dialog）检测拜访失败提示。
VisitFailureMatch detect_visit_failure_toast(TaskContext& ctx, const ImageView& frame_bgr);

// 等待拜访失败提示消失，避免残留 toast 遮挡或污染下一次好友拜访判定。
// 返回 true 表示确认提示已消失；false 表示超时或任务被外部停止。
bool wait_visit_failure_toast_dismissed(TaskContext& ctx,
                                        double max_wait_s = 4.0,
                                        double poll_s = 0.35);

// 返回原因对应的稳定机器码（用于运行摘要与 @@PETIT:METRIC@@）。
const char* visit_failure_reason_code(VisitFailureReason reason) noexcept;

// 返回原因对应的中文可读标签。
const char* visit_failure_reason_label(VisitFailureReason reason) noexcept;

} // namespace petit
