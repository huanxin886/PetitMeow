#include "petit/services/eat_service.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <utility>
#include <vector>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"

namespace petit::services {

namespace {

constexpr double kPreEatReleaseSettleS = 0.08, kClickRetryGapS = 0.15, kFailedAttemptGapS = 0.20;
constexpr double kFirstPollCapS = 0.15, kForceNoIndicatorSettleCapS = 2.5, kBagCloseWaitS = 3.6;
constexpr double kBagClosePollS = 0.25, kBagStablePostS = 0.15, kSlotWaitPollS = 0.15;
constexpr double kToastFadeWaitS = 2.2, kDeadlineEpsS = 1e-6;
constexpr int kMaxDeadlinePolls = 256, kEatTapHoldMs = 55;

enum class PollStepStatus : std::uint8_t { Advanced = 0, Expired, Stopped };

// 统一定时轮询步进：以 kDeadlineEpsS (1e-6s) 抵御 IEEE-754 尾数误差并拦截停滞时钟死循环。
PollStepStatus advance_deadline_poll(const ServiceContext& ctx,
                                     double deadline_s,
                                     double max_step_s,
                                     int& stalled_steps) {
    if (ctx.should_stop()) return PollStepStatus::Stopped;
    const double rem = deadline_s - ctx.clock.now_s();
    if (!std::isfinite(rem) || rem <= kDeadlineEpsS) return PollStepStatus::Expired;
    const double t0 = ctx.clock.now_s();
    if (!common::sleep_interruptible(&ctx.clock, std::min(max_step_s, rem), [&ctx]() { return ctx.should_stop(); })) {
        return PollStepStatus::Stopped;
    }
    if ((ctx.clock.now_s() - t0) <= kDeadlineEpsS) {
        if (++stalled_steps >= 3) return PollStepStatus::Expired;
    } else {
        stalled_steps = 0;
    }
    return PollStepStatus::Advanced;
}

struct ReasonMeta {
    EatStopReason reason;
    const char* code;
    const char* cn;
};

constexpr std::array<ReasonMeta, 12> kReasonTable = {{
    {EatStopReason::Disabled, "eat_disabled", "未开启自动吃食物"},
    {EatStopReason::FoodNotConfigured, "eat_food_not_configured", "快捷栏未配置食物"},
    {EatStopReason::FoodExhausted, "eat_food_exhausted", "快捷栏已无食物"},
    {EatStopReason::PreWaitTimeout, "eat_pre_wait_timeout", "进食前等待工具空闲或界面恢复超时"},
    {EatStopReason::Unconfirmed, "eat_unconfirmed", "进食后未能确认体力恢复"},
    {EatStopReason::ClickFailed, "eat_click_failed", "进食点击发送失败"},
    {EatStopReason::StateBlocked, "eat_state_blocked", "当前状态无法进食"},
    {EatStopReason::BagMisopened, "eat_bag_misopened", "进食误开食物背包"},
    {EatStopReason::BagCloseUnconfirmed, "eat_bag_close_unconfirmed", "退出食物背包后未确认快捷栏恢复"},
    {EatStopReason::BagCircuitBroken, "eat_bag_circuit_broken", "连续误开食物背包，自动进食已暂停"},
    {EatStopReason::MaxAttemptsReached, "eat_max_attempts", "体力恢复尝试次数已达上限"},
    {EatStopReason::SlotHidden, "eat_slot_hidden", "快捷食物栏不可见或按键坐标可能偏移"},
}};

struct TriggerSourceMeta {
    EatTriggerSource source;
    const char* code;
    const char* cn;
};

constexpr std::array<TriggerSourceMeta, 7> kTriggerSourceTable = {{
    {EatTriggerSource::AimHungerZero, "aim_hunger_zero", "瞄准零值"},
    {EatTriggerSource::AimLowStaminaToast, "aim_low_stamina_toast", "瞄准低体力"},
    {EatTriggerSource::AimOcrNoStamina, "aim_ocr_no_stamina", "瞄准OCR低体力"},
    {EatTriggerSource::ReelStamina, "reel_stamina", "收线低体力"},
    {EatTriggerSource::PostCatchZero, "post_catch_zero", "上鱼后零值"},
    {EatTriggerSource::PortableGauge, "portable_gauge", "便携低体力读数"},
    {EatTriggerSource::Forced, "forced", "强制补食"},
}};

thread_local AimStaminaAbortRecord g_last_aim_stamina_abort{};
thread_local EatTriggerSource g_scoped_eat_trigger_source = EatTriggerSource::None;

double region_mean_diff(const ImageView& before, const ImageView& after, const Rect& roi) noexcept {
    if (roi.w < 4 || roi.h < 4) return 0.0;
    const int bc = before.channels(), ac = after.channels();
    double diff_sum = 0.0;
    int count = 0;
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const std::uint8_t* brow = before.row(y);
        const std::uint8_t* arow = after.row(y);
        for (int x = roi.x; x < roi.right(); ++x) {
            const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
            const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
            diff_sum += static_cast<double>(
                            std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0])) +
                            std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1])) +
                            std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]))) /
                        3.0;
            ++count;
        }
    }
    return (count > 0) ? (diff_sum / static_cast<double>(count)) : 0.0;
}

bool region_diff_exceeds(const ImageView& before,
                         const ImageView& after,
                         const Rect& roi,
                         bool circle_mask,
                         int px_thr,
                         double mean_thr,
                         double ratio_thr,
                         int min_changed) noexcept {
    if (roi.w < 4 || roi.h < 4) return false;
    const int bc = before.channels(), ac = after.channels();
    const double cx = static_cast<double>(roi.x) + static_cast<double>(roi.w) * 0.5;
    const double cy = static_cast<double>(roi.y) + static_cast<double>(roi.h) * 0.5;
    const double r = 0.46 * static_cast<double>(std::min(roi.w, roi.h));
    const double r2 = r * r;
    int count = 0, changed = 0;
    double diff_sum = 0.0;
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const double dy = (static_cast<double>(y) + 0.5) - cy;
        const std::uint8_t* brow = before.row(y);
        const std::uint8_t* arow = after.row(y);
        for (int x = roi.x; x < roi.right(); ++x) {
            if (circle_mask) {
                const double dx = (static_cast<double>(x) + 0.5) - cx;
                if (dx * dx + dy * dy > r2) continue;
            }
            const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
            const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
            const int db = std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0]));
            const int dg = std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1]));
            const int dr = std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]));
            diff_sum += static_cast<double>(db + dg + dr) / 3.0;
            if (std::max({db, dg, dr}) >= px_thr) ++changed;
            ++count;
        }
    }
    if (count <= 0) return false;
    const double mean_diff = diff_sum / static_cast<double>(count);
    const double ratio = static_cast<double>(changed) / static_cast<double>(count);
    return mean_diff >= mean_thr || (changed >= min_changed && ratio >= ratio_thr);
}

struct PreEatLumaGrid {
    static constexpr int kW = 16;
    static constexpr int kH = 9;
    bool valid = false;
    std::array<std::uint8_t, kW * kH> lumas{};
};

PreEatLumaGrid sample_luma_grid(const ImageView& frame) noexcept {
    PreEatLumaGrid out{};
    if (frame.empty() || frame.width() < 16 || frame.height() < 16 || frame.channels() < 3) {
        return out;
    }
    const int w = frame.width();
    const int h = frame.height();
    const int ch = frame.channels();
    for (int gy = 0; gy < PreEatLumaGrid::kH; ++gy) {
        const int y = std::clamp((gy * 2 + 1) * h / (PreEatLumaGrid::kH * 2), 0, h - 1);
        const std::uint8_t* row = frame.row(y);
        for (int gx = 0; gx < PreEatLumaGrid::kW; ++gx) {
            const int x = std::clamp((gx * 2 + 1) * w / (PreEatLumaGrid::kW * 2), 0, w - 1);
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            out.lumas[static_cast<std::size_t>(gy * PreEatLumaGrid::kW + gx)] =
                common::luma_rec601_u8(p[0], p[1], p[2]);
        }
    }
    out.valid = true;
    return out;
}

// 检测点击吃食后是否弹出全屏半透明暗幕（模态对话框典型特征：>=70% 非暗格一致变暗 >=18 且均值显著下降），
// 防止暗幕压暗食槽与饥饿数字区域被误判为真实进食反馈 hud_fb = true。
bool is_luma_grid_modal_dimmed(const PreEatLumaGrid& before, const PreEatLumaGrid& after) noexcept {
    if (!before.valid || !after.valid) {
        return false;
    }
    int lit_cells = 0;
    int dimmed_cells = 0;
    int brightened_cells = 0;
    double sum_before = 0.0;
    double sum_after = 0.0;
    for (std::size_t i = 0; i < before.lumas.size(); ++i) {
        const int b = static_cast<int>(before.lumas[i]);
        const int a = static_cast<int>(after.lumas[i]);
        if (b < 35) continue;
        ++lit_cells;
        sum_before += static_cast<double>(b);
        sum_after += static_cast<double>(a);
        if (a <= b - 18) {
            ++dimmed_cells;
        } else if (a >= b + 10) {
            ++brightened_cells;
        }
    }
    if (lit_cells < 16) {
        return false;
    }
    const double mean_b = sum_before / static_cast<double>(lit_cells);
    const double mean_a = sum_after / static_cast<double>(lit_cells);
    const double dimmed_ratio = static_cast<double>(dimmed_cells) / static_cast<double>(lit_cells);
    const double bright_ratio = static_cast<double>(brightened_cells) / static_cast<double>(lit_cells);
    return dimmed_ratio >= 0.70 && bright_ratio < 0.08 &&
           (mean_b - mean_a) >= 18.0 && mean_a <= mean_b * 0.82;
}

} // namespace

