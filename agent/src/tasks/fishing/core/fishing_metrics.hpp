#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../task_internal.hpp"

namespace petit {
class HarvestCatalog;
struct PierObstacleState;
struct CoastalSceneSegment;
} // namespace petit

namespace petit::detail {

// 连续绕码头失败判定窗口：一对失败必须反映每次绕行后的码头状态，而非尝试前的旧状态。
class DockTrapFailureWindow {
public:
    bool record_failed_bypass(const PierObstacleState* post_failure, double observed_s);
    void reset() { last_failure_s_.reset(); }

private:
    std::optional<double> last_failure_s_;
};

// 独立于海岸分割模型的强陆地启动证据判据。
bool has_classic_startup_inland_evidence(const CoastalSceneSegment& classic_scene);

inline const char* fishing_stop_reason_cn(FishingStopReason reason) {
    switch (reason) {
    case FishingStopReason::CompletedMaxCasts: return "已达目标次数";
    case FishingStopReason::CustomTargetCatchesReached: return "已达自定义钓获条数";
    case FishingStopReason::CustomDurationReached: return "已达自定义最长时长";
    case FishingStopReason::InvalidCustomStop: return "自定义停止条件未设置有效阈值";
    case FishingStopReason::Stopped: return "已手动停止";
    case FishingStopReason::BagFullOrToolBroken: return "背包已满或工具损坏";
    case FishingStopReason::OutOfStaminaNoFood: return "体力耗尽且无食物";
    case FishingStopReason::EatCircuitBroken: return "补食失败触发熔断";
    case FishingStopReason::RejectCastSpot: return "当前位置无法钓鱼";
    case FishingStopReason::CaptureFailed: return "截屏失败";
    case FishingStopReason::LoopLimitReached: return "达到安全循环上限";
    case FishingStopReason::NetworkFatal: return "网络断线重连失败";
    default: return "已结束";
    }
}

// 闭环浮标瞄准抛竿（供定点/海岸/河流/街市钓鱼复用）。
void ensure_rod_equipped(TaskContext& ctx, const ImageView& frame);
// 确保钓竿已收起（空手）。举竿时角色无法移动，巡海走路前必须先调用。
// 返回 true 表示已确认脱手。
bool stow_rod_if_equipped(TaskContext& ctx, const ImageView& frame);
// 重置进程内 v037 会话级瞄准增益先验（防止双排六池与正常白线鱼塘跨任务状态污染）。
void reset_v037_session_gain_prior() noexcept;

// 扩展断线提示 ROI：并集原 center_toast 与 TopCenter(-400, 95, 800, 360)（720p 下 y=95..455），
// 兼容 16:10 平板（如小米平板 6 Max 1152x720）居中偏下横幅防底边裁切。
inline Rect line_snap_roi(const CoordMapper& mapper) {
    const Rect primary = mapper.roi("center_toast");
    const Rect ext = mapper.map_roi(RoiSpec{Anchor::TopCenter, -400.0, 95.0, 800.0, 360.0});
    if (primary.empty()) return ext;
    if (ext.empty()) return primary;
    const int x0 = std::min(primary.x, ext.x);
    const int y0 = std::min(primary.y, ext.y);
    const int x1 = std::max(primary.right(), ext.right());
    const int y1 = std::max(primary.bottom(), ext.bottom());
    return Rect{x0, y0, x1 - x0, y1 - y0}.clamped(mapper.frame_width(), mapper.frame_height());
}

// 直接在给定帧或扩展 center_toast 裁剪区核查中央「鱼线断了/鱼跑了/挣脱」提示，避免 sleep 期间提示淡出漏检（Issue #3 / #16）。
// 扩展 ROI 为原 center_toast 的严格超集，单帧仅执行 1 次 OCR，严禁空结果二次重扫。
inline bool is_line_snap_in_frame(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const Rect expanded = line_snap_roi(*ctx.mapper);
    const bool is_cropped = (fv.width() < ctx.mapper->frame_width() || fv.height() < ctx.mapper->frame_height());
    const Rect scan_roi = is_cropped ? Rect{0, 0, fv.width(), fv.height()}
                                     : expanded.clamped(fv.width(), fv.height());
    std::vector<std::string> texts;
    for (const auto& h : ocr_roi(ctx, fv, scan_roi)) {
        if (!h.text.empty()) texts.push_back(h.text);
    }
    return is_line_snap_texts(texts);
}

// 批量扫描收竿过渡裁剪帧（pre_idle / idle_streak==1 / end_frame），任一帧命中扩展断线词即返回 true。
inline bool is_line_snap_in_frames(TaskContext& ctx, const std::vector<Image>& frames) {
    if (!ctx.ocr || !ctx.mapper || frames.empty()) return false;
    for (const auto& f : frames) {
        if (!f.empty() && is_line_snap_in_frame(ctx, f.view())) {
            return true;
        }
    }
    return false;
}

// 左侧渔获提示暗底白字零 OCR 视觉打分（供 run_reel_loop 与 settle_reel_outcome 共享）。
double score_catch_toast_visual(const ImageView& fv, const CoordMapper& mapper);

// 统一收竿结算器（Issue #16）：收口全部 5+2 条钓鱼链路，废除空证默认上鱼（Opt-Out）与断线误记「未知渔获」。
enum class SettledReelOutcome {
    Caught,
    Escaped,
    Stopped,
};

struct SettleReelOptions {
    bool ocr_catch_name = true;
    bool radiant_screenshot = false;
    bool strict_pond_result = false;
    bool allow_visual_toast_fallback = false;
    bool dismiss_new_catch_dialogue = true;
    int max_dialogue_dismiss_clicks = 6;
    double dialogue_dismiss_sleep_s = 0.40;
    double max_post_wait_s = 1.20;
    double post_wait_poll_s = 0.15;
    double deadline_s = 1e18;
    std::function<bool()> can_continue;
    // 可选只读物种目录（nullptr 时按需从 ctx.resolver 懒加载进程缓存，用于拒绝非水生/昆虫误采）。
    const HarvestCatalog* harvest_catalog = nullptr;
};

// 按 ResourceResolver 解析并缓存进程级只读 HarvestCatalog（首次加载后 O(1) 复用，线程安全）。
std::shared_ptr<const HarvestCatalog> resolve_fishing_harvest_catalog(const ResourceResolver* resolver);

struct SettleReelResult {
    SettledReelOutcome outcome = SettledReelOutcome::Escaped;
    bool is_new_catch = false;
    bool is_radiant = false;
    bool confirmed_by_line_snap_ocr = false;
    bool confirmed_by_visual_toast = false;
    std::optional<std::string> fish_name;
    Image radiant_live_frame;
};

SettleReelResult settle_reel_outcome(TaskContext& ctx,
                                     const ReelResult& rr,
                                     const SettleReelOptions& opts);

// 离线无阻塞结算入口（供后台异步渔获 OCR 线程调用）：仅扫描 rr 中已截好的裁剪帧，绝不触发实时抓帧或 sleep。
SettleReelResult settle_reel_outcome_offline_ocr(TaskContext& ctx,
                                                 const ReelResult& rr,
                                                 const SettleReelOptions& opts);

struct AimCastResult {
    bool cast_released = false;
    bool hit_fish = false;
    bool clamped = false;
    bool cancelled = false;
    bool competitor_aborted = false;
    Point final_bobber{};
};

bool two_frame_competitor_check(TaskContext& ctx,
                                const ImageView& frame1,
                                const ImageView& canal_small,
                                double interval_s,
                                std::optional<Point> self_bobber = std::nullopt);

AimCastResult aim_and_cast_reticle(TaskContext& ctx,
                                   Point target_xy,
                                   double fallback_hold_s,
                                   double timeout_s,
                                   bool strict_hit,
                                   bool cancel_down,
                                   OceanSide coast_side = OceanSide::None,
                                   bool guard_competitor = false,
                                   const ImageView& canal_mask_small = {});

// ---- 结构化钓鱼鱼获统计事件（@@PETIT:METRIC@@，供 Android FishingStatsStore 实时入账） ----

inline std::string make_fishing_session_id(std::string_view mode) {
    static std::atomic<std::uint64_t> g_seq{1};
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    return std::string(mode) + "_" + std::to_string(now_ms) + "_" + std::to_string(seq);
}

struct FishSessionStrategyMeta {
    std::string target_quality;  // "all" | "gold_priority" | "gold_only"
    std::string patrol_strategy; // "white_line" | "white_line_legacy" | "water_edge" | "inner_bank"
    std::string cast_strategy;   // "v034_classic" | "mobile_refined" | "center_recheck" | "flick_cast" | "v037_fast_precise" | "v040_adaptive" | "predictive_flick" | "adaptive_flick" | "independent_reticle"
    std::string line_model;      // "v4" | "v6" | "v7" | "cv" | "v4_fallback_v7" | "v6_fallback_v7"

