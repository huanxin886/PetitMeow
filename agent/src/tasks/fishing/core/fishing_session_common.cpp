#include "fishing_core.hpp"
#include "petit/async_catch_settler.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/route_metrics.hpp"
#include "petit/task_recovery.hpp"
#include "petit/touch_guard.hpp"

namespace petit {

namespace {

double round_metric(double v, int digits) {
    if (!std::isfinite(v)) return 0.0;
    double scale = 1.0;
    for (int i = 0; i < digits; ++i) scale *= 10.0;
    const double r = std::round(v * scale) / scale;
    return (r == 0.0) ? 0.0 : r;
}

} // namespace

namespace fishing_core {

detail::FishSessionEndMetric make_patrol_session_end_metric(const PatrolFishingResult& res,
                                                            const PatrolSessionStats& stats) {
    detail::FishSessionEndMetric m{};
    m.interrupt_reason = res.interrupt_reason;
    m.casts = res.casts_attempted;
    m.catches = res.total_catches;
    m.radiant_catches = res.radiant_catches;
    m.new_catches = res.new_catches;
    m.red_events = res.red_events;
    m.eats = res.eat_attempts;
    m.escaped = stats.escaped;
    m.bite_timeouts = stats.bite_timeouts;
    m.reel_timeouts = stats.reel_timeouts;
    m.timeouts = stats.timeouts();
    return m;
}

detail::FishSessionEndMetric make_fixed_session_end_metric(const FixedFishingResult& res,
                                                           int radiant_catches) {
    detail::FishSessionEndMetric m{};
    m.casts = res.casts_attempted;
    m.catches = res.total_catches;
    m.radiant_catches = radiant_catches;
    m.new_catches = res.new_catches;
    m.red_events = res.red_events;
    m.eats = res.eat_attempts;
    m.escaped = res.escaped;
    m.bite_timeouts = res.bite_timeouts;
    m.reel_timeouts = res.reel_timeouts;
    m.timeouts = res.bite_timeouts + res.reel_timeouts;
    return m;
}

void append_patrol_result_summary(PatrolFishingResult& res, std::string_view radiant_prefix) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (res.radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += std::string(radiant_prefix) + std::to_string(res.radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

void append_fixed_result_summary(FixedFishingResult& res, int radiant_catches) {
    res.summary = format_harvest_summary(res.harvest_counts, res.total_catches);
    if (radiant_catches > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "【焕彩】×" + std::to_string(radiant_catches);
    }
    if (res.footprints_claimed > 0) {
        if (!res.summary.empty()) res.summary += "｜";
        res.summary += "顺手领足迹 " + std::to_string(res.footprints_claimed) + " 项";
    }
}

void finalize_patrol_session(TaskContext& ctx,
                             VirtualJoystick& stick,
                             PatrolFishingResult& res,
                             detail::FishSessionMetricGuard& session_guard,
                             bool session_interrupted,
                             bool network_fatal_triggered,
                             std::string_view default_timeout_msg,
                             const std::string& funnel_summary_cn) {
    stick.release_all();
    if (ctx.async_catch_settler != nullptr) {
        ctx.async_catch_settler->drain();
    }
    append_patrol_result_summary(res);
    if (!funnel_summary_cn.empty()) {
        detail::emit_info(ctx, funnel_summary_cn);
    }
    const bool manual_stopped = ctx.should_stop() && !network_fatal_triggered;
    if (manual_stopped) {
        res.ok = false;
        res.interrupt_reason.clear();
        res.message = "已手动停止";
    } else if (res.message.empty()) {
        res.message = std::string(default_timeout_msg);
    }
    const std::string_view final_status =
        manual_stopped ? "stopped" : ((!res.ok || session_interrupted) ? "interrupted" : "completed");
    session_guard.finish(
        final_status,
        (final_status == "interrupted") ? std::string_view(res.interrupt_reason) : std::string_view{});
}

void save_settled_radiant_screenshot(TaskContext& ctx,
                                     const RadiantScreenshotConfig& rcfg,
                                     const ReelResult& rr,
                                     const detail::SettleReelResult& settled,
                                     const std::optional<std::string>& fish_name,
                                     std::string_view mode_tag) {
    if (!rcfg.enabled || !settled.is_radiant) return;
    // 优先采用打字稳定后的实拍焕彩帧（radiant_live_frame），避免保存半打字的首帧气泡。
    const ImageView primary_shot =
        !settled.radiant_live_frame.empty()
            ? settled.radiant_live_frame.view()
            : (((settled.is_new_catch || settled.is_radiant) && !rr.dialogue_frame.empty())
                   ? rr.dialogue_frame.view()
                   : (!rr.best_toast_full_frame.empty() ? rr.best_toast_full_frame.view()
                                                        : rr.end_frame.view()));
    const ImageView fallback_shot =
        !rr.dialogue_frame.empty()
            ? rr.dialogue_frame.view()
            : (!rr.end_frame.empty() ? rr.end_frame.view() : rr.best_toast_full_frame.view());
    (void)save_radiant_catch_screenshot(
        ctx, rcfg, primary_shot, fallback_shot, fish_name.value_or(""), mode_tag);
}

void emit_settled_fish_catch_metric(TaskContext& ctx,
                                    std::string_view task,
                                    std::string_view mode,
                                    std::string_view session_id,
                                    const detail::SettleReelResult& settled,
                                    const std::optional<std::string>& fish_name,
                                    bool is_gold_shadow,
                                    int casts,
                                    int catches,
                                    int red_events,
                                    int eats,
                                    int escaped,
                                    int bite_timeouts,
                                    int reel_timeouts,
                                    int timeouts,
                                    double duration_s) {
    detail::FishCatchMetric cm{};
    cm.task = task;
    cm.mode = mode;
    cm.session_id = session_id;
    cm.fish_name = fish_name.value_or("");
    cm.is_radiant = settled.is_radiant;
    cm.is_new = settled.is_new_catch;
    cm.is_gold_shadow = is_gold_shadow;
    cm.casts = casts;
    cm.catches = catches;
    cm.red_events = red_events;
    cm.eats = eats;
    cm.escaped = escaped;
    cm.bite_timeouts = bite_timeouts;
    cm.reel_timeouts = reel_timeouts;
    cm.timeouts = timeouts;
    cm.duration_s = duration_s;
    detail::emit_fish_catch(ctx, cm);
}

void emit_wait_bite_metric(TaskContext& ctx,
                           double gate_ms,
                           double bite_cc,
                           double fps,
                           bool gate_triggered,
                           bool safety_refine) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "wait_bite");
    obj.set("gate_ms", round_metric(gate_ms, 3));
    obj.set("bite_cc", round_metric(bite_cc, 4));
    obj.set("fps", round_metric(fps, 1));
    obj.set("gate", gate_triggered);
    obj.set("safety", safety_refine);
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

void emit_reel_metric(TaskContext& ctx,
                      bool locked,
                      int roi_px,
                      bool has_red,
                      double fps) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("task", "fixed_fishing");
    obj.set("phase", "reel");
    obj.set("locked", locked);
    obj.set("roi_px", roi_px);
    obj.set("red", has_red);
    obj.set("fps", round_metric(fps, 1));
    common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(obj);
}

double resolve_patrol_effective_minutes(const PatrolFishingConfig& cfg) noexcept {
    if (cfg.custom_stop) {
        return (cfg.custom_max_duration_minutes > 0.0) ? cfg.custom_max_duration_minutes
                                                       : kUnboundedStopMinutes;
    }
    return (cfg.patrol_minutes > 0.0) ? cfg.patrol_minutes : kUnboundedStopMinutes;
}

PatrolNetAction apply_patrol_network_result(const NetworkRecoveryResult& nr,
                                            PatrolFishingResult& res,
                                            bool& session_interrupted,
                                            bool& network_fatal_triggered) {
    if (!nr.ok_to_continue()) {
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            network_fatal_triggered = true;
            res.interrupt_reason = "network_fatal";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        session_interrupted = true;
        return PatrolNetAction::Abort;
    }
    return nr.recovered() ? PatrolNetAction::Recovered : PatrolNetAction::Ok;
}

bool has_no_stamina_toast(TaskContext& ctx, const ImageView& fv, bool allow_ocr) {
    if (ctx.food != nullptr) {
        const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
        if (fst.hunger_zero || fst.low_stamina_toast) {
            return true;
        }
    }
    if (allow_ocr && ctx.ocr != nullptr) {
        std::vector<std::string> texts;
        for (const auto& h : detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"))) {
            texts.push_back(h.text);
        }
        if (is_no_stamina_texts(texts)) return true;
    }
    return false;
}

bool has_center_toast_pill(const ImageView& fv, const CoordMapper& mapper) noexcept {
    if (fv.empty() || fv.channels() < 3) return false;
    const Rect r = mapper.roi("center_toast").clamped(fv.width(), fv.height());
    if (r.w < 24 || r.h < 12) return false;

    const double s = std::max(0.25, mapper.scale());
    // 720p 下 2px 采样步长（<0.05ms），避免 4px 跳采漏掉细笔画中英文提示。
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    const int ch = fv.channels();
    const int min_span_px = std::max(24, static_cast<int>(std::lround(80.0 * s)));
    const int row_total = (r.w + step - 1) / step;
    const int min_row_dark = std::max(12, row_total / 10);

    auto is_dark_pill_px = [](int b, int g, int rv) noexcept {
        return b < 135 && g < 135 && rv < 135 &&
               std::abs(rv - b) <= 40 && std::abs(rv - g) <= 34;
    };
    auto is_white_text_px = [](int b, int g, int rv) noexcept {
        const int mx = std::max({b, g, rv});
        const int mn = std::min({b, g, rv});
        return mx >= 190 && (mx - mn) * 255 <= mx * 75;
    };

    int pill_rows = 0;
    int total_white_in_dark = 0;
    for (int y = r.y; y < r.bottom(); y += step) {
        const std::uint8_t* row = fv.row(y);
        int row_dark = 0;
        int row_white = 0;
        int min_dark_x = r.right();
        int max_dark_x = r.x - 1;
        for (int x = r.x; x < r.right(); x += step) {
            const std::uint8_t* p = row + x * ch;
            const int b = p[0], g = p[1], rv = p[2];
            if (is_dark_pill_px(b, g, rv)) {
                ++row_dark;
                if (x < min_dark_x) min_dark_x = x;
                if (x > max_dark_x) max_dark_x = x;
            } else if (is_white_text_px(b, g, rv)) {
                ++row_white;
            }
        }
        if (row_dark < min_row_dark || row_white < 2 || (max_dark_x - min_dark_x) < min_span_px) {
            continue;
        }
        // 只要求亮白文字像素落在同一行深色横条左右边界之内，过滤“左暗树右亮天”伪命中。
        int white_in_dark = 0;
        for (int x = min_dark_x + step; x < max_dark_x; x += step) {
            const std::uint8_t* p = row + x * ch;
            if (is_white_text_px(p[0], p[1], p[2])) {
                ++white_in_dark;
            }
        }
        if (white_in_dark >= 2) {
            ++pill_rows;
            total_white_in_dark += white_in_dark;
            if (pill_rows >= 2) return true;
        }
    }
    return total_white_in_dark >= 6;
}

std::vector<std::string> ocr_center_toast_cached(TaskContext& ctx, const ImageView& fv) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || fv.empty() || ctx.should_stop()) {
        return {};
    }
    const Rect roi = ctx.mapper->roi("center_toast");
    std::vector<std::string> texts;
    if (auto* fp = perception::onnx::ScopedFramePerception::current();
        fp != nullptr && perception::onnx::ScopedFramePerception::matches_frame(fv)) {
        const auto res = fp->get_ocr_roi(*ctx.ocr, roi);
        if (!res.ok()) return {};
        texts.reserve(res.value.size());
        for (const auto& h : res.value) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        return texts;
    }
    const auto hits = detail::ocr_roi(ctx, fv, roi);
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!h.text.empty()) texts.push_back(h.text);
    }
    return texts;
}

