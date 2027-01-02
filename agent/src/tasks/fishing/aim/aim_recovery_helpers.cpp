#include "aim_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace petit::aim_internal {

bool AimSession::move_stick_with_3step_ramp(int target_ax, int target_ay, double step_sleep_s) {
    target_ax = std::clamp(target_ax, drag_x0, drag_x1);
    target_ay = std::clamp(target_ay, drag_y0, drag_y1);
    const double jump_px = std::hypot(
        static_cast<double>(target_ax - cur_ax),
        static_cast<double>(target_ay - cur_ay));
    if (jump_px > 160.0 * s) {
        // 全屏长距拖拽拆 4 段平滑斜坡（~36ms），防 Unity IDragHandler 丢包。
        constexpr double kFracs[4] = {0.22, 0.50, 0.78, 1.0};
        for (int i = 0; i < 4; ++i) {
            const int mx = std::clamp(
                static_cast<int>(std::lround(cur_ax + (target_ax - cur_ax) * kFracs[i])), drag_x0, drag_x1);
            const int my = std::clamp(
                static_cast<int>(std::lround(cur_ay + (target_ay - cur_ay) * kFracs[i])), drag_y0, drag_y1);
            if (ctx.should_stop() || !ctx.touch->move(0, mx, my)) return false;
            if (i < 3) ctx.clock->sleep_s(step_sleep_s);
        }
        return true;
    }
    if (jump_px >= 16.0 * s) {
        // Unity UI IBeginDragHandler 需先越过 pixelDragThreshold 再触发 OnDrag，拆 3 段微斜坡消除卡顿冻结。
        const double frac1 = std::clamp(std::max(0.20, (14.0 * s) / jump_px), 0.20, 0.50);
        const int mid1_x = std::clamp(
            static_cast<int>(std::lround(cur_ax + (target_ax - cur_ax) * frac1)), drag_x0, drag_x1);
        const int mid1_y = std::clamp(
            static_cast<int>(std::lround(cur_ay + (target_ay - cur_ay) * frac1)), drag_y0, drag_y1);
        const int mid2_x = std::clamp(
            static_cast<int>(std::lround(cur_ax + (target_ax - cur_ax) * 0.65)), drag_x0, drag_x1);
        const int mid2_y = std::clamp(
            static_cast<int>(std::lround(cur_ay + (target_ay - cur_ay) * 0.65)), drag_y0, drag_y1);
        bool ok = ctx.touch->move(0, mid1_x, mid1_y);
        if (ok) {
            ctx.clock->sleep_s(step_sleep_s);
            ok = !ctx.should_stop() && ctx.touch->move(0, mid2_x, mid2_y);
        }
        if (ok) {
            ctx.clock->sleep_s(step_sleep_s);
            ok = !ctx.should_stop() && ctx.touch->move(0, target_ax, target_ay);
        }
        return ok;
    }
    return ctx.touch->move(0, target_ax, target_ay);
}

