#pragma once

#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/network_recovery.hpp"
#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"

namespace petit {
class VirtualJoystick;
} // namespace petit

namespace petit::routine {

// 按需加载 task_profiles/routine.json（仅在任务入口调用一次，严禁热循环读盘）。
inline common::TaskProfile load_routine_profile(const TaskContext& ctx) {
    return common::TaskProfile::load(ctx.resolver, "task_profiles/routine.json");
}

// 按需将 l2_guards.json 的 claim_vision 分节同步至 ClaimVision（按 resolver 签名缓存，零热循环读盘）。
void sync_claim_vision_from_resolver(const ResourceResolver* resolver);

// 按动态词表在 ROI 内检索首个 OCR 命中（兼容 TaskProfileView::read_string_list）。
inline std::optional<OcrHit> find_ocr_roi_vec(TaskContext& ctx,
                                              const ImageView& frame,
                                              const Rect& roi,
                                              const std::vector<std::string>& keywords,
                                              bool exact = false) {
    if (keywords.empty()) return std::nullopt;
    return perception::find_ocr_any(detail::ocr_roi(ctx, frame, roi), keywords, exact);
}

inline bool contains_any_keyword_vec(const std::vector<std::string>& texts,
                                     const std::vector<std::string>& keywords) noexcept {
    if (keywords.empty()) return false;
    for (const auto& t : texts) {
        if (common::contains_any(t, keywords)) return true;
    }
    return false;
}

// 统一记录日常循环截屏失败状态，防止循环内 break 后沿用 ClaimTaskResult::ok 默认 true 假报成功。
void mark_capture_failed(ClaimTaskResult& res, std::string_view stage, std::string_view err);

// 统一日常循环抓帧入口：失败或空帧时自动写入 res.ok=false 与阶段错误信息。
std::optional<Image> capture_frame_checked(TaskContext& ctx, ClaimTaskResult& res, std::string_view stage);

// 校验停止标志与触控依赖后，优先点击 OCR 命中中心，否则回退给定坐标。
bool click_target_checked(TaskContext& ctx, const std::optional<OcrHit>& hit, const Point& fallback);

// 检测当前帧是否被「获得物品 / 点击空白处关闭」领奖弹窗遮挡（供关键点击前预检）。
bool has_reward_popup_overlay(TaskContext& ctx, const ImageView& fv);

// 统一校验弹窗/交互区 OCR 文本是否命中付费/战令付费/退出风险词（返回 true 表示安全可交互）：
// 非通行证弹窗保留 filter_daily_card_low_days_renewal_lines 防误判保护，严禁对付费/退出词放行。
bool is_popup_texts_payment_or_exit_safe(const std::vector<std::string>& texts);

// 薄委托 L2 PhoneMenuService 点击右上角关闭 ×（优先模板命中，回退 close_button）。
inline void click_close_x_or_fallback(TaskContext& ctx, const ImageView& frame, double thr = 0.78) {
    services::ServiceContext sctx = detail::make_service_context(ctx);
    (void)services::PhoneMenuService::click_close_x_or_fallback(sctx, frame, thr);
}

// 独立调用清领奖弹窗（返回清理点击与回退总次数，异常阻断/超限返回 -1）。
int dismiss_reward_popup(TaskContext& ctx, int max_taps = 4, bool assume_clicked = false);

// 统一日常/领奖任务清弹窗入口：累加 popups_dismissed；遇风险阻断、超限或复核失败时写明原因并返回 -1。
int dismiss_reward_popup(TaskContext& ctx,
                         ClaimTaskResult& res,
                         std::string_view stage,
                         int max_taps = 4,
                         bool assume_clicked = false);

// 统一日常域网络断线/顶号守卫：0=正常，1=已自动重连恢复，-1=致命止损或已停止。
template <typename ResultT>
inline int check_network_result(TaskContext& ctx,
                                NetworkReconnectGuard& guard,
                                const ImageView& fv,
                                ResultT& res,
                                VirtualJoystick* joy = nullptr,
                                bool throttled = false,
                                bool require_visual_hint = false,
                                bool* out_fatal = nullptr) {
    if (fv.empty() || ctx.should_stop() || ctx.mapper == nullptr) return 0;
    const auto nr = throttled
                        ? guard.check_throttled(ctx, fv, joy, 2.0, require_visual_hint, 8.0)
                        : guard.check_and_recover(ctx, fv, joy, require_visual_hint);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.recovered()) return 1;
    if constexpr (requires { res.ok = false; }) {
        res.ok = false;
    }
    if constexpr (requires { res.succeeded = false; }) {
        res.succeeded = false;
    }
    if constexpr (requires { res.stopped = true; }) {
        if (ctx.should_stop()) res.stopped = true;
    }
    if constexpr (requires { res.error_code = nr.error_code; }) {
        res.error_code = nr.error_code;
    }
    if (nr.is_fatal()) {
        if constexpr (requires { res.interrupt_reason = "network_fatal"; }) {
            res.interrupt_reason = "network_fatal";
        }
        if constexpr (requires { res.stop_reason = "network_fatal"; }) {
            res.stop_reason = "network_fatal";
        }
        if (out_fatal != nullptr) *out_fatal = true;
    } else if constexpr (requires { res.stop_reason = "stopped"; }) {
        res.stop_reason = "stopped";
    }
    if constexpr (requires { res.message = std::string{}; }) {
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
    }
    return -1;
}

