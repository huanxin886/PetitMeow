#include "six_pond_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <numbers>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_adaptive_v2.hpp"
#include "petit/cast_calibration.hpp"
#include "petit/common/runtime/op_span.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_core.hpp"

namespace petit::six_pond::internal {

namespace {

std::string format_fixed(double v, int prec) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

const char* aim_status_to_tag(AimCastStatus st) noexcept {
    switch (st) {
    case AimCastStatus::HitCast: return "hit_cast";
    case AimCastStatus::Released: return "released";
    case AimCastStatus::Cancelled: return "cancelled";
    case AimCastStatus::Clamped: return "clamped";
    case AimCastStatus::CastRejected: return "rejected";
    case AimCastStatus::CompetitorAborted: return "competitor";
    case AimCastStatus::StaminaExhausted: return "stamina";
    case AimCastStatus::CaptureFailed: return "cap_fail";
    case AimCastStatus::Stopped: return "stopped";
    }
    return "unknown";
}

SixPondFlickStep compute_clean_big_step(double cur_sx,
                                        double cur_sy,
                                        double ex_720,
                                        double ey_720,
                                        const SixPondFlickGain& gain,
                                        double scale_x,
                                        double scale_y,
                                        double step_cap_720,
                                        double max_r_720) noexcept {
    SixPondFlickStep out{};
    const double sx = std::isfinite(cur_sx) ? cur_sx : 0.0;
    const double sy = std::isfinite(cur_sy) ? cur_sy : 0.0;
    const double ex = std::isfinite(ex_720) ? ex_720 : 0.0;
    const double ey = std::isfinite(ey_720) ? ey_720 : 0.0;
    const double kx = std::clamp(std::isfinite(gain.kx) ? gain.kx : 1.35, 0.35, SixPondFlickGainStore::kMaxGain);
    const double ky = std::clamp(
        std::isfinite(gain.ky_for_error(ey)) ? gain.ky_for_error(ey) : 0.92, 0.35, SixPondFlickGainStore::kMaxGain);

    double vx = (ex * scale_x) / kx;
    double vy = (ey * scale_y) / ky;
    const double step_len = std::hypot(vx, vy);
    if (step_len > step_cap_720 && step_len > 1e-9) {
        const double ratio = step_cap_720 / step_len;
        vx *= ratio;
        vy *= ratio;
    }

    const double safe_max_r = (std::isfinite(max_r_720) && max_r_720 > 20.0) ? max_r_720 : 420.0;
    const double qx = sx + vx;
    const double qy = sy + vy;
    const double q_len = std::hypot(qx, qy);
    if (q_len <= safe_max_r) {
        out.next_sx = qx;
        out.next_sy = qy;
        out.delta_sx = vx;
        out.delta_sy = vy;
        out.boundary_clipped = false;
        return out;
    }

    out.boundary_clipped = true;
    const double a = vx * vx + vy * vy;
    const double b = sx * vx + sy * vy;
    const double c = sx * sx + sy * sy - safe_max_r * safe_max_r;
    const double p_len = std::hypot(sx, sy);
    if (p_len < safe_max_r && a > 1e-9) {
        const double disc = std::max(0.0, b * b - a * c);
        const double t = std::clamp((-b + std::sqrt(disc)) / a, 0.0, 1.0);
        out.next_sx = sx + t * vx;
        out.next_sy = sy + t * vy;
    } else {
        const double k = safe_max_r / std::max(1e-9, q_len);
        out.next_sx = qx * k;
        out.next_sy = qy * k;
    }
    out.delta_sx = out.next_sx - sx;
    out.delta_sy = out.next_sy - sy;
    return out;
}

// 仅当干撤掩膜在画面北侧真实水域/北岸带（y ∈ [8%..28%]，x ∈ [35%..65%]）几乎全为干地（>=95%）时，
// 才允许正北兜底，避免在双池/单池中盲拖正北跨水湿撤。
bool is_north_edge_dry_in_mask(const ImageView& cancel_mask_small) noexcept {
    if (cancel_mask_small.empty() || cancel_mask_small.channels() != 1) {
        return false;
    }
    const int w = cancel_mask_small.width();
    const int h = cancel_mask_small.height();
    const int x0 = std::clamp(static_cast<int>(std::lround(w * 0.35)), 0, std::max(0, w - 1));
    const int x1 = std::clamp(static_cast<int>(std::lround(w * 0.65)), x0 + 1, w);
    const int y0 = std::clamp(static_cast<int>(std::lround(h * 0.08)), 0, std::max(0, h - 1));
    const int y1 = std::clamp(static_cast<int>(std::lround(h * 0.28)), y0 + 1, h);
    int dry = 0;
    int total = 0;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = cancel_mask_small.row(y);
        for (int x = x0; x < x1; ++x) {
            ++total;
            if (row[x] == 0u) ++dry;
        }
    }
    return total > 0 && (static_cast<double>(dry) / static_cast<double>(total)) >= 0.95;
}

} // namespace