AimFlow AimSession::handle_knob_red_invalid(AimTickState& ts,
                                            const BobberDetector::CastKnobRedCheck& knob_red) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    knob_red_ever_seen = true;
    last_knob_red_pixels_720 = knob_red.red_pixels_720;

    // Run 110 实测：连续红球观察窗内每帧硬跑同步 PP-OCR 会白耗 50ms×5-9 帧；
    // 节流为每 >=0.65s 跑一次 OCR（首帧必跑，100% 保留体力耗尽弹窗瞬检，零冗余主线程阻塞）。
    const bool allow_red_ocr = (now - last_stamina_ocr_t) >= 0.65;
    if (allow_red_ocr) {
        last_stamina_ocr_t = now;
    }
    if (check_aim_toasts(fv, allow_red_ocr, nullptr)) {
        res = abort_stamina(ts.frame);
        return AimFlow::ReturnOutcome;
    }

    // P0-3：仅在透传脚位（鱼塘模式）且为起手零点红球时，尝试单次原地 3 段微斜坡拉右摇杆入水挽救（观察 0.28s）。
    if (player_feet.has_value() && !knob_red_rescue_tried && !reticle_ever_seen &&
        std::hypot(stick_x, stick_y) < 1.0) {
        const Point anchor = player_feet.value_or(
            Point{fv.width() / 2, static_cast<int>(std::lround(fv.height() * 0.54))});
        double vx = static_cast<double>(target_xy.x - anchor.x);
        double vy = static_cast<double>(target_xy.y - anchor.y);
        const double vn = std::hypot(vx, vy);
        if (vn < 1.0) {
            vx = 0.0;
            vy = -1.0;
        } else {
            vx /= vn;
            vy /= vn;
        }
        const double rescue_r_720 = compute_knob_red_rescue_radius_720(vn / std::max(0.25, s));
        const int ax = std::clamp(
            static_cast<int>(std::lround(cast_pt.x + vx * rescue_r_720 * s)), drag_x0, drag_x1);
        const int ay = std::clamp(
            static_cast<int>(std::lround(cast_pt.y + vy * rescue_r_720 * s)), drag_y0, drag_y1);
        const bool moved = move_stick_with_3step_ramp(ax, ay, 0.012);
        knob_red_rescue_tried = true;
        knob_red_rescue_started_s = ctx.clock->now_s();
        knob_red_rescue_initial_px_720 = knob_red.red_pixels_720;
        if (moved) {
            stick_x = static_cast<double>(ax - cast_pt.x) / s;
            stick_y = static_cast<double>(ay - cast_pt.y) / s;
            cur_ax = ax;
            cur_ay = ay;
            detail::emit_info(
                ctx, "t=" + std::to_string(static_cast<int>(std::lround((now - down_ts) * 1000.0))) +
                         "ms 起手红球无效态（red_px=" + std::to_string(knob_red.red_pixels) +
                         "），尝试 3 段微斜坡原地拉杆入水挽救 stick=(" +
                         std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                         std::to_string(static_cast<int>(std::lround(stick_y))) + ")");
            ctx.clock->sleep_s(0.06);
            return AimFlow::ContinueTick;
        }
    }

    if (knob_red_rescue_tried && knob_red_rescue_started_s >= 0.0 &&
        (now - knob_red_rescue_started_s) < 0.28) {
        if (!should_early_abort_knob_red_rescue(
                now - knob_red_rescue_started_s,
                knob_red.red_pixels_720,
                knob_red_rescue_initial_px_720)) {
            ctx.clock->sleep_s(0.05);
            return AimFlow::ContinueTick;
        }
        detail::emit_info(
            ctx, "起手红球拉杆后像素未明显下降（" +
                     std::to_string(static_cast<int>(std::lround(knob_red_rescue_initial_px_720))) + "->" +
                     std::to_string(static_cast<int>(std::lround(knob_red.red_pixels_720))) +
                     "@720p），确认砖角死锁提前结束观察窗");
    }

    const bool dragged_into_red =
        reticle_ever_seen || (std::hypot(stick_x, stick_y) >= 1.0 && !knob_red_rescue_tried);
    BobberDetector::CastKnobRedCheck eff_knob_red = knob_red;
    // Run 86：首跳/滑行 0.30s 内跨过薄石埂或水闸角时可能仅瞬红 ~150ms 后即滑入水面鱼旁；
    // 若单帧复检 60ms 后已脱红回水，则不中断瞄准、继续命中目标鱼，杜绝误中止并抬指落水。
    if (dragged_into_red && !knob_red_rescue_tried && !dragged_red_pullback_tried &&
        !in_flight_moves.empty() && ((now - in_flight_moves.back().ts) < 0.30) &&
        !ctx.should_stop() && ctx.frames) {
        ctx.clock->sleep_s(0.06);
        if (!ctx.should_stop()) {
            if (auto ccap = ctx.frames->capture(); ccap.ok() && !ccap.value.empty()) {
                const auto cchk = BobberDetector::detect_cast_knob_red_invalid(
                    ccap.value.view(), *ctx.mapper, cast_pt);
                if (!cchk.is_red_invalid) {
                    return AimFlow::ContinueTick;
                }
                eff_knob_red = cchk;
            }
        }
    }
    const double dragged_red_observe_max_s =
        std::max(kAimR24DraggedRedObserveMaxS, hot.dragged_red_pullback_wait_ms / 1000.0 + 0.08);
    if (dragged_red_pullback_tried && dragged_red_pullback_started_s >= 0.0 &&
        (now - dragged_red_pullback_started_s) < dragged_red_observe_max_s) {
        ctx.clock->sleep_s(0.05);
        return AimFlow::ContinueTick;
    }

    if (dragged_into_red && !dragged_red_pullback_tried && reticle_ever_seen && prev_bobber.has_value()) {
        const double red_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
        const bool red_use_pred = prof.predictive_lead && (red_sp_720 <= 120.0);
        const auto [red_pred_fx, red_pred_fy] = red_use_pred
            ? tracker.predict_position(now, s)
            : std::make_pair(static_cast<double>(res.final_fish.x), static_cast<double>(res.final_fish.y));
        const bool has_fresh_solid_stick = (best_hit_t >= 0.0) && ((now - best_hit_t) <= 0.85);
        const DraggedRedPullbackPlan pb = compute_dragged_red_pullback(DraggedRedPullbackInput{
            /*dragged_into_red=*/dragged_into_red,
            /*already_tried=*/dragged_red_pullback_tried,
            /*reticle_ever_seen=*/reticle_ever_seen,
            /*has_prev_bobber=*/prev_bobber.has_value(),
            /*prev_bobber=*/*prev_bobber,
            /*pred_fish_x=*/red_pred_fx,
            /*pred_fish_y=*/red_pred_fy,
            /*stick_x=*/stick_x,
            /*stick_y=*/stick_y,
            /*cast_pt=*/cast_pt,
            /*scale=*/s,
            /*safe_x0=*/drag_x0,
            /*safe_y0=*/drag_y0,
            /*safe_x1=*/drag_x1,
            /*safe_y1=*/drag_y1,
            /*has_recent_solid_stick=*/has_fresh_solid_stick,
            /*recent_solid_sx=*/best_hit_sx,
            /*recent_solid_sy=*/best_hit_sy,
        });
        if (pb.should_pullback) {
            bool moved = true;
            for (int step = 1; step <= 3 && moved; ++step) {
                const double frac = static_cast<double>(step) / 3.0;
                const int mx = std::clamp(
                    static_cast<int>(std::lround(cur_ax + (pb.target_ax - cur_ax) * frac)),
                    drag_x0, drag_x1);
                const int my = std::clamp(
                    static_cast<int>(std::lround(cur_ay + (pb.target_ay - cur_ay) * frac)),
                    drag_y0, drag_y1);
                moved = !ctx.should_stop() && ctx.touch->move(0, mx, my);
                if (moved) {
                    ctx.clock->sleep_s(0.012);
                }
            }
            dragged_red_pullback_tried = true;
            dragged_red_pullback_started_s = ctx.clock->now_s();
            if (moved) {
                last_sent_dx = static_cast<double>(pb.target_ax - cur_ax) / s;
                last_sent_dy = static_cast<double>(pb.target_ay - cur_ay) / s;
                clear_in_flight();
                push_in_flight(last_sent_dx, last_sent_dy, dragged_red_pullback_started_s);
                stick_x = static_cast<double>(pb.target_ax - cast_pt.x) / s;
                stick_y = static_cast<double>(pb.target_ay - cast_pt.y) / s;
                cur_ax = pb.target_ax;
                cur_ay = pb.target_ay;
                detail::emit_info(
                    ctx, "t=" + std::to_string(static_cast<int>(std::lround((now - down_ts) * 1000.0))) +
                             "ms 近鱼拖红（red_px=" + std::to_string(knob_red.red_pixels) +
                             "），尝试单次 3 段微斜坡内收脱红 stick=(" +
                             std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                             std::to_string(static_cast<int>(std::lround(stick_y))) + ")");
                // Run 28：内收后必须清空限幅连击并等待 >=1~2 渲染帧（默认 75ms），
                // 杜绝 32ms 读到旧红帧直接触发误抛或 clamped 提前抬指甩水。
                edge_clamp_streak = 0;
                motion_clamp_streak = 0;
                reachability_clamp_streak = 0;
                if (hot.dragged_red_pullback_wait_ms > 0.0) {
                    ctx.clock->sleep_s(hot.dragged_red_pullback_wait_ms / 1000.0);
                }
                return AimFlow::ContinueTick;
            }
        }
    }

    bool use_already_invalid =
        !dragged_red_pullback_tried &&
        !(dragged_into_red && eff_knob_red.red_pixels_720 < kAimR82StrongKnobRedExemptPx720);
    // 拖红后仅单帧见红就原地抬指（skip_drag=1）在摇杆滑行过渡期易在下一帧脱红落水（act_fish=1 烧 2.5s）；
    // 间隔 1 渲染帧（36ms）复核红球持续有效才允许原地抬指，已脱红则回退常规干岸取消路径。
    if (use_already_invalid && dragged_into_red && !ctx.should_stop() && ctx.frames) {
        ctx.clock->sleep_s(0.036);
        if (!ctx.should_stop()) {
            if (auto rcap = ctx.frames->capture(); rcap.ok() && !rcap.value.empty()) {
                const auto rchk = BobberDetector::detect_cast_knob_red_invalid(
                    rcap.value.view(), *ctx.mapper, cast_pt);
                if (!rchk.is_red_invalid || rchk.red_pixels_720 < kAimR82StrongKnobRedExemptPx720) {
                    use_already_invalid = false;
                } else {
                    eff_knob_red = rchk;
                }
            }
        }
    }
    detail::emit_info(ctx, "t=" +
                               std::to_string(static_cast<int>(std::lround((now - down_ts) * 1000.0))) +
                               "ms 检测到右下抛竿摇杆红球无效态（red_px=" +
                               std::to_string(eff_knob_red.red_pixels) +
                               (knob_red_rescue_tried ? ", rescue_failed" : "") +
                               (dragged_red_pullback_tried ? ", pullback_failed" : "") +
                               (dragged_into_red ? ", dragged_into_red" : "") +
                               "），提前中止本竿并重新对准");
    res = abort_cast_rejected(ts.frame, use_already_invalid, /*early_knob_abort=*/true,
                              eff_knob_red.red_pixels_720);
    return AimFlow::ReturnOutcome;
}