const char* eat_stop_reason_code(EatStopReason r) noexcept { for (const auto& m : kReasonTable) if (m.reason == r) return m.code; return ""; }
const char* eat_stop_reason_cn(EatStopReason r) noexcept { for (const auto& m : kReasonTable) if (m.reason == r) return m.cn; return ""; }
EatStopReason parse_eat_stop_reason(std::string_view code) noexcept { for (const auto& m : kReasonTable) if (code == m.code) return m.reason; return EatStopReason::None; }

const char* eat_trigger_source_code(EatTriggerSource source) noexcept {
    for (const auto& m : kTriggerSourceTable) {
        if (m.source == source) return m.code;
    }
    return "";
}

const char* eat_trigger_source_cn(EatTriggerSource source) noexcept {
    for (const auto& m : kTriggerSourceTable) {
        if (m.source == source) return m.cn;
    }
    return "";
}

void set_last_aim_stamina_abort_record(const AimStaminaAbortRecord& record) noexcept {
    g_last_aim_stamina_abort = record;
}

void clear_last_aim_stamina_abort_record() noexcept {
    g_last_aim_stamina_abort = AimStaminaAbortRecord{};
}

AimStaminaAbortRecord last_aim_stamina_abort_record() noexcept {
    return g_last_aim_stamina_abort;
}

ScopedEatTriggerSource::ScopedEatTriggerSource(EatTriggerSource source) noexcept
    : prev_(g_scoped_eat_trigger_source) {
    g_scoped_eat_trigger_source = source;
}

ScopedEatTriggerSource::~ScopedEatTriggerSource() noexcept {
    g_scoped_eat_trigger_source = prev_;
}

EatTriggerSource current_scoped_eat_trigger_source() noexcept {
    return g_scoped_eat_trigger_source;
}

const char* eat_outcome_cn(EatOutcome outcome) noexcept {
    switch (outcome) {
    case EatOutcome::NotNeeded: return "体力充足无需补食";
    case EatOutcome::Deferred: return "当前窗口暂缓补食";
    case EatOutcome::AteRestored: return "已补食恢复";
    case EatOutcome::OvereatDismissed: return "过饱弹窗已取消";
    case EatOutcome::NoFoodConfigured: return "快捷食物槽为空";
    case EatOutcome::CircuitBroken: return "补食熔断";
    case EatOutcome::PolicyDisabled: return "策略禁止自动补食";
    case EatOutcome::Stopped: return "已手动停止";
    case EatOutcome::CaptureFailed: return "截屏或依赖失败";
    }
    return "未知状态";
}

AutoEatService::AutoEatService(AutoEatServiceConfig config) { configure(config); }

void AutoEatService::configure(const AutoEatServiceConfig& config) noexcept {
    config_ = config;
    config_.max_eat_attempts = std::clamp(config_.max_eat_attempts, 1, 5);
    config_.food_bag_circuit_limit = std::clamp(config_.food_bag_circuit_limit, 1, 10);
    config_.slot_reappear_timeout_s = std::clamp(config_.slot_reappear_timeout_s, 0.0, 5.0);
    config_.settle_timeout_s = std::clamp(config_.settle_timeout_s, 0.2, 20.0);
    config_.poll_interval_s = std::clamp(config_.poll_interval_s, 0.05, 2.0);
    config_.overeat_cooldown_s = std::clamp(config_.overeat_cooldown_s, 0.0, 5.0);
    bag_backoff_.set_limit(config_.food_bag_circuit_limit);
}

void AutoEatService::reset_session_state() noexcept {
    bag_backoff_.reset(); toast_latch_.reset(); last_diagnostics_ = {};
    cooldown_until_s_ = -1e9; last_eat_succeeded_s_ = -1e9; guard_until_s_ = -1e9;
    no_gain_streak_ = 0; total_eat_actions_ = 0; total_bag_misopens_ = 0; food_inspect_calls_ = 0;
}

const perception::FoodPerception& AutoEatService::perceive_food(const ServiceContext& ctx,
                                                                perception::FramePerception& fp) {
    return fp.get_or_compute_food([&](const ImageView& frame) -> perception::FoodPerception {
        ++food_inspect_calls_;
        if (frame.empty() || ctx.mapper == nullptr) return {};
        if (hooks_.inspect_food) return hooks_.inspect_food(frame, *ctx.mapper);
        if (ctx.food != nullptr) return to_food_perception(ctx.food->inspect(frame, *ctx.mapper));
        return {};
    });
}

bool AutoEatService::evaluate_cached_hud_ready(const perception::FramePerception& fp,
                                               const GuardPolicy& policy,
                                               const CoordMapper* mapper) const {
    if (const auto& ovl = fp.cached_overlay(); ovl.has_value()) {
        if (ovl->incoming_call_detected || ovl->friend_summary_detected ||
            ovl->has_blocking_modal || ovl->has_monthly_card_popup || ovl->has_battle_pass_popup) {
            return false;
        }
    }
    bool idle_hud = true, has_hud = false;
    if (const auto& hud = fp.cached_hud(); hud.has_value()) {
        has_hud = true;
        if (hud->is_phone_menu_open) return false;
        idle_hud = hud->is_idle_hud;
        if (config_.require_idle_hud && !idle_hud) return false;
    }
    if (const auto& dlg = fp.cached_dialogue(); dlg.has_value()) {
        if (dlg->has_dialogue_hit || dlg->has_dark_broadcast) return false;
        if (dlg->has_cream_bubble) {
            if (!dlg->choice_pills.empty()) return false;
            if (policy.exclude_beach_cream) return true;
            if (policy.exclude_workbench_cream) {
                if (policy.is_workbench_ui) {
                    return mapper != nullptr && fp.has_frame() && policy.is_workbench_ui(fp.frame(), *mapper);
                }
                return true;
            }
            const bool food_zero = fp.cached_food().has_value() && fp.cached_food()->hunger_zero;
            if (!(has_hud && idle_hud) && !food_zero) return false;
        }
    }
    return true;
}

bool AutoEatService::is_pre_eat_hud_ready(const ServiceContext& ctx,
                                          perception::FramePerception& fp,
                                          const GuardPolicy& policy) {
    if (!fp.has_frame() || ctx.mapper == nullptr) return false;
    // 全部感知结果统一懒读写 FramePerception 共享槽位；仅在奶油气泡且非空闲 HUD 需判 food_zero 时才懒调 perceive_food。
    (void)fp.get_or_compute_overlay([&](const ImageView& fv) {
        perception::OverlayPerception ovl{};
        if (const auto c = detect_incoming_call_popup(fv, *ctx.mapper); c.has_value()) {
            ovl.incoming_call_detected = true; ovl.incoming_call_hangup = c->hangup;
            ovl.incoming_call_answer = c->answer; ovl.detected_kind = "incoming_call";
        }
        if (const auto fs = detect_friend_summary_popup(fv, *ctx.mapper); fs.has_value()) {
            ovl.friend_summary_detected = true; ovl.friend_summary_close = fs->close_pt; ovl.friend_summary_score = fs->score;
            if (ovl.detected_kind.empty()) ovl.detected_kind = "friend_summary";
        }
        return ovl;
    });
    if (ctx.is_idle_hud) {
        (void)fp.get_or_compute_hud([&](const ImageView& fv) {
            const bool idle = ctx.is_idle_hud(fv, *ctx.mapper);
            return perception::HudPerception{idle, idle, false, {}};
        });
    }
    const auto& dlg = fp.get_or_compute_dialogue([&](const ImageView& fv) {
        perception::DialoguePerception d{};
        if (ctx.dialogue != nullptr) {
            if (const auto hit = ctx.dialogue->detect(fv, *ctx.mapper); hit.has_value()) {
                d.has_dialogue_hit = true; d.choice_pills = hit->choice_boxes; d.confidence = hit->cc_score;
            }
        }
        if (!d.has_dialogue_hit && DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper)) {
            d.has_cream_bubble = true; d.choice_pills = DialogueDetector::find_choice_pills(fv, *ctx.mapper);
        }
        return d;
    });
    const bool idle_hud = fp.cached_hud().has_value() && fp.cached_hud()->is_idle_hud;
    if (!dlg.has_dialogue_hit && !dlg.has_dark_broadcast && dlg.has_cream_bubble && dlg.choice_pills.empty() &&
        !policy.exclude_beach_cream && !policy.exclude_workbench_cream && !idle_hud && !fp.cached_food().has_value()) {
        (void)perceive_food(ctx, fp);
    }
    return evaluate_cached_hud_ready(fp, policy, ctx.mapper);
}