bool check_bag_full(TaskContext& ctx, const ImageView& fv,
                    double* io_last_ocr_t, double min_interval_s) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || fv.empty() || ctx.should_stop()) {
        return false;
    }
    // 无中心提示胶囊特征时直接跳过 PP-OCRv6 且不消耗节流窗口，确保胶囊出现首帧立即响应。
    if (!has_center_toast_pill(fv, *ctx.mapper)) {
        return false;
    }
    if (io_last_ocr_t != nullptr && ctx.clock != nullptr && min_interval_s > 0.0) {
        const double now = ctx.clock->now_s();
        if ((now - *io_last_ocr_t) < min_interval_s) {
            return false;
        }
        *io_last_ocr_t = now;
    }
    return is_bag_full_texts(ocr_center_toast_cached(ctx, fv));
}

bool ensure_patrol_stamina_ok(TaskContext& ctx,
                              VirtualJoystick& stick,
                              const ImageView& fv,
                              bool auto_eat,
                              int& eat_attempts,
                              bool* out_ate) {
    if (out_ate != nullptr) *out_ate = false;
    if (!ctx.food) return true;
    const FoodStatus st = ctx.food->inspect(fv, *ctx.mapper);
    if (!st.hunger_zero && !st.low_stamina_toast) return true;
    if (!auto_eat) return false;
    stick.release_camera();
    stick.release_move();
    // 空手巡海/未持竿态下 is_idle_hud 会返回 false 导致预检阻塞，补食前先确保装备鱼竿。
    if (ctx.hud_probe != nullptr && !ctx.hud_probe->is_rod_equipped(fv, *ctx.mapper)) {
        detail::ensure_rod_equipped(ctx, fv);
    }
    AutoEatConfig ecfg{};
    ecfg.defer_when_slot_hidden = false;
    bool force_eat = st.low_stamina_toast && !st.hunger_zero;
    bool pre_blocked = false;
    AutoEatResult er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
    eat_attempts += er.attempts;
    if ((pre_blocked || (er.outcome == EatOutcome::CircuitBroken && !er.food_bag_circuit_broken)) &&
        !ctx.should_stop() && ctx.frames != nullptr) {
        if (auto retry_cap = ctx.frames->capture(); retry_cap.ok() && !retry_cap.value.empty()) {
            const ImageView retry_fv = retry_cap.value.view();
            // 先尝试清理误开背包/面板/意外弹窗，避免在背包界面上盲点工具轮盘切鱼竿。
            const auto rec =
                recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false, &retry_fv);
            if (rec.recovered) {
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            } else if (pre_blocked && ctx.hud_probe != nullptr &&
                       !ctx.hud_probe->is_rod_equipped(retry_fv, *ctx.mapper)) {
                detail::ensure_rod_equipped(ctx, retry_fv);
                pre_blocked = false;
                er = run_safe_eat_guarded(ctx, ecfg, force_eat, 2.6, 0.12, &pre_blocked);
                eat_attempts += er.attempts;
            }
        }
    }
    if (!pre_blocked && er.outcome == EatOutcome::NotNeeded && !force_eat && !ctx.should_stop()) {
        // 已确认低体力但吐司在等待 HUD 期间淡出，补试一次强制进食防止静默跳过。
        force_eat = true;
        pre_blocked = false;
        er = run_safe_eat_guarded(ctx, ecfg, /*force_attempt=*/true, 2.6, 0.12, &pre_blocked);
        eat_attempts += er.attempts;
    }
    if (pre_blocked) {
        // 已确认低体力/空体力前提下严禁将前置阻塞静默当作已恢复放行。
        detail::emit_shot(ctx, "stuck", "eat_blocked", "eat_blocked");
        detail::emit_warn(ctx, "检测到体力不足但补食前主界面持续受阻，拒绝静默放行");
        return false;
    }
    const bool restored = (er.outcome == EatOutcome::AteRestored ||
                           er.outcome == EatOutcome::OvereatDismissed);
    if (!restored && er.outcome == EatOutcome::NotNeeded) {
        detail::emit_warn(ctx, "检测到体力不足但补食返回无需进食，拒绝静默放行");
    }
    if (out_ate != nullptr && er.outcome == EatOutcome::AteRestored) *out_ate = true;
    return restored;
}

bool claim_footprints_after_catch(TaskContext& ctx,
                                  detail::HudFootprintsClaimState& fp_state,
                                  int& out_footprints_claimed,
                                  bool* out_triggered) {
    if (out_triggered) *out_triggered = false;
    if (!ctx.frames || ctx.should_stop()) return true;
    auto fc = ctx.frames->capture();
    if (!fc.ok() || fc.value.empty()) return true;
    const auto fp_r = detail::maybe_claim_hud_footprints_scheduled(
        ctx, fc.value.view(), fp_state, FootprintsBoundaryKind::AfterCatch);
    out_footprints_claimed = fp_state.total_claimed;
    if (out_triggered) *out_triggered = fp_r.triggered;
    return !fp_r.triggered || fp_r.returned_to_hud || ctx.should_stop();
}

} // namespace fishing_core

} // namespace petit