AimFlow AimSession::handle_zero_detect_none(AimTickState& ts) {
    const ImageView fv = ts.fv;
    const double now = ts.now;
    ++dbg_none_frames;
    hit_confirm_streak = 0;
    miss_center_streak = 0;
    near_miss_streak = 0;
    hit_refine_started_s = -1.0;
    hit_refine_ticks = 0;
    reset_direct_settling(/*clear_anchor=*/true);
    direct_settle_samples = 0;
    last_step_was_direct = false;
    last_step_boundary_clipped = false;
    last_sent_dx = 0.0;
    last_sent_dy = 0.0;
    clear_in_flight();
    if (++none_streak >= 2) {
        prev_bobber.reset();
        prev_bobber_scale = 1.0;
    }

    // #47 海岸左下护栏：抛竿圈出现后失锁仅原地重看 1 帧（禁推杆/禁重按），第 2 帧失锁立即撤竿。
    if (guard_lower_left) {
        if (reticle_ever_seen) {
            if (evaluate_coastal_lower_left_miss(lower_left_lost_frames) ==
                CoastalLowerLeftMissAction::Cancel) {
                detail::emit_info(ctx, "海岸左下护栏：抛竿圈连续失锁，取消抛竿防误锁邻鱼");
                return AimFlow::BreakLoop;
            }
            ctx.clock->sleep_s(kCoastalLowerLeftMissSleepS);
            return AimFlow::ContinueTick;
        }
        const double zero_elapsed = now - started;
        if (none_streak >= 6 && zero_elapsed >= 0.95) {
            return AimFlow::BreakLoop;
        }
        ctx.clock->sleep_s(kCoastalLowerLeftMissSleepS);
        return AimFlow::ContinueTick;
    }

    // 全程从未检出浮标时的零检出自愈：
    // 1) 使用 3 段微斜坡（每段 12ms）向鱼影方向推进 48px 真正唤醒 Unity IBeginDragHandler，推出被遮挡落点圈；
    // 2) 超时抬手前需满足 none_streak>=5 防低帧误杀；抬手后先检是否已落水（非空闲 HUD），
    //    若已落水则严禁二次重按，立即退出并单次干净收竿止损。
    if (should_allow_zero_detect_recovery(reticle_ever_seen, v037_origin_bobber.has_value(), prev_bobber.has_value())) {
        const double zero_elapsed = now - started;
        if (!zero_detect_nudged && none_streak >= 3 && zero_elapsed >= 0.32 &&
            std::hypot(stick_x, stick_y) < 1.0) {
            const Point anchor = player_feet.value_or(
                Point{fv.width() / 2, static_cast<int>(std::lround(fv.height() * 0.54))});
            double vx = static_cast<double>(target_xy.x - anchor.x);
            double vy = static_cast<double>(target_xy.y - anchor.y);
            const double vn = std::hypot(vx, vy);
            if (vn < 1.0) {
                vx = 0.0;
                vy = -1.0;
            } else {
                vx /= vn;
                vy /= vn;
            }
            constexpr double kZeroDetectNudgeR720 = 48.0;
            const int ax = std::clamp(
                static_cast<int>(std::lround(cast_pt.x + vx * kZeroDetectNudgeR720 * s)), drag_x0, drag_x1);
            const int ay = std::clamp(
                static_cast<int>(std::lround(cast_pt.y + vy * kZeroDetectNudgeR720 * s)), drag_y0, drag_y1);
            if (move_stick_with_3step_ramp(ax, ay, 0.012)) {
                stick_x = static_cast<double>(ax - cast_pt.x) / s;
                stick_y = static_cast<double>(ay - cast_pt.y) / s;
                cur_ax = ax;
                cur_ay = ay;
            }
            zero_detect_nudged = true;
        } else if (!zero_detect_repressed && zero_elapsed >= 0.95 && none_streak >= 5) {
            (void)ctx.touch->up(0);
            const double up_ts = ctx.clock->now_s();
            ctx.clock->sleep_s(0.18);
            if (ctx.should_stop()) return AimFlow::BreakLoop;
            bool already_cast_dropped = false;
            if (ctx.frames && ctx.hud_probe) {
                if (auto chk_cap = ctx.frames->capture();
                    chk_cap.ok() && !chk_cap.value.empty() &&
                    !ctx.hud_probe->is_idle_hud(chk_cap.value.view(), *ctx.mapper)) {
                    already_cast_dropped = true;
                }
            }
            if (already_cast_dropped) {
                zero_detect_cast_dropped = true;
                zero_detect_drop_ts = up_ts;
                detail::emit_info(
                    ctx, "零检出抬手后检测到非空闲 HUD（浮漂已落水），跳过重按并执行单次快速收竿止损");
                return AimFlow::BreakLoop;
            }
            if (!ctx.touch->down(0, cast_pt.x, cast_pt.y)) return AimFlow::BreakLoop;
            ctx.clock->sleep_s(0.32);
            stick_x = 0.0;
            stick_y = 0.0;
            cur_ax = std::clamp(cast_pt.x, drag_x0, drag_x1);
            cur_ay = std::clamp(cast_pt.y, drag_y0, drag_y1);
            zero_detect_repressed = true;
            none_streak = 0;
            return AimFlow::ContinueTick;
        } else if (zero_detect_repressed && zero_elapsed >= 1.75) {
            return AimFlow::BreakLoop;
        }
    } else if (prof.fast_damped_first_jump && (v037_origin_bobber.has_value() || reticle_ever_seen) && none_streak >= 6) {
        return AimFlow::BreakLoop;
    }

    // 必须保持 60ms 节拍（Run 128/129/131 三方实机 A/B 实证）：36ms 过快轮询会在镜头缩放动画尚未稳停时抢拍首帧，
    // 导致 0.3.7 直达首跳基于缩放中旧坐标大过冲（verify2 p50 39->169ms、微调数翻倍 26->47 并诱发空竿）。
    ctx.clock->sleep_s(0.06);
    return AimFlow::ContinueTick;
}