    bool empty() const noexcept {
        return target_quality.empty() && patrol_strategy.empty() &&
               cast_strategy.empty() && line_model.empty();
    }
};

inline std::string cast_strategy_wire_name(CastStrategy strategy) {
    switch (strategy) {
    case CastStrategy::V034Classic:
        return "v034_classic";
    case CastStrategy::MobileRefined:
        return "mobile_refined";
    case CastStrategy::CenterRecheck:
        return "center_recheck";
    case CastStrategy::FlickCast:
        return "flick_cast";
    case CastStrategy::V037FastPrecise:
        return "v037_fast_precise";
    case CastStrategy::V040Adaptive:
        return "v040_adaptive";
    case CastStrategy::AdaptiveFlick:
        return "adaptive_flick";
    case CastStrategy::IndependentReticle:
        return "independent_reticle";
    }
    return {};
}

inline std::string format_effective_line_model(std::string_view requested,
                                               std::string_view active,
                                               bool has_ai,
                                               bool fell_back) {
    if (!has_ai) {
        return "cv";
    }
    if (fell_back && !requested.empty() && !active.empty() && requested != active) {
        return std::string(requested) + "_fallback_" + std::string(active);
    }
    if (!active.empty()) {
        return std::string(active);
    }
    if (!requested.empty()) {
        return std::string(requested);
    }
    return "cv";
}

inline void attach_strategy_meta(JsonValue& obj, const FishSessionStrategyMeta& meta) {
    if (!meta.target_quality.empty()) {
        obj.set("target_quality", meta.target_quality);
    }
    if (!meta.patrol_strategy.empty()) {
        obj.set("patrol_strategy", meta.patrol_strategy);
    }
    if (!meta.cast_strategy.empty()) {
        obj.set("cast_strategy", meta.cast_strategy);
    }
    if (!meta.line_model.empty()) {
        obj.set("line_model", meta.line_model);
    }
}

inline void emit_fish_session_start(TaskContext& ctx,
                                    std::string_view task,
                                    std::string_view mode,
                                    std::string_view session_id,
                                    const FishSessionStrategyMeta* meta = nullptr) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fish_session_start");
    obj.set("mode", std::string(mode));
    obj.set("session_id", std::string(session_id));
    if (meta != nullptr) {
        attach_strategy_meta(obj, *meta);
    }
    emit_metric_json(ctx, obj);
}