enum class ClaimVerifyStatus {
    Verified,
    Unverified,
    TouchFailed,
    Aborted,
};

// 统一「点击领取 -> 延迟 -> 清领奖弹窗 -> 领后抓帧复核（按钮/角标消失或 ROI 视觉签名变化）」闭环。
ClaimVerifyStatus click_and_verify_claim(TaskContext& ctx,
                                         ClaimTaskResult& res,
                                         std::string_view stage_prefix,
                                         const Point& click_pt,
                                         double post_click_sleep_s,
                                         const Rect& sig_roi,
                                         const ImageView& before_frame,
                                         const std::function<bool(const ImageView&)>& extra_gone_check);

bool badge_near_point(const std::vector<BadgeHit>& badges, const Point& ref, double radius);

bool point_in_tried(const Point& pt, const std::vector<Point>& tried, double min_dist);

int parse_max_rounds(std::string_view json_text, int def_val, int max_val);

// 统一日常领奖任务退出阶段：按需清残留弹窗后关闭子应用并清理手机菜单回主世界。
void exit_subapp_to_world(TaskContext& ctx,
                          ClaimTaskResult& res,
                          std::string_view pre_dismiss_stage,
                          const std::function<bool(const ImageView&)>& in_subapp,
                          bool pre_dismiss_before_exit = false,
                          std::string_view retry_warn_msg = {});

// 统一收尾文案：区分失败、手动停止、未确认状态变更与正常完成。
void finalize_claim_result(TaskContext& ctx,
                           ClaimTaskResult& res,
                           std::string_view fail_msg,
                           std::string_view ok_msg,
                           std::string_view unverified_zero_msg = {});

// 收起 Android Unity TouchScreenKeyboard 输入条（浅色纯白条、深色主题暗条及右侧纵带「确定/完成」兜底）。
bool dismiss_unity_keyboard_bar_on_frame(TaskContext& ctx,
                                         const ImageView& fv,
                                         bool allow_wide_right_scan = false);

bool dismiss_unity_keyboard_bar(TaskContext& ctx);

// 足迹手册页头/每日页检测与退出返回主世界 HUD（供 task_claim_footprints 与 hud_footprints_claim 共享）。
bool is_fp_header_frame(TaskContext& ctx, const ImageView& fv, const Rect& header_roi);
bool is_fp_daily_frame(TaskContext& ctx, const ImageView& fv, const Rect& daily_banner_roi);
bool close_footprints_to_world_hud(TaskContext& ctx,
                                   const std::function<bool(const ImageView&)>& in_fp,
                                   double poll_s,
                                   ClaimTaskResult* res = nullptr);

} // namespace petit::routine