bool AimSession::is_verified_solid_reticle_at(const BobberHit& h, double ref_dist_720) const noexcept {
    if (h.state != BobberState::Hit) return false;
    if (h.ai_used) {
        const double p_sol = h.ai_probs[static_cast<std::size_t>(ReticleClass::Solid)];
        const double p_ms = h.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
        const double eff_sol = (h.ai_label == ReticleClass::Solid) ? std::max(p_sol, h.ai_confidence) : p_sol;
        // 当白实圈紧贴角色帽子/遮挡物导致 AI 判 None（非 Miss）时，若传统环几何高度确信实线且已精准套鱼，允许放行。
        if (h.ai_label == ReticleClass::None && p_ms < 0.25 && ref_dist_720 <= 26.0 &&
            h.ring_cov >= 0.55 && h.ring_transitions <= 8) {
            return true;
        }
        if (h.ai_label == ReticleClass::None && p_ms < 0.12 && p_sol >= 0.25 && ref_dist_720 <= 16.0 &&
            h.ring_cov >= 0.50 && h.ring_transitions <= 8) {
            return true;
        }
        if (h.ai_label != ReticleClass::Solid && p_sol < 0.72) return false;
        // 严禁在虚线概率显著 (>=0.25) 或实线置信不足时误判实线，杜绝未亮实线就抛竿。
        if (p_ms >= 0.25) return false;
        const double min_solid_conf =
            (h.ai_label == ReticleClass::Solid && ref_dist_720 <= 18.0 && p_ms < 0.12)
                ? std::clamp(hot.solid_dead_center_min_conf, 0.45, 0.65)
                : ((h.ai_label == ReticleClass::Solid && ref_dist_720 <= 35.0)
                       ? 0.60
                       : ((prof.fast_damped_first_jump && h.ai_label == ReticleClass::Solid)
                              ? std::max(0.66, eff_v037_min_solid_conf)
                              : std::max(0.62, eff_v037_min_solid_conf)));
        if (eff_sol < min_solid_conf) return false;
        return true;
    }
    return (h.ring_cov >= 0.50) && (h.ring_transitions <= 10);
}

bool AimSession::is_inner_shore_near_feet(Point bob_pt, Point fish_pt, double bob_fish_d_720) const noexcept {
    if (!player_feet.has_value() || bob_pt.x <= 0 || bob_pt.y <= 0 ||
        fish_pt.x <= 0 || fish_pt.y <= 0 ||
        bob_fish_d_720 > hot.solid_inner_edge_max_dist_720) {
        return false;
    }
    const double s_safe = std::max(0.5, s);
    if (!res.initial_fish.has_value()) {
        return false;
    }
    const auto aim_feet = estimate_aim_camera_feet(*player_feet, target_xy, *res.initial_fish, s_safe);
    if (!aim_feet.has_value()) {
        return false;
    }
    const double fish_feet_720 =
        std::hypot(static_cast<double>(fish_pt.x) - aim_feet->x,
                   static_cast<double>(fish_pt.y) - aim_feet->y) / s_safe;
    const double bob_feet_720 =
        std::hypot(static_cast<double>(bob_pt.x) - aim_feet->x,
                   static_cast<double>(bob_pt.y) - aim_feet->y) / s_safe;
    return (fish_feet_720 + 12.0 < bob_feet_720) && (fish_feet_720 <= 135.0);
}

} // namespace petit::aim_internal
