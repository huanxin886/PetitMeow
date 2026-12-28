#pragma once

#include <string>
#include <string_view>

#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit::detail::cook {

inline constexpr int kQuantityMaxPlusClicks = 6;
inline constexpr int kSlotMaxRetries = 2;
// 仅用于 no_slots（界面淡入/右侧槽位滑入过渡期容错：8 * 0.14s ≈ 1.12s），不影响已检出槽位后的品质红线拦截速度。
inline constexpr int kNoSlotsFadeMaxRetries = 8;
inline constexpr int kPostClickInsufficientConfirmFrames = 2;
inline constexpr int kPostClickDisabledConfirmFrames = 3;
inline constexpr int kHqConfirmMaxAttempts = 2;
inline constexpr int kUnknownConfirmModalMaxRetries = 2;
inline constexpr double kSkipCooldownS = 0.18;
inline constexpr double kStage2CooldownS = 0.06;
inline constexpr double kRewardCooldownS = 0.40;
inline constexpr double kRewardFadeHoldS = 0.70;
inline constexpr double kPostSkipWindowS = 10.0;
inline constexpr double kRewardCloseWindowS = 4.0;
inline constexpr double kCookMenuArmWindowS = 8.0;
inline constexpr int kMaxRewardPresses = 5;
inline constexpr double kBackpackPollS = 0.25;
inline constexpr double kBackpackWatchS = 2.0;
inline constexpr const char* kDefaultMiracleFeastDir = "overrides/cooking_screenshots/miracle_feast";

// #728: 非 16:9 窄屏（如 16:10 平板 vertical_scale=0.90）下纵向收窄并合并 ROI 覆盖范围。
[[nodiscard]] Rect map_cook_roi(const CoordMapper& mapper, const RoiSpec& spec, int pad_y = 6);

[[nodiscard]] std::string quality_short_label_cn(CookMaxQuality q);
[[nodiscard]] std::string slot_block_message_cn(std::string_view reason, CookMaxQuality max_quality);
void apply_confirm_modal_cancel_result(const HighQualityWarningHit& hit,
                                       AutoCookTaskResult& res,
                                       std::string_view stage_prefix = {});
[[nodiscard]] bool detect_cook_backpack_full(TaskContext& ctx, const ImageView& frame);

} // namespace petit::detail::cook