inline void emit_fish_session_meta(TaskContext& ctx,
                                   std::string_view task,
                                   std::string_view mode,
                                   std::string_view session_id,
                                   const FishSessionStrategyMeta& meta) {
    if (!ctx.log || meta.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fish_session_meta");
    obj.set("mode", std::string(mode));
    obj.set("session_id", std::string(session_id));
    attach_strategy_meta(obj, meta);
    emit_metric_json(ctx, obj);
}

struct FishCatchMetric {
    std::string_view task;
    std::string_view mode;
    std::string_view session_id;
    std::string fish_name;
    bool is_radiant = false;
    bool is_new = false;
    bool is_gold_shadow = false;
    int casts = 0;
    int catches = 0;
    int red_events = 0;
    int eats = 0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int timeouts = 0;
    double duration_s = 0.0;
    FishSessionStrategyMeta strategy_meta{};
};

inline void emit_fish_catch(TaskContext& ctx, const FishCatchMetric& m) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(m.task));
    obj.set("phase", "fish_catch");
    obj.set("mode", std::string(m.mode));
    obj.set("session_id", std::string(m.session_id));
    if (!m.session_id.empty() && m.catches > 0) {
        obj.set("capture_id", std::string(m.session_id) + "#" + std::to_string(m.catches));
    }
    obj.set("fish_name", m.fish_name);
    obj.set("is_radiant", m.is_radiant);
    obj.set("is_new", m.is_new);
    obj.set("is_gold_shadow", m.is_gold_shadow);
    obj.set("casts", m.casts);
    obj.set("catches", m.catches);
    obj.set("red_events", m.red_events);
    obj.set("eats", m.eats);
    obj.set("escaped", m.escaped);
    obj.set("bite_timeouts", m.bite_timeouts);
    obj.set("reel_timeouts", m.reel_timeouts);
    obj.set("timeouts", std::max(m.timeouts, m.bite_timeouts + m.reel_timeouts));
    obj.set("duration_s", round_metric_1dp(m.duration_s));
    emit_metric_json(ctx, obj);
}

