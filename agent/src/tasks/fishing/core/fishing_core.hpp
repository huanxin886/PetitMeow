#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/network_recovery.hpp"
#include "petit/pond.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"
#include "../../task_internal.hpp"
#include "fishing_metrics.hpp"

namespace petit::fishing_core {

// S4 单一执行者停止保护：任意转镜/等待阶段命中 ctx.should_stop() 立即全触点释放并锁止，退出作用域自动解绑。
struct ScopedStickStopProbe {
    VirtualJoystick& stick;
    ScopedStickStopProbe(VirtualJoystick& stick_ref, const TaskContext& task_ctx) : stick(stick_ref) {
        stick.set_external_stop_probe([&task_ctx]() { return task_ctx.should_stop(); });
    }
    ScopedStickStopProbe(const ScopedStickStopProbe&) = delete;
    ScopedStickStopProbe& operator=(const ScopedStickStopProbe&) = delete;
    ~ScopedStickStopProbe() noexcept { stick.set_external_stop_probe({}); }
};

// 作用域退出时统一抬起虚拟摇杆触点（支持指定释放原因），消除各钓鱼任务重复局部 RAII 守卫。
struct ScopedStickReleaseGuard {
    VirtualJoystick& stick;
    TouchReleaseReason reason = TouchReleaseReason::NormalHold;
    explicit ScopedStickReleaseGuard(VirtualJoystick& stick_ref,
                                     TouchReleaseReason release_reason = TouchReleaseReason::NormalHold)
        : stick(stick_ref), reason(release_reason) {}
    ScopedStickReleaseGuard(const ScopedStickReleaseGuard&) = delete;
    ScopedStickReleaseGuard& operator=(const ScopedStickReleaseGuard&) = delete;
    ~ScopedStickReleaseGuard() noexcept { stick.release_all(reason); }
};

struct PatrolSessionStats {
    std::string task, mode, session_id;
    double session_start_s = 0.0;
    int escaped = 0, bite_timeouts = 0, reel_timeouts = 0;
    int timeouts() const { return bite_timeouts + reel_timeouts; }
};

enum class CastReelOutcome { Caught, Escaped, Miss, CastRejected, StaminaExhausted, Stopped, CaptureFailed };
enum class PatrolNetAction { Ok, Recovered, Abort };

// 30Hz 等咬钩单帧评估结果：纯黄钩气泡图标主检测 + 按需空闲 HUD 校验（音频初报可辅助放宽同帧图标门槛）。
struct BiteFrameEval {
    std::optional<BiteHit> bite_hit;
    double detect_ms = 0.0;
    bool idle_checked = false, idle_now = false, bite_by_audio = false, bite_by_icon = false;
    bool got_bite() const noexcept { return bite_by_audio || bite_by_icon; }
};

// 30Hz 等咬钩单帧命中确认结果：区分严格视觉瞬发命中与音频放宽阈值边缘命中。
struct WaitBiteHitDecision {
    bool confirmed = false;
    bool by_audio = false;
    bool by_icon = false;
    bool pending_audio_relax = false;
};

// 音频放宽咬钩阈值双帧确认守卫（Shift Left 纯函数）：
// - 满足严格视觉阈值（cc>=strict.cc && sq>=strict.sq）时单帧零延迟即刻命中并清零放宽连击；
// - 音频咬钩叠加中高置信放宽分（默认 cc>=0.75 && sq>=0.67，即距离严格阈值 <= min(0.03, relax/2)）
//   也保持单帧零延迟即刻确认，避免夜间/水面反光下强黄钩白白增加 1 帧提竿延迟；
// - 仅靠音频深放宽低边缘分（如 0.72..0.749）命中时，须连续 2 帧确认防轻啄误提竿。
[[nodiscard]] inline WaitBiteHitDecision confirm_wait_bite_hit(
    const std::optional<BiteHit>& hit,
    const BiteDetectThresholds& strict_thr,
    bool bite_by_audio_raw,
    int& audio_relaxed_streak) noexcept {
    WaitBiteHitDecision dec{};
    if (!hit.has_value()) {
        audio_relaxed_streak = 0;
        return dec;
    }
    const bool meets_strict =
        (hit->cc_score >= strict_thr.cc_threshold) && (hit->sq_score >= strict_thr.sq_threshold);
    if (meets_strict) {
        audio_relaxed_streak = 0;
        dec.confirmed = true;
        dec.by_audio = bite_by_audio_raw;
        dec.by_icon = !bite_by_audio_raw;
        return dec;
    }
    if (bite_by_audio_raw) {
        const double fast_margin = std::min(0.03, std::max(0.0, strict_thr.audio_relax_margin * 0.5));
        const double audio_fast_cc = std::max(0.50, strict_thr.cc_threshold - fast_margin);
        const double audio_fast_sq = std::max(0.45, strict_thr.sq_threshold - fast_margin);
        if (hit->cc_score >= audio_fast_cc && hit->sq_score >= audio_fast_sq) {
            audio_relaxed_streak = 0;
            dec.confirmed = true;
            dec.by_audio = true;
            return dec;
        }
        ++audio_relaxed_streak;
        if (audio_relaxed_streak >= 2) {
            dec.confirmed = true;
            dec.by_audio = true;
            return dec;
        }
        dec.pending_audio_relax = true;
        return dec;
    }
    audio_relaxed_streak = 0;
    return dec;
}

// ---- 会话指标与总结公共工具 ----
detail::FishSessionEndMetric make_patrol_session_end_metric(const PatrolFishingResult& res, const PatrolSessionStats& stats);
detail::FishSessionEndMetric make_fixed_session_end_metric(const FixedFishingResult& res, int radiant_catches);
void append_patrol_result_summary(PatrolFishingResult& res, std::string_view radiant_prefix = "【焕彩】×");
void append_fixed_result_summary(FixedFishingResult& res, int radiant_catches);

// 巡逻钓鱼会话收尾通用路径（海岸/河流/街市共享）：松杆、拼装摘要、打印漏斗统计、判定最终状态并收口 metric guard。
void finalize_patrol_session(TaskContext& ctx, VirtualJoystick& stick, PatrolFishingResult& res,
                             detail::FishSessionMetricGuard& session_guard, bool session_interrupted,
                             bool network_fatal_triggered, std::string_view default_timeout_msg,
                             const std::string& funnel_summary_cn = {});

// 结算确认上鱼后统一递增计数、记入收获图鉴并在焕彩时落盘留证，返回带【焕彩】/（新图鉴！）后缀的展示名。
std::string apply_settled_catch_record(TaskContext& ctx, bool ocr_catch_name, const RadiantScreenshotConfig& rcfg,
                                       const ReelResult& rr, const detail::SettleReelResult& settled,
                                       std::string_view mode_tag, int& total_catches, int& new_catches,
                                       int& radiant_catches, std::map<std::string, int>& harvest_counts,
                                       std::optional<std::string>* out_recorded_name = nullptr);

void save_settled_radiant_screenshot(TaskContext& ctx, const RadiantScreenshotConfig& rcfg, const ReelResult& rr,
                                     const detail::SettleReelResult& settled,
                                     const std::optional<std::string>& fish_name, std::string_view mode_tag);

void emit_settled_fish_catch_metric(TaskContext& ctx, std::string_view task, std::string_view mode,
                                    std::string_view session_id, const detail::SettleReelResult& settled,
                                    const std::optional<std::string>& fish_name, bool is_gold_shadow,
                                    int casts, int catches, int red_events, int eats, int escaped,
                                    int bite_timeouts, int reel_timeouts, int timeouts, double duration_s);

void emit_wait_bite_metric(TaskContext& ctx, double gate_ms, double bite_cc,
                           double fps, bool gate_triggered, bool safety_refine);
void emit_reel_metric(TaskContext& ctx, bool locked, int roi_px, bool has_red, double fps);
double resolve_patrol_effective_minutes(const PatrolFishingConfig& cfg) noexcept;

// ---- 通用 HUD / OCR / 断网 / 体力 / 背包 / 收竿辅助 ----
std::vector<std::string> ocr_texts(TaskContext& ctx, const ImageView& frame, const Rect& roi);
bool is_idle_hud(TaskContext& ctx, const ImageView& frame);
bool retract_cast_and_wait(TaskContext& ctx, int max_attempts = 3);
bool is_non_choice_dialogue(const DialogueDetector* dlg, const ImageView& frame, const CoordMapper& mapper);

double score_catch_toast_frame(const ImageView& fv,
                               const CoordMapper& mapper,
                               const ReelTuningProfile* reel_prof = nullptr);
bool is_new_catch_toast_pop_in(double cur_score,
                               const ImageView& cur_crop,
                               double base_score,
                               const ImageView& base_crop,
                               const ReelTuningProfile* reel_prof = nullptr);
bool has_explicit_catch_verb_texts(const std::vector<std::string>& texts);
bool has_new_catch_dialogue_evidence(const std::vector<std::string>& texts);

PatrolNetAction apply_patrol_network_result(const NetworkRecoveryResult& nr, PatrolFishingResult& res,
                                            bool& session_interrupted, bool& network_fatal_triggered);
bool has_no_stamina_toast(TaskContext& ctx, const ImageView& fv, bool allow_ocr = true);
// 轻量 <0.05ms 中心提示胶囊视觉门控：仅当 center_toast ROI 内出现深炭色横条 + 内部亮白文字像素时放行 OCR。
bool has_center_toast_pill(const ImageView& fv, const CoordMapper& mapper) noexcept;
// 优先命中当前线程绑定的同帧 ScopedFramePerception OCR 缓存，避免同帧重复调用 PP-OCRv6。
std::vector<std::string> ocr_center_toast_cached(TaskContext& ctx, const ImageView& fv);
bool check_bag_full(TaskContext& ctx, const ImageView& fv,
                    double* io_last_ocr_t = nullptr, double min_interval_s = 0.0);
bool ensure_patrol_stamina_ok(TaskContext& ctx, VirtualJoystick& stick, const ImageView& fv,
                              bool auto_eat, int& eat_attempts, bool* out_ate = nullptr,
                              bool auto_refill_food_bag = false);

// 钓获后按日程尝试自动领取足迹奖励；返回 false 仅表示触发领奖但未能确认返回主世界 HUD（应安全停机）。
bool claim_footprints_after_catch(TaskContext& ctx, detail::HudFootprintsClaimState& fp_state,
                                  int& out_footprints_claimed, bool* out_triggered = nullptr);

BiteFrameEval evaluate_bite_frame(TaskContext& ctx,
                                  const ImageView& fv,
                                  std::optional<Point> bobber_hint = std::nullopt,
                                  const BiteDetectThresholds* thresholds = nullptr);

// 30Hz 等咬钩统一轮询配置与结果（定点/巡逻/鱼塘共享）。
enum class WaitBiteOutcome {
    Bite, EarlyDialogue, CastCancelled, CastRejected,
    StaminaExhausted, Timeout, DurationExpired, Stopped, CaptureFailed,
};
struct WaitBiteOptions {
    double timeout_s = 12.0, deadline_s = 1e18, cancel_grace_s = 1.8;
    std::optional<Point> bobber_hint;
    bool strict_pond_result = false, check_stamina_hot = false, emit_metrics_and_shots = false;
    bool use_knock_audio = false;
    bool fast_bite = false;
    bool retract_with_wait_on_knock_silence = false;
    // <=0 时沿用默认 kKnockSilenceSeconds (7.5s)；鱼塘高速档可配置为实测安全下界（如 5.9s）。
    double knock_silence_timeout_s = 0.0;
    double calm_baseline_delay_s = 0.20;
    bool calm_baseline_delay_explicit = false;
    int cast_number = 0;
    // #1518 可选安全帧被动观察回调（例如鱼塘白名单拜访申请检查）；返回 true 表示已点击，需跳过本帧重新抓帧。
    std::function<bool(const ImageView&)> passive_frame_poll;
};
struct WaitBiteResult {
    WaitBiteOutcome outcome = WaitBiteOutcome::Timeout;
    double wait_s = 0.0;
    bool bite_by_audio = false;
    double bite_cc = 0.0;
    Image early_frame, stamina_frame, calm_button_baseline;
    std::string bite_perf_log;
    std::string error_msg;
};

// 便携餐食包 4x6 右侧食物网格布局与自动补食（1280x720 实测锚点，纯只读判定 + 硬安全护栏）：
// 仅在 FoodVision::detect_food_bag_open() 确认 FoodBagKind::PortableFoodBag（游戏自动过滤为 100% 可食用食物）后操作。
inline constexpr int kPortableFoodGridCols = 4;
inline constexpr int kPortableFoodGridRows = 6;

Point portable_food_bag_cell_center(const CoordMapper& mapper, int col, int row) noexcept;
bool is_portable_food_cell_occupied(const ImageView& frame, const CoordMapper& mapper, int col, int row) noexcept;
bool is_portable_food_cell_equipped(const ImageView& frame, const CoordMapper& mapper, int col, int row) noexcept;
// 按逆序扫描 4x6 网格，优先装备基础水果/普通食物并保留高稀有度料理，返回最多 max_equip 个未装备食物格中心。
std::vector<Point> select_portable_food_cells_to_equip(const ImageView& frame,
                                                       const CoordMapper& mapper,
                                                       int max_equip = 3);
// 当快捷食物槽为空（EatOutcome::NoFoodConfigured）时自动打开背包 -> 便携餐食包 -> 装备最多 max_equip 种食物 -> 关闭回主世界。
bool try_refill_portable_food_bag(TaskContext& ctx, VirtualJoystick* stick = nullptr, int max_equip = 3);

// 安全补食并自动处理“未持竿导致主界面预检受阻”的单次重装竿补试与空槽自动便携餐食包补食（定点/巡逻/鱼塘共享）。
AutoEatResult run_safe_eat_with_rod_retry(TaskContext& ctx, const AutoEatConfig& ecfg, bool force_attempt,
                                          int& io_eat_attempts, bool& out_pre_blocked,
                                          double pre_eat_timeout_s = 2.6, double pre_eat_settle_s = 0.12,
                                          const std::function<bool(const ImageView&)>& retry_frame_ok = {});

// 定点钓鱼补食回退封装：收竿/补装竿、受阻重试、NotNeeded 强补、诊断码与熔断计数统一收口。
std::optional<FishingStopReason> run_fixed_fallback_eat(TaskContext& ctx, const FixedFishingConfig& cfg,
                                                        bool force, const ImageView& ref_frame,
                                                        int& consecutive_eat_failures, int& total_eat_attempts,
                                                        detail::EatDiagnostics& eat_diag, std::string& out_message);

WaitBiteResult wait_for_bite_30hz(TaskContext& ctx, const WaitBiteOptions& opts, double& last_call_check_t);

// 统一等咬钩 -> 自动控线收竿 -> 结算入账桥接（供海岸/河流/街市/鱼塘复用）。
CastReelOutcome run_one_bite_and_reel(TaskContext& ctx, const PatrolFishingConfig& cfg, IlluminantCache& illum_cache,
                                      PatrolFishingResult& out, double& last_call_check_t,
                                      Image* out_stamina_frame = nullptr, double deadline_s = 1e18,
                                      std::optional<Point> bobber_hint = std::nullopt,
                                      PatrolSessionStats* session_stats = nullptr, bool is_gold_shadow = false,
                                      bool strict_pond_result = false, bool already_bitten = false,
                                      bool allow_visual_toast_fallback = false, double max_post_wait_s = 1.20,
                                      bool fast_bite = false,
                                      const ImageView& pre_calm_button_baseline = {},
                                      std::function<bool(const ImageView&)> passive_frame_poll = {},
                                      double knock_silence_timeout_s = 0.0,
                                      NetworkReconnectGuard* net_guard = nullptr);

} // namespace petit::fishing_core
