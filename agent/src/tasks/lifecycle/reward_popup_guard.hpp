#pragma once

#include <string>
#include <vector>

#include "petit/common/input/touch_actions.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

inline constexpr int kRewardItemDetailMaxRecoveries = 2;
inline constexpr double kRewardItemOwnedMinScore = 0.70;
inline constexpr int kAndroidKeycodeBack = common::kAndroidKeyBack;

// 领奖弹窗防误触与「持有」物品详情自愈结果。
struct RewardPopupGuardResult {
    bool cleared = false;
    bool had_popup = false;
    bool blocked_unsafe = false;
    bool limit_exceeded = false;
    int dismissed_clicks = 0;
    int detail_recoveries = 0;
    int back_fallbacks = 0;
    std::string stop_reason;
};

// 返回 720P 基准左侧空白安全点 (160, 540) 的映射坐标，避开中央奖励物品图标。
Point reward_blank_point(const CoordMapper& mapper);

// 返回领奖流程内「持有」物品详情限定 ROI（720P 基准 (740, 210, 220, 150)）。
Rect reward_item_owned_roi(const CoordMapper& mapper);

// 判定单条 OCR 命中是否为限定 ROI 内高置信度的「持有[:：]?[0-9,，]*」详情标记。
bool is_item_owned_detail_hit(const OcrHit& hit, const Rect& owned_roi);

// 判定 OCR 命中列表中是否存在误触物品详情的「持有」标记（仅限领奖点击后调用）。
bool has_reward_item_detail_overlay(const std::vector<OcrHit>& hits, const Rect& owned_roi);

// 统一关闭领奖/月卡/季卡弹窗：
// 1) 改点左侧空白 (160, 540) 避开中央物品图标；
// 2) 每次点击后重新截屏识别确认弹窗确实消失；
// 3) 领奖流程内识别限定 ROI「持有」自动恢复（最多 2 次）；
// 4) 左侧空白点击后弹窗仍在时按「左侧空白 -> 返回键」顺序兜底；
// 5) 命中付费/风险关键词立即零点击停止。
RewardPopupGuardResult guard_dismiss_reward_popup(TaskContext& ctx,
                                                  int max_taps = 4,
                                                  bool allow_back_fallback = true,
                                                  Image* out_last_frame = nullptr);

// 在已触发一次领奖点击后，复核并清理可能出现的物品详情「持有」或下层「获得物品」弹窗。
RewardPopupGuardResult guard_post_reward_click(TaskContext& ctx,
                                               int max_taps = 4,
                                               bool allow_back_fallback = true,
                                               Image* out_last_frame = nullptr);

} // namespace petit