/** #921/#960 确认钓获焕彩鱼时的即时推送指标（任务未中止时发出）。 */
inline void emit_radiant_catch_alert(TaskContext& ctx,
                                     std::string_view task,
                                     std::string_view mode,
                                     std::string_view fish_name,
                                     int cast_index) {
    if (!ctx.log || ctx.should_stop()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "fishing_radiant_catch");
    obj.set("mode", std::string(mode));
    if (!fish_name.empty()) {
        obj.set("fish_name", std::string(fish_name));
    }
    obj.set("cast_index", std::max(0, cast_index));
    emit_metric_json(ctx, obj);
}

/**
 * #859 每任务 5 分钟（300 秒）连续无鱼获提醒追踪器。
 *
 * 独立于海岸无鱼获停止策略：
 * - 有效持续无鱼获时长达到阈值（默认 300s）时发出一次 `active=true`（携带当前 `cycle`）；
 * - 确认上鱼后重置计时，若此前处于激活态则递增 `cycle` 并发出 `active=false`；
 * - 支持同步外部暂停累计秒数（如访问/网络重连），避免暂停期误报。
 */
class NoCatchAlertTracker {
public:
    static constexpr double kDefaultThresholdS = 300.0;

    NoCatchAlertTracker(std::string task,
                        std::string mode,
                        double threshold_s = kDefaultThresholdS)
        : task_(std::move(task)),
          mode_(std::move(mode)),
          threshold_s_(threshold_s > 0.0 ? threshold_s : kDefaultThresholdS) {}

    void start(double now_s, double paused_total_s = 0.0) {
        started_ = true;
        active_ = false;
        cycle_ = 0;
        paused_total_s_ = std::max(0.0, paused_total_s);
        last_catch_effective_s_ = effective_time(now_s);
    }

    void sync_paused_total(double paused_total_s) {
        if (paused_total_s > paused_total_s_) {
            paused_total_s_ = paused_total_s;
        }
    }

    void tick(TaskContext& ctx, double now_s) {
        if (!started_ || active_ || ctx.should_stop()) return;
        const double elapsed_s = std::max(0.0, effective_time(now_s) - last_catch_effective_s_);
        if (elapsed_s < threshold_s_) return;
        active_ = true;
        emit_state(ctx, true, elapsed_s);
    }