StaminaVerdict AutoEatService::evaluate_from_snapshot(const perception::FoodPerception& food,
                                                      bool hud_ready,
                                                      const GuardPolicy& policy,
                                                      double now_s) const {
    StaminaVerdict v{};
    v.hunger_zero = food.hunger_zero;
    v.low_stamina_toast = food.low_stamina_toast;
    v.triggered_by_toast = !food.hunger_zero && food.low_stamina_toast;
    v.food_slot_visible = food.food_slot_visible;
    v.food_configured = food.food_configured;
    v.food_bag_open = food.food_bag_open;
    v.hud_ready = hud_ready;

    auto ret = [&](StaminaDecision d, ErrorCode ec, EatStopReason sr, std::string msg) {
        v.decision = d; v.error_code = ec; v.stop_reason = sr; v.reason = std::move(msg);
        return v;
    };
    if (!policy.allow_eat) return ret(StaminaDecision::DisabledByPolicy, ErrorCode::None, EatStopReason::Disabled, "策略禁止自动进食");
    if (bag_backoff_.paused()) {
        return ret(StaminaDecision::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::BagCircuitBroken,
                   "连续 " + std::to_string(bag_backoff_.limit()) + " 次误开便携餐食包，已熔断");
    }
    if (food.food_bag_open) {
        if (policy.high_risk_no_touch || policy.defer_eat_while_casting) {
            return ret(StaminaDecision::DeferredCasting, ErrorCode::None, EatStopReason::None, "高危/蓄力期暂缓关包");
        }
        return ret(StaminaDecision::BagOpenNeedsClose, ErrorCode::None, EatStopReason::None, "检测到误开背包需关闭");
    }
    if (!food.hunger_zero && !food.low_stamina_toast) {
        return ret(StaminaDecision::NotNeeded, ErrorCode::None, EatStopReason::None, "当前体力充足");
    }
    if (policy.high_risk_no_touch || policy.defer_eat_while_casting) {
        return ret(StaminaDecision::DeferredCasting, ErrorCode::None, EatStopReason::None, "抛竿蓄力/高危期延迟进食");
    }
    if (!toast_latch_.should_trigger(food.hunger_zero, food.low_stamina_toast)) {
        return ret(StaminaDecision::LatchSuppressed, ErrorCode::None, EatStopReason::None, "低体力吐司单次锁存中");
    }
    if (config_.respect_cooldown && std::isfinite(now_s) && now_s < cooldown_until_s_) {
        v.retry_after_s = cooldown_until_s_ - now_s;
        return ret(StaminaDecision::CooldownActive, ErrorCode::None, EatStopReason::None, "退避冷却中");
    }
    if (food.low_stamina_toast && !food.hunger_zero && !food.food_slot_visible) {
        return ret(StaminaDecision::SlotHiddenDeferred, ErrorCode::None, EatStopReason::None, "快捷食物槽动态隐藏暂缓");
    }
    if (!hud_ready) {
        return ret(StaminaDecision::HudNotReady, ErrorCode::None, EatStopReason::StateBlocked, "非空闲 HUD 或遮挡暂缓");
    }
    if (food.food_slot_visible && !food.food_configured) {
        return ret(StaminaDecision::NoFoodConfigured, ErrorCode::GuardEatBlocked, EatStopReason::FoodNotConfigured,
                   "快捷食物槽未配置食物");
    }
    return ret(StaminaDecision::NeedEat, ErrorCode::None, EatStopReason::None,
               food.hunger_zero ? "检测到饥饿归零，需要补食" : "检测到低体力吐司，需要补食");
}

StaminaVerdict AutoEatService::evaluate_stamina(const perception::FramePerception& fp,
                                                const GuardPolicy& policy,
                                                double now_s,
                                                const CoordMapper* mapper) const {
    if (!policy.allow_eat || bag_backoff_.paused()) {
        return evaluate_from_snapshot(perception::FoodPerception{}, true, policy, now_s);
    }
    const auto& cached = fp.cached_food();
    if (!cached.has_value()) {
        StaminaVerdict v{};
        v.reason = "当前帧尚未填充 FoodPerception 槽位";
        return v;
    }
    return evaluate_from_snapshot(*cached, evaluate_cached_hud_ready(fp, policy, mapper), policy, now_s);
}

StaminaVerdict AutoEatService::evaluate_stamina(const ServiceContext& ctx,
                                                perception::FramePerception& fp,
                                                const GuardPolicy& policy,
                                                double now_s) {
    PETIT_OP_SPAN(common::OpCategory::AutoEat, "eat_eval");
    if (!policy.allow_eat || bag_backoff_.paused()) {
        return evaluate_from_snapshot(perception::FoodPerception{}, true, policy, now_s);
    }
    const perception::FoodPerception& food = perceive_food(ctx, fp);
    const bool hud_ready = is_pre_eat_hud_ready(ctx, fp, policy);
    // 仅在清晰空闲 HUD 且吐司彻底消退时解锁单次吐司锁存；进食动画遮挡 HUD 期间严禁误解锁。
    toast_latch_.observe(hud_ready, food.food_slot_visible, food.hunger_zero, food.low_stamina_toast);
    if (!food.hunger_zero && !food.low_stamina_toast && !food.food_bag_open) no_gain_streak_ = 0;
    return evaluate_from_snapshot(food, hud_ready, policy, now_s);
}

FoodBagHit AutoEatService::detect_bag_open(const ServiceContext& ctx, const ImageView& frame) const {
    if (frame.empty() || ctx.mapper == nullptr) return {};
    if (hooks_.detect_food_bag) return hooks_.detect_food_bag(frame, *ctx.mapper);
    return (ctx.food != nullptr) ? ctx.food->detect_food_bag_open(frame, *ctx.mapper) : FoodBagHit{};
}

bool AutoEatService::check_slot_visible(const ServiceContext& ctx, const ImageView& frame) const {
    if (frame.empty() || ctx.mapper == nullptr) return false;
    if (hooks_.is_slot_visible) return hooks_.is_slot_visible(frame, *ctx.mapper);
    if (hooks_.inspect_food) return hooks_.inspect_food(frame, *ctx.mapper).food_slot_visible;
    return (ctx.food != nullptr) ? ctx.food->is_quick_food_slot_visible(frame, *ctx.mapper) : true;
}

bool AutoEatService::close_misopened_bag(ServiceContext& ctx,
                                         const GuardPolicy& policy,
                                         const FoodBagHit& initial_hit,
                                         FoodBagGuard& bag_guard,
                                         AutoEatExecutionResult& res,
                                         Image& out_settled) {
    if (!initial_hit.is_any_bag_open()) return true;
    bag_guard.begin_close_sequence();
    res.food_bag_misopened = true;
    if (bag_guard.consume_opening_credit()) {
        ++total_bag_misopens_;
        if (bag_backoff_.record_opening()) {
            ctx.emit_warn("连续 " + std::to_string(bag_backoff_.limit()) + " 次进食误开便携餐食包，触发熔断");
        }
    }

    FoodBagHit cur = initial_hit;
    bool alt_tried = false, back_tried = false;
    const double deadline = ctx.clock.now_s() + kBagCloseWaitS;
    int stalled = 0;
    for (int iter = 0; iter < kMaxDeadlinePolls && !ctx.should_stop(); ++iter) {
        const double now_t = ctx.clock.now_s();
        if (bag_guard.should_attempt_close(cur.is_any_bag_open(), now_t)) {
            ctx.touch->release_all();
            const Point pt = (cur.close_pt.x > 0 || cur.close_pt.y > 0) ? cur.close_pt : ctx.mapper->point("close_button");
            (void)ctx.touch->click(pt.x, pt.y);
        } else if (!alt_tried && bag_guard.close_attempts() >= FoodBagGuard::kMaxCloseAttempts && cur.is_any_bag_open()) {
            alt_tried = true;
            ctx.touch->release_all();
            const Point alt_pt = ctx.mapper->map_point({Anchor::TopRight, -66.0, 35.0});
            (void)ctx.touch->click(alt_pt.x, alt_pt.y);
        } else if (!back_tried && alt_tried && policy.allow_back_key && cur.is_any_bag_open()) {
            back_tried = true;
            ctx.touch->release_all();
            (void)ctx.touch->click_key(common::kAndroidKeyBack);
        }

        const PollStepStatus ps = advance_deadline_poll(ctx, deadline, kBagClosePollS, stalled);
        if (ps == PollStepStatus::Stopped) return false;
        if (ps == PollStepStatus::Expired) break;
        auto rechk = ctx.capture_frame();
        if (!rechk.ok() || rechk.value.empty()) return false;
        cur = detect_bag_open(ctx, rechk.value.view());
        if (!cur.is_any_bag_open()) {
            (void)common::sleep_interruptible(&ctx.clock, kBagStablePostS, [&ctx]() { return ctx.should_stop(); });
            if (!ctx.should_stop()) {
                if (auto settled = ctx.capture_frame(); settled.ok() && !settled.value.empty()) {
                    out_settled = std::move(settled.value);
                    return !detect_bag_open(ctx, out_settled.view()).is_any_bag_open();
                }
            }
            out_settled = std::move(rechk.value);
            return true;
        }
    }
    return false;
}

void AutoEatService::apply_post_eat_backoff(bool triggered_by_toast,
                                            const AutoEatExecutionResult& res,
                                            double now_s) noexcept {
    toast_latch_.on_eat_result(triggered_by_toast, res.outcome, res.food_bag_misopened, bag_backoff_.openings());
    const double t = std::isfinite(now_s) ? now_s : 0.0;
    if (res.food_bag_circuit_broken || bag_backoff_.paused()) {
        cooldown_until_s_ = t + 8.00;
    } else if (res.outcome == EatOutcome::AteRestored) {
        ++total_eat_actions_; no_gain_streak_ = 0; guard_until_s_ = t + 2.40; cooldown_until_s_ = t + 4.20;
    } else if (res.outcome == EatOutcome::OvereatDismissed) {
        no_gain_streak_ = 0; guard_until_s_ = t + 1.20; cooldown_until_s_ = t + 2.40;
    } else if (res.outcome == EatOutcome::NoFoodConfigured) {
        cooldown_until_s_ = t + 4.20;
    } else if (res.food_bag_misopened) {
        ++no_gain_streak_; cooldown_until_s_ = t + (bag_backoff_.openings() <= 1 ? 1.00 : 4.20); guard_until_s_ = t + 1.00;
    } else if (res.attempts > 0) {
        ++no_gain_streak_; cooldown_until_s_ = t + (no_gain_streak_ < 4 ? 1.00 : (no_gain_streak_ == 4 ? 4.20 : 8.00));
    }
}