AimCastOutcome run_six_pond_turbo_cast_v4(const SixPondTurboCastParams& p) {
    AimCastOutcome res{};
    if (p.ctx == nullptr || p.cfg == nullptr || p.ai == nullptr ||
        p.funnel == nullptr || p.flick_gains == nullptr || p.frame_seq == nullptr ||
        p.ctx->frames == nullptr || p.ctx->touch == nullptr || p.ctx->clock == nullptr ||
        p.ctx->mapper == nullptr || p.ctx->vision == nullptr) {
        res.cancelled = true;
        res.status = AimCastStatus::Cancelled;
        return res;
    }

    TaskContext& ctx = *p.ctx;
    const SixPondFishingConfig& cfg = *p.cfg;
    const SixPondAiModels& ai = *p.ai;
    FishingFunnel& funnel = *p.funnel;
    SixPondFlickGainStore& flick_gains = *p.flick_gains;
    std::uint64_t& frame_seq = *p.frame_seq;
    const int max_judgements = std::clamp(p.max_judgements, 2, 4);

    PETIT_OP_SPAN(common::OpCategory::Action, "cast");
    services::clear_last_aim_stamina_abort_record();

    const double aim_started_s = ctx.clock->now_s();
    const Point cast_pt = ctx.mapper->cast_stick_center();
    const double s = std::max(0.25, ctx.mapper->scale());
    const int frame_w = std::max(1, ctx.mapper->frame_width());
    const int frame_h = std::max(1, ctx.mapper->frame_height());
    const int phys_short_side = resolve_display_short_side(frame_h, 0);
    const int eff_dpi = resolve_display_dpi(phys_short_side, 0);
    const double dpi_ratio = std::clamp(reticle_radial_gain_720(phys_short_side, eff_dpi) / 1.72, 0.55, 2.20);
    SixPondFlickGain live_gain = flick_gains.get(p.scene, dpi_ratio);

    constexpr double kMaxStickR720 = 420.0;
    const Rect safe = ctx.mapper->safe_rect();
    const int safe_x0 = std::clamp(safe.x, 0, frame_w - 1);
    const int safe_y0 = std::clamp(safe.y, 0, frame_h - 1);
    const int safe_x1 = std::clamp(safe.right() - 1, safe_x0, frame_w - 1);
    const int safe_y1 = std::clamp(safe.bottom() - 1, safe_y0, frame_h - 1);
    const int min_dx = static_cast<int>(std::lround(500.0 * s));
    const int min_dy = static_cast<int>(std::lround(100.0 * s));
    const int drag_x0 = std::clamp(std::max(safe_x0, min_dx), safe_x0,
                                   std::max(safe_x0, cast_pt.x - static_cast<int>(std::lround(120.0 * s))));
    const int drag_y0 = std::clamp(std::max(safe_y0, min_dy), safe_y0,
                                   std::max(safe_y0, cast_pt.y - static_cast<int>(std::lround(120.0 * s))));
    const int right_bottom_margin = static_cast<int>(std::lround(12.0 * s));
    const int drag_x1 = std::max(drag_x0, safe_x1 - right_bottom_margin);
    const int drag_y1 = std::max(drag_y0, safe_y1 - right_bottom_margin);

    const ReticleClassifierAI* reticle_ai =
        (cfg.use_onnx && ai.reticle_cls != nullptr && ai.reticle_cls->ready())
            ? ai.reticle_cls
            : ((cfg.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->reticle.ready())
                   ? &ctx.coastal_ai->reticle
                   : nullptr);

    // 遥测与结构化汇总字段
    double first_hit_ms = -1.0;
    double verify2_ms = 0.0;
    double cap_ms = 0.0;
    int cap_calls = 0;
    double bobber_ms = 0.0;
    int bobber_calls = 0;
    double fish_ms = 0.0;
    int fish_calls = 0;
    int verify2_passes = 0;
    int judgements_used = 0;
    int verify2_relocates = 0;
    double cancel_ms = 0.0;
    int loop_frames = 0;
    double first_reticle_ms = -1.0;
    double step1_ms = -1.0;
    double step2_ms = -1.0;
    double init_dist_720 = -1.0;
    double jump1_err_720 = -1.0;
    double final_dist_720 = -1.0;
    double final_dy_720 = 0.0;
    bool mode_cold = false;
    bool wet_retracted = false;
    std::string cancel_reason = "none";

    double stick_x = 0.0;
    double stick_y = 0.0;
    int cur_ax = std::clamp(cast_pt.x, drag_x0, drag_x1);
    int cur_ay = std::clamp(cast_pt.y, drag_y0, drag_y1);
    bool reticle_ever_seen = false;
    bool knob_red_ever_seen = false;
    bool ever_clipped = false;
    bool ever_switched_fish = false;
    bool capture_aborted = false;
    BobberState last_seen_state = BobberState::None;
    std::optional<Point> prev_bobber;
    double last_aim_ring_yolo_t = -1e9;
    int visual_stamina_streak = 0;
    double last_stamina_ocr_t = aim_started_s - 1.0;
    services::EatTriggerSource pending_stamina_trigger = services::EatTriggerSource::None;
    FoodStatus last_stamina_food_status{};
    bool has_last_stamina_food_status = false;

    auto emit_telem = [&]() {
        // 若任意阶段（含 cancel_flick_cast 内部干撤/HUD 轮询）发生截帧中断且非用户主动停止，
        // 统一收敛为 CaptureFailed，避免掩盖截帧断链延迟到下一轮才触发 LoopExit::Lost。
        if (capture_aborted && res.status != AimCastStatus::HitCast) {
            if (ctx.should_stop()) {
                res.status = AimCastStatus::Stopped;
                cancel_reason = "stopped";
            } else {
                res.status = AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
            }
        }
        const double total_ms = std::max(0.0, (ctx.clock->now_s() - aim_started_s) * 1000.0);
        funnel.record_stage_ms(FunnelStage::Aim, total_ms);
        if (first_hit_ms >= 0.0) funnel.record_stage_ms(FunnelStage::AimFirstLocate, first_hit_ms);
        if (verify2_passes > 0) funnel.record_stage_ms(FunnelStage::AimSecondVerify, verify2_ms);
        PETIT_DBG_LOG(
            ctx,
            "[TELEM][AIM] algo=six_pond strat=six_pond_turbo_v4 status=" +
                std::string(aim_status_to_tag(res.status)) +
                " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                " locate1_ms=" + std::to_string(first_hit_ms >= 0.0 ? static_cast<int>(std::lround(first_hit_ms)) : -1) +
                " verify2_ms=" + std::to_string(static_cast<int>(std::lround(verify2_ms))) +
                " cap_ms=" + std::to_string(static_cast<int>(std::lround(cap_ms))) +
                " cap_n=" + std::to_string(cap_calls) +
                " model_ms=" + std::to_string(static_cast<int>(std::lround(bobber_ms + fish_ms))) +
                " bobber_ms=" + std::to_string(static_cast<int>(std::lround(bobber_ms))) +
                " bobber_n=" + std::to_string(bobber_calls) +
                " fish_ms=" + std::to_string(static_cast<int>(std::lround(fish_ms))) +
                " fish_n=" + std::to_string(fish_calls) +
                " v_pass=" + std::to_string(verify2_passes) +
                " v_nudge=" + std::to_string(judgements_used) +
                " v_reloc=" + std::to_string(verify2_relocates) +
                " cancel_ms=" + std::to_string(static_cast<int>(std::lround(cancel_ms))) +
                " frames=" + std::to_string(loop_frames) +
                " ret_ms=" + std::to_string(first_reticle_ms >= 0.0 ? static_cast<int>(std::lround(first_reticle_ms)) : -1) +
                " jump1_ms=" + std::to_string(step1_ms >= 0.0 ? static_cast<int>(std::lround(step1_ms)) : -1) +
                " init_d=" + std::to_string(init_dist_720 >= 0.0 ? static_cast<int>(std::lround(init_dist_720)) : -1) +
                " j1_d=" + std::to_string(jump1_err_720 >= 0.0 ? static_cast<int>(std::lround(jump1_err_720)) : -1) +
                " fin_d=" + std::to_string(final_dist_720 >= 0.0 ? static_cast<int>(std::lround(final_dist_720)) : -1) +
                " fin_dy=" + std::to_string(static_cast<int>(std::lround(final_dy_720))) +
                " kx=" + std::to_string(static_cast<int>(std::lround(live_gain.kx * 100.0))) +
                "% ky=" + std::to_string(static_cast<int>(std::lround(live_gain.ky_up * 100.0))) +
                "% reason=" + cancel_reason);
        PETIT_DBG_LOG(
            ctx,
            "[SIX][TURBO_CAST] pond=" + std::string(p.pond_id) +
                " mode=" + std::string(mode_cold ? "cold" : "warm") +
                " judgements=" + std::to_string(judgements_used) + "/" + std::to_string(max_judgements) +
                " step1_ms=" + std::to_string(step1_ms >= 0.0 ? static_cast<int>(std::lround(step1_ms)) : -1) +
                " step2_ms=" + std::to_string(step2_ms >= 0.0 ? static_cast<int>(std::lround(step2_ms)) : -1) +
                " total_ms=" + std::to_string(static_cast<int>(std::lround(total_ms))) +
                " kx=" + format_fixed(live_gain.kx, 2) +
                " ky=" + format_fixed(live_gain.ky_up, 2) +
                " err_px=" + std::to_string(final_dist_720 >= 0.0 ? static_cast<int>(std::lround(final_dist_720)) : -1) +
                " outcome=" + std::string(aim_status_to_tag(res.status)) +
                " wet_retract=" + std::to_string(wet_retracted ? 1 : 0) +
                " reason=" + cancel_reason);
    };

    auto capture_frame = [&]() -> Result<Image> {
        const double t0 = ctx.clock->now_s();
        auto cap = ctx.frames->capture();
        const double dt = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
        cap_ms += dt;
        ++cap_calls;
        funnel.record_stage_ms(FunnelStage::Capture, dt);
        return cap;
    };

    auto detect_bobber = [&](const ImageView& fv, std::optional<Point> pred, int none_streak_cur,
                             bool fast_yolo_recovery = false) -> BobberHit {
        const double t0 = ctx.clock->now_s();
        if (p.bobber_detect_fn) {
            BobberHit injected = p.bobber_detect_fn(fv, pred);
            const double dt = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
            bobber_ms += dt;
            ++bobber_calls;
            funnel.record_stage_ms(FunnelStage::Recognition, dt);
            return injected;
        }
        BobberHit out = ctx.vision->bobber.detect(fv, *ctx.mapper, pred, reticle_ai, cfg.use_onnx);
        const std::optional<Point> anchor_pred =
            pred.has_value()
                ? pred
                : ((res.final_bobber.x > 0 && res.final_bobber.y > 0)
                       ? std::optional<Point>(res.final_bobber)
                       : res.initial_bobber);
        const int yolo_streak_min = fast_yolo_recovery ? 1 : 3;
        if (out.state == BobberState::None && none_streak_cur >= yolo_streak_min && cfg.use_onnx &&
            ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready() &&
            ctx.coastal_ai->fish.is_multiclass_6() && (t0 - last_aim_ring_yolo_t) >= 0.12) {
            last_aim_ring_yolo_t = t0;
            const auto all = ctx.coastal_ai->fish.detect_all_classes(
                fv, /*conf_fish=*/2.0, /*conf_gold=*/2.0, /*conf_bobber=*/2.0, /*conf_aim_ring=*/0.40, 0.45);
            const FishDetBox* best = nullptr;
            double best_key = -1e9;
            for (const auto& ring : all.aim_rings) {
                const Point pt{static_cast<int>(std::lround(0.5 * (ring.x1 + ring.x2))),
                               static_cast<int>(std::lround(0.5 * (ring.y1 + ring.y2)))};
                double key = ring.score;
                if (anchor_pred.has_value()) {
                    const double d720 = std::hypot(static_cast<double>(pt.x - anchor_pred->x),
                                                   static_cast<double>(pt.y - anchor_pred->y)) / s;
                    if (d720 > 320.0) continue;
                    key -= d720 * 0.0005;
                }
                if (best == nullptr || key > best_key) {
                    best = &ring;
                    best_key = key;
                }
            }
            if (best != nullptr && reticle_ai != nullptr && reticle_ai->ready()) {
                const Point pt{static_cast<int>(std::lround(0.5 * (best->x1 + best->x2))),
                               static_cast<int>(std::lround(0.5 * (best->y1 + best->y2)))};
                const bool is_solid = (best->raw_class_id == kBppFishClassAimSolid);
                if (const auto cls = reticle_ai->classify(fv, pt.x, pt.y, s, 1.0); cls.has_value()) {
                    const double p_none = cls->probs[static_cast<std::size_t>(ReticleClass::None)];
                    const double p_miss = cls->probs[static_cast<std::size_t>(ReticleClass::Miss)];
                    const double p_solid = cls->probs[static_cast<std::size_t>(ReticleClass::Solid)];
                    const double p_red = cls->probs[static_cast<std::size_t>(ReticleClass::Red)];
                    BobberState resolved = BobberState::None;
                    if (p_none >= 0.80 ||
                        (cls->label == ReticleClass::None && p_solid < 0.25 && p_miss < 0.25 && p_red < 0.25)) {
                        resolved = BobberState::None;
                    } else if (p_red >= 0.65 && p_red >= p_solid && p_red >= p_miss) {
                        resolved = BobberState::Red;
                    } else if ((p_solid >= 0.72 || (is_solid && p_solid >= 0.50)) &&
                               p_solid > p_miss && p_miss < 0.25) {
                        resolved = BobberState::Hit;
                    } else {
                        resolved = BobberState::Miss;
                    }
                    if (resolved != BobberState::None) {
                        out.center = pt;
                        out.score = (resolved == BobberState::Red) ? p_red : best->score;
                        out.state = resolved;
                        out.ai_used = true;
                        out.ai_label = cls->label;
                        out.ai_confidence = cls->confidence;
                        out.ai_probs = cls->probs;
                    }
                }
            }
        }
        if (out.state == BobberState::Red && anchor_pred.has_value()) {
            const int right_hud_x = static_cast<int>(std::lround(safe.right() - 200.0 * s));
            const int right_hud_y = static_cast<int>(std::lround(safe.y + 270.0 * s));
            const double jump_720 =
                std::hypot(static_cast<double>(out.center.x - anchor_pred->x),
                           static_cast<double>(out.center.y - anchor_pred->y)) / s;
            if (out.center.x >= right_hud_x && out.center.y >= right_hud_y && jump_720 > 300.0) {
                out = BobberHit{};
            }
        }
        const double dt = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
        bobber_ms += dt;
        ++bobber_calls;
        funnel.record_stage_ms(FunnelStage::Recognition, dt);
        return out;
    };

    auto detect_fish_local = [&](const ImageView& fv, Point center, int half_720) -> std::vector<FishShadow> {
        const double t0 = ctx.clock->now_s();
        std::vector<FishShadow> hits;
        if (p.local_fish_detect_fn) {
            const int half = std::max(120, static_cast<int>(std::lround(static_cast<double>(half_720) * s)));
            const int x0 = std::clamp(center.x - half, 0, std::max(0, fv.width() - 1));
            const int y0 = std::clamp(center.y - half, 0, std::max(0, fv.height() - 1));
            const int x1 = std::clamp(center.x + half, x0 + 1, fv.width());
            const int y1 = std::clamp(center.y + half, y0 + 1, fv.height());
            hits = p.local_fish_detect_fn(fv, Rect{x0, y0, x1 - x0, y1 - y0});
        }
        if (hits.empty() && p.live_fish_detect_fn) {
            hits = p.live_fish_detect_fn(fv);
        }
        const double dt = std::max(0.0, (ctx.clock->now_s() - t0) * 1000.0);
        fish_ms += dt;
        ++fish_calls;
        funnel.record_stage_ms(FunnelStage::Recognition, dt);
        return hits;
    };

    auto abort_stamina = [&](const Image& frame, services::EatTriggerSource trigger) -> AimCastOutcome {
        const services::EatTriggerSource resolved =
            (trigger != services::EatTriggerSource::None)
                ? trigger
                : ((pending_stamina_trigger != services::EatTriggerSource::None)
                       ? pending_stamina_trigger
                       : services::EatTriggerSource::AimLowStaminaToast);
        FoodStatus diag = last_stamina_food_status;
        if (!has_last_stamina_food_status && ctx.food != nullptr && !frame.empty()) {
            diag = ctx.food->inspect(frame.view(), *ctx.mapper);
        }
        services::AimStaminaAbortRecord rec{};
        rec.trigger = resolved;
        rec.zero_score = diag.zero_score;
        rec.zero_geom_ok = diag.zero_geometry_ok;
        rec.toast_score = diag.toast_score;
        rec.slot_visible = diag.food_slot_visible;
        rec.food_configured = diag.food_configured;
        rec.eat_pt = ctx.mapper->bottom_anchored_point("eat_button");
        services::set_last_aim_stamina_abort_record(rec);
        res.stamina_exhausted = true;
        res.cancelled = true;
        res.cast_released = false;
        res.status = AimCastStatus::StaminaExhausted;
        res.last_frame = frame.clone();
        if (!ctx.touch->up(0)) ctx.touch->release_all();
        cancel_reason = "stamina";
        emit_telem();
        return res;
    };

    auto cancel_flick_cast = [&](bool already_invalid, double knob_red_hint = -1.0,
                                 bool forbid_strong_red_exempt = false,
                                 bool prefer_origin_when_invalid = true) {
        const double c_t0 = ctx.clock->now_s();
        if (ctx.should_stop() || capture_aborted) {
            if (!ctx.touch->up(0)) ctx.touch->release_all();
            res.cancelled = true;
            res.cast_released = false;
            cancel_ms += std::max(0.0, (ctx.clock->now_s() - c_t0) * 1000.0);
            return;
        }
        const bool stick_displaced = (std::hypot(stick_x, stick_y) >= 4.0);
        const bool never_saw =
            !reticle_ever_seen && !knob_red_ever_seen &&
            (last_seen_state == BobberState::None) &&
            (res.final_bobber.x == 0 && res.final_bobber.y == 0) &&
            !stick_displaced;
        // 仅允许调用方显式传入当帧实测红球像素（knob_red_hint >= 280）且未禁用豁免时走强红直抬，
        // 绝不回退读历史红球值（避免 Phase 0 挽救脱红后 red_ring/confirm_red 误豁免湿撤）；
        // start_red 经 68px 挽救位移或跨隔堤衰减瞬红（forbid_strong_red_exempt=true）必须安全回拖确认稳态红再抬手。
        const bool strong_red_exempt =
            already_invalid && !forbid_strong_red_exempt && (knob_red_hint >= 280.0);
        bool red_confirmed = strong_red_exempt;

        if (!never_saw && !strong_red_exempt) {
            const bool is_single_pool = (target_side_for_pond(p.pond_id) == std::optional<int>(0));
            const Point origin_pt{
                std::clamp(cast_pt.x, drag_x0, drag_x1),
                std::clamp(cast_pt.y, drag_y0, drag_y1),
            };
            const Point south_pt{
                std::clamp(cast_pt.x, drag_x0, drag_x1),
                std::clamp(drag_y1, drag_y0, drag_y1),
            };
            const Point south_east_pt{drag_x1, drag_y1};
            const Point east_pt{drag_x1, std::clamp(cast_pt.y, drag_y0, drag_y1)};
            // Phase 1/R31：单池（A1/B1）默认纯东灰砖庭院 east_pt；双池默认正南 south_pt；
            // Dry-SDF 优先以出圈点 p0 为绝对锚点预测落点（免疫 out_of_range 饱和失真），并支持单池正北干步道兜底。
            Point cancel_pt = is_single_pool ? east_pt : south_pt;
            bool has_dry_secondary = false;
            Point dry_secondary_pt{};
            bool north_dry_in_sdf = false;
            bool north_west_dry_in_sdf = false;
            bool south_west_dry_in_sdf = false;
            if ((already_invalid && prefer_origin_when_invalid) || (stick_displaced && !reticle_ever_seen)) {
                cancel_pt = origin_pt;
            } else if (!already_invalid && (res.final_bobber.x != 0 || res.final_bobber.y != 0) &&
                       !p.cancel_mask_small.empty() && p.cancel_mask_small.channels() == 1) {
                const SixPondWaterSdf dry_sdf = compute_dry_sdf_small(p.cancel_mask_small);
                const Point bobber_720{
                    static_cast<int>(std::lround(static_cast<double>(res.final_bobber.x) / s)),
                    static_cast<int>(std::lround(static_cast<double>(res.final_bobber.y) / s)),
                };
                std::optional<Point> p0_anchor_720;
                if (res.initial_bobber.has_value() &&
                    (res.initial_bobber->x > 0 || res.initial_bobber->y > 0)) {
                    p0_anchor_720 = Point{
                        static_cast<int>(std::lround(static_cast<double>(res.initial_bobber->x) / s)),
                        static_cast<int>(std::lround(static_cast<double>(res.initial_bobber->y) / s)),
                    };
                }
                const SixPondDryCancelPlan dry_plan = plan_dry_sdf_cancel_targets(
                    dry_sdf, bobber_720, stick_x, stick_y, live_gain,
                    cast_pt, drag_x0, drag_y0, drag_x1, drag_y1, s, kMaxStickR720, p0_anchor_720);
                if (dry_plan.valid) {
                    cancel_pt = dry_plan.primary_pt;
                    has_dry_secondary = dry_plan.has_secondary;
                    dry_secondary_pt = dry_plan.secondary_pt;
                }
                if (dry_sdf.valid()) {
                    const Point anc = p0_anchor_720.value_or(bobber_720);
                    const double kx_eff = std::clamp(live_gain.kx, 0.45, SixPondFlickGainStore::kMaxGain);
                    const double ky_u = std::clamp(live_gain.ky_up, 0.35, SixPondFlickGainStore::kMaxGain);
                    const double ky_d = std::clamp(live_gain.ky_dn, 0.35, SixPondFlickGainStore::kMaxGain);
                    for (const double pull_px : {260.0, 340.0}) {
                        const double ny_pred = std::max(20.0, static_cast<double>(anc.y) - pull_px * ky_u);
                        if (ny_pred >= 16.0 && ny_pred <= 620.0 &&
                            dry_sdf.dist_720(static_cast<double>(anc.x), ny_pred) >= 16.0) {
                            north_dry_in_sdf = true;
                            break;
                        }
                    }
                    const double nw_x = std::clamp(static_cast<double>(anc.x) - 260.0 * kx_eff, 24.0, 1256.0);
                    const double nw_y = std::clamp(static_cast<double>(anc.y) - 260.0 * ky_u, 20.0, 620.0);
                    if (dry_sdf.dist_720(nw_x, nw_y) >= 20.0) {
                        north_west_dry_in_sdf = true;
                    }
                    const double sw_x = std::clamp(static_cast<double>(anc.x) - 340.0 * kx_eff, 24.0, 1256.0);
                    const double sw_y = std::clamp(static_cast<double>(anc.y) + 135.0 * ky_d, 24.0, 696.0);
                    if (dry_sdf.dist_720(sw_x, sw_y) >= 28.0) {
                        south_west_dry_in_sdf = true;
                    }
                }
            }
            for (int step = 1; step <= 3 && !ctx.should_stop(); ++step) {
                const double f = static_cast<double>(step) / 3.0;
                const int tx = static_cast<int>(std::lround(cur_ax + (cancel_pt.x - cur_ax) * f));
                const int ty = static_cast<int>(std::lround(cur_ay + (cancel_pt.y - cur_ay) * f));
                if (!ctx.touch->move(0, tx, ty)) break;
                if (step < 3) ctx.clock->sleep_s(0.010);
            }
            cur_ax = cancel_pt.x;
            cur_ay = cancel_pt.y;
            // Phase 1/R32/R38：干撤红球确认要求连续 2 帧稳态红 (>=280px，首轮 6×26ms=156ms，若末帧刚好首红 streak==1 补 1 帧 28ms 确认防刚变红就被拉回水里)。
            int cancel_red_streak = 0;
            for (int poll = 0; poll < 7 && !ctx.should_stop(); ++poll) {
                if (poll == 6 && cancel_red_streak == 0) {
                    break;
                }
                ctx.clock->sleep_s((poll == 6) ? 0.028 : 0.026);
                auto chk = capture_frame();
                if (!chk.ok()) {
                    capture_aborted = true;
                    break;
                }
                const auto kr = BobberDetector::detect_cast_knob_red_invalid(chk.value.view(), *ctx.mapper, cast_pt);
                if (kr.is_red_invalid && kr.red_pixels_720 >= 280.0) {
                    if (++cancel_red_streak >= 2) {
                        red_confirmed = true;
                        break;
                    }
                } else {
                    cancel_red_streak = 0;
                }
            }
            // 安全有界兜底：
            // 1) 优先 Dry-SDF 次优高余量干地（与主点夹角 >=40°）；
            // 2) 严禁在 !already_invalid（起手 p0 在水中央）时把 origin_pt 放进兜底（R31 A2 因此把竿拖回水里湿撤 3 次！）；
            // 3) 仅 already_invalid 时优先回 origin_pt；双池按 south -> south_east -> east -> north(dry) 干岸兜底。
            if (!red_confirmed && !ctx.should_stop() && !capture_aborted) {
                std::vector<Point> fallbacks;
                fallbacks.reserve(6);
                auto push_if_far = [&](Point pt) {
                    if (std::hypot(static_cast<double>(cur_ax - pt.x),
                                   static_cast<double>(cur_ay - pt.y)) <= 12.0 * s) {
                        return;
                    }
                    for (const auto& prev : fallbacks) {
                        if (std::hypot(static_cast<double>(prev.x - pt.x),
                                       static_cast<double>(prev.y - pt.y)) <= 12.0 * s) {
                            return;
                        }
                    }
                    fallbacks.push_back(pt);
                };
                if (has_dry_secondary) {
                    push_if_far(dry_secondary_pt);
                }
                const bool north_edge_dry = is_north_edge_dry_in_mask(p.cancel_mask_small);
                if (is_single_pool) {
                    push_if_far(east_pt);
                    // R39：B1 偏西远鱼 east_pt (+136px) 未达东墙时，右上东北干庭院 (+136px, -260px) 直抵干地（防 R38 01:03.750 B1 湿撤）。
                    const Point east_north_pt{
                        drag_x1,
                        std::max(drag_y0, cast_pt.y - static_cast<int>(std::lround(260.0 * s))),
                    };
                    push_if_far(east_north_pt);
                    // R31/R37：若北岸证干依次拉中北 (-260px) 与满幅正北 (drag_y0, -420px) 直抵宽北步道。
                    if (north_edge_dry || north_dry_in_sdf) {
                        const Point north_mid_pt{
                            std::clamp(cast_pt.x, drag_x0, drag_x1),
                            std::max(drag_y0, cast_pt.y - static_cast<int>(std::lround(260.0 * s))),
                        };
                        const Point north_full_pt{
                            std::clamp(cast_pt.x, drag_x0, drag_x1),
                            drag_y0,
                        };
                        push_if_far(north_mid_pt);
                        push_if_far(north_full_pt);
                    }
                    if (already_invalid) {
                        push_if_far(origin_pt);
                    }
                } else {
                    push_if_far(south_pt);
                    push_if_far(south_east_pt);
                    // R38/R39：仅在掩膜实证北岸/西北/西南为真干地时追加高北（-340px 越北墙，严守 ev.y>180）、西北干墙（+37° B2 秒红）与西南干撤点。
                    if (north_west_dry_in_sdf) {
                        const Point north_west_pt{
                            std::max(drag_x0, cast_pt.x - static_cast<int>(std::lround(260.0 * s))),
                            std::max(drag_y0, cast_pt.y - static_cast<int>(std::lround(260.0 * s))),
                        };
                        push_if_far(north_west_pt);
                    }
                    if (north_edge_dry || north_dry_in_sdf) {
                        const Point north_mid_pt{
                            std::clamp(cast_pt.x, drag_x0, drag_x1),
                            std::max(drag_y0, cast_pt.y - static_cast<int>(std::lround(260.0 * s))),
                        };
                        const Point north_high_pt{
                            std::clamp(cast_pt.x, drag_x0, drag_x1),
                            std::max(drag_y0, cast_pt.y - static_cast<int>(std::lround(340.0 * s))),
                        };
                        push_if_far(north_mid_pt);
                        push_if_far(north_high_pt);
                    }
                    if (south_west_dry_in_sdf) {
                        const Point south_west_far_pt{
                            std::max(drag_x0, cast_pt.x - static_cast<int>(std::lround(340.0 * s))),
                            drag_y1,
                        };
                        push_if_far(south_west_far_pt);
                    }
                    if (already_invalid) {
                        push_if_far(origin_pt);
                    }
                }
                for (std::size_t fi = 0; fi < fallbacks.size() && !red_confirmed && !ctx.should_stop() && !capture_aborted; ++fi) {
                    const Point fb = fallbacks[fi];
                    for (int step = 1; step <= 2 && !ctx.should_stop(); ++step) {
                        const double f = static_cast<double>(step) / 2.0;
                        if (!ctx.touch->move(0,
                                             static_cast<int>(std::lround(cur_ax + (fb.x - cur_ax) * f)),
                                             static_cast<int>(std::lround(cur_ay + (fb.y - cur_ay) * f)))) {
                            break;
                        }
                        if (step < 2) ctx.clock->sleep_s(0.010);
                    }
                    cur_ax = fb.x;
                    cur_ay = fb.y;
                    // R32/R38：兜底轮询 6×26ms=156ms（>=280px 连续 2 帧），末帧首红 streak==1 补 1 帧 28ms 确认防错过刚抵岸红球。
                    constexpr int kFallbackPolls = 6;
                    int fb_red_streak = 0;
                    for (int poll = 0; poll < kFallbackPolls + 1 && !ctx.should_stop() && !capture_aborted; ++poll) {
                        if (poll == kFallbackPolls && fb_red_streak == 0) {
                            break;
                        }
                        ctx.clock->sleep_s((poll == kFallbackPolls) ? 0.028 : 0.026);
                        auto chk = capture_frame();
                        if (!chk.ok()) {
                            capture_aborted = true;
                            break;
                        }
                        const auto kr =
                            BobberDetector::detect_cast_knob_red_invalid(chk.value.view(), *ctx.mapper, cast_pt);
                        if (kr.is_red_invalid && kr.red_pixels_720 >= 280.0) {
                            if (++fb_red_streak >= 2) {
                                red_confirmed = true;
                                break;
                            }
                        } else {
                            fb_red_streak = 0;
                        }
                    }
                }
            }
        }
        const double up_ts_cancel = ctx.clock->now_s();
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
        }
        if (!ctx.should_stop() && !capture_aborted && ctx.hud_probe != nullptr) {
            const bool need_wet_guard = (!red_confirmed && stick_displaced);
            const int max_polls = strong_red_exempt ? 6 : (need_wet_guard ? 10 : 9);
            const double poll_dt = strong_red_exempt ? 0.032 : 0.040;
            bool idle_restored = false;
            int idle_streak = 0;
            Image last_after;
            for (int poll = 0; poll < max_polls && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(poll_dt);
                auto chk = capture_frame();
                if (!chk.ok()) {
                    capture_aborted = true;
                    break;
                }
                const bool is_idle = ctx.hud_probe->is_idle_hud(chk.value.view(), *ctx.mapper);
                const double since_up_s = ctx.clock->now_s() - up_ts_cancel;
                if (need_wet_guard) {
                    // 未确认红球即抬手且摇杆曾移出原点：起竿飞行初期 (<0.24s) 忽略瞬时 is_idle_hud（对齐 Run20 护栏），
                    // >=0.24s 后须连续 2 帧空闲才放行，彻底杜绝 R20 #13 隐性湿撤漏检连环触发 no_reticle_spawn 与 5.7s 复位。
                    if (since_up_s >= 0.239 && is_idle) {
                        if (++idle_streak >= 2) {
                            idle_restored = true;
                            break;
                        }
                    } else {
                        idle_streak = 0;
                    }
                } else if (is_idle) {
                    idle_restored = true;
                    break;
                }
                last_after = std::move(chk.value);
            }
            if (!idle_restored && !last_after.empty() && !ctx.should_stop() && !capture_aborted) {
                const bool active_cast =
                    TemplateHudProbe::is_positive_active_fishing_hud(last_after.view(), *ctx.mapper) ||
                    (!red_confirmed && stick_displaced);
                if (active_cast) {
                    const double wait_left = 0.85 - (ctx.clock->now_s() - up_ts_cancel);
                    if (wait_left > 0.0) ctx.clock->sleep_s(wait_left);
                    if (!ctx.should_stop()) {
                        auto fcap = capture_frame();
                        if (!fcap.ok()) {
                            capture_aborted = true;
                        } else {
                            const ImageView rv = fcap.value.view();
                            if (!ctx.hud_probe->is_idle_hud(rv, *ctx.mapper)) {
                                const RetractLineOutcome retract_out =
                                    retract_line_if_active_detailed(ctx, rv, 0.0, nullptr, 3);
                                if (retract_out == RetractLineOutcome::RetractedToIdle) {
                                    wet_retracted = true;
                                    detail::emit_info(ctx, "[SIX][TURBO_CAST] cancel_cast wet-release auto retracted pond=" +
                                                               std::string(p.pond_id));
                                } else if (retract_out == RetractLineOutcome::RetractFailed) {
                                    detail::emit_info(ctx, "[SIX][TURBO_CAST] cancel_cast wet-release retract failed pond=" +
                                                               std::string(p.pond_id));
                                } else if (retract_out == RetractLineOutcome::Aborted) {
                                    detail::emit_info(ctx, "[SIX][TURBO_CAST] cancel_cast wet-release retract aborted pond=" +
                                                               std::string(p.pond_id));
                                }
                            }
                        }
                    }
                }
            }
        }
        if (capture_aborted) {
            res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
            cancel_reason = ctx.should_stop() ? "stopped" : "capture_failed";
        }
        res.cancelled = true;
        res.cast_released = false;
        cancel_ms += std::max(0.0, (ctx.clock->now_s() - c_t0) * 1000.0);
    };

    auto check_frame_stamina_and_toasts = [&](const Image& frame, bool reticle_vis, bool is_red,
                                              int none_streak_cur, bool& out_rejected) -> bool {
        out_rejected = false;
        const ImageView fv = frame.view();
        bool stamina_healthy = false;
        if (ctx.food != nullptr) {
            const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
            last_stamina_food_status = fst;
            has_last_stamina_food_status = true;
            if (fst.hunger_zero || fst.low_stamina_toast) {
                if (++visual_stamina_streak >= 2) {
                    pending_stamina_trigger = fst.hunger_zero
                                                  ? services::EatTriggerSource::AimHungerZero
                                                  : services::EatTriggerSource::AimLowStaminaToast;
                    return true;
                }
            } else {
                visual_stamina_streak = 0;
                stamina_healthy = !fst.food_bag_open;
            }
        }
        const double now = ctx.clock->now_s();
        const bool need_ocr =
            ctx.ocr != nullptr &&
            (!stamina_healthy || is_red || (!reticle_vis && none_streak_cur >= 2)) &&
            ((now - last_stamina_ocr_t) >= 0.35) &&
            fishing_core::has_center_toast_pill(fv, *ctx.mapper);
        if (need_ocr) {
            last_stamina_ocr_t = now;
            const auto texts = fishing_core::ocr_center_toast_cached(ctx, fv);
            if (is_no_stamina_texts(texts)) {
                pending_stamina_trigger = services::EatTriggerSource::AimOcrNoStamina;
                return true;
            }
            if (is_reject_cast_texts(texts)) {
                out_rejected = true;
            }
        }
        return false;
    };

    // 0. 按下抛竿键（含单帧黑屏瞬态重试保护）
    double down_ts = ctx.clock->now_s();
    bool down_ok = false;
    for (int attempt = 1; attempt <= 2 && !ctx.should_stop(); ++attempt) {
        down_ts = ctx.clock->now_s();
        if (ctx.touch->down(0, cast_pt.x, cast_pt.y)) {
            down_ok = true;
            break;
        }
        if (attempt == 1) {
            ctx.clock->sleep_s(0.120);
            (void)capture_frame();
        }
    }
    if (!down_ok) {
        res.cancelled = true;
        res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
        cancel_reason = "touch_down_failed";
        emit_telem();
        return res;
    }
    // 跳过按竿前 ~135ms 必然无圈窗口
    ctx.clock->sleep_s(0.135);

    const double started = ctx.clock->now_s();
    res.final_fish = p.target_xy;
    Point cur_fish = p.target_xy;
    bool ever_saw_real_fish = false;
    double last_real_fish_t = started;

    // Phase 0：等待抛竿白圈首次出现
    Image spawn_frame;
    BobberHit spawn_bh{};
    int spawn_none_streak = 0;
    int spawn_red_streak = 0;
    bool tried_zero_detect_nudge = false;
    bool start_red_rescue_tried = false;
    double start_red_rescue_t = -1.0;
    double start_red_init_px = 0.0;
    // R25：Phase 0 等圈超时由 0.95s 放宽至 1.15s（正常 340–490ms 立即跳出零额外耗时，抗 CPU/延迟抖动防 1.9s no_reticle_spawn）
    while (!ctx.should_stop() && (ctx.clock->now_s() - down_ts) < 1.15) {
        auto cap = capture_frame();
        if (!cap.ok()) {
            capture_aborted = true;
            cancel_flick_cast(false);
            res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
            cancel_reason = "capture_failed";
            emit_telem();
            return res;
        }
        const double cap_t = ctx.clock->now_s();
        ++loop_frames;
        const ImageView fv = cap.value.view();
        perception::FramePerception fp;
        fp.reset_for_frame(fv, ++frame_seq);
        perception::onnx::ScopedFramePerception fp_scope(fp, /*detach_on_exit=*/true);
        const double now = cap_t;

        BobberHit bh = detect_bobber(fv, std::nullopt, spawn_none_streak);
        last_seen_state = bh.state;

        bool toast_rej = false;
        if (check_frame_stamina_and_toasts(cap.value,
                                           bh.state == BobberState::Hit || bh.state == BobberState::Miss,
                                           bh.state == BobberState::Red,
                                           spawn_none_streak, toast_rej)) {
            return abort_stamina(cap.value, pending_stamina_trigger);
        }
        if (toast_rej) {
            cancel_flick_cast(false);
            res.cast_rejected = true;
            res.status = AimCastStatus::CastRejected;
            res.last_frame = std::move(cap.value);
            cancel_reason = "toast_reject";
            emit_telem();
            return res;
        }

        if (bh.state != BobberState::Hit && (now - down_ts) >= kCastInvalidEarlyCheckS) {
            const auto kr = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
            if (kr.is_red_invalid) {
                knob_red_ever_seen = true;
                // R5：起手零点红球单次 68px 微斜坡朝目标鱼影拉入水挽救（与 Run 127/128 实证最优包络一致）
                if (!start_red_rescue_tried && std::hypot(stick_x, stick_y) < 1.0) {
                    start_red_rescue_tried = true;
                    start_red_rescue_t = now;
                    start_red_init_px = kr.red_pixels_720;
                    double rvx = static_cast<double>(p.target_xy.x - p.feet_pt.x);
                    double rvy = static_cast<double>(p.target_xy.y - p.feet_pt.y);
                    const double rlen = std::hypot(rvx, rvy);
                    if (rlen < 1.0) {
                        rvx = 0.0;
                        rvy = -1.0;
                    } else {
                        rvx /= rlen;
                        rvy /= rlen;
                    }
                    // 起手零点红球单次 68px 斜坡入水挽救（R12 验证 115px 未降 start_red，棘轮回滚至 68px）
                    const int rax = std::clamp(
                        static_cast<int>(std::lround(cast_pt.x + rvx * 68.0 * s)), drag_x0, drag_x1);
                    const int ray = std::clamp(
                        static_cast<int>(std::lround(cast_pt.y + rvy * 68.0 * s)), drag_y0, drag_y1);
                    bool rescue_moved = true;
                    for (int st = 1; st <= 3 && !ctx.should_stop(); ++st) {
                        const double f = static_cast<double>(st) / 3.0;
                        if (!ctx.touch->move(0,
                                             static_cast<int>(std::lround(cur_ax + (rax - cur_ax) * f)),
                                             static_cast<int>(std::lround(cur_ay + (ray - cur_ay) * f)))) {
                            rescue_moved = false;
                            break;
                        }
                        if (st < 3) ctx.clock->sleep_s(0.012);
                    }
                    if (!rescue_moved || ctx.should_stop()) {
                        cancel_flick_cast(false);
                        res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
                        cancel_reason = ctx.should_stop() ? "stopped" : "touch_move_failed";
                        emit_telem();
                        return res;
                    }
                    cur_ax = rax;
                    cur_ay = ray;
                    stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
                    stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
                    ctx.clock->sleep_s(0.055);
                    continue;
                }
                if (start_red_rescue_tried && start_red_rescue_t >= 0.0 && (now - start_red_rescue_t) < 0.24) {
                    const bool no_drop =
                        (now - start_red_rescue_t) >= 0.11 && (kr.red_pixels_720 >= start_red_init_px * 0.85);
                    if (!no_drop) {
                        ctx.clock->sleep_s(0.045);
                        continue;
                    }
                }
                // R26/R32：start_red 挽救失败说明起手 origin_pt 150ms 前刚被实证为红球无效区，
                // 优先回拖 68px 回到 origin_pt 确认稳态红球秒干撤，严禁原地豁免（防湿抛）。
                cancel_flick_cast(/*already_invalid=*/true, kr.red_pixels_720,
                                  /*forbid_strong_red_exempt=*/start_red_rescue_tried,
                                  /*prefer_origin_when_invalid=*/start_red_rescue_tried);
                res.cast_rejected = true;
                res.invalid_knob_early_abort = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "start_red";
                emit_telem();
                return res;
            }
        }

        if (bh.state == BobberState::Red) {
            if (++spawn_red_streak >= 3) {
                cancel_flick_cast(/*already_invalid=*/true);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "red_ring";
                emit_telem();
                return res;
            }
            ctx.clock->sleep_s(0.032);
            continue;
        }
        spawn_red_streak = 0;

        if (bh.state == BobberState::Hit || bh.state == BobberState::Miss) {
            reticle_ever_seen = true;
            first_reticle_ms = std::max(0.0, (now - aim_started_s) * 1000.0);
            spawn_bh = bh;
            spawn_frame = std::move(cap.value);
            break;
        }
        ++spawn_none_streak;
        if (!tried_zero_detect_nudge && spawn_none_streak >= 3 && (now - down_ts) >= 0.40 &&
            std::hypot(stick_x, stick_y) < 2.0) {
            tried_zero_detect_nudge = true;
            double nvx = static_cast<double>(p.target_xy.x - p.feet_pt.x);
            double nvy = static_cast<double>(p.target_xy.y - p.feet_pt.y);
            const double nlen = std::hypot(nvx, nvy);
            if (nlen < 1.0) {
                nvx = 0.0;
                nvy = -1.0;
            } else {
                nvx /= nlen;
                nvy /= nlen;
            }
            const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + nvx * 48.0 * s)), drag_x0, drag_x1);
            const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + nvy * 48.0 * s)), drag_y0, drag_y1);
            bool nudge_moved = true;
            for (int st = 1; st <= 3 && !ctx.should_stop(); ++st) {
                const double f = static_cast<double>(st) / 3.0;
                if (!ctx.touch->move(0,
                                     static_cast<int>(std::lround(cur_ax + (nax - cur_ax) * f)),
                                     static_cast<int>(std::lround(cur_ay + (nay - cur_ay) * f)))) {
                    nudge_moved = false;
                    break;
                }
                if (st < 3) ctx.clock->sleep_s(0.012);
            }
            if (!nudge_moved || ctx.should_stop()) {
                cancel_flick_cast(false);
                res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
                cancel_reason = ctx.should_stop() ? "stopped" : "touch_move_failed";
                emit_telem();
                return res;
            }
            cur_ax = nax;
            cur_ay = nay;
            stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
            stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
            ctx.clock->sleep_s(0.050);
            continue;
        }
        ctx.clock->sleep_s(0.008);
    }

    if (!reticle_ever_seen) {
        cancel_flick_cast(false);
        res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
        cancel_reason = "no_reticle_spawn";
        emit_telem();
        return res;
    }

    // R38：对齐主瞄准器 AimSession::is_verified_solid_reticle_at 物理实线判据——
    // 1) 正中鱼心/内圈低虚线概率分级阈值（d<=20 && p_ms<0.12 放行 0.48，d<=36 && p_ms<0.18 放行 0.58）；
    // 2) 蘑菇帽/角色遮挡白实圈下半弧豁免（Hit 且 ai_label==None 或 bobber_vision:878 将几何实环降级为 Miss 但 p_ms<0.10 && p_sol>=0.28 && ring_cov>=0.58 && ring_transitions<=8）。
    auto is_solid_reticle = [](const BobberHit& h, double min_conf, double ref_dist_720) noexcept -> bool {
        if (h.state == BobberState::Hit) {
            if (!h.ai_used) return true;
            const double p_sol = h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
            const double p_ms = h.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
            const double eff_sol =
                (h.ai_label == ReticleClass::Solid) ? std::max(p_sol, h.ai_confidence) : p_sol;
            if (h.ai_label == ReticleClass::Solid && eff_sol >= min_conf && p_ms < 0.35) {
                return true;
            }
            if (p_ms >= 0.25) return false;
            if (h.ai_label == ReticleClass::None && p_ms < 0.22 && ref_dist_720 <= 26.0 &&
                h.ring_cov >= 0.55 && h.ring_transitions <= 8) {
                return true;
            }
            if (h.ai_label == ReticleClass::None && p_ms < 0.12 && p_sol >= 0.25 &&
                ref_dist_720 <= 18.0 && h.ring_cov >= 0.50 && h.ring_transitions <= 8) {
                return true;
            }
            if (h.ai_label != ReticleClass::Solid && p_sol < 0.72) return false;
            const double eff_min =
                (h.ai_label == ReticleClass::Solid && ref_dist_720 <= 20.0 && p_ms < 0.12)
                    ? std::min(min_conf, 0.48)
                    : ((h.ai_label == ReticleClass::Solid && ref_dist_720 <= 36.0 && p_ms < 0.18)
                           ? std::min(min_conf, 0.58)
                           : min_conf);
            return eff_sol >= eff_min;
        }
        if (h.state == BobberState::Miss && h.ai_used && h.ai_label == ReticleClass::None) {
            const double p_sol = h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
            const double p_ms = h.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
            if (p_ms < 0.10 && p_sol >= 0.28 && p_sol > p_ms * 3.0 && ref_dist_720 <= 26.0 &&
                h.ring_cov >= 0.58 && h.ring_transitions <= 8) {
                return true;
            }
        }
        return false;
    };

    auto nudge_point_inward = [&](Point pt, double min_clear_720, double max_shift_720) -> Point {
        if (p.active_sdf == nullptr || !p.active_sdf->valid()) {
            return pt;
        }
        const auto [nx720, ny720] = p.active_sdf->nudge_point_inward_720(
            static_cast<double>(pt.x) / s, static_cast<double>(pt.y) / s, min_clear_720, max_shift_720);
        return Point{static_cast<int>(std::lround(nx720 * s)),
                     static_cast<int>(std::lround(ny720 * s))};
    };

    Point p0 = spawn_bh.center;
    // 记录 p0 时刻的初始摇杆位置，端到端增益回写时减除 Phase 0 挽救/微推偏移，防止污染 (kx, ky)。
    const double stick_x0 = stick_x;
    const double stick_y0 = stick_y;
    Point f0 = p.target_xy;
    bool f0_was_real = false;
    res.initial_bobber = p0;
    res.final_bobber = p0;
    prev_bobber = p0;

    // R35/R39/R40：支持可选贴墙回退放宽包络；若在确认帧撞红（bh2==Red）且调用方提供 out_confirm_red，
    // 先把红球信号交回调用方尝试红球回退（不松手），否则必须走安全 Dry-SDF 干撤（already_invalid=false），
    // 严禁把摇杆拖回水面 origin_pt 导致湿抛自动收竿（R39 视频 03:59.0 B3 wet_retract=1 根因）。
    auto confirm_and_release = [&](Point first_bobber,
                                   const ImageView& /*trigger_fv*/,
                                   double max_d2_override = -1.0,
                                   double max_dy2_override = -1.0,
                                   bool* out_confirm_red = nullptr) -> std::optional<AimCastOutcome> {
        if (out_confirm_red != nullptr) {
            *out_confirm_red = false;
        }
        const double v2_t0 = ctx.clock->now_s();
        if (first_hit_ms < 0.0) {
            first_hit_ms = std::max(0.0, (v2_t0 - aim_started_s) * 1000.0);
        }
        Point anchor = first_bobber;
        for (int pass = 0; pass < 2 && !ctx.should_stop(); ++pass) {
            ++verify2_passes;
            ctx.clock->sleep_s((pass == 0) ? 0.028 : 0.022);
            if (ctx.should_stop()) {
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                cancel_flick_cast(false);
                res.status = AimCastStatus::Stopped;
                cancel_reason = "stopped";
                emit_telem();
                return res;
            }
            auto c2 = capture_frame();
            if (!c2.ok()) {
                capture_aborted = true;
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                cancel_flick_cast(false);
                res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
                emit_telem();
                return res;
            }
            const ImageView fv2 = c2.value.view();
            perception::FramePerception fp2;
            fp2.reset_for_frame(fv2, ++frame_seq);
            perception::onnx::ScopedFramePerception fp2_scope(fp2, /*detach_on_exit=*/true);
            const BobberHit bh2 = detect_bobber(fv2, anchor, 0);
            last_seen_state = bh2.state;
            if (bh2.state == BobberState::Red) {
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                if (out_confirm_red != nullptr) {
                    *out_confirm_red = true;
                    return std::nullopt;
                }
                // R40：仅当 Phase 0 实证过 origin_pt 为红球干地（start_red_rescue_tried）才允许回拖 origin_pt；
                // 起手在水内时必须走 Dry-SDF 安全干撤（already_invalid=false），严禁拖回水面湿抛。
                cancel_flick_cast(/*already_invalid=*/start_red_rescue_tried, 0.0, false,
                                  /*prefer_origin_when_invalid=*/start_red_rescue_tried);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(c2.value);
                cancel_reason = "confirm_red";
                emit_telem();
                return res;
            }
            const double d2_fish = std::hypot(static_cast<double>(bh2.center.x - cur_fish.x),
                                              static_cast<double>(bh2.center.y - cur_fish.y)) / s;
            const double dy2_below = static_cast<double>(bh2.center.y - cur_fish.y) / s;
            if (!is_solid_reticle(bh2, 0.65, d2_fish)) {
                if (bh2.state == BobberState::Miss) {
                    prev_bobber = bh2.center;
                    res.final_bobber = bh2.center;
                }
                // R38：pass==0 遇帽子遮挡瞬态低置信（非真虚线 p_ms<0.20）允许进 pass==1 再验一帧（+22ms），防单帧遮挡误拒已亮实线。
                const double p_ms2 = bh2.ai_used ? bh2.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)] : 1.0;
                if (pass == 0 && bh2.state != BobberState::None && p_ms2 < 0.20) {
                    anchor = bh2.center;
                    continue;
                }
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                return std::nullopt;
            }
            const double drift2 = std::hypot(static_cast<double>(bh2.center.x - anchor.x),
                                             static_cast<double>(bh2.center.y - anchor.y)) / s;
            anchor = bh2.center;
            prev_bobber = bh2.center;
            res.final_bobber = bh2.center;
            if (pass == 0 && drift2 > 12.0) {
                continue;
            }
            if (pass > 0 && drift2 > 12.0) {
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                return std::nullopt;
            }
            // R38/R39：放宽至完整鱼身包络（兼顾巨骨舌鱼 36px 体型，同时严挡 R36 54..62px 空水外缘假实线）；
            // 若由「撞红回退至上次已亮白实线位」或「贴南墙起手实线」显式传入 override，采用对应安全包络。
            const double max_d2_fish =
                (max_d2_override > 0.0)
                    ? max_d2_override
                    : ((judgements_used == 0) ? 40.0 : ((dy2_below <= 28.0) ? 55.0 : 52.0));
            const double max_dy2_below =
                (max_dy2_override > 0.0) ? max_dy2_override : ((judgements_used == 0) ? 26.0 : 38.0);
            if (ever_saw_real_fish && (d2_fish > max_d2_fish || dy2_below > max_dy2_below)) {
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                return std::nullopt;
            }
            if (p.authorize_release && !p.authorize_release(fv2, bh2.center)) {
                verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
                return std::nullopt;
            }
            verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);

            const bool stopped_before_up = ctx.should_stop();
            const bool up_ok = !stopped_before_up && ctx.touch->up(0);
            if (stopped_before_up || !up_ok) {
                if (!stopped_before_up || !ctx.touch->up(0)) ctx.touch->release_all();
                res.cast_released = false;
                res.hit_fish = false;
                res.cancelled = true;
                res.status = stopped_before_up ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
                cancel_reason = stopped_before_up ? "stopped" : "touch_up_failed";
                emit_telem();
                return res;
            }

            if (f0_was_real && ever_saw_real_fish && !ever_clipped && !ever_switched_fish &&
                verify2_relocates == 0 && std::hypot(stick_x, stick_y) <= 220.0) {
                const double fish_jump = std::hypot(static_cast<double>(cur_fish.x - f0.x),
                                                    static_cast<double>(cur_fish.y - f0.y)) / s;
                if (fish_jump <= 100.0) {
                    const double delta_sx = stick_x - stick_x0;
                    const double delta_sy = stick_y - stick_y0;
                    const double cl_x = ((f0.x - p0.x) - (cur_fish.x - bh2.center.x)) / s;
                    const double cl_y = ((f0.y - p0.y) - (cur_fish.y - bh2.center.y)) / s;
                    if (std::abs(delta_sx) >= 26.0 && cl_x * delta_sx > 0.0) {
                        const double obs_kx = cl_x / delta_sx;
                        if (obs_kx >= 1.15 * dpi_ratio) {
                            (void)flick_gains.observe_x(p.scene, obs_kx, dpi_ratio);
                        }
                    }
                    if (std::abs(delta_sy) >= 26.0 && cl_y * delta_sy > 0.0) {
                        (void)flick_gains.observe_y(p.scene, delta_sy, cl_y / delta_sy, dpi_ratio);
                    }
                }
            }

            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::HitCast;
            res.final_bobber = bh2.center;
            res.last_frame = std::move(c2.value);
            final_dist_720 = std::hypot(static_cast<double>(bh2.center.x - cur_fish.x),
                                        static_cast<double>(bh2.center.y - cur_fish.y)) / s;
            final_dy_720 = static_cast<double>(bh2.center.y - cur_fish.y) / s;
            detail::emit_info(
                ctx, "六池极速甩杆双帧实线放竿 [pond=" + std::string(p.pond_id) +
                         " mode=" + std::string(mode_cold ? "cold" : "warm") +
                         " j=" + std::to_string(judgements_used) + "/" + std::to_string(max_judgements) +
                         " conf=" + std::to_string(static_cast<int>(std::lround(bh2.ai_confidence * 100.0))) +
                         "% dist=" + std::to_string(static_cast<int>(std::lround(final_dist_720))) + "px]");
            emit_telem();
            return res;
        }
        verify2_ms += std::max(0.0, (ctx.clock->now_s() - v2_t0) * 1000.0);
        return std::nullopt;
    };

    // 出圈帧局部 ROI 刷新鱼影真位
    {
        const ImageView sfv = spawn_frame.view();
        perception::FramePerception sfp;
        sfp.reset_for_frame(sfv, ++frame_seq);
        perception::onnx::ScopedFramePerception sfp_scope(sfp, /*detach_on_exit=*/true);
        const auto fishes0 = detect_fish_local(sfv, p.target_xy, 165);
        const FishShadow* best0 = nullptr;
        double best0_d = 170.0;
        for (const auto& fh : fishes0) {
            const double d = std::hypot(static_cast<double>(fh.cx - p.target_xy.x),
                                        static_cast<double>(fh.cy - p.target_xy.y)) / s;
            if (d < best0_d) {
                best0_d = d;
                best0 = &fh;
            }
        }
        if (best0 != nullptr) {
            f0 = Point{best0->cx, best0->cy};
            f0_was_real = true;
            cur_fish = f0;
            res.final_fish = f0;
            ever_saw_real_fish = true;
            last_real_fish_t = ctx.clock->now_s();
        }
        // R41（R40 视频 02:35.667 A2 实锤）：若起手浮漂 p0 距初定远鱼 >160px，但脚下 <=65px 就有一条本池内高置信活鱼，
        // 直接就近先钓脚下鱼，杜绝先甩 400px 去左鱼再跨鱼切锁甩回右鱼的来回乱甩！
        const double d0_raw = std::hypot(static_cast<double>(f0.x - p0.x), static_cast<double>(f0.y - p0.y)) / s;
        if (d0_raw > 160.0 && (!p.authorize_release || p.authorize_release(sfv, p0))) {
            const auto near_p0_fishes = detect_fish_local(sfv, p0, 75);
            const FishShadow* best_near_p0 = nullptr;
            double best_near_p0_d = 65.0001;
            for (const auto& fh : near_p0_fishes) {
                if (fh.score < 0.70) continue;
                const double dp = std::hypot(static_cast<double>(fh.cx - p0.x),
                                             static_cast<double>(fh.cy - p0.y)) / s;
                if (dp < best_near_p0_d) {
                    const double fsdf = (p.active_sdf != nullptr && p.active_sdf->valid())
                                            ? p.active_sdf->dist_720(static_cast<double>(fh.cx) / s,
                                                                     static_cast<double>(fh.cy) / s)
                                            : 99.0;
                    if (fsdf >= 16.0 &&
                        (!p.authorize_release || p.authorize_release(sfv, Point{fh.cx, fh.cy}))) {
                        best_near_p0_d = dp;
                        best_near_p0 = &fh;
                    }
                }
            }
            if (best_near_p0 != nullptr) {
                f0 = Point{best_near_p0->cx, best_near_p0->cy};
                f0_was_real = true;
                cur_fish = f0;
                res.final_fish = f0;
                ever_saw_real_fish = true;
                ever_switched_fish = true;
                last_real_fish_t = ctx.clock->now_s();
            }
        }
    }

    const double ex0 = static_cast<double>(f0.x - p0.x) / s;
    const double ey0 = static_cast<double>(f0.y - p0.y) / s;
    const double d0 = std::hypot(ex0, ey0);
    init_dist_720 = d0;

    // 策略 2（混合两段甩杆）模式判定与岸壁 SDF 评估前置，供起手贴墙白实线直放与红球回退共享。
    const bool has_scene_cal =
        (live_gain.samples_x >= 1) || ((live_gain.samples_y_up + live_gain.samples_y_dn) >= 1);
    const double p0_sdf = (p.active_sdf != nullptr && p.active_sdf->valid())
                              ? p.active_sdf->dist_720(static_cast<double>(p0.x) / s, static_cast<double>(p0.y) / s)
                              : 99.0;
    const double f0_sdf = (p.active_sdf != nullptr && p.active_sdf->valid())
                              ? p.active_sdf->dist_720(static_cast<double>(f0.x) / s, static_cast<double>(f0.y) / s)
                              : 99.0;
    mode_cold = !has_scene_cal || (p0_sdf < 16.0 && f0_sdf < 24.0);

    // R39/R40：同时记录「最近一次已亮白实线摇杆位」与「本步拖曳前最近一次有效白水摇杆位（含 Miss 虚线）」；
    // 后续拖曳或确认帧若拉入南壁/岸沿红球（dragged_red / red_ring / confirm_red）：
    // - 优先退回已验证的白实线摇杆位；
    // - 若尚未亮过实线（如 B3@-37° 起手为虚线），沿来路回拉 55% 至墙边安全白水带复核（仍红再退回原白水起点），亮实线即放竿！
    bool has_last_solid = false;
    Point last_solid_stick{};
    Point last_solid_bobber{};
    bool has_prev_valid_stick = true;
    Point prev_valid_stick{cur_ax, cur_ay};
    Point prev_valid_bobber = p0;
    bool red_pullback_tried = false;

    const double signed_p0_below_dy = static_cast<double>(p0.y - f0.y) / s;
    const bool p0_auth_ok = (!p.authorize_release || p.authorize_release(spawn_frame.view(), p0));
    if (is_solid_reticle(spawn_bh, 0.65, d0) && p0_auth_ok && d0 <= 76.0 && signed_p0_below_dy <= 26.0) {
        has_last_solid = true;
        last_solid_stick = Point{cur_ax, cur_ay};
        last_solid_bobber = p0;
    }

    // R36/R39：起手 0 步正中鱼心（d0<=22, |ey0|<=14, dy_below<=10）或贴南壁鱼起手已亮高置信实线在鱼正上方
    // （f0_sdf<30 && d0<=56 && dy_below<=4，继续往下拉必然撞红，见 R38 视频 02:00.500 & 03:54.000）直接 0 步放竿！
    const bool p0_dead_center = (d0 <= 22.0 && std::abs(ey0) <= 14.0 && signed_p0_below_dy <= 10.0);
    const bool p0_wall_solid_above =
        (f0_sdf < 30.0 && d0 <= 56.0 && signed_p0_below_dy <= 4.0);
    if (is_solid_reticle(spawn_bh, 0.72, d0) && p0_auth_ok && (p0_dead_center || p0_wall_solid_above)) {
        const double ov_d = p0_wall_solid_above ? 62.0 : -1.0;
        const double ov_dy = p0_wall_solid_above ? 24.0 : -1.0;
        if (auto done = confirm_and_release(p0, spawn_frame.view(), ov_d, ov_dy); done.has_value()) {
            return *done;
        }
    }

    // R40：通用撞红单次回拉（有白实线优先退回原白实线位；无白实线则沿来路向有效白水前位回拉 55%，首帧仍红再退回原白水前位）。
    // 回拉成功亮实线即放竿；若仍失败，调用方必须走安全 Dry-SDF 干撤（already_invalid=false）杜绝湿抛。
    auto try_pullback_from_red = [&]() -> std::optional<AimCastOutcome> {
        if ((!has_last_solid && !has_prev_valid_stick) || red_pullback_tried || ctx.should_stop()) {
            return std::nullopt;
        }
        red_pullback_tried = true;
        const bool using_solid = has_last_solid;
        Point target_stick = last_solid_stick;
        Point search_bobber = last_solid_bobber;
        bool can_fallback_to_prev = false;
        if (!using_solid) {
            const double drag_len_720 =
                std::hypot(static_cast<double>(cur_ax - prev_valid_stick.x),
                           static_cast<double>(cur_ay - prev_valid_stick.y)) / s;
            if (drag_len_720 < 4.0) {
                return std::nullopt;
            }
            if (drag_len_720 >= 10.0) {
                // 从撞红位向原有效白水前位回拉 55%（即 prev + 0.45 * (cur - prev)），精准落到贴壁安全白水带。
                target_stick = Point{
                    std::clamp(static_cast<int>(std::lround(prev_valid_stick.x + 0.45 * (cur_ax - prev_valid_stick.x))),
                               drag_x0, drag_x1),
                    std::clamp(static_cast<int>(std::lround(prev_valid_stick.y + 0.45 * (cur_ay - prev_valid_stick.y))),
                               drag_y0, drag_y1),
                };
                search_bobber = Point{
                    std::clamp(static_cast<int>(std::lround(prev_valid_bobber.x + 0.45 * (cur_fish.x - prev_valid_bobber.x))),
                               16, std::max(16, frame_w - 17)),
                    std::clamp(static_cast<int>(std::lround(prev_valid_bobber.y + 0.45 * (cur_fish.y - prev_valid_bobber.y))),
                               16, std::max(16, frame_h - 17)),
                };
                can_fallback_to_prev =
                    (std::hypot(static_cast<double>(target_stick.x - prev_valid_stick.x),
                                static_cast<double>(target_stick.y - prev_valid_stick.y)) / s) >= 8.0;
            } else {
                target_stick = prev_valid_stick;
                search_bobber = prev_valid_bobber;
            }
        }

        auto move_stick_to = [&](Point dst) -> bool {
            for (int st = 1; st <= 2 && !ctx.should_stop(); ++st) {
                const double frac = static_cast<double>(st) / 2.0;
                const int tx = static_cast<int>(std::lround(cur_ax + (dst.x - cur_ax) * frac));
                const int ty = static_cast<int>(std::lround(cur_ay + (dst.y - cur_ay) * frac));
                if (!ctx.touch->move(0, tx, ty)) {
                    return false;
                }
                if (st < 2) ctx.clock->sleep_s(0.010);
            }
            cur_ax = dst.x;
            cur_ay = dst.y;
            stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
            stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
            return !ctx.should_stop();
        };

        if (!move_stick_to(target_stick)) {
            return std::nullopt;
        }
        ctx.clock->sleep_s(0.085);

        bool did_full_prev_fallback = false;
        for (int prf = 0; prf < 3 && !ctx.should_stop(); ++prf) {
            auto pcap = capture_frame();
            if (!pcap.ok()) {
                capture_aborted = true;
                return std::nullopt;
            }
            ++loop_frames;
            const ImageView pfv = pcap.value.view();
            perception::FramePerception pfp;
            pfp.reset_for_frame(pfv, ++frame_seq);
            perception::onnx::ScopedFramePerception pfp_scope(pfp, /*detach_on_exit=*/true);

            const auto pkr = BobberDetector::detect_cast_knob_red_invalid(pfv, *ctx.mapper, cast_pt);
            if (pkr.is_red_invalid && pkr.red_pixels_720 >= 280.0) {
                if (can_fallback_to_prev && !did_full_prev_fallback) {
                    did_full_prev_fallback = true;
                    search_bobber = prev_valid_bobber;
                    if (!move_stick_to(prev_valid_stick)) {
                        return std::nullopt;
                    }
                    ctx.clock->sleep_s(0.075);
                    continue;
                }
                if (prf < 2) {
                    ctx.clock->sleep_s(0.036);
                    continue;
                }
                return std::nullopt;
            }

            const BobberHit pbh = detect_bobber(pfv, search_bobber, 0, /*fast_yolo_recovery=*/true);
            last_seen_state = pbh.state;
            if (pbh.state == BobberState::Red || pbh.state == BobberState::None) {
                if (pbh.state == BobberState::Red && can_fallback_to_prev && !did_full_prev_fallback) {
                    did_full_prev_fallback = true;
                    search_bobber = prev_valid_bobber;
                    if (!move_stick_to(prev_valid_stick)) {
                        return std::nullopt;
                    }
                    ctx.clock->sleep_s(0.075);
                    continue;
                }
                if (prf < 2) {
                    ctx.clock->sleep_s(0.036);
                    continue;
                }
                return std::nullopt;
            }
            prev_bobber = pbh.center;
            res.final_bobber = pbh.center;
            search_bobber = pbh.center;

            // 局部刷新鱼位
            const auto pfishes = detect_fish_local(pfv, cur_fish, 95);
            for (const auto& fh : pfishes) {
                const double df = std::hypot(static_cast<double>(fh.cx - cur_fish.x),
                                             static_cast<double>(fh.cy - cur_fish.y)) / s;
                if (df <= 75.0) {
                    cur_fish = Point{fh.cx, fh.cy};
                    res.final_fish = cur_fish;
                    ever_saw_real_fish = true;
                    last_real_fish_t = ctx.clock->now_s();
                    break;
                }
            }
            const double pd = std::hypot(static_cast<double>(cur_fish.x - pbh.center.x),
                                         static_cast<double>(cur_fish.y - pbh.center.y)) / s;
            const double pdy_below = static_cast<double>(pbh.center.y - cur_fish.y) / s;
            if (is_solid_reticle(pbh, 0.62, pd) && pd <= 76.0 && pdy_below <= 28.0 &&
                (!p.authorize_release || p.authorize_release(pfv, pbh.center))) {
                detail::emit_info(
                    ctx, std::string("[SIX][TURBO_CAST] red_pullback_") +
                             (using_solid ? "to_solid" : "water_backoff") + " recovered pond=" +
                             std::string(p.pond_id) + " dist=" +
                             std::to_string(static_cast<int>(std::lround(pd))) + "px");
                if (auto done = confirm_and_release(pbh.center, pfv, 78.0, 32.0, /*out_confirm_red=*/nullptr);
                    done.has_value()) {
                    return *done;
                }
            }
            if (prf < 2) {
                ctx.clock->sleep_s(0.036);
            }
        }
        return std::nullopt;
    };

    // R41 相机平移免疫鱼速测量：严禁跨 j=1 甩杆使用旧屏坐标 fish_pos_0（甩杆相机平移会把静止鱼伪造为反向高速鱼！），
    // 改在 j=1 浮漂落稳后以「相对浮漂水面坐标系 rel(t) = fish(t) - bobber(t)」双帧一致测速，100% 抵消相机缓动漂移。
    double fish_vx_720 = 0.0;
    double fish_vy_720 = 0.0;
    bool has_fish_vel = false;

    Point cur_p = (res.final_bobber.x > 0 && res.final_bobber.y > 0) ? res.final_bobber : p0;
    bool cur_fish_real = f0_was_real;

    // R35：严格恢复有限次干净 2 步大步闭环（砍掉 j=3 扩步杜绝 3 步乱飘），直瞄真鱼中心一次落地。
    for (int j = 1; j <= max_judgements && !ctx.should_stop(); ++j) {
        if ((ctx.clock->now_s() - started) >= p.timeout_s) {
            break;
        }

        const double cur_err_d = std::hypot(static_cast<double>(cur_fish.x - cur_p.x),
                                            static_cast<double>(cur_fish.y - cur_p.y)) / s;
        Point step_target = cur_fish;
        double scale_x = 0.96;
        double scale_y = 0.96;
        double step_cap = (j == 1) ? 240.0 : 200.0;

        const bool is_left37 = (p.scene == SixPondFlickScene::Left37);
        const double cur_fish_sdf =
            (p.active_sdf != nullptr && p.active_sdf->valid())
                ? p.active_sdf->dist_720(static_cast<double>(cur_fish.x) / s, static_cast<double>(cur_fish.y) / s)
                : 99.0;

        if (j == 1 && mode_cold && max_judgements >= 2) {
            // R28/R40 Cold/Risk 判定 #1：远距推进至 0.85；Left37（B3/A3 抬高厚水泥壁）贴壁鱼（sdf<32）必按 28/28 内缩至安全白水带，
            // 常规开阔水近鱼（<=42px）保持不内缩防推飞近鱼。
            Point raw_probe = cur_fish;
            if (cur_err_d > 95.0) {
                raw_probe = Point{
                    static_cast<int>(std::lround(cur_p.x + 0.85 * (cur_fish.x - cur_p.x))),
                    static_cast<int>(std::lround(cur_p.y + 0.85 * (cur_fish.y - cur_p.y))),
                };
            }
            if (is_left37) {
                step_target = nudge_point_inward(raw_probe, /*min_clear_720=*/28.0, /*max_shift_720=*/28.0);
            } else {
                step_target = (cur_err_d <= 42.0 && cur_fish_sdf >= 22.0)
                                  ? raw_probe
                                  : nudge_point_inward(raw_probe, /*min_clear_720=*/22.0, /*max_shift_720=*/18.0);
            }
            const double cold_scale = has_scene_cal ? 0.94 : 0.82;
            scale_x = cold_scale;
            scale_y = cold_scale;
            step_cap = 220.0;
        } else {
            // R41：第 2 步（j >= 2）仅在浮漂落稳后相对水面坐标系连续两帧同向确认真实游动时叠加速度提前量
            // （T_lead = 0.22s，上限 18px 720p），100% 免疫相机平移导致的反向预判与静止鱼推偏！
            Point aim_pt = cur_fish;
            if (j >= 2 && has_fish_vel) {
                constexpr double kLeadTimeS = 0.22;
                constexpr double kMaxLeadPx720 = 18.0;
                double lead_x = fish_vx_720 * kLeadTimeS;
                double lead_y = fish_vy_720 * kLeadTimeS;
                const double lead_len = std::hypot(lead_x, lead_y);
                if (lead_len > kMaxLeadPx720 && lead_len > 1e-6) {
                    const double r = kMaxLeadPx720 / lead_len;
                    lead_x *= r;
                    lead_y *= r;
                }
                aim_pt = Point{
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(cur_fish.x) + lead_x * s)),
                               16, std::max(16, frame_w - 17)),
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(cur_fish.y) + lead_y * s)),
                               16, std::max(16, frame_h - 17)),
                };
            }
            const double aim_sdf =
                (p.active_sdf != nullptr && p.active_sdf->valid())
                    ? p.active_sdf->dist_720(static_cast<double>(aim_pt.x) / s, static_cast<double>(aim_pt.y) / s)
                    : 99.0;
            const bool wall_must_nudge = is_left37 ? (aim_sdf < 28.0) : (aim_sdf < 18.0 && cur_fish_sdf < 20.0);
            if (!wall_must_nudge && cur_err_d <= 28.0 && (!has_fish_vel || j == 1)) {
                step_target = aim_pt;
                scale_x = 0.96;
                scale_y = 0.96;
            } else {
                const double min_clr = is_left37 ? 28.0 : 18.0;
                const double max_sh = is_left37 ? 28.0 : 12.0;
                step_target = nudge_point_inward(aim_pt, min_clr, max_sh);
                const bool cal_x = live_gain.calibrated_x() || (j >= 2);
                const bool cal_y = live_gain.calibrated_y(static_cast<double>(step_target.y - cur_p.y) / s) || (j >= 2);
                scale_x = cal_x ? 0.96 : 0.92;
                scale_y = cal_y ? 0.96 : 0.92;
            }
        }

        const double ex_step = static_cast<double>(step_target.x - cur_p.x) / s;
        const double ey_step = static_cast<double>(step_target.y - cur_p.y) / s;
        const SixPondFlickStep plan = compute_clean_big_step(
            stick_x, stick_y, ex_step, ey_step, live_gain, scale_x, scale_y, step_cap, kMaxStickR720);

        int raw_ax = static_cast<int>(std::lround(cast_pt.x + plan.next_sx * s));
        int raw_ay = static_cast<int>(std::lround(cast_pt.y + plan.next_sy * s));
        int ax = std::clamp(raw_ax, drag_x0, drag_x1);
        int ay = std::clamp(raw_ay, drag_y0, drag_y1);
        const bool step_clipped = (plan.boundary_clipped || ax != raw_ax || ay != raw_ay);
        if (step_clipped) {
            ever_clipped = true;
        }

        double move_dist_720 =
            std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay)) / s;
        if (move_dist_720 < 2.0) {
            // 区分真触边饱和（已触边且仍距鱼 >15px）与近靶已对齐（未触边或距鱼 <=15px）：
            // 近靶绝不误判 Clamped/edge_saturated（防止误触发右池 +37° 偏镜或跳过区）。
            if (step_clipped && cur_err_d > 15.0) {
                cancel_flick_cast(false);
                res.clamped = true;
                res.status = AimCastStatus::Clamped;
                cancel_reason = "edge_saturated";
                emit_telem();
                return res;
            }
            ctx.clock->sleep_s(0.034);
            if (ctx.should_stop()) {
                cancel_flick_cast(false);
                res.status = AimCastStatus::Stopped;
                cancel_reason = "stopped";
                emit_telem();
                return res;
            }
            auto hold_cap = capture_frame();
            if (!hold_cap.ok()) {
                capture_aborted = true;
                cancel_flick_cast(false);
                res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
                emit_telem();
                return res;
            }
            ++loop_frames;
            const ImageView hfv = hold_cap.value.view();
            perception::FramePerception hfp;
            hfp.reset_for_frame(hfv, ++frame_seq);
            perception::onnx::ScopedFramePerception hfp_scope(hfp, /*detach_on_exit=*/true);
            const BobberHit hbh = detect_bobber(hfv, cur_p, 0, /*fast_yolo_recovery=*/true);
            last_seen_state = hbh.state;
            if (hbh.state == BobberState::Red) {
                cancel_flick_cast(/*already_invalid=*/true);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(hold_cap.value);
                cancel_reason = "red_ring";
                emit_telem();
                return res;
            }
            const double hd = std::hypot(static_cast<double>(cur_fish.x - hbh.center.x),
                                         static_cast<double>(cur_fish.y - hbh.center.y)) / s;
            const double hdy_below = static_cast<double>(hbh.center.y - cur_fish.y) / s;
            if (is_solid_reticle(hbh, 0.65, hd) &&
                (!p.authorize_release || p.authorize_release(hfv, hbh.center))) {
                if (hd <= 48.0 && hdy_below <= 36.0) {
                    if (auto done = confirm_and_release(hbh.center, hfv); done.has_value()) {
                        return *done;
                    }
                }
            }
            if (hbh.state == BobberState::Hit || hbh.state == BobberState::Miss) {
                cur_p = hbh.center;
                prev_bobber = hbh.center;
                res.final_bobber = hbh.center;
            }
            // 仅当原位复核确认浮漂为 Miss 虚线时才用刷新后 cur_p 做一次微小纵向探针（ey - 10px 避开鱼影中心盲区）；
            // 若丢圈（None）或仍为 Hit（确认帧未通过）绝不盲推。
            if (hbh.state == BobberState::Miss) {
                const double probe_ex = static_cast<double>(step_target.x - cur_p.x) / s;
                const double probe_ey = static_cast<double>(step_target.y - cur_p.y) / s;
                const SixPondFlickStep probe_plan = compute_clean_big_step(
                    stick_x, stick_y, probe_ex, probe_ey - 10.0, live_gain, 1.0, 1.0, step_cap, kMaxStickR720);
                const int probe_raw_ax = static_cast<int>(std::lround(cast_pt.x + probe_plan.next_sx * s));
                const int probe_raw_ay = static_cast<int>(std::lround(cast_pt.y + probe_plan.next_sy * s));
                const int probe_ax = std::clamp(probe_raw_ax, drag_x0, drag_x1);
                const int probe_ay = std::clamp(probe_raw_ay, drag_y0, drag_y1);
                const bool probe_clipped =
                    (probe_plan.boundary_clipped || probe_ax != probe_raw_ax || probe_ay != probe_raw_ay);
                const double probe_dist_720 =
                    std::hypot(static_cast<double>(probe_ax - cur_ax), static_cast<double>(probe_ay - cur_ay)) / s;
                if (!probe_clipped && probe_dist_720 >= 2.0) {
                    ax = probe_ax;
                    ay = probe_ay;
                    move_dist_720 = probe_dist_720;
                } else {
                    final_dist_720 = std::hypot(static_cast<double>(cur_fish.x - cur_p.x),
                                                static_cast<double>(cur_fish.y - cur_p.y)) / s;
                    final_dy_720 = static_cast<double>(cur_p.y - cur_fish.y) / s;
                    break;
                }
            } else {
                final_dist_720 = std::hypot(static_cast<double>(cur_fish.x - cur_p.x),
                                            static_cast<double>(cur_fish.y - cur_p.y)) / s;
                final_dy_720 = static_cast<double>(cur_p.y - cur_fish.y) / s;
                break;
            }
        }

        // R40：记录本步起拖前的有效白水摇杆位与浮漂位置（供本步拉入红球时 55% 沿来路回拉到墙边安全白水带）。
        if (last_seen_state == BobberState::Hit || last_seen_state == BobberState::Miss) {
            has_prev_valid_stick = true;
            prev_valid_stick = Point{cur_ax, cur_ay};
            prev_valid_bobber = cur_p;
        }

        // 执行单次干净大步拖曳（2–3 段短斜坡，杜绝跳帧与高频抖动）
        const int ramp_steps = (move_dist_720 > 135.0) ? 3 : 2;
        bool moved = true;
        for (int st = 1; st <= ramp_steps && !ctx.should_stop(); ++st) {
            const double frac = static_cast<double>(st) / static_cast<double>(ramp_steps);
            const int tx = static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * frac));
            const int ty = static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * frac));
            if (!ctx.touch->move(0, tx, ty)) {
                moved = false;
                break;
            }
            if (st < ramp_steps) ctx.clock->sleep_s(0.010);
        }
        if (!moved || ctx.should_stop()) {
            cancel_flick_cast(false);
            res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
            cancel_reason = ctx.should_stop() ? "stopped" : "touch_move_failed";
            emit_telem();
            return res;
        }

        const double move_dsx = static_cast<double>(ax - cur_ax) / s;
        const double move_dsy = static_cast<double>(ay - cur_ay) / s;
        const Point move_prev_p = cur_p;
        const Point move_prev_f = cur_fish;
        const bool move_prev_fish_real = cur_fish_real;

        cur_ax = ax;
        cur_ay = ay;
        stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
        stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
        judgements_used = j;
        const double step_ts_ms = std::max(0.0, (ctx.clock->now_s() - aim_started_s) * 1000.0);
        if (j == 1) step1_ms = step_ts_ms;
        if (j == 2) step2_ms = step_ts_ms;

        // 稳态等待：让客户端浮漂与命中光圈完成物理飞行与渲染切换
        const double flight_sleep_s = std::clamp(0.064 + 0.00028 * move_dist_720, 0.068, 0.102);
        ctx.clock->sleep_s(flight_sleep_s);

        // 读取本步稳态落点 + j=1 浮漂落稳后相对水面坐标系 (fish - bobber) 连续双帧测速（100% 抵消相机缓动平移）
        BobberHit bh{};
        std::optional<FishShadow> active_fish;
        bool has_nearby_fish = false;
        bool step_switched_fish = false;
        int none_streak = 0;
        int red_streak = 0;
        int near_target_waits = 0;
        std::optional<Point> step_prev_bob;
        bool step_settled = false;
        Point step_rel_a{};
        double step_rel_a_t = -1.0;
        bool has_step_rel_a = false;
        Point step_rel_prev{};
        double rel_step1_dx = 0.0;
        double rel_step1_dy = 0.0;
        bool need_vel_confirm_frame = false;
        bool fish_moving_detected = false;

        int seen_frames = 0;
        bool dragged_red_rechecked = false;
        constexpr int kMaxSettleFrames = 7;
        for (int rf = 0; rf < kMaxSettleFrames && !ctx.should_stop(); ++rf) {
            auto cap = capture_frame();
            if (!cap.ok()) {
                capture_aborted = true;
                cancel_flick_cast(false);
                res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                cancel_reason = "capture_failed";
                emit_telem();
                return res;
            }
            const double cap_t = ctx.clock->now_s();
            ++loop_frames;
            const ImageView fv = cap.value.view();
            perception::FramePerception fp;
            fp.reset_for_frame(fv, ++frame_seq);
            perception::onnx::ScopedFramePerception fp_scope(fp, /*detach_on_exit=*/true);
            const double now = cap_t;

            const auto kr = BobberDetector::detect_cast_knob_red_invalid(fv, *ctx.mapper, cast_pt);
            if (kr.is_red_invalid && kr.red_pixels_720 >= 400.0) {
                // R27：恢复 R8 dragged_red 节奏——本步首次命中强红执行 1×58ms 复核，脱红回水即 continue 续瞄，
                // 仍红（>=280px）直接传入 kr2.red_pixels_720 走 235ms 原地秒干撤。
                double confirmed_red_px = kr.red_pixels_720;
                if (!dragged_red_rechecked) {
                    dragged_red_rechecked = true;
                    ctx.clock->sleep_s(0.058);
                    if (ctx.should_stop()) {
                        cancel_flick_cast(false);
                        res.status = AimCastStatus::Stopped;
                        cancel_reason = "stopped";
                        emit_telem();
                        return res;
                    }
                    auto rchk = capture_frame();
                    if (!rchk.ok()) {
                        capture_aborted = true;
                        cancel_flick_cast(false);
                        res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::CaptureFailed;
                        cancel_reason = "capture_failed";
                        emit_telem();
                        return res;
                    }
                    const auto kr2 = BobberDetector::detect_cast_knob_red_invalid(
                        rchk.value.view(), *ctx.mapper, cast_pt);
                    if (!kr2.is_red_invalid || kr2.red_pixels_720 < 280.0) {
                        continue;
                    }
                    confirmed_red_px = kr2.red_pixels_720;
                    cap.value = std::move(rchk.value);
                }
                knob_red_ever_seen = true;
                // R39/R40：撞红后优先执行通用红球回拉（有白实线回原位；无白实线且原白水位距鱼<=125px 或 Left37/贴壁鱼时向白水前位回拉 55%）；
                // 远距跨隔堤撞红（>125px 且非贴壁）直接保持 R8 强红原地秒撤；回拉失败后严禁复用旧红豁免，安全干撤杜绝湿抛。
                const double prev_valid_d_fish =
                    std::hypot(static_cast<double>(cur_fish.x - prev_valid_bobber.x),
                               static_cast<double>(cur_fish.y - prev_valid_bobber.y)) / s;
                const bool can_water_backoff =
                    has_prev_valid_stick && (prev_valid_d_fish <= 125.0 || is_left37 || cur_fish_sdf < 32.0);
                if ((has_last_solid || can_water_backoff) && !red_pullback_tried) {
                    if (auto recovered = try_pullback_from_red(); recovered.has_value()) {
                        return *recovered;
                    }
                    cancel_flick_cast(/*already_invalid=*/start_red_rescue_tried, 0.0, false,
                                      /*prefer_origin_when_invalid=*/start_red_rescue_tried);
                } else {
                    // R32：dragged_red 仅复核帧强红 (>=420px) 才走原地秒抬，280..419px 衰减边缘红走安全干撤防 L9443 湿撤。
                    cancel_flick_cast(/*already_invalid=*/true, confirmed_red_px,
                                      /*forbid_strong_red_exempt=*/(confirmed_red_px < 420.0));
                }
                res.cast_rejected = true;
                res.invalid_knob_early_abort = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "dragged_red";
                emit_telem();
                return res;
            }

            // Phase 3：步后首帧传入物理预测落点直击 BobberDetector tight (5-8ms) 快路径（未命中内部自动回退 local/full，零召回损失）；
            // 丢圈后 (none_streak >= 1) 仍传 std::nullopt 全图兜底。
            std::optional<Point> search_pred;
            if (none_streak >= 1) {
                search_pred = std::nullopt;
            } else if (rf == 0) {
                const double pred_ky = live_gain.ky_for_error(move_dsy);
                search_pred = Point{
                    std::clamp(static_cast<int>(std::lround(move_prev_p.x + move_dsx * live_gain.kx * s)),
                               16, std::max(16, frame_w - 17)),
                    std::clamp(static_cast<int>(std::lround(move_prev_p.y + move_dsy * pred_ky * s)),
                               16, std::max(16, frame_h - 17)),
                };
            } else {
                search_pred = step_prev_bob;
            }
            bh = detect_bobber(fv, search_pred, none_streak, /*fast_yolo_recovery=*/true);
            last_seen_state = bh.state;

            bool toast_rej = false;
            if (check_frame_stamina_and_toasts(cap.value,
                                               bh.state == BobberState::Hit || bh.state == BobberState::Miss,
                                               bh.state == BobberState::Red,
                                               none_streak, toast_rej)) {
                return abort_stamina(cap.value, pending_stamina_trigger);
            }
            if (toast_rej) {
                cancel_flick_cast(false);
                res.cast_rejected = true;
                res.status = AimCastStatus::CastRejected;
                res.last_frame = std::move(cap.value);
                cancel_reason = "toast_reject";
                emit_telem();
                return res;
            }

            if (bh.state == BobberState::Red) {
                if (++red_streak >= 2 || rf == kMaxSettleFrames - 1) {
                    const double prev_valid_d_fish =
                        std::hypot(static_cast<double>(cur_fish.x - prev_valid_bobber.x),
                                   static_cast<double>(cur_fish.y - prev_valid_bobber.y)) / s;
                    const bool can_water_backoff =
                        has_prev_valid_stick && (prev_valid_d_fish <= 125.0 || is_left37 || cur_fish_sdf < 32.0);
                    if ((has_last_solid || can_water_backoff) && !red_pullback_tried) {
                        if (auto recovered = try_pullback_from_red(); recovered.has_value()) {
                            return *recovered;
                        }
                    }
                    cancel_flick_cast(/*already_invalid=*/start_red_rescue_tried, 0.0, false,
                                      /*prefer_origin_when_invalid=*/start_red_rescue_tried);
                    res.cast_rejected = true;
                    res.status = AimCastStatus::CastRejected;
                    res.last_frame = std::move(cap.value);
                    cancel_reason = "red_ring";
                    emit_telem();
                    return res;
                }
                ctx.clock->sleep_s(0.032);
                continue;
            }
            red_streak = 0;

            if (bh.state == BobberState::None) {
                ++none_streak;
                if (none_streak >= 4 || rf == kMaxSettleFrames - 1) {
                    cancel_flick_cast(false);
                    res.status = AimCastStatus::Cancelled;
                    cancel_reason = "lost_reticle";
                    emit_telem();
                    return res;
                }
                ctx.clock->sleep_s(0.032);
                continue;
            }
            none_streak = 0;
            ++seen_frames;

            const double drift_720 = step_prev_bob.has_value()
                                         ? (std::hypot(static_cast<double>(bh.center.x - step_prev_bob->x),
                                                       static_cast<double>(bh.center.y - step_prev_bob->y)) / s)
                                         : 0.0;
            step_prev_bob = bh.center;
            prev_bobber = bh.center;
            res.final_bobber = bh.center;

            // 锚定原目标鱼追踪（半径 90px 内优先匹配距 cur_fish <=75px 的鱼影，不计 reloc）；
            // 仅当浮漂已实线命中（BobberState::Hit）且原鱼不在浮漂附近时，才允许切锁至浮漂旁 <=kCastVerifyRadius720 的鱼影，
            // 彻底杜绝大步掠过邻鱼（Miss 态）时劫持 cur_fish 导致 j=2 乱飞。
            const auto fishes_cur = detect_fish_local(fv, cur_fish, 90);
            std::optional<FishShadow> tracked_fish;
            double tracked_d_fish = 75.0001;
            for (const auto& fh : fishes_cur) {
                const double df = std::hypot(static_cast<double>(fh.cx - cur_fish.x),
                                             static_cast<double>(fh.cy - cur_fish.y)) / s;
                if (df < tracked_d_fish) {
                    tracked_d_fish = df;
                    tracked_fish = fh;
                }
            }
            active_fish = tracked_fish;
            has_nearby_fish = false;
            bool switched_to_other = false;
            if (tracked_fish.has_value()) {
                const double fd_bob = std::hypot(static_cast<double>(tracked_fish->cx - bh.center.x),
                                                 static_cast<double>(tracked_fish->cy - bh.center.y)) / s;
                if (fd_bob <= kCastVerifyRadius720) {
                    has_nearby_fish = true;
                }
            }
            if (!has_nearby_fish && bh.state == BobberState::Hit) {
                std::vector<FishShadow> bob_fishes;
                const std::vector<FishShadow>* search_list = &fishes_cur;
                if (std::hypot(static_cast<double>(bh.center.x - cur_fish.x),
                               static_cast<double>(bh.center.y - cur_fish.y)) / s > 35.0) {
                    bob_fishes = detect_fish_local(fv, bh.center, 95);
                    search_list = &bob_fishes;
                }
                std::optional<FishShadow> hit_fish;
                double hit_d_bob = 48.0001;
                for (const auto& fh : *search_list) {
                    const double fd_bob = std::hypot(static_cast<double>(fh.cx - bh.center.x),
                                                     static_cast<double>(fh.cy - bh.center.y)) / s;
                    const double fdy_below = static_cast<double>(bh.center.y - fh.cy) / s;
                    // R41（R40 视频 02:35.8–02:36.5 A2 来回跨鱼乱甩根因）：仅当浮漂已高置信实线锁定脚下邻鱼
                    // （d<=48, dy_below<=32）可立即放竿时才允许切锁，严禁大步途经瞬态误切导致 j=2 反向甩回池另一头！
                    if (fd_bob < hit_d_bob && fdy_below <= 32.0 && is_solid_reticle(bh, 0.66, fd_bob)) {
                        hit_d_bob = fd_bob;
                        hit_fish = fh;
                    }
                }
                if (hit_fish.has_value()) {
                    active_fish = hit_fish;
                    has_nearby_fish = true;
                    switched_to_other = true;
                    step_switched_fish = true;
                    ever_switched_fish = true;
                }
            }
            if (active_fish.has_value()) {
                const Point new_f{active_fish->cx, active_fish->cy};
                if (switched_to_other &&
                    std::hypot(static_cast<double>(new_f.x - cur_fish.x),
                               static_cast<double>(new_f.y - cur_fish.y)) / s > 60.0) {
                    ++verify2_relocates;
                }
                cur_fish = new_f;
                cur_fish_real = true;
                res.final_fish = cur_fish;
                ever_saw_real_fish = true;
                last_real_fish_t = now;
            }

            const double ex_now = static_cast<double>(cur_fish.x - bh.center.x) / s;
            const double ey_now = static_cast<double>(cur_fish.y - bh.center.y) / s;
            const double d_now = std::hypot(ex_now, ey_now);
            const double signed_bob_below_dy = static_cast<double>(bh.center.y - cur_fish.y) / s;
            const double conf = bh.ai_used ? bh.ai_confidence : bh.score;
            const bool auth_ok = (!p.authorize_release || p.authorize_release(fv, bh.center));
            const bool has_more_rf = (rf + 1 < kMaxSettleFrames);
            if (is_solid_reticle(bh, 0.65, d_now) && auth_ok && d_now <= 76.0 && signed_bob_below_dy <= 28.0) {
                has_last_solid = true;
                last_solid_stick = Point{cur_ax, cur_ay};
                last_solid_bobber = bh.center;
            }

            // R41 相机平移 100% 免疫的相对水面坐标系测速（彻底终结 R40 8/21 竿反向预判与阻断 4–13px 居中 1 步快放）：
            // 在摇杆静止且浮漂已停稳（drift_720 <= 6.0）后，相机缓动同时平移 cur_fish 与 bh.center 相同位移，
            // 故相对向量 rel(t) = cur_fish(t) - bh.center(t) 对相机平移严格不变！
            // 仅当相邻两段停稳帧同向位移（dot_12 > 0）且总相对位移 >=4.5px / 均速 >=50px/s 时才判定鱼真在游动；
            // 静止鱼（相机平移 Δrel=0）或 YOLO ±3px 反相抖动（dot_12<=0）0 误报，立即 1 步居中直放！
            if (j == 1 && max_judgements >= 2 && active_fish.has_value() && !step_switched_fish) {
                const Point rel_now{cur_fish.x - bh.center.x, cur_fish.y - bh.center.y};
                if (!has_step_rel_a) {
                    step_rel_a = rel_now;
                    step_rel_a_t = now;
                    step_rel_prev = rel_now;
                    has_step_rel_a = true;
                } else if (drift_720 > 6.0) {
                    // 浮漂自身仍在惯性滑行，重置相对锚点防止把浮漂减速滑行误当成鱼游动！
                    step_rel_a = rel_now;
                    step_rel_a_t = now;
                    step_rel_prev = rel_now;
                    need_vel_confirm_frame = false;
                    fish_vx_720 = 0.0;
                    fish_vy_720 = 0.0;
                    has_fish_vel = false;
                    fish_moving_detected = false;
                } else if (!need_vel_confirm_frame) {
                    const double dt1 = now - step_rel_a_t;
                    if (dt1 >= 0.025) {
                        const double drx = static_cast<double>(rel_now.x - step_rel_a.x) / s;
                        const double dry = static_cast<double>(rel_now.y - step_rel_a.y) / s;
                        const double dr = std::hypot(drx, dry);
                        if (dr >= 2.2 && has_more_rf) {
                            // 疑似真实游动：补采 1 帧 34ms 做双段同向确认（过滤单帧 ±3px YOLO 抖动）。
                            rel_step1_dx = drx;
                            rel_step1_dy = dry;
                            step_rel_prev = rel_now;
                            need_vel_confirm_frame = true;
                            ctx.clock->sleep_s(0.034);
                            continue;
                        }
                        fish_vx_720 = 0.0;
                        fish_vy_720 = 0.0;
                        has_fish_vel = false;
                        fish_moving_detected = false;
                    }
                } else {
                    const double d2x = static_cast<double>(rel_now.x - step_rel_prev.x) / s;
                    const double d2y = static_cast<double>(rel_now.y - step_rel_prev.y) / s;
                    const double dot_12 = rel_step1_dx * d2x + rel_step1_dy * d2y;
                    const double tot_dx = static_cast<double>(rel_now.x - step_rel_a.x) / s;
                    const double tot_dy = static_cast<double>(rel_now.y - step_rel_a.y) / s;
                    const double tot_d = std::hypot(tot_dx, tot_dy);
                    const double tot_dt = now - step_rel_a_t;
                    const double spd_rel = (tot_dt > 1e-4) ? (tot_d / tot_dt) : 0.0;
                    if (dot_12 > 0.0 && tot_d >= 4.5 && spd_rel >= 50.0) {
                        fish_moving_detected = true;
                        if (tot_d >= 5.5 && spd_rel >= 60.0 && tot_d > 1e-6) {
                            const double eff_spd = std::min(95.0, spd_rel);
                            fish_vx_720 = (tot_dx / tot_d) * eff_spd;
                            fish_vy_720 = (tot_dy / tot_d) * eff_spd;
                            has_fish_vel = true;
                        } else {
                            fish_vx_720 = 0.0;
                            fish_vy_720 = 0.0;
                            has_fish_vel = false;
                        }
                    } else {
                        fish_vx_720 = 0.0;
                        fish_vy_720 = 0.0;
                        has_fish_vel = false;
                        fish_moving_detected = false;
                    }
                    need_vel_confirm_frame = false;
                }
            }

            // R41：j=1 大跨度飞跃 (>=30px) 或多鱼群 (>=3 条) 补 1 帧 34ms 等浮漂落稳并完成相机无关相对速度检验；
            // 静止鱼 Δrel=0 立刻放行 1 步直放（绝不阻塞 4–16px 居中实线）。
            if (j == 1 && max_judgements >= 2 && seen_frames == 1 && has_more_rf &&
                (move_dist_720 >= 30.0 || fishes_cur.size() >= 3)) {
                ctx.clock->sleep_s(0.034);
                continue;
            }

            // R38/R40/R41 两步鱼身包络放竿门控：
            // - j == 1（仍有第 2 步）：静止鱼且落入鱼身内圈（常规 d<=38、Left37/贴壁鱼 d<=42）直接 1 步快放；
            // - j >= 2：常规 d<=48 && dy_below<=36；高置信真双实线（conf>=0.82 && p_ms<0.12 && dy_below<=28）放宽至 d<=54
            //   （根治 R40 视频 02:02.25 B1 49px 明明亮双实线却差 1px 取消重抛，同时严挡 56/45 空水外缘假实线）。
            bool solid_ready = false;
            const double j1_max_d = (is_left37 || cur_fish_sdf < 30.0 || f0_sdf < 30.0) ? 42.0 : 38.0;
            const bool j1_can_release =
                (j >= max_judgements) ||
                (!fish_moving_detected && d_now <= j1_max_d && signed_bob_below_dy <= 26.0);
            const double p_ms_now = bh.ai_used ? bh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)] : 0.0;
            const double j2_max_d =
                (j >= max_judgements && bh.state == BobberState::Hit && conf >= 0.82 && p_ms_now < 0.12 &&
                 signed_bob_below_dy <= 28.0)
                    ? 54.0
                    : 48.0;
            const double req_solid_conf = (j < max_judgements) ? 0.66 : 0.65;
            if (j1_can_release && is_solid_reticle(bh, req_solid_conf, d_now) && auth_ok) {
                if (has_nearby_fish) {
                    solid_ready = (d_now <= j2_max_d && signed_bob_below_dy <= 36.0);
                } else if (ever_saw_real_fish && (now - last_real_fish_t) <= 2.5 &&
                           conf >= 0.72 && d_now <= j2_max_d && signed_bob_below_dy <= 36.0) {
                    solid_ready = true;
                }
            }
            if (solid_ready) {
                bool confirm_saw_red = false;
                if (auto done = confirm_and_release(bh.center, fv, -1.0, -1.0,
                                                    (!red_pullback_tried && (has_last_solid || has_prev_valid_stick))
                                                        ? &confirm_saw_red
                                                        : nullptr);
                    done.has_value()) {
                    return *done;
                }
                if (confirm_saw_red) {
                    if (auto recovered = try_pullback_from_red(); recovered.has_value()) {
                        return *recovered;
                    }
                    cancel_flick_cast(/*already_invalid=*/start_red_rescue_tried, 0.0, false,
                                      /*prefer_origin_when_invalid=*/start_red_rescue_tried);
                    res.cast_rejected = true;
                    res.status = AimCastStatus::CastRejected;
                    cancel_reason = "confirm_red";
                    emit_telem();
                    return res;
                }
                // 实线已亮但因尚在减速未过稳态确认（last_seen_state 仍为 Hit）或末步近靶：
                // 原位等完整 1 帧（36ms > 33.3ms）落稳再确认，不把刚亮实线的杆拖走取消！
                if ((last_seen_state == BobberState::Hit || (j == max_judgements && d_now <= 38.0)) &&
                    near_target_waits < 1 && has_more_rf && !ctx.should_stop()) {
                    ++near_target_waits;
                    ctx.clock->sleep_s(0.036);
                    continue;
                }
                step_settled = true;
                break;
            }

            // R38 末步完整帧稳态等待：j == max_judgements 落入鱼身包络（d<=48, dy<=36）但首帧白圈刚滑抵仍在展开实线时
            // （R37 视频 02:26.250->02:26.500 实锤），完整等待 38ms (>33.3ms 1 帧) 再判（极近 <=38px 最多补 2 帧），杜绝抢跑取消实线！
            if (has_more_rf) {
                if (j == max_judgements && d_now <= 48.0 && signed_bob_below_dy <= 36.0 &&
                    (near_target_waits == 0 || (near_target_waits == 1 && d_now <= 38.0))) {
                    ++near_target_waits;
                    ctx.clock->sleep_s((near_target_waits == 1) ? 0.038 : 0.036);
                    continue;
                }
                if (seen_frames == 1 && move_dist_720 >= 30.0) {
                    ctx.clock->sleep_s(0.016);
                    continue;
                }
                if (seen_frames == 2 && drift_720 > 12.0) {
                    ctx.clock->sleep_s(0.016);
                    continue;
                }
            }
            step_settled = true;
            break;
        }

        if (!step_settled) {
            break;
        }

        // 若 confirm_and_release 失败返回 nullopt，优先同步其更新后的最新浮漂坐标 res.final_bobber。
        cur_p = (res.final_bobber.x > 0 && res.final_bobber.y > 0) ? res.final_bobber : bh.center;
        if (j == 1 && jump1_err_720 < 0.0) {
            jump1_err_720 = std::hypot(static_cast<double>(cur_p.x - cur_fish.x),
                                       static_cast<double>(cur_p.y - cur_fish.y)) / s;
        }

        const double d_after = std::hypot(static_cast<double>(cur_fish.x - cur_p.x),
                                          static_cast<double>(cur_fish.y - cur_p.y)) / s;

        // Phase 1/R32：无偏过冲在线增益学习（跨鱼切换后仍无条件禁写）：
        // 小步 (12..21px) 仅在鱼影位移 <=45px 时采纳，且持久回写上限收口至 2.65/2.35*dpi_ratio，
        // 既保留未标定过冲即时学习（如 obs_kx≈2.47），又根治 R31 游鱼噪点除以 12px 把 kx 拉爆至 3.00 毒害后续抛竿。
        if (active_fish.has_value() && move_prev_fish_real && !step_switched_fish) {
            const double f_jump = std::hypot(static_cast<double>(cur_fish.x - move_prev_f.x),
                                             static_cast<double>(cur_fish.y - move_prev_f.y)) / s;
            if (f_jump <= 115.0) {
                const double cl_x = ((move_prev_f.x - move_prev_p.x) - (cur_fish.x - cur_p.x)) / s;
                const double cl_y = ((move_prev_f.y - move_prev_p.y) - (cur_fish.y - cur_p.y)) / s;
                const double max_step_kx = std::min(SixPondFlickGainStore::kMaxGain, 2.65 * dpi_ratio);
                const double max_step_ky = std::min(SixPondFlickGainStore::kMaxGain, 2.35 * dpi_ratio);
                if (std::abs(move_dsx) >= 12.0 && cl_x * move_dsx > 0.0 &&
                    (std::abs(move_dsx) >= 22.0 || f_jump <= 45.0)) {
                    const double obs_kx = std::clamp(
                        cl_x / move_dsx, SixPondFlickGainStore::kMinKxBase * dpi_ratio, max_step_kx);
                    const double alpha_x = (std::abs(move_dsx) >= 22.0) ? 0.72 : 0.55;
                    live_gain.kx = alpha_x * obs_kx + (1.0 - alpha_x) * live_gain.kx;
                    if (!ever_clipped && !ever_switched_fish && std::hypot(stick_x, stick_y) <= 220.0 &&
                        obs_kx >= 1.15 * dpi_ratio && (cl_x / move_dsx) <= max_step_kx) {
                        (void)flick_gains.observe_x(p.scene, obs_kx, dpi_ratio);
                    }
                }
                if (std::abs(move_dsy) >= 12.0 && cl_y * move_dsy > 0.0 &&
                    (std::abs(move_dsy) >= 18.0 || f_jump <= 45.0)) {
                    const double min_ky =
                        ((move_dsy < 0.0) ? SixPondFlickGainStore::kMinKyUpBase : SixPondFlickGainStore::kMinKyDnBase) *
                        dpi_ratio;
                    const double obs_ky = std::clamp(cl_y / move_dsy, min_ky, max_step_ky);
                    const double alpha_y = (std::abs(move_dsy) >= 18.0) ? 0.72 : 0.55;
                    if (move_dsy < 0.0) {
                        live_gain.ky_up = alpha_y * obs_ky + (1.0 - alpha_y) * live_gain.ky_up;
                        // R41（R40 视频 02:58.5 A1 L11732 实锤）：j=1 向上过冲刚学出大 ky_up 时，若向下 ky_dn 仍停留在冷启动小值，
                        // j=2 回调向下会把浮漂猛甩 71px 穿鱼飞走！同局即刻耦合抬升反向通道下限至 0.85*ky_up。
                        if (live_gain.samples_y_dn < 2 || live_gain.ky_dn < 0.85 * live_gain.ky_up) {
                            live_gain.ky_dn = std::max(live_gain.ky_dn, 0.85 * live_gain.ky_up);
                        }
                    } else {
                        live_gain.ky_dn = alpha_y * obs_ky + (1.0 - alpha_y) * live_gain.ky_dn;
                        if (live_gain.samples_y_up < 2 || live_gain.ky_up < 0.85 * live_gain.ky_dn) {
                            live_gain.ky_up = std::max(live_gain.ky_up, 0.85 * live_gain.ky_dn);
                        }
                    }
                    if (!ever_clipped && !ever_switched_fish && std::hypot(stick_x, stick_y) <= 220.0 &&
                        (cl_y / move_dsy) <= max_step_ky) {
                        (void)flick_gains.observe_y(p.scene, move_dsy, obs_ky, dpi_ratio);
                    }
                }
            }
        }

        final_dist_720 = d_after;
        final_dy_720 = static_cast<double>(cur_p.y - cur_fish.y) / s;

        const int pin_tol = static_cast<int>(std::lround(6.0 * s));
        const bool pinned_edge =
            (cur_ax <= drag_x0 + pin_tol || cur_ax >= drag_x1 - pin_tol ||
             cur_ay <= drag_y0 + pin_tol || cur_ay >= drag_y1 - pin_tol ||
             std::hypot(stick_x, stick_y) >= kMaxStickR720 * 0.90);
        if (pinned_edge && d_after > 55.0) {
            cancel_flick_cast(false);
            res.clamped = true;
            res.status = AimCastStatus::Clamped;
            cancel_reason = "out_of_range";
            emit_telem();
            return res;
        }
    }

    // R38/R41 撤竿前最后一帧实线兜底复核：若末步落点就在鱼身包络内 (d<=54, dy<=36) 且非红圈，
    // 撤竿前补抓 1 帧确认是否刚亮成双实线，避免白圈已经亮起却在下一步白白取消。
    if (!ctx.should_stop() && !capture_aborted && last_seen_state != BobberState::Red &&
        final_dist_720 >= 0.0 && final_dist_720 <= 54.0 && final_dy_720 <= 36.0 &&
        (ctx.clock->now_s() - started) < p.timeout_s) {
        ctx.clock->sleep_s(0.036);
        if (!ctx.should_stop()) {
            auto pchk = capture_frame();
            if (!pchk.ok()) {
                capture_aborted = true;
            } else {
                ++loop_frames;
                const ImageView pfv = pchk.value.view();
                perception::FramePerception pfp;
                pfp.reset_for_frame(pfv, ++frame_seq);
                perception::onnx::ScopedFramePerception pfp_scope(pfp, /*detach_on_exit=*/true);
                const BobberHit pbh = detect_bobber(pfv, cur_p, 0, /*fast_yolo_recovery=*/true);
                last_seen_state = pbh.state;
                const double pd = std::hypot(static_cast<double>(cur_fish.x - pbh.center.x),
                                             static_cast<double>(cur_fish.y - pbh.center.y)) / s;
                const double pdy = static_cast<double>(pbh.center.y - cur_fish.y) / s;
                const double p_ms_chk = pbh.ai_used ? pbh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)] : 0.0;
                const double p_conf_chk = pbh.ai_used ? pbh.ai_confidence : pbh.score;
                const double p_max_d =
                    (pbh.state == BobberState::Hit && p_conf_chk >= 0.82 && p_ms_chk < 0.12 && pdy <= 28.0) ? 54.0 : 48.0;
                if (is_solid_reticle(pbh, 0.65, pd) && pd <= p_max_d && pdy <= 36.0 &&
                    (!p.authorize_release || p.authorize_release(pfv, pbh.center))) {
                    if (auto done = confirm_and_release(pbh.center, pfv); done.has_value()) {
                        return *done;
                    }
                }
            }
        }
    }

    cancel_flick_cast(false);
    res.status = ctx.should_stop() ? AimCastStatus::Stopped : AimCastStatus::Cancelled;
    cancel_reason = ctx.should_stop() ? "stopped" : "judgements_exhausted";
    emit_telem();
    return res;
}

} // namespace petit::six_pond::internal