    void on_catch(TaskContext& ctx, double now_s) {
        if (!started_) {
            start(now_s, paused_total_s_);
            return;
        }
        last_catch_effective_s_ = effective_time(now_s);
        if (active_) {
            active_ = false;
            ++cycle_;
            emit_state(ctx, false, 0.0);
        }
    }

    bool active() const { return active_; }
    int cycle() const { return cycle_; }

private:
    double effective_time(double now_s) const {
        return now_s - paused_total_s_;
    }

    void emit_state(TaskContext& ctx, bool active, double elapsed_s) const {
        if (!ctx.log) return;
        JsonValue obj = JsonValue::object();
        obj.set("task", task_);
        obj.set("phase", "fishing_no_catch_alert");
        obj.set("mode", mode_);
        obj.set("active", active);
        obj.set("cycle", cycle_);
        obj.set("elapsed_s", round_metric_1dp(elapsed_s));
        emit_metric_json(ctx, obj);
    }

    std::string task_;
    std::string mode_;
    double threshold_s_ = kDefaultThresholdS;
    bool started_ = false;
    bool active_ = false;
    int cycle_ = 0;
    double paused_total_s_ = 0.0;
    double last_catch_effective_s_ = 0.0;
};

using FishNoCatchAlert = NoCatchAlertTracker;

/** 轻量单竿失败事件（脱钩/等咬超时/收线超时），供悬浮窗实时调试面板即时记录，不进入账本入账阶段。 */
inline void emit_fish_cast_result(TaskContext& ctx,
                                  std::string_view task,
                                  std::string_view mode,
                                  std::string_view session_id,
                                  std::string_view cast_result,
                                  int escaped,
                                  int bite_timeouts,
                                  int reel_timeouts) {
    if (!ctx.log || cast_result.empty()) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(task));
    obj.set("phase", "cast_result");
    obj.set("mode", std::string(mode));
    if (!session_id.empty()) {
        obj.set("session_id", std::string(session_id));
    }
    obj.set("cast_result", std::string(cast_result));
    obj.set("escaped", escaped);
    obj.set("bite_timeouts", bite_timeouts);
    obj.set("reel_timeouts", reel_timeouts);
    obj.set("timeouts", bite_timeouts + reel_timeouts);
    emit_metric_json(ctx, obj);
}

struct FishSessionEndMetric {
    std::string_view task;
    std::string_view mode;
    std::string_view session_id;
    std::string_view status = "completed"; // "completed" | "stopped" | "interrupted"
    std::string_view interrupt_reason;     // 可选异常中断归因码，如 no_catch_timeout / coast_search_failed
    int casts = 0;
    int catches = 0;
    int radiant_catches = 0;
    int new_catches = 0;
    int red_events = 0;
    int eats = 0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int timeouts = 0;
    double duration_s = 0.0;
    FishSessionStrategyMeta strategy_meta{};
};

inline void emit_fish_session_end(TaskContext& ctx, const FishSessionEndMetric& m) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", std::string(m.task));
    obj.set("phase", "fish_session_end");
    obj.set("mode", std::string(m.mode));
    obj.set("session_id", std::string(m.session_id));
    obj.set("status", std::string(m.status));
    if (!m.interrupt_reason.empty()) {
        obj.set("interrupt_reason", std::string(m.interrupt_reason));
    }
    obj.set("casts", m.casts);
    obj.set("catches", m.catches);
    obj.set("radiant_catches", m.radiant_catches);
    obj.set("new_catches", m.new_catches);
    obj.set("red_events", m.red_events);
    obj.set("eats", m.eats);
    obj.set("escaped", m.escaped);
    obj.set("bite_timeouts", m.bite_timeouts);
    obj.set("reel_timeouts", m.reel_timeouts);
    obj.set("timeouts", std::max(m.timeouts, m.bite_timeouts + m.reel_timeouts));
    obj.set("duration_s", round_metric_1dp(m.duration_s));
    if (!m.strategy_meta.empty()) {
        attach_strategy_meta(obj, m.strategy_meta);
    }
    emit_metric_json(ctx, obj);
}