bool AutoEatService::is_fullscreen_modal_dimmed(const ImageView& before,
                                                const ImageView& after) noexcept {
    if (before.empty() || after.empty() || before.width() != after.width() ||
        before.height() != after.height() || before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    return is_luma_grid_modal_dimmed(sample_luma_grid(before), sample_luma_grid(after));
}

bool AutoEatService::has_eat_hud_feedback(const ImageView& before,
                                          const ImageView& after,
                                          const CoordMapper& mapper) {
    if (before.empty() || after.empty() || before.width() != after.width() ||
        before.height() != after.height() || before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    // 排除全屏模态暗幕覆盖（弹窗弹出压暗整个画面）导致的伪食槽/体力区像素变化。
    if (is_fullscreen_modal_dimmed(before, after)) {
        return false;
    }
    const int fw = before.width(), fh = before.height();
    const Rect slot = mapper.bottom_anchored_roi("food_slot", 0).clamped(fw, fh);
    if (slot.w >= 8 && slot.h >= 8 &&
        region_diff_exceeds(before, after, slot, /*circle_mask=*/true, 24, 6.0, 0.025, 24)) {
        return true;
    }
    const Rect hroi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(fw, fh);
    if (hroi.w >= 8 && hroi.h >= 8) {
        const int px = std::max(1, (hroi.w * 15) / 100), py = std::max(1, (hroi.h * 15) / 100);
        const Rect inner{hroi.x + px, hroi.y + py, std::max(1, hroi.w - 2 * px), std::max(1, hroi.h - 2 * py)};
        if (region_diff_exceeds(before, after, inner, /*circle_mask=*/false, 28, 6.0, 0.020, 12)) {
            return true;
        }
    }
    return false;
}

AutoEatExecutionResult AutoEatService::execute_eat(ServiceContext& ctx,
                                                   perception::FramePerception& fp,
                                                   const GuardPolicy& policy,
                                                   double now_s,
                                                   bool force_attempt) {
    PETIT_OP_SPAN(common::OpCategory::AutoEat, "eat_execute");
    AutoEatExecutionResult res{};
    bool triggered_by_toast = false;
    auto finalize = [&](EatOutcome out, ErrorCode ec, EatStopReason sr, std::string msg,
                        bool backoff = false, bool inv = false) {
        res.outcome = out; res.error_code = ec; res.message = std::move(msg);
        if (backoff) {
            const double end_t = ctx.clock.valid() ? std::max(now_s, ctx.clock.now_s()) : now_s;
            apply_post_eat_backoff(triggered_by_toast, res, end_t);
        }
        res.diagnostics.bag_misopens = bag_backoff_.openings();
        res.diagnostics.no_gain_streak = no_gain_streak_;
        res.diagnostics.cooldown_until_s = cooldown_until_s_;
        res.diagnostics.set(sr, ec, res.message);
        if (sr != EatStopReason::None || ec != ErrorCode::None) last_diagnostics_ = res.diagnostics;
        if (inv) fp.invalidate();
        return res;
    };
    auto stopped = [&](bool inv) {
        return finalize(EatOutcome::Stopped, ErrorCode::TaskCancelled, EatStopReason::None, "已手动停止补食", false, inv);
    };
    auto sleep_ok = [&](double dt) {
        return common::sleep_interruptible(&ctx.clock, dt, [&ctx]() { return ctx.should_stop(); });
    };
    auto record_eat_succeeded_time = [&]() {
        const double ok_t = ctx.clock.valid() ? std::max(now_s, ctx.clock.now_s()) : now_s;
        if (std::isfinite(ok_t)) {
            last_eat_succeeded_s_ = ok_t;
        }
    };
    auto restored_ok = [&]() {
        record_eat_succeeded_time();
        (void)bag_backoff_.observe_recovery(true);
        return finalize(EatOutcome::AteRestored, ErrorCode::None, EatStopReason::None, "自动补食成功，体力已恢复", true, true);
    };
    auto overeat_ok = [&]() {
        record_eat_succeeded_time();
        res.overeat_cancelled = true;
        return finalize(EatOutcome::OvereatDismissed, ErrorCode::None, EatStopReason::None,
                        "命中过饱确认弹窗，已取消并停止连按", true, true);
    };
    auto bag_tripped = [&](bool inv) {
        res.food_bag_circuit_broken = true;
        return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::BagCircuitBroken,
                        "连续 " + std::to_string(bag_backoff_.limit()) + " 次进食误开便携餐食包，已触发熔断暂停自动进食",
                        true, inv);
    };

    if (!policy.allow_eat) return finalize(EatOutcome::PolicyDisabled, ErrorCode::None, EatStopReason::Disabled, "策略禁止自动吃食物");
    if (policy.high_risk_no_touch || policy.defer_eat_while_casting) {
        return finalize(EatOutcome::Deferred, ErrorCode::None, EatStopReason::None, "抛竿蓄力/高危期延迟进食");
    }
    if (bag_backoff_.paused()) return bag_tripped(false);
    if (ctx.should_stop()) return stopped(false);
    if (ctx.mapper == nullptr) {
        return finalize(EatOutcome::CaptureFailed, ErrorCode::EnvRuntimeUnavailable, EatStopReason::None, "缺少 CoordMapper");
    }

    Image owned_initial;
    perception::FramePerception local_initial_fp;
    perception::FramePerception* initial_fp = &fp;
    if (!fp.has_frame()) {
        auto cap = ctx.capture_into_perception(local_initial_fp);
        if (!cap.ok()) return finalize(EatOutcome::CaptureFailed, cap.code, EatStopReason::None, cap.error);
        owned_initial = std::move(cap.value);
        initial_fp = &local_initial_fp;
    }

    const StaminaVerdict verdict = evaluate_stamina(ctx, *initial_fp, policy, now_s);
    triggered_by_toast = verdict.triggered_by_toast;
    if (!force_attempt) {
        switch (verdict.decision) {
        case StaminaDecision::NotNeeded: return finalize(EatOutcome::NotNeeded, ErrorCode::None, EatStopReason::None, verdict.reason);
        case StaminaDecision::DeferredCasting:
        case StaminaDecision::CooldownActive:
        case StaminaDecision::LatchSuppressed: return finalize(EatOutcome::Deferred, ErrorCode::None, EatStopReason::None, verdict.reason);
        case StaminaDecision::SlotHiddenDeferred:
            if (!config_.defer_when_slot_hidden ||
                (config_.slot_reappear_timeout_s > 0.0 && ctx.clock.valid() && ctx.capture_frame)) break;
            res.slot_hidden_deferred = true;
            return finalize(EatOutcome::Deferred, ErrorCode::None, EatStopReason::None, verdict.reason);
        case StaminaDecision::HudNotReady:
            res.hud_pre_blocked = true;
            return finalize(EatOutcome::Deferred, ErrorCode::None, EatStopReason::None, verdict.reason);
        case StaminaDecision::NoFoodConfigured:
            return finalize(EatOutcome::NoFoodConfigured, ErrorCode::GuardEatBlocked, EatStopReason::FoodNotConfigured, verdict.reason, true);
        case StaminaDecision::CircuitBroken: return bag_tripped(false);
        case StaminaDecision::DisabledByPolicy: return finalize(EatOutcome::PolicyDisabled, ErrorCode::None, EatStopReason::Disabled, verdict.reason);
        case StaminaDecision::NeedEat:
        case StaminaDecision::BagOpenNeedsClose: break;
        }
    }

    if (ctx.touch == nullptr || !ctx.clock.valid() || !ctx.capture_frame) {
        return finalize(EatOutcome::CaptureFailed, ErrorCode::EnvRuntimeUnavailable, EatStopReason::None, "缺少执行依赖");
    }

    FoodBagGuard bag_guard{};
    bool prev_unverified = false, any_progress = false, last_click_failed = false, had_confirmed_zero = false;
    bool saw_confirm_modal = false;
    bool slot_hidden_unresolved = false;
    bool saw_visible_slot_before_click = false;
    PreEatLumaGrid last_pre_luma{};
    Image last_unwind_frame;

    auto format_slot_hud_probe = [&](const ImageView& frame) -> std::string {
        if (ctx.food == nullptr || ctx.mapper == nullptr || frame.empty()) {
            return {};
        }
        return " " + ctx.food->diagnose_food_slot(frame, *ctx.mapper).format_summary();
    };

    // 即将因达最大尝试次数触发 CircuitBroken 前的有界安全退回：
    // 依次清理残留背包、过饱/奇迹弹窗；若仍非空闲 HUD（或暗幕覆盖）且允许返回键则发 1 次 BACK，绝不卡死在确认页。
    auto safe_unwind_before_circuit_break = [&]() {
        if (ctx.should_stop() || !ctx.capture_frame || ctx.touch == nullptr || ctx.mapper == nullptr) {
            return;
        }
        perception::FramePerception exit_fp;
        auto cap = ctx.capture_into_perception(exit_fp);
        if (!cap.ok()) return;
        Image exit_img = std::move(cap.value);
        last_unwind_frame = exit_img;

        if (const FoodBagHit b = detect_bag_open(ctx, exit_img.view()); b.is_any_bag_open()) {
            Image settled;
            if (close_misopened_bag(ctx, policy, b, bag_guard, res, settled) && !settled.empty()) {
                exit_img = std::move(settled);
                if (++ctx.frame_seq == 0u) ctx.frame_seq = 1u;
                exit_fp.reset_for_frame(exit_img.view(), ctx.frame_seq);
            }
            if (ctx.should_stop()) return;
        }
        if (dismiss_overeat_confirm_checked(ctx, exit_fp, policy) == EatModalActionStatus::DismissedVerified) {
            res.overeat_cancelled = true;
            return;
        }
        if (ctx.should_stop()) return;
        if (try_confirm_miracle_modal_checked(ctx, exit_fp, policy) == EatModalActionStatus::DismissedVerified) {
            return;
        }
        if (ctx.should_stop()) return;

        // 仍处于非空闲 HUD 或暗幕模态遮挡时，若策略允许则发 1 次 BACK 安全退回主世界。
        const bool still_non_idle = ctx.is_idle_hud && !ctx.is_idle_hud(exit_img.view(), *ctx.mapper);
        const bool still_dimmed = last_pre_luma.valid &&
                                  is_luma_grid_modal_dimmed(last_pre_luma, sample_luma_grid(exit_img.view()));
        if ((still_non_idle || still_dimmed) && policy.allow_back_key) {
            ctx.touch->release_all();
            ctx.emit_warn("自动补食熔断前检测到画面仍非空闲主世界，补发 1 次 BACK 键安全退回");
            (void)ctx.touch->click_key(common::kAndroidKeyBack);
            (void)sleep_ok(0.35);
        }
    };

    for (int attempt = 0; attempt < config_.max_eat_attempts; ++attempt) {
        if (ctx.should_stop()) return stopped(true);
        if (bag_backoff_.paused()) return bag_tripped(true);

        Image step_img;
        perception::FramePerception step_fp;
        perception::FramePerception* cur_fp = initial_fp;
        if (attempt > 0) {
            auto cap = ctx.capture_into_perception(step_fp);
            if (!cap.ok()) return finalize(EatOutcome::CaptureFailed, cap.code, EatStopReason::None, cap.error, false, true);
            step_img = std::move(cap.value);
            cur_fp = &step_fp;
        }

        // 每次点击 eat_button 前统一执行完整前置清理：关背包 -> 关过饱弹窗 -> 处理奇迹料理弹窗；
        // 若已清理过饱弹窗或发现弹窗/背包无法关闭，严禁继续盲点 eat_button。
        if (const FoodBagHit pre_bag = detect_bag_open(ctx, cur_fp->frame()); pre_bag.is_any_bag_open()) {
            policy.prepare_touch_safely(ctx.touch);
            Image settled;
            const bool closed = close_misopened_bag(ctx, policy, pre_bag, bag_guard, res, settled);
            if (ctx.should_stop()) return stopped(true);
            if (bag_backoff_.paused()) return bag_tripped(true);
            if (!closed || settled.empty()) {
                return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                EatStopReason::BagCloseUnconfirmed, "误开便携餐食包未能安全关闭，触发熔断", true, true);
            }
            step_img = std::move(settled);
            if (++ctx.frame_seq == 0u) ctx.frame_seq = 1u;
            step_fp.reset_for_frame(step_img.view(), ctx.frame_seq);
            cur_fp = &step_fp;
        }
        // 常规亮屏空闲 HUD 首轮预检走单小 ROI（overeat_choice 同帧缓存共享），
        // 避免无弹窗时连续执行 4 次大半屏 PP-OCR 白耗 1.5–2.0s；非空闲/重试仍跑全量 4 ROI。
        // 接入常驻 25 类 HUD 轻量模型：亮屏进食动画期间右下钓竿按钮短暂隐藏导致 is_idle_hud=false，
        // 若顶角 TopPhone + TopBackpack 同时高置信可见且无关闭 X，明确仍处大世界而非全屏弹窗，保留单小 ROI 快检。
        auto is_bright_world_hud_only_rod_hidden = [&](const ImageView& fv) -> bool {
            if (ctx.mapper == nullptr || fv.empty() || fv.width() < 640 || fv.height() < 360) {
                return false;
            }
            const auto bag = HudIconTinyClassifier::classify_slot(fv, *ctx.mapper, HudIconSlot::TopBackpack);
            if (!bag.has_value() || bag->is(HudIconClass::UiCloseBtn, 0.72f) ||
                !bag->is(HudIconClass::TopBackpack, 0.78f)) {
                return false;
            }
            const auto phone = HudIconTinyClassifier::classify_slot(fv, *ctx.mapper, HudIconSlot::TopPhone);
            return phone.has_value() && phone->is(HudIconClass::TopPhone, 0.78f);
        };
        const bool pre_hud_occluded =
            ctx.is_idle_hud && !ctx.is_idle_hud(cur_fp->frame(), *ctx.mapper) &&
            !is_bright_world_hud_only_rod_hidden(cur_fp->frame());
        const bool pre_fast_small_roi = (attempt == 0 && !pre_hud_occluded);
        {
            const auto pre_overeat = dismiss_overeat_confirm_checked(ctx, *cur_fp, policy, pre_fast_small_roi);
            if (ctx.should_stop()) return stopped(true);
            if (pre_overeat == EatModalActionStatus::DismissedVerified) {
                return overeat_ok();
            }
            if (pre_overeat == EatModalActionStatus::StillOpenFailed) {
                return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                EatStopReason::StateBlocked, "过饱确认弹窗多次尝试仍未关闭，停止补食并熔断", true, true);
            }
        }
        {
            const auto pre_miracle = try_confirm_miracle_modal_checked(ctx, *cur_fp, policy, pre_fast_small_roi);
            if (ctx.should_stop()) return stopped(true);
            if (pre_miracle == EatModalActionStatus::StillOpenFailed) {
                return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                EatStopReason::StateBlocked, "奇迹料理确认弹窗未能关闭，停止补食并熔断", true, true);
            }
            if (pre_miracle == EatModalActionStatus::DismissedVerified) {
                saw_confirm_modal = true;
                any_progress = true;
                auto recap = ctx.capture_into_perception(step_fp);
                if (!recap.ok()) {
                    return finalize(EatOutcome::CaptureFailed, recap.code, EatStopReason::None, recap.error, false, true);
                }
                step_img = std::move(recap.value);
                cur_fp = &step_fp;
            }
        }

        perception::FoodPerception st = perceive_food(ctx, *cur_fp);
        if (!st.hunger_zero && !any_progress && had_confirmed_zero && !hooks_.inspect_food && ctx.food != nullptr) {
            bool recheck_geom = false;
            const double recheck_score = ctx.food->recheck_hunger_zero(cur_fp->frame(), *ctx.mapper, &recheck_geom);
            if (recheck_score >= FoodVision::kZeroMaskCcThreshold) {
                st.zero_score = recheck_score; st.hunger_zero = true; st.food_slot_visible = true; st.hud_visible = true;
                st.food_configured = !ctx.food->has_empty_template() ||
                    (ctx.food->match_empty_slot(cur_fp->frame(), *ctx.mapper) < FoodVision::kEmptySlotGrayCcThreshold);
            }
        }
        if (st.hunger_zero) had_confirmed_zero = true;
        // 统一检查食槽可见性：FoodVision::inspect 在无低体力指示时会早退而不测食槽可见性，故未设 inspect_food 钩子时
        // 需补调 check_slot_visible；已设 inspect_food 且未单设 is_slot_visible 钩子时直接采信 st.food_slot_visible 避免重复回调。
        auto is_slot_visible_on_frame = [&](const perception::FoodPerception& fp_food,
                                            const ImageView& frame_v) -> bool {
            if (fp_food.food_slot_visible) return true;
            if (hooks_.is_slot_visible) return hooks_.is_slot_visible(frame_v, *ctx.mapper);
            if (hooks_.inspect_food) return false;
            return check_slot_visible(ctx, frame_v);
        };
        auto format_default_eat_pt = [&]() -> std::string {
            const Point ep = ctx.mapper->bottom_anchored_point("eat_button");
            return "(" + std::to_string(ep.x) + "," + std::to_string(ep.y) + ")";
        };

        HungerZeroOffsetHit shifted_hud{};
        bool slot_visible_now = is_slot_visible_on_frame(st, cur_fp->frame());
        if (slot_visible_now) {
            slot_hidden_unresolved = false;
        }
        const bool slot_hidden =
            ((st.hunger_zero || st.low_stamina_toast) && !slot_visible_now) ||
            ((force_attempt || prev_unverified) && !st.hunger_zero && !st.low_stamina_toast && !slot_visible_now);
        if (slot_hidden) {
            const double wait_cap = config_.defer_when_slot_hidden ? config_.slot_reappear_timeout_s
                                                                   : std::min(config_.slot_reappear_timeout_s, 0.35);
            const double dl = ctx.clock.now_s() + wait_cap;
            bool restored = false;
            int wait_stalled = 0;
            for (int iter = 0; iter < kMaxDeadlinePolls; ++iter) {
                const PollStepStatus ps = advance_deadline_poll(ctx, dl, kSlotWaitPollS, wait_stalled);
                if (ps == PollStepStatus::Stopped) return stopped(true);
                if (ps == PollStepStatus::Expired) break;
                perception::FramePerception wait_fp;
                auto wcap = ctx.capture_into_perception(wait_fp);
                if (!wcap.ok()) return finalize(EatOutcome::CaptureFailed, wcap.code, EatStopReason::None, wcap.error, false, true);
                const perception::FoodPerception wst = perceive_food(ctx, wait_fp);
                const bool visible_now = is_slot_visible_on_frame(wst, wcap.value.view());
                if (visible_now) {
                    step_img = std::move(wcap.value);
                    if (++ctx.frame_seq == 0u) ctx.frame_seq = 1u;
                    step_fp.reset_for_frame(step_img.view(), ctx.frame_seq);
                    step_fp.store_food(wst);
                    cur_fp = &step_fp; st = wst; restored = true;
                    slot_visible_now = true;
                    slot_hidden_unresolved = false;
                    break;
                }
            }
            if (!restored) {
                if (config_.defer_when_slot_hidden && !force_attempt && !st.hunger_zero && res.attempts == 0) {
                    res.slot_hidden_deferred = true;
                    return finalize(EatOutcome::Deferred, ErrorCode::None, EatStopReason::None,
                                    "挥工具期间快捷食物槽短暂隐藏，暂缓本轮进食", false, attempt > 0);
                }
                if (!st.hunger_zero && !st.low_stamina_toast) {
                    // 当前帧既无零值也无低体力提示且快捷食物栏不可见：先探测是否存在右侧偏移红 0。
                    if (ctx.food != nullptr && !hooks_.inspect_food) {
                        shifted_hud = ctx.food->locate_shifted_hunger_zero(cur_fp->frame(), *ctx.mapper, /*pre_eat=*/true);
                    }
                    if (!shifted_hud.found) {
                        if (res.attempts > 0) {
                            if (any_progress) return restored_ok();
                            // 点过可见食槽后，复核帧回到亮屏空闲主 HUD 且红 0/低体力提示消失、食槽自动隐藏，
                            // 按游戏机制即代表进食已生效且体力恢复（避免动态海水噪声漏判 hud_fb 导致误报 SlotHidden）。
                            const bool recheck_dimmed =
                                last_pre_luma.valid &&
                                is_luma_grid_modal_dimmed(last_pre_luma, sample_luma_grid(cur_fp->frame()));
                            const bool recheck_idle =
                                !ctx.is_idle_hud || ctx.is_idle_hud(cur_fp->frame(), *ctx.mapper);
                            if (saw_visible_slot_before_click && !recheck_dimmed && recheck_idle) {
                                return restored_ok();
                            }
                            safe_unwind_before_circuit_break();
                            if (ctx.should_stop()) return stopped(true);
                            return finalize(
                                EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::SlotHidden,
                                "快捷食物栏不可见或按键坐标可能偏移（eat_pt=" + format_default_eat_pt() +
                                    " 复核帧未检出快捷食物栏且无低体力/零值指示" +
                                    format_slot_hud_probe(cur_fp->frame()) +
                                    "），已停止继续尝试，请检查快捷食物栏配置与坐标校准",
                                true, true);
                        }
                        // 游戏机制：体力充足时快捷食物栏自动隐藏。仅当存在权威 OCR 低体力实锤却找不到食槽时才熔断，
                        // 其余场景（如刚吃完饭食槽已自动隐藏、单帧视觉抖动等）零盲点直接判定体力充足。
                        if (is_authoritative_stamina_empty_trigger(current_scoped_eat_trigger_source())) {
                            return finalize(
                                EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::SlotHidden,
                                "快捷食物栏不可见或按键坐标可能偏移（eat_pt=" + format_default_eat_pt() +
                                    " 未检出快捷食物栏且当前帧无低体力/零值指示" +
                                    format_slot_hud_probe(cur_fp->frame()) +
                                    "），已停止盲点，请检查快捷食物栏配置与坐标校准",
                                true, true);
                        }
                        return finalize(
                            EatOutcome::NotNeeded, ErrorCode::None, EatStopReason::None,
                            "快捷食物栏未显示且当前帧无低体力/零值指示，判定当前体力充足，无需补食",
                            false, attempt > 0);
                    }
                    st.hunger_zero = true;
                    st.zero_score = shifted_hud.score;
                    had_confirmed_zero = true;
                    slot_hidden_unresolved = false;
                    ctx.emit_log("[HUD] 检测到右侧快捷栏偏移 (dx=" + std::to_string(shifted_hud.dx_px) +
                                 "px, dy=" + std::to_string(shifted_hud.dy_px) +
                                 "px)，已自适应校准补食点至 (" + std::to_string(shifted_hud.derived_eat_point.x) +
                                 "," + std::to_string(shifted_hud.derived_eat_point.y) + ")");
                } else if (config_.defer_when_slot_hidden && res.attempts > 0) {
                    if (any_progress) return restored_ok();
                    safe_unwind_before_circuit_break();
                    if (ctx.should_stop()) return stopped(true);
                    return finalize(
                        EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::SlotHidden,
                        "快捷食物栏持续不可见未能复核（eat_pt=" + format_default_eat_pt() +
                            format_slot_hud_probe(cur_fp->frame()) +
                            "），可能快捷栏未显示或按键坐标偏移，请检查快捷食物栏配置与坐标校准",
                        true, true);
                } else {
                    // 真实确认到低体力/零值但快捷栏未检出轮廓：保留亮背景容错尝试机会；若最终仍未恢复则归类 SlotHidden。
                    slot_hidden_unresolved = true;
                }
            }
        }

        // 收紧 prev_unverified 二次重按守卫：
        // 仅当未见任何恢复进展、未出现过确认弹窗、仍处于空闲主 HUD、无遮挡且快捷食槽可见时才允许重按；
        // 若 !st.hunger_zero && !st.low_stamina_toast 且已有进展或出现过确认界面，绝不再点 eat_button。
        bool allow_unverified_retry = false;
        if (prev_unverified && !any_progress && !saw_confirm_modal) {
            const bool slot_vis_now = slot_visible_now || is_slot_visible_on_frame(st, cur_fp->frame());
            const bool idle_ok = !ctx.is_idle_hud || ctx.is_idle_hud(cur_fp->frame(), *ctx.mapper);
            const bool hud_clear = is_pre_eat_hud_ready(ctx, *cur_fp, policy);
            allow_unverified_retry = slot_vis_now && idle_ok && hud_clear;
        }
        const bool need_eat =
            st.hunger_zero || st.low_stamina_toast || (force_attempt && attempt == 0) || allow_unverified_retry;
        if (!need_eat) {
            if (res.attempts == 0) {
                return finalize(EatOutcome::NotNeeded, ErrorCode::None,
                                res.food_bag_misopened ? EatStopReason::BagMisopened : EatStopReason::None,
                                res.food_bag_misopened ? "已关闭误开背包，当前体力充足" : "当前体力充足，无需补食",
                                res.food_bag_misopened, attempt > 0 || res.food_bag_misopened);
            }
            if (any_progress) return restored_ok();
            safe_unwind_before_circuit_break();
            if (ctx.should_stop()) return stopped(true);
            if (slot_hidden_unresolved && !last_click_failed && !res.food_bag_misopened) {
                return finalize(
                    EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::SlotHidden,
                    "快捷食物栏不可见或按键坐标可能偏移（eat_pt=" + format_default_eat_pt() +
                        " 未观测到生效证据" + format_slot_hud_probe(cur_fp->frame()) +
                        "），请检查快捷食物栏配置与坐标校准",
                    true, true);
            }
            return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::Unconfirmed,
                            "自动补食未观测到生效证据且不满足安全重按条件，停止二次连点并熔断", true, true);
        }
        const bool extra_empty_check =
            !hooks_.inspect_food && ctx.food != nullptr && ctx.food->has_empty_template() &&
            (!config_.defer_when_slot_hidden ||
             ((force_attempt || allow_unverified_retry) && !st.hunger_zero && !st.low_stamina_toast &&
              check_slot_visible(ctx, cur_fp->frame()))) &&
            ctx.food->match_empty_slot(cur_fp->frame(), *ctx.mapper) >= FoodVision::kEmptySlotGrayCcThreshold;
        if (((st.hunger_zero || st.low_stamina_toast) && st.food_slot_visible && !st.food_configured) || extra_empty_check) {
            const EatStopReason r = res.attempts > 0 ? EatStopReason::FoodExhausted : EatStopReason::FoodNotConfigured;
            return finalize(EatOutcome::NoFoodConfigured, ErrorCode::GuardEatBlocked, r, "快捷食物槽为空", true, true);
        }

        // 仅裁剪 food_slot 与 hunger_zero 两个小 ROI 用于反馈差分，避免 1280x720 整帧深拷贝；
        // 同时采样 16x9 亮度网格快照与相邻背景对照块，分别用于识破全屏暗幕与动态海水/镜头微晃伪反馈。
        const ImageView pre_view = cur_fp->frame();
        const PreEatLumaGrid pre_luma = sample_luma_grid(pre_view);
        last_pre_luma = pre_luma;

        // 右侧快捷栏偏移自适应（仅在默认 hunger_zero 未命中且存在低体力/强制补食请求时按需探测；
        // 正常未偏移用户完全不命中，点击点与 ROI 100% 保持原样）。
        if (!shifted_hud.found && !st.hunger_zero && (st.low_stamina_toast || force_attempt) &&
            ctx.food != nullptr && !hooks_.inspect_food) {
            shifted_hud = ctx.food->locate_shifted_hunger_zero(pre_view, *ctx.mapper, /*pre_eat=*/true);
            if (shifted_hud.found) {
                st.hunger_zero = true;
                st.zero_score = shifted_hud.score;
                had_confirmed_zero = true;
                slot_hidden_unresolved = false;
                ctx.emit_log("[HUD] 检测到右侧快捷栏偏移 (dx=" + std::to_string(shifted_hud.dx_px) +
                             "px, dy=" + std::to_string(shifted_hud.dy_px) +
                             "px)，已自适应校准补食点至 (" + std::to_string(shifted_hud.derived_eat_point.x) +
                             "," + std::to_string(shifted_hud.derived_eat_point.y) + ")");
            }
        }

        const Rect slot_roi = shifted_hud.found
                                  ? shifted_hud.slot_roi
                                  : ctx.mapper->bottom_anchored_roi("food_slot", 0).clamped(pre_view.width(), pre_view.height());
        const Rect h_raw = shifted_hud.found
                               ? shifted_hud.zero_roi
                               : ctx.mapper->bottom_anchored_roi("hunger_zero", 0).clamped(pre_view.width(), pre_view.height());
        const double sc_ref = std::max(0.25, ctx.mapper->scale());
        const Rect bg_ref_roi = Rect{
            slot_roi.x,
            std::max(0, slot_roi.y - static_cast<int>(std::lround(54.0 * sc_ref))),
            slot_roi.w,
            static_cast<int>(std::lround(40.0 * sc_ref)),
        }.clamped(pre_view.width(), pre_view.height());
        Rect hunger_inner{};
        if (h_raw.w >= 8 && h_raw.h >= 8) {
            const int px = std::max(1, (h_raw.w * 15) / 100), py = std::max(1, (h_raw.h * 15) / 100);
            hunger_inner = {h_raw.x + px, h_raw.y + py, std::max(1, h_raw.w - 2 * px), std::max(1, h_raw.h - 2 * py)};
        }
        Image before_slot, before_hunger, before_bg_ref;
        if (!hooks_.has_hud_feedback) {
            if (slot_roi.w >= 8 && slot_roi.h >= 8) before_slot = Image::from_view(pre_view.subview(slot_roi));
            if (hunger_inner.w >= 4 && hunger_inner.h >= 4) before_hunger = Image::from_view(pre_view.subview(hunger_inner));
            if (bg_ref_roi.w >= 8 && bg_ref_roi.h >= 8) before_bg_ref = Image::from_view(pre_view.subview(bg_ref_roi));
        }
        policy.prepare_touch_safely(ctx.touch);
        ctx.touch->release_all();
        if (!sleep_ok(kPreEatReleaseSettleS)) return stopped(true);

        const Point eat_pt = shifted_hud.found
                                 ? shifted_hud.derived_eat_point
                                 : ctx.mapper->bottom_anchored_point("eat_button");
        if (slot_visible_now || shifted_hud.found) {
            saw_visible_slot_before_click = true;
        }
        ++res.attempts;
        bool click_ok = ctx.touch->click_short(eat_pt.x, eat_pt.y, kEatTapHoldMs);
        if (!click_ok) {
            ctx.emit_warn("自动补食点击失败，释放残指后短暂补点一次");
            ctx.touch->release_all();
            if (!sleep_ok(kClickRetryGapS)) return stopped(true);
            click_ok = ctx.touch->click_short(eat_pt.x, eat_pt.y, kEatTapHoldMs);
        }
        if (!click_ok) {
            last_click_failed = true;
            prev_unverified = (!any_progress && !saw_confirm_modal);
            if (attempt + 1 < config_.max_eat_attempts) (void)sleep_ok(kFailedAttemptGapS);
            continue;
        }
        last_click_failed = false;

        const double settle_w = (st.hunger_zero || st.low_stamina_toast)
                                    ? config_.settle_timeout_s
                                    : std::min(config_.settle_timeout_s, kForceNoIndicatorSettleCapS);
        const double deadline = ctx.clock.now_s() + settle_w;
        bool hunger_cleared = false, hud_fb = false, bag_opened = false, first_poll = true;
        bool last_frame_modal_dimmed = false;
        int settle_stalled = 0;
        for (int iter = 0; iter < kMaxDeadlinePolls; ++iter) {
            const double step = first_poll ? std::min(config_.poll_interval_s, kFirstPollCapS) : config_.poll_interval_s;
            first_poll = false;
            const PollStepStatus ps = advance_deadline_poll(ctx, deadline, step, settle_stalled);
            if (ps == PollStepStatus::Stopped) return stopped(true);
            if (ps == PollStepStatus::Expired) break;
            perception::FramePerception after_fp;
            auto after = ctx.capture_into_perception(after_fp);
            if (!after.ok()) return finalize(EatOutcome::CaptureFailed, after.code, EatStopReason::None, after.error, false, true);

            // 必须先于食槽像素差分检测是否误开背包，防止背包 UI 伪造食槽变化。
            if (const FoodBagHit after_bag = detect_bag_open(ctx, after.value.view()); after_bag.is_any_bag_open()) {
                hunger_cleared = false; hud_fb = false; bag_opened = true;
                Image settled;
                const bool closed = close_misopened_bag(ctx, policy, after_bag, bag_guard, res, settled);
                if (ctx.should_stop()) return stopped(true);
                if (bag_backoff_.paused()) return bag_tripped(true);
                if (!closed) {
                    return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                    EatStopReason::BagCloseUnconfirmed, "误开便携餐食包未能安全关闭，触发熔断", true, true);
                }
                break;
            }
            const bool modal_dimmed = is_luma_grid_modal_dimmed(pre_luma, sample_luma_grid(after.value.view()));
            last_frame_modal_dimmed = modal_dimmed;
            perception::FoodPerception after_st = perceive_food(ctx, after_fp);
            if (shifted_hud.found && ctx.food != nullptr) {
                const double z_sc = ctx.food->match_hunger_zero_in_roi(
                    after.value.view(), *ctx.mapper, shifted_hud.zero_roi, nullptr, /*pre_eat=*/true);
                after_st.hunger_zero = (z_sc >= FoodVision::kZeroMaskCcThreshold);
                after_st.zero_score = z_sc;
            }
            if (st.hunger_zero && !after_st.hunger_zero && !modal_dimmed) {
                hunger_cleared = true;
                any_progress = true;
            }
            if (!hud_fb && !modal_dimmed) {
                bool chg = hooks_.has_hud_feedback ? hooks_.has_hud_feedback(pre_view, after.value.view(), *ctx.mapper) : false;
                if (!hooks_.has_hud_feedback && after.value.width() == pre_view.width() && after.value.height() == pre_view.height()) {
                    const ImageView av = after.value.view();
                    const double bg_noise =
                        !before_bg_ref.empty()
                            ? region_mean_diff(before_bg_ref.view(), av.subview(bg_ref_roi),
                                               {0, 0, bg_ref_roi.w, bg_ref_roi.h})
                            : 0.0;
                    if (!before_slot.empty()) {
                        if (bg_noise >= 3.5) {
                            // 动态海水/镜头微晃背景：仅比对高不透明度食槽内核（内缩 22% 避开外圈透明海水），
                            // 且要求核心像素变化显著超越相邻背景波动，杜绝海水波纹伪造 hud_fb=true。
                            const int ins_x = std::max(2, slot_roi.w * 22 / 100);
                            const int ins_y = std::max(2, slot_roi.h * 22 / 100);
                            const Rect core{ins_x, ins_y,
                                            std::max(4, slot_roi.w - 2 * ins_x),
                                            std::max(4, slot_roi.h - 2 * ins_y)};
                            chg = region_diff_exceeds(
                                before_slot.view(), av.subview(slot_roi), core, /*circle_mask=*/true,
                                32, std::max(10.0, bg_noise * 1.8 + 8.0), 0.12, 45);
                        } else {
                            chg = region_diff_exceeds(
                                before_slot.view(), av.subview(slot_roi),
                                {0, 0, slot_roi.w, slot_roi.h}, true, 24, 6.0, 0.025, 24);
                        }
                    }
                    if (!chg && !before_hunger.empty() && bg_noise < 3.5) {
                        chg = region_diff_exceeds(before_hunger.view(), av.subview(hunger_inner),
                                                  {0, 0, hunger_inner.w, hunger_inner.h}, false, 28, 6.0, 0.020, 12);
                    }
                }
                if (chg || (after_st.food_slot_visible && !after_st.food_configured)) { hud_fb = true; any_progress = true; }
            }

            // 任何即将返回 AteRestored 的路径必须先执行至少一次弹窗核查，彻底封堵弹窗盖住「0」时跳过 OCR 的漏洞；
            // 亮屏且 HUD 未被遮挡时复用同帧单小 ROI（overeat_choice）快退（省回 ~1.5–2.0s 全屏 OCR 阻塞），
            // 暗幕或非空闲 HUD 仍跑完整 4 ROI 严防奇异弹窗位置。
            const bool zero_vanished = st.hunger_zero && !after_st.hunger_zero;
            const bool ready_to_restore =
                !after_st.hunger_zero && !after_st.low_stamina_toast && (hunger_cleared || hud_fb);
            const bool hud_occluded =
                ctx.is_idle_hud && !ctx.is_idle_hud(after.value.view(), *ctx.mapper) &&
                !(!modal_dimmed && is_bright_world_hud_only_rod_hidden(after.value.view()));
            // 兜底弹窗 OCR 周期按时间不变量（~0.90s）随 poll_interval_s 伸缩：
            // 默认 0.45s 时 stride=2 与历史 (iter%2==1) 完全等价；鱼塘 0.15s 快轮询时 stride=6 保持 0.90s 周期免 3x OCR 开销。
            const int periodic_ocr_stride =
                std::max(2, static_cast<int>(std::lround(0.90 / std::max(0.05, config_.poll_interval_s))));
            const bool periodic_modal_poll =
                (iter > 0) && ((iter % periodic_ocr_stride) == (periodic_ocr_stride - 1));
            const bool need_modal_ocr =
                ready_to_restore || zero_vanished || modal_dimmed || hud_occluded || !st.hunger_zero || periodic_modal_poll;
            const bool post_fast_small_roi = !modal_dimmed && !hud_occluded;
            if (need_modal_ocr) {
                const auto mir = try_confirm_miracle_modal_checked(ctx, after_fp, policy, post_fast_small_roi);
                if (ctx.should_stop()) return stopped(true);
                if (mir == EatModalActionStatus::DismissedVerified) {
                    saw_confirm_modal = true;
                    hud_fb = true;
                    any_progress = true;
                    continue;
                }
                if (mir == EatModalActionStatus::StillOpenFailed) {
                    return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                    EatStopReason::StateBlocked, "奇迹料理确认弹窗未能关闭，触发熔断", true, true);
                }

                const auto ov = dismiss_overeat_confirm_checked(ctx, after_fp, policy, post_fast_small_roi);
                if (ctx.should_stop()) return stopped(true);
                if (ov == EatModalActionStatus::DismissedVerified) {
                    saw_confirm_modal = true;
                    return overeat_ok();
                }
                if (ov == EatModalActionStatus::StillOpenFailed) {
                    return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                    EatStopReason::StateBlocked, "过饱确认弹窗多次尝试仍未关闭，触发熔断", true, true);
                }
            }
            if (ready_to_restore && !modal_dimmed) {
                return restored_ok();
            }
        }
        if (bag_opened) {
            prev_unverified = (!any_progress && !saw_confirm_modal);
            continue;
        }
        if (hunger_cleared || hud_fb) {
            const double fade_dl = ctx.clock.now_s() + kToastFadeWaitS;
            bool hunger_still_zero = st.hunger_zero && !hunger_cleared;
            bool toast_still_visible = st.low_stamina_toast;
            bool fade_bag_opened = false;
            bool fade_verified_clean = false;
            int fade_stalled = 0;
            for (int iter = 0; iter < kMaxDeadlinePolls; ++iter) {
                const PollStepStatus ps = advance_deadline_poll(ctx, fade_dl, 0.30, fade_stalled);
                if (ps == PollStepStatus::Stopped) return stopped(true);
                if (ps == PollStepStatus::Expired) break;
                perception::FramePerception fade_fp;
                if (auto after2 = ctx.capture_into_perception(fade_fp); after2.ok()) {
                    if (const FoodBagHit fbag = detect_bag_open(ctx, after2.value.view()); fbag.is_any_bag_open()) {
                        fade_bag_opened = true;
                        Image settled;
                        const bool closed = close_misopened_bag(ctx, policy, fbag, bag_guard, res, settled);
                        if (ctx.should_stop()) return stopped(true);
                        if (bag_backoff_.paused()) return bag_tripped(true);
                        if (!closed) {
                            return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                            EatStopReason::BagCloseUnconfirmed, "进食后迟到误开背包未能关闭，触发熔断", true, true);
                        }
                        break;
                    }
                    const bool fade_dimmed = is_luma_grid_modal_dimmed(pre_luma, sample_luma_grid(after2.value.view()));
                    const bool fade_hud_occluded =
                        ctx.is_idle_hud && !ctx.is_idle_hud(after2.value.view(), *ctx.mapper) &&
                        !(!fade_dimmed && is_bright_world_hud_only_rod_hidden(after2.value.view()));
                    const bool fade_fast_small_roi = !fade_dimmed && !fade_hud_occluded;
                    const auto fmir = try_confirm_miracle_modal_checked(ctx, fade_fp, policy, fade_fast_small_roi);
                    if (ctx.should_stop()) return stopped(true);
                    if (fmir == EatModalActionStatus::DismissedVerified) {
                        saw_confirm_modal = true;
                        any_progress = true;
                        continue;
                    }
                    if (fmir == EatModalActionStatus::StillOpenFailed) {
                        return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                        EatStopReason::StateBlocked, "进食后迟到奇迹料理弹窗未能关闭，触发熔断", true, true);
                    }
                    const auto fov = dismiss_overeat_confirm_checked(ctx, fade_fp, policy, fade_fast_small_roi);
                    if (ctx.should_stop()) return stopped(true);
                    if (fov == EatModalActionStatus::DismissedVerified) {
                        saw_confirm_modal = true;
                        return overeat_ok();
                    }
                    if (fov == EatModalActionStatus::StillOpenFailed) {
                        return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                        EatStopReason::StateBlocked, "进食后迟到过饱弹窗未能关闭，触发熔断", true, true);
                    }
                    perception::FoodPerception st2 = perceive_food(ctx, fade_fp);
                    if (shifted_hud.found && ctx.food != nullptr) {
                        const double z2 = ctx.food->match_hunger_zero_in_roi(
                            after2.value.view(), *ctx.mapper, shifted_hud.zero_roi, nullptr, /*pre_eat=*/true);
                        st2.hunger_zero = (z2 >= FoodVision::kZeroMaskCcThreshold);
                    }
                    hunger_still_zero = st2.hunger_zero;
                    toast_still_visible = st2.low_stamina_toast;
                    fade_verified_clean = !fade_dimmed;
                    if (!st2.hunger_zero && !st2.low_stamina_toast && !fade_dimmed) break;
                }
            }
            if (fade_bag_opened) {
                prev_unverified = (!any_progress && !saw_confirm_modal);
                continue;
            }
            // 严禁在未确认 hunger_cleared 且顶部「没有力气」提示仍滞留时无条件假报 AteRestored！
            if ((hunger_cleared || (!hunger_still_zero && !toast_still_visible && (saw_confirm_modal || hud_fb))) &&
                !last_frame_modal_dimmed) {
                // 若 fade 环因窗口到期未采样过干净帧，补采 1 帧完成终态背包/弹窗核查再返回 AteRestored。
                if (!fade_verified_clean) {
                    perception::FramePerception final_fp;
                    if (auto fcap = ctx.capture_into_perception(final_fp); fcap.ok()) {
                        if (const FoodBagHit fbag = detect_bag_open(ctx, fcap.value.view()); fbag.is_any_bag_open()) {
                            Image settled;
                            (void)close_misopened_bag(ctx, policy, fbag, bag_guard, res, settled);
                            if (ctx.should_stop()) return stopped(true);
                            if (bag_backoff_.paused()) return bag_tripped(true);
                            prev_unverified = false;
                            continue;
                        }
                        if (try_confirm_miracle_modal_checked(ctx, final_fp, policy) ==
                            EatModalActionStatus::StillOpenFailed) {
                            return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                            EatStopReason::StateBlocked, "终态核查奇迹料理弹窗未能关闭，触发熔断", true, true);
                        }
                        const auto fov = dismiss_overeat_confirm_checked(ctx, final_fp, policy);
                        if (fov == EatModalActionStatus::DismissedVerified) return overeat_ok();
                        if (fov == EatModalActionStatus::StillOpenFailed) {
                            return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked,
                                            EatStopReason::StateBlocked, "终态核查过饱弹窗未能关闭，触发熔断", true, true);
                        }
                    }
                }
                return restored_ok();
            }
        }
        prev_unverified = (!any_progress && !saw_confirm_modal);
    }

    safe_unwind_before_circuit_break();
    if (ctx.should_stop()) return stopped(true);
    if (slot_hidden_unresolved && !last_click_failed && !res.food_bag_misopened) {
        const Point ep = ctx.mapper->bottom_anchored_point("eat_button");
        const ImageView diag_fv =
            !last_unwind_frame.empty() ? last_unwind_frame.view() : initial_fp->frame();
        return finalize(
            EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, EatStopReason::SlotHidden,
            "确认低体力/零值但快捷食物栏始终不可见（eat_pt=(" + std::to_string(ep.x) + "," +
                std::to_string(ep.y) + ")" + format_slot_hud_probe(diag_fv) +
                "），可能快捷栏未显示或按键坐标偏移，请检查快捷食物栏配置与坐标校准",
            true, true);
    }
    const EatStopReason final_reason =
        last_click_failed ? EatStopReason::ClickFailed
                          : (res.food_bag_misopened ? EatStopReason::BagMisopened : EatStopReason::Unconfirmed);
    return finalize(EatOutcome::CircuitBroken, ErrorCode::GuardEatBlocked, final_reason,
                    last_click_failed ? "连续点击进食按钮均注入失败，触发熔断"
                                      : "连续尝试吃食达到上限仍未恢复体力，触发熔断",
                    true, true);
}

} // namespace petit::services