inline std::string_view fishing_stop_reason_to_metric_status(FishingStopReason reason) {
    switch (reason) {
    case FishingStopReason::CompletedMaxCasts:
    case FishingStopReason::CustomTargetCatchesReached:
    case FishingStopReason::CustomDurationReached:
        return "completed";
    case FishingStopReason::Stopped:
        return "stopped";
    default:
        return "interrupted";
    }
}

// 单场钓鱼会话统计 RAII 守卫：构造即发 fish_session_start，正常退出可显式 finish(status)，
// 异常/早退栈展开时析构兜底补发 1 次 fish_session_end，确保时长与计数不丢。
// 调用方须在被 snapshot_fn 捕获的局部计数器之后声明本守卫，保证析构顺序安全。
class FishSessionMetricGuard {
public:
    FishSessionMetricGuard(TaskContext& ctx,
                           std::string task,
                           std::string mode,
                           double start_t,
                           std::function<FishSessionEndMetric()> snapshot_fn)
        : ctx_(ctx),
          task_(std::move(task)),
          mode_(std::move(mode)),
          session_id_(make_fishing_session_id(mode_)),
          start_t_(start_t),
          snapshot_fn_(std::move(snapshot_fn)) {
        emit_fish_session_start(ctx_, task_, mode_, session_id_);
    }

    FishSessionMetricGuard(const FishSessionMetricGuard&) = delete;
    FishSessionMetricGuard& operator=(const FishSessionMetricGuard&) = delete;

    ~FishSessionMetricGuard() {
        if (!emitted_) {
            finish(ctx_.should_stop() ? "stopped" : "interrupted");
        }
    }

    const std::string& session_id() const { return session_id_; }
    const std::string& task() const { return task_; }
    const std::string& mode() const { return mode_; }
    double start_t() const { return start_t_; }
    double elapsed_s() const {
        return ctx_.clock ? std::max(0.0, ctx_.clock->now_s() - start_t_) : 0.0;
    }

    void set_strategy_meta(FishSessionStrategyMeta meta) {
        strategy_meta_ = std::move(meta);
        if (!emitted_ && !strategy_meta_.empty()) {
            emit_fish_session_meta(ctx_, task_, mode_, session_id_, strategy_meta_);
        }
    }

    void finish(std::string_view status, std::string_view interrupt_reason = {}) {
        if (emitted_) return;
        emitted_ = true;
        FishSessionEndMetric m = snapshot_fn_ ? snapshot_fn_() : FishSessionEndMetric{};
        m.task = task_;
        m.mode = mode_;
        m.session_id = session_id_;
        m.status = status;
        if (!interrupt_reason.empty()) {
            m.interrupt_reason = interrupt_reason;
        }
        if (m.strategy_meta.empty() && !strategy_meta_.empty()) {
            m.strategy_meta = strategy_meta_;
        }
        m.duration_s = elapsed_s();
        emit_fish_session_end(ctx_, m);
    }

private:
    TaskContext& ctx_;
    std::string task_;
    std::string mode_;
    std::string session_id_;
    double start_t_ = 0.0;
    std::function<FishSessionEndMetric()> snapshot_fn_;
    FishSessionStrategyMeta strategy_meta_{};
    bool emitted_ = false;
};

} // namespace petit::detail

namespace petit {

// 碰钩声保护下空闲 HUD 退出的有界否决（Shift Left 纯函数）：
// 短期 3~11 帧空闲误判仍由碰钩声保护防误撤；若连续 >=12 帧（~0.55s）持续检出空闲主界面 HUD，
// 说明浮漂确已由游戏回收/脱钩，立即结束等咬避免在空闲态白跑重复 OCR。
[[nodiscard]] inline bool should_veto_patrol_idle_hud_by_knock(
    bool knock_protects_visual,
    int consecutive_idle_frames) noexcept {
    return knock_protects_visual && consecutive_idle_frames < 12;
}

} // namespace petit
