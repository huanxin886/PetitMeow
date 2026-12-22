#include "aim_session.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <tuple>
#include <utility>

#include "petit/common/math/angle.hpp"
#include "petit/common/runtime/telemetry.hpp"

namespace petit {

namespace detail {

double reticle_deadbeat_axis(double stick_720, double err_720, double gain) {
    const double safe_gain = (std::isfinite(gain) && gain >= 1.0) ? std::min(gain, 8.0) : 2.5;
    const double dist = std::abs(err_720);
    const double cap = dist <= 10.0 ? 2.0 : dist <= 22.0 ? 4.0 : dist <= 40.0 ? 7.0
                     : dist <= 70.0 ? 12.0 : dist <= 120.0 ? 18.0 : 24.0;
    return stick_720 + std::clamp(err_720 / safe_gain, -cap, cap);
}

std::pair<double, double> reticle_deadbeat_vector_v037(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.6) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.6) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist < 1e-6) return {stick_x, stick_y};
    double dsx = ex_720 / safe_kx;
    double dsy = ey_720 / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    double cap = 0.0;
    if (gain_calibrated) {
        const double base_cap = dist <= 10.0 ? 3.5 : dist <= 22.0 ? 7.0 : dist <= 45.0 ? 13.0
                              : dist <= 85.0 ? 22.0 : dist <= 140.0 ? 30.0 : 38.0;
        const double screen_cap = dist <= 10.0 ? 7.0 : dist <= 22.0 ? 14.0 : dist <= 45.0 ? 28.0
                                : dist <= 85.0 ? 48.0 : dist <= 140.0 ? 68.0 : 84.0;
        const double eff_k = (step_len > 1e-6) ? (dist / step_len) : 2.0;
        cap = std::clamp(std::max(base_cap, screen_cap / std::max(0.65, eff_k)), base_cap, 44.0);
    } else {
        cap = dist <= 10.0 ? 2.5 : dist <= 22.0 ? 5.0 : dist <= 45.0 ? 10.0
            : dist <= 85.0 ? 16.0 : 24.0;
    }
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

// 4.0 专用临界阻尼 2D 矢量控制器（杜绝纯 1.0 deadbeat 过冲与 2D 极限环画圈）：
// - <=4.5px 死区抗 YOLO 框微抖；
// - 分段阻尼（远段 0.85 / 中段 0.76 / 近段 0.62）；
// - 若检测到误差反向或大角度拐弯（extra_damp < 1.0），叠加额外收敛阻尼掐死绕鱼画圈。
std::pair<double, double> reticle_damped_vector_v040(
    double stick_x, double stick_y, double ex_720, double ey_720, double kx, double ky,
    bool gain_calibrated, double extra_damp = 1.0) {
    const double safe_kx = (std::isfinite(kx) && kx >= 0.65) ? std::min(kx, 8.0) : 2.5;
    const double safe_ky = (std::isfinite(ky) && ky >= 0.65) ? std::min(ky, 8.0) : 2.5;
    const double dist = std::hypot(ex_720, ey_720);
    if (dist <= 4.5) {
        return {stick_x, stick_y};
    }
    const double base_damp = (dist > 90.0) ? 0.85 : (dist > 35.0 ? 0.76 : 0.62);
    const double damp = std::clamp(base_damp * std::clamp(extra_damp, 0.35, 1.0), 0.25, 0.90);
    double dsx = (ex_720 * damp) / safe_kx;
    double dsy = (ey_720 * damp) / safe_ky;
    const double step_len = std::hypot(dsx, dsy);
    const double cap = gain_calibrated
        ? (dist <= 12.0 ? 3.0
           : dist <= 26.0 ? 6.5
           : dist <= 50.0 ? 12.5
           : dist <= 95.0 ? 21.0
           : dist <= 150.0 ? 29.0
           : 36.0)
        : (dist <= 12.0 ? 2.5
           : dist <= 26.0 ? 5.0
           : dist <= 50.0 ? 9.5
           : dist <= 95.0 ? 15.0
           : 22.0);
    if (step_len > cap && step_len > 1e-9) {
        const double scale = cap / step_len;
        dsx *= scale;
        dsy *= scale;
    }
    return {stick_x + dsx, stick_y + dsy};
}

std::pair<double, double> reticle_near_miss_offset(double dist_720, int miss_streak, int micro_idx) {
    if (dist_720 <= 12.0 || dist_720 > 32.0 || miss_streak < 3) return {0.0, 0.0};
    constexpr std::array<std::pair<double, double>, 8> kNearMissSearch = {{
        {5.0, 0.0}, {-5.0, 0.0}, {0.0, 5.0}, {0.0, -5.0},
        {4.0, 4.0}, {4.0, -4.0}, {-4.0, 4.0}, {-4.0, -4.0},
    }};
    return kNearMissSearch[static_cast<std::size_t>(micro_idx) % kNearMissSearch.size()];
}

} // namespace detail

namespace aim_internal {

void AimSession::cancel_cast(bool already_invalid) {
    const double cancel_t0 = ctx.clock->now_s();
    // 严禁往干地大幅甩杆画圈探红：无论当前红球还是水面，直接原地抬指松手；
    // 若为红球无效态，等待空闲 HUD 恢复即可；若落水，短等落水后直接单点收杆拉回，全程零甩杆。
    if (!ctx.touch->up(0)) ctx.touch->release_all();
    if (!ctx.should_stop()) {
        if (authorize_release && ctx.should_stop()) {
            res.cancelled = true;
            res.cast_released = false;
            return;
        }
        if (ctx.frames && ctx.hud_probe) {
            bool idle_restored = false;
            int polls_used = 0;
            if (already_invalid) {
                ctx.clock->sleep_s(0.14);
                Image last_after_cap;
                for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                    ++polls_used;
                    if (auto after_cap = ctx.frames->capture(); after_cap.ok() && !after_cap.value.empty()) {
                        if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                            idle_restored = true;
                            break;
                        }
                        last_after_cap = std::move(after_cap.value);
                    }
                    if (poll + 1 < 6) {
                        ctx.clock->sleep_s(0.10);
                    }
                }
                if (!idle_restored && !ctx.should_stop() && !last_after_cap.empty()) {
                    idle_restored = retract_if_line_still_active(ctx, last_after_cap.view(), 0.0);
                }
            } else {
                // 非红球态松手会直接原地落水：等待 0.88s 落水动画完全结束进入可收杆态后再点收杆，
                // 避免 0.58s 抢点被落水动画吞掉而干等 1.55s 触发二次重拍。
                ctx.clock->sleep_s(0.88);
                if (!ctx.should_stop()) {
                    if (auto after_cap = ctx.frames->capture(); after_cap.ok() && !after_cap.value.empty()) {
                        if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                            idle_restored = true;
                        } else if (!ctx.should_stop()) {
                            idle_restored = retract_if_line_still_active(ctx, after_cap.value.view(), 0.0);
                        }
                    }
                }
            }
            (void)polls_used;
            PETIT_DBG_LOG(ctx, "[AIM] cancel_cast already_invalid=" + std::to_string(already_invalid ? 1 : 0) +
                                   " polls=" + std::to_string(polls_used) +
                                   " idle=" + std::to_string(idle_restored ? 1 : 0) +
                                   " dt_ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - cancel_t0) * 1000.0))));
        }
    }
    res.cancelled = true;
    res.cast_released = false;
    telem.cancel_ms += std::max(0.0, (ctx.clock->now_s() - cancel_t0) * 1000.0);
}

bool AimSession::finalize_exit_release_or_cancel() {
    auto set_cancelled = [&](AimCastStatus st) {
        res.cancelled = true;
        res.cast_released = false;
        res.status = st;
    };
    if (ctx.should_stop()) {
        (void)ctx.touch->up(0);
        set_cancelled(AimCastStatus::Stopped);
    } else if (capture_aborted) {
        (void)ctx.touch->up(0);
        set_cancelled(AimCastStatus::CaptureFailed);
    } else if (res.clamped) {
        // 仅在 strict_hit 模式下，若摇杆触边受限时落点圈已稳定实心白圈锁中目标鱼影附近，
        // 或末帧处于 Hit 态且复采确认高置信 AI Solid (>=0.80) 并通过水域授权，直接校验放行抛竿。
        bool release_solid_clamped = false;
        const Point clamp_fish_ref =
            (res.final_fish.x > 0 && res.final_fish.y > 0) ? res.final_fish : target_xy;
        const double clamp_dist_720 =
            (res.final_bobber.x > 0 && res.final_bobber.y > 0)
                ? (std::hypot(static_cast<double>(res.final_bobber.x - clamp_fish_ref.x),
                              static_cast<double>(res.final_bobber.y - clamp_fish_ref.y)) /
                   std::max(0.5, s))
                : 1e9;
        Image release_frame;
        const double near_clamp_dist_cap = prof.require_ai_solid_dist_gate ? 82.0 : 105.0;
        const bool solid_hit_clamped_near =
            (last_seen_state == BobberState::Hit && clamp_dist_720 <= near_clamp_dist_cap) ||
            (telem.verify2_passes > 0 && last_seen_state == BobberState::None && clamp_dist_720 <= 85.0);
        // 策略 B：取消前实心最后复核闸门。即使鱼影追踪框发生跳变导致 clamp_dist_720 > 105px，
        // 只要末帧处于 Hit 态且复采确认高置信 AI Solid (>=0.80) 并通过水域授权，直接放行抛竿，
        // 杜绝 cancel_cast() 抬手落水命中后 0.88s 误点收杆；
        // 对开启 require_ai_solid_dist_gate 的 MobileRefined 保留距离护栏，严禁越过距离上限反向放行。
        const bool solid_hit_clamped_precancel =
            !prof.require_ai_solid_dist_gate && (last_seen_state == BobberState::Hit && !solid_hit_clamped_near);
        if (strict_hit && (solid_hit_clamped_near || solid_hit_clamped_precancel) &&
            !dashed_cancel_abort && dist_stall_streak < 3) {
            auto fin_cap = ctx.frames->capture();
            if (fin_cap.ok() && !fin_cap.value.empty()) {
                const BobberHit cbh = detect_bobber_now(fin_cap.value.view(), res.final_bobber);
                const bool fresh_solid_ok =
                    solid_hit_clamped_near
                        ? ((cbh.state == BobberState::Hit) &&
                           (!cbh.ai_used || (cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.72)))
                        : ((cbh.state == BobberState::Hit) &&
                           cbh.ai_used && cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.80);
                if (fresh_solid_ok) {
                    res.final_bobber = cbh.center;
                    release_solid_clamped = !authorize_release ||
                                            authorize_release(fin_cap.value.view(), res.final_bobber);
                    if (release_solid_clamped) {
                        release_frame = std::move(fin_cap.value);
                    }
                }
            }
        }
        if (release_solid_clamped && !ctx.should_stop() && ctx.touch->up(0)) {
            res.clamped = false;
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            res.last_frame = std::move(release_frame);
            finalize_trial(true, "");
            PETIT_DBG_LOG(ctx, "[AIM] ClampedSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ") precancel=" +
                                   std::to_string(solid_hit_clamped_precancel ? 1 : 0));
        } else if (ctx.should_stop()) {
            if (!ctx.touch->up(0)) ctx.touch->release_all();
            set_cancelled(AimCastStatus::Stopped);
        } else {
            cancel_cast();
            res.status = AimCastStatus::Clamped;
        }
    } else if (last_seen_state == BobberState::Red) {
        if (auto fin_cap = ctx.frames->capture();
            fin_cap.ok() && !fin_cap.value.empty() &&
            check_aim_toasts(fin_cap.value.view(), /*allow_ocr=*/true, nullptr)) {
            res = abort_stamina(fin_cap.value);
            return true;
        }
        cancel_cast(/*already_invalid=*/true);
        res.cast_rejected = true;
        res.status = AimCastStatus::CastRejected;
    } else if (strict_hit || dashed_cancel_abort ||
               (has_live_fish_fn &&
                (fish_miss_ticks >= 6 || (ctx.clock->now_s() - last_real_fish_obs_t) > 2.2))) {
        const bool never_saw_reticle =
            (dbg_none_frames > 0 && last_seen_state == BobberState::None &&
             res.final_bobber.x == 0 && res.final_bobber.y == 0);
        bool precancel_solid_release = false;
        Image release_frame;
        const Point precancel_fish_ref =
            (res.final_fish.x > 0 && res.final_fish.y > 0) ? res.final_fish : target_xy;
        const double precancel_dist_720 =
            (res.final_bobber.x > 0 && res.final_bobber.y > 0)
                ? (std::hypot(static_cast<double>(res.final_bobber.x - precancel_fish_ref.x),
                              static_cast<double>(res.final_bobber.y - precancel_fish_ref.y)) /
                   std::max(0.5, s))
                : 1e9;
        if (!never_saw_reticle && !dashed_cancel_abort && last_seen_state == BobberState::Hit &&
            res.final_bobber.x > 0 && res.final_bobber.y > 0 &&
            (!prof.require_ai_solid_dist_gate || precancel_dist_720 <= 82.0)) {
            auto fin_cap = ctx.frames->capture();
            if (fin_cap.ok() && !fin_cap.value.empty()) {
                const BobberHit cbh = detect_bobber_now(fin_cap.value.view(), res.final_bobber);
                if (cbh.state == BobberState::Hit &&
                    cbh.ai_used && cbh.ai_label == ReticleClass::Solid && cbh.ai_confidence >= 0.80) {
                    res.final_bobber = cbh.center;
                    precancel_solid_release = !authorize_release ||
                                              authorize_release(fin_cap.value.view(), res.final_bobber);
                    if (precancel_solid_release) {
                        release_frame = std::move(fin_cap.value);
                    }
                }
            }
        }
        if (precancel_solid_release && !ctx.should_stop() && ctx.touch->up(0)) {
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            res.last_frame = std::move(release_frame);
            finalize_trial(true, "");
            PETIT_DBG_LOG(ctx, "[AIM] PreCancelSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ")");
        } else if (ctx.should_stop()) {
            if (!ctx.touch->up(0)) ctx.touch->release_all();
            set_cancelled(AimCastStatus::Stopped);
        } else {
            cancel_cast(/*already_invalid=*/never_saw_reticle);
            res.status = AimCastStatus::Cancelled;
        }
    } else if (!ctx.touch->up(0)) {
        ctx.touch->release_all();
        set_cancelled(AimCastStatus::Cancelled);
    } else {
        res.cast_released = true;
        res.status = AimCastStatus::Released;
        detail::emit_shot(ctx, "cast", "released", "cast_released");
    }
    return false;
}

bool AimSession::commit_stick_move(int ax, int ay, double ts) {
    const bool moved = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, ax, ay);
    if (moved) {
        last_sent_dx = static_cast<double>(ax - cur_ax) / s;
        last_sent_dy = static_cast<double>(ay - cur_ay) / s;
        push_in_flight(last_sent_dx, last_sent_dy, ts);
        stick_x = static_cast<double>(ax - cast_pt.x) / s;
        stick_y = static_cast<double>(ay - cast_pt.y) / s;
        cur_ax = ax;
        cur_ay = ay;
        return true;
    }
    last_sent_dx = 0.0;
    last_sent_dy = 0.0;
    return false;
}

bool AimSession::try_commit_anti_windup_nudge(double err_dx_720, double err_dy_720, double kx, double ky,
                                              double max_step_720, double min_delta_720, double ts) {
    const AntiWindupStickStep aw = compute_reticle_anti_windup_step(
        stick_x, stick_y, err_dx_720, err_dy_720, 1.0 / kx, 1.0 / ky, max_step_720, kMaxStickRadius720);
    if (min_delta_720 > 0.0 && std::hypot(aw.delta_sx, aw.delta_sy) < min_delta_720) return false;
    const int nax = std::clamp(static_cast<int>(std::lround(cast_pt.x + aw.next_sx * s)), safe_x0, safe_x1);
    const int nay = std::clamp(static_cast<int>(std::lround(cast_pt.y + aw.next_sy * s)), safe_y0, safe_y1);
    return commit_stick_move(nax, nay, ts);
}

AimFlow AimSession::run_steer_step(AimTickState& ts) {
    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;
    const double d_center_720 = ts.d_center_720;
    const Point& active_bobber_center = ts.active_bobber_center;
    const double aim_tx = ts.aim_tx;
    const double aim_ty = ts.aim_ty;

    if (bh.state != last_logged_state || (now - last_ai_log_t) >= 0.50) {
        last_logged_state = bh.state;
        last_ai_log_t = now;
        const char* cls_str = bh.ai_used
            ? reticle_class_to_string(bh.ai_label)
            : (bh.state == BobberState::Red ? "red" : (bh.state == BobberState::Hit ? "solid" : "miss"));
        const int conf_pct = bh.ai_used
            ? static_cast<int>(std::lround(bh.ai_confidence * 100.0))
            : static_cast<int>(std::lround(std::clamp(bh.score, 0.0, 1.0) * 100.0));
        const char* prefix = (bh.state == BobberState::Hit) ? "抛竿圈已亮继续向鱼心微调 [" : "抛竿圈瞄准中 [";
        detail::emit_info(ctx, std::string(prefix) + "reticle_cls=" + std::string(cls_str) +
                                   " conf=" + std::to_string(conf_pct) +
                                   "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                   "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
                                   "px pos=(" + std::to_string(active_bobber_center.x) + "," + std::to_string(active_bobber_center.y) +
                                   ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                   ") v=(" + std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vx() : 0.0))) + "," +
                                   std::to_string(static_cast<int>(std::lround(prof.predictive_lead ? tracker.vy() : 0.0))) +
                                   ") -> aim=(" + std::to_string(static_cast<int>(std::lround(aim_tx))) + "," +
                                   std::to_string(static_cast<int>(std::lround(aim_ty))) + ")]");
    }

    double ex = (aim_tx - active_bobber_center.x) / s;
    double ey = (aim_ty - active_bobber_center.y) / s;
    const double dist = std::hypot(ex, ey);

    // FlickCast（PR #429/#536）首段直达甩枪：首次实时同步鱼影完成且距离 >75px 时绕过 24dp 步长限制。
    if (direct_pending && !first_live_snap) {
        direct_pending = false;
        if (bh.state != BobberState::Hit && dist > kCastDirectMinDist720) {
            const double direct_frac = reticle_aim_calib().direct_fraction(ex, ey);
            const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
                stick_x, stick_y, ex * direct_frac, ey * direct_frac,
                reticle_aim_calib().live_kx(), reticle_aim_calib().live_ky(),
                /*calibrated=*/true, kMaxStickRadius720);
            const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
            const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
            const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
            const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
            if (commit_stick_move(ax, ay, now)) {
                direct_settling = true;
                direct_settle_samples = 0;
                direct_settle_prev_pt.reset();
                direct_settle_prev_gap_720.reset();
                direct_start_bobber = active_bobber_center;
                direct_target_pt = Point{
                    static_cast<int>(std::lround(aim_tx)),
                    static_cast<int>(std::lround(aim_ty)),
                };
                last_step_was_direct = true;
                last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
                reticle_aim_calib().record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
                detail::emit_info(ctx, "甩枪首段直达 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                           "px scale=" + std::to_string(static_cast<int>(std::lround(direct_frac * 100.0))) +
                                           "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                           std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                           (flick.boundary_clipped ? " clipped" : "") + "]");
                ctx.clock->sleep_s(kCastDirectSettleS);
                return AimFlow::ContinueTick;
            }
        }
    }

    // #712/#727 V034Classic DPI 补偿首步直达 + Anti-Windup（<= 0.95*R_max）。
    if (cast_strategy == CastStrategy::V034Classic && !v034_first_miss_jump_done &&
        bh.state == BobberState::Miss && dist > 95.0) {
        if (try_commit_anti_windup_nudge(
                ex * 0.85, ey * 0.85,
                std::max(1.0, reticle_aim_calib().live_kx()),
                std::max(1.0, reticle_aim_calib().live_ky()),
                kMaxStickRadius720 * 0.85, 0.0, now)) {
            v034_first_miss_jump_done = true;
            ctx.clock->sleep_s(prof.loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // 0.3.7 极速精准：直接基于物理短边/DPI 归一化标称增益执行 85% 确定性阻尼首跳（>45px）。
    if (prof.fast_damped_first_jump && !fast_jump_done &&
        bh.state != BobberState::Red && bh.state != BobberState::Hit &&
        dist > prof.fast_first_jump_min_dist_720) {
        const double safe_kx = std::max(0.50, active_kx());
        const double safe_ky = std::max(0.50, active_ky());
        const double damped_frac = cast_gain_calibrated
            ? std::min(0.94, eff_v037_first_jump_frac + 0.06)
            : (v037_has_session_prior ? std::min(0.92, eff_v037_first_jump_frac + 0.04) : eff_v037_first_jump_frac);
        const MobileFlickStickTarget flick = compute_mobile_flick_stick_target(
            stick_x, stick_y, ex * damped_frac, ey * damped_frac,
            safe_kx, safe_ky, /*calibrated=*/true, kMaxStickRadius720);
        const int raw_ax = static_cast<int>(std::lround(cast_pt.x + flick.next_sx * s));
        const int raw_ay = static_cast<int>(std::lround(cast_pt.y + flick.next_sy * s));
        const int ax = std::clamp(raw_ax, safe_x0, safe_x1);
        const int ay = std::clamp(raw_ay, safe_y0, safe_y1);
        bool moved = false;
        if (!authorize_release || !ctx.should_stop()) {
            // Unity UI IBeginDragHandler 需先越过 pixelDragThreshold 再触发 OnDrag，拆 3 段微斜坡消除 500ms 冻结。
            const double jump_px = std::hypot(static_cast<double>(ax - cur_ax), static_cast<double>(ay - cur_ay));
            if (std::hypot(stick_x, stick_y) < 4.0 && jump_px >= 16.0 * s) {
                const double frac1 = std::clamp(std::max(0.20, (14.0 * s) / jump_px), 0.20, 0.50);
                const int mid1_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * frac1)), safe_x0, safe_x1);
                const int mid1_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * frac1)), safe_y0, safe_y1);
                const int mid2_x = std::clamp(static_cast<int>(std::lround(cur_ax + (ax - cur_ax) * 0.65)), safe_x0, safe_x1);
                const int mid2_y = std::clamp(static_cast<int>(std::lround(cur_ay + (ay - cur_ay) * 0.65)), safe_y0, safe_y1);
                bool ok = ctx.touch->move(0, mid1_x, mid1_y);
                if (ok) {
                    ctx.clock->sleep_s(0.012);
                    ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, mid2_x, mid2_y);
                }
                if (ok) {
                    ctx.clock->sleep_s(0.012);
                    ok = (!authorize_release || !ctx.should_stop()) && ctx.touch->move(0, ax, ay);
                }
                moved = ok;
            } else {
                moved = ctx.touch->move(0, ax, ay);
            }
        }
        if (moved) {
            fast_jump_done = true;
            last_step_was_direct = true;
            last_step_boundary_clipped = flick.boundary_clipped || (ax != raw_ax) || (ay != raw_ay);
            if (last_step_boundary_clipped) v037_ever_clipped = true;
            if (use_online_calib) {
                reticle_aim_calib().record_trial_motion(/*is_direct=*/true, /*is_probing=*/false, /*is_retry=*/false);
            }
            last_sent_dx = static_cast<double>(ax - cur_ax) / s;
            last_sent_dy = static_cast<double>(ay - cur_ay) / s;
            push_in_flight(last_sent_dx, last_sent_dy, ctx.clock->now_s());
            stick_x = static_cast<double>(ax - cast_pt.x) / s;
            stick_y = static_cast<double>(ay - cast_pt.y) / s;
            cur_ax = ax;
            cur_ay = ay;
            detail::emit_info(ctx, "0.3.7直达首跳 [dist=" + std::to_string(static_cast<int>(std::lround(dist))) +
                                       "px scale=" + std::to_string(static_cast<int>(std::lround(damped_frac * 100.0))) +
                                       "% stick=(" + std::to_string(static_cast<int>(std::lround(stick_x))) + "," +
                                       std::to_string(static_cast<int>(std::lround(stick_y))) + ")" +
                                       (flick.boundary_clipped ? " clipped" : "") + "]");
            ctx.clock->sleep_s(eff_loop_sleep_s);
            return AimFlow::ContinueTick;
        }
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
    }

    // 扣除仍在采集/触控管线中尚未反映到画面的在途位移，防止 L=1..2 延迟叠加重复推杆导致过冲。
    if (!in_flight_moves.empty()) {
        double pend_x = 0.0;
        double pend_y = 0.0;
        const double safe_kx = std::max(0.5, active_kx());
        const double safe_ky = std::max(0.5, active_ky());
        for (const auto& m : in_flight_moves) {
            pend_x += m.dx * safe_kx;
            pend_y += m.dy * safe_ky;
        }
        auto deduct_pending = [&](double err, double pend) -> double {
            if (err > 0.0 && pend > 0.0) {
                if (prof.fast_damped_first_jump && cast_gain_calibrated && (pend - err) > 14.0) {
                    return (err - pend) * 0.75;
                }
                return std::max(0.0, err - pend);
            }
            if (err < 0.0 && pend < 0.0) {
                if (prof.fast_damped_first_jump && cast_gain_calibrated && (err - pend) > 14.0) {
                    return (err - pend) * 0.75;
                }
                return std::min(0.0, err - pend);
            }
            return err;
        };
        ex = deduct_pending(ex, pend_x);
        ey = deduct_pending(ey, pend_y);
        const double fresh_window_s = (prof.strategy == CastStrategy::V040Adaptive) ? 0.16 : 0.13;
        const bool fresh_in_flight = (now - in_flight_moves.back().ts) <= fresh_window_s;
        const double inflight_skip_px = cast_gain_calibrated ? 9.0 : (fast_jump_done ? 20.0 : 12.0);
        if (prof.fast_damped_first_jump && fresh_in_flight && std::hypot(ex, ey) <= inflight_skip_px) {
            last_sent_dx = 0.0;
            last_sent_dy = 0.0;
            ctx.clock->sleep_s(eff_loop_sleep_s);
            return AimFlow::ContinueTick;
        }
    }

    // 4.0 2D 绕鱼画圈检测 + 反向制动 + 硬熔断。
    double v040_extra_damp = 1.0;
    if (prof.strategy == CastStrategy::V040Adaptive) {
        const double raw_ex_for_osc = ex;
        const double raw_ey_for_osc = ey;
        const double cur_err_mag = std::hypot(raw_ex_for_osc, raw_ey_for_osc);
        const double prev_err_mag = std::hypot(prev_aim_ex, prev_aim_ey);
        if (fast_jump_done && d_body_720 >= 12.0 && d_body_720 <= 130.0) {
            const double cur_ang = std::atan2(
                static_cast<double>(active_bobber_center.y) - ts.cur_fy,
                static_cast<double>(active_bobber_center.x) - ts.cur_fx);
            if (v040_has_prev_angle) {
                const double d_ang = common::wrap_rad_pi(cur_ang - v040_prev_angle_rad);
                if (std::abs(d_ang) <= 2.2) {
                    v040_orbit_angle_rad += d_ang;
                }
            }
            v040_prev_angle_rad = cur_ang;
            v040_has_prev_angle = true;
        }
        bool big_turn_or_flip = false;
        if (has_prev_aim_err && cur_err_mag > 8.0 && prev_err_mag > 8.0) {
            const double cos_turn = (prev_aim_ex * raw_ex_for_osc + prev_aim_ey * raw_ey_for_osc) /
                                    std::max(1e-6, cur_err_mag * prev_err_mag);
            if (cos_turn < 0.25) {
                big_turn_or_flip = true;
                if (cos_turn < -0.10) {
                    ++v040_dir_flips;
                }
            }
            if (prev_aim_ex * ex < 0.0 && std::abs(ex) > 6.0 && std::abs(prev_aim_ex) > 6.0) {
                ex *= 0.55;
            }
            if (prev_aim_ey * ey < 0.0 && std::abs(ey) > 6.0 && std::abs(prev_aim_ey) > 6.0) {
                ey *= 0.55;
            }
        }
        prev_aim_ex = raw_ex_for_osc;
        prev_aim_ey = raw_ey_for_osc;
        has_prev_aim_err = true;

        const double orbit_deg = std::abs(v040_orbit_angle_rad) * (180.0 / common::kPi);
        if (orbit_deg >= 165.0 || v040_dir_flips >= 4) {
            if (!v040_orbit_hold_used && d_body_720 <= 40.0) {
                v040_orbit_hold_used = true;
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                clear_in_flight();
                ctx.clock->sleep_s(0.05);
                return AimFlow::ContinueTick;
            }
            dashed_cancel_abort = true;
            res.dashed_aborted = true;
            detail::emit_info(ctx, "4.0 触发防画圈硬熔断（orbit=" +
                                       std::to_string(static_cast<int>(std::lround(orbit_deg))) +
                                       "° flips=" + std::to_string(v040_dir_flips) +
                                       " dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                       "px），立刻撤竿并跳过该点");
            return AimFlow::BreakLoop;
        }
        if (big_turn_or_flip) {
            v040_extra_damp = (v040_dir_flips >= 2) ? 0.50 : 0.65;
            if (!in_flight_moves.empty() && (now - in_flight_moves.back().ts) < 0.18) {
                last_sent_dx = 0.0;
                last_sent_dy = 0.0;
                ctx.clock->sleep_s(eff_loop_sleep_s);
                return AimFlow::ContinueTick;
            }
        }
    }

    // Astra 10b §5.3 可达性预判：持续顶边 1.5s 无收敛或连续 2 帧顶边仍超 1.18*R_max 时提前退出重靠岸。
    const double cur_stick_r_now = std::hypot(stick_x, stick_y);
    const double cur_err_dist_now = std::hypot(ex, ey);
    if (prof.enable_reachability_precheck && bh.state == BobberState::Miss &&
        aim_loop_frames >= 3 &&
        cur_stick_r_now >= kMaxStickRadius720 * 0.90 && cur_err_dist_now > 50.0) {
        if (persistent_clamp_since_s < 0.0) {
            persistent_clamp_since_s = now;
            persistent_clamp_best_dist_720 = cur_err_dist_now;
        } else if (cur_err_dist_now < persistent_clamp_best_dist_720 - 10.0) {
            persistent_clamp_since_s = now;
            persistent_clamp_best_dist_720 = cur_err_dist_now;
        } else if ((now - persistent_clamp_since_s) >= 1.5) {
            ++edge_clamp_streak;
            res.clamped = true;
            detail::emit_info(ctx, "0.3.7摇杆持续顶边 1.5s 无收敛 [dist=" +
                                       std::to_string(static_cast<int>(std::lround(cur_err_dist_now))) +
                                       "px]，快速放弃远鱼");
            return AimFlow::BreakLoop;
        }
    } else if (bh.state == BobberState::Hit ||
               cur_stick_r_now < kMaxStickRadius720 * 0.85 ||
               cur_err_dist_now <= 45.0) {
        persistent_clamp_since_s = -1.0;
        persistent_clamp_best_dist_720 = 1e9;
    }
    if (prof.enable_reachability_precheck && bh.state == BobberState::Miss && cur_err_dist_now > 45.0 &&
        aim_loop_frames >= 3 && in_flight_moves.empty() && last_bobber_step_720 <= 16.0) {
        const double safe_kx = std::max(1.0, active_kx());
        const double safe_ky = std::max(1.0, active_ky());
        const double cur_stick_r = cur_stick_r_now;
        const double req_stick_r = std::hypot(stick_x + ex / safe_kx, stick_y + ey / safe_ky);
        if (cur_stick_r >= kMaxStickRadius720 * 0.90 && req_stick_r > kMaxStickRadius720 * 1.18) {
            if (++reachability_clamp_streak >= 2) {
                ++edge_clamp_streak;
                res.clamped = true;
                detail::emit_info(ctx, "0.3.7可达性预判超限 [dist=" +
                                           std::to_string(static_cast<int>(std::lround(cur_err_dist_now))) +
                                           "px req_r=" + std::to_string(static_cast<int>(std::lround(req_stick_r))) +
                                           "px]，提前结束并重靠岸");
                return AimFlow::BreakLoop;
            }
        } else {
            reachability_clamp_streak = 0;
        }
    } else {
        reachability_clamp_streak = 0;
    }

    const double near_miss_max_dist = prof.verify_fish_before_release ? 34.0 : 32.0;
    const bool near_miss = (bh.state == BobberState::Miss) && (dist <= near_miss_max_dist);
    near_miss_streak = near_miss ? (near_miss_streak + 1) : 0;
    const int v037_sweep_min_streak =
        (prof.strategy == CastStrategy::V040Adaptive) ? 3 : ((dist <= 14.0) ? 3 : 2);
    const bool v037_occluded_sweep_ready =
        prof.fast_damped_first_jump && near_miss && (near_miss_streak >= v037_sweep_min_streak) &&
        (prof.strategy != CastStrategy::V040Adaptive || v037_occluded_sweep_steps < 2);
    if (near_miss && dist <= 12.0 && !v037_occluded_sweep_ready &&
        (!prof.verify_fish_before_release || near_miss_streak < 3)) {
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        ctx.clock->sleep_s(prof.fast_damped_first_jump ? eff_loop_sleep_s : 0.06);
        return AimFlow::ContinueTick;
    }
    bool used_probing_sweep = false;
    if (v037_occluded_sweep_ready) {
        if (prof.strategy == CastStrategy::V040Adaptive) {
            const double sw = std::min(eff_v037_micro_sweep_step_720, 8.0);
            const double oy = (v037_occluded_sweep_steps == 0) ? -sw : sw;
            ey += oy;
        } else {
            const double v_sp_720 = prof.predictive_lead ? (tracker.speed() / s) : 0.0;
            const double sw = eff_v037_micro_sweep_step_720;
            double ox = 0.0;
            double oy = 0.0;
            if (v_sp_720 >= 15.0) {
                const double ux = (tracker.vx() / s) / v_sp_720;
                const double uy = (tracker.vy() / s) / v_sp_720;
                const double px = -uy;
                const double py = ux;
                const std::array<std::pair<double, double>, 4> kV037VelSweep = {{
                    {(sw * 1.4) * ux, (sw * 1.4) * uy},
                    {(sw * 2.4) * ux, (sw * 2.4) * uy},
                    {(sw * 1.1) * px, (sw * 1.1) * py},
                    {(-sw * 1.1) * px, (-sw * 1.1) * py},
                }};
                std::tie(ox, oy) = kV037VelSweep[
                    static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037VelSweep.size()];
            } else {
                const std::array<std::pair<double, double>, 4> kV037OccludedSweep = {{
                    {0.0, -sw}, {0.0, sw}, {sw, 0.0}, {-sw, 0.0},
                }};
                std::tie(ox, oy) = kV037OccludedSweep[
                    static_cast<std::size_t>(v037_occluded_sweep_steps) % kV037OccludedSweep.size()];
            }
            ex += ox;
            ey += oy;
        }
        ++v037_occluded_sweep_steps;
        used_probing_sweep = true;
    } else if (near_miss && !prof.disable_near_miss_probing) {
        if (prof.verify_fish_before_release && near_miss_streak >= 3) {
            constexpr std::array<std::pair<double, double>, 6> kHexMicroSweep = {{
                {6.0, 0.0}, {3.0, 5.2}, {-3.0, 5.2},
                {-6.0, 0.0}, {-3.0, -5.2}, {3.0, -5.2},
            }};
            const auto [ox, oy] = kHexMicroSweep[static_cast<std::size_t>(micro_idx) % kHexMicroSweep.size()];
            ex += ox;
            ey += oy;
            ++micro_idx;
            used_probing_sweep = true;
        } else {
            const auto [ox, oy] = detail::reticle_near_miss_offset(dist, near_miss_streak, micro_idx);
            if (ox != 0.0 || oy != 0.0) {
                ex += ox;
                ey += oy;
                ++micro_idx;
                used_probing_sweep = true;
            }
        }
    }

    const bool recover_lost_hit =
        !prof.verify_fish_before_release &&
        (bh.state == BobberState::Miss) && (best_hit_t >= 0.0) &&
        ((now - best_hit_t) <= 0.60) && (best_hit_d <= 36.0) &&
        (!last_sync_saw_fish || fish_miss_ticks >= 1) && (lost_hit_recover_tries < 2);
    double next_sx = 0.0;
    double next_sy = 0.0;
    if (recover_lost_hit) {
        ++lost_hit_recover_tries;
        next_sx = best_hit_sx;
        next_sy = best_hit_sy;
    } else if (prof.strategy == CastStrategy::V040Adaptive) {
        std::tie(next_sx, next_sy) = detail::reticle_damped_vector_v040(
            stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated, v040_extra_damp);
    } else if (prof.fast_damped_first_jump) {
        std::tie(next_sx, next_sy) = detail::reticle_deadbeat_vector_v037(
            stick_x, stick_y, ex, ey, active_kx(), active_ky(), cast_gain_calibrated);
    } else {
        next_sx = detail::reticle_deadbeat_axis(stick_x, ex, active_kx());
        next_sy = detail::reticle_deadbeat_axis(stick_y, ey, active_ky());
    }
    if (use_online_calib) {
        reticle_aim_calib().record_trial_motion(/*is_direct=*/false, used_probing_sweep, recover_lost_hit);
    }
    const double next_len = std::hypot(next_sx, next_sy);
    if (next_len > kMaxStickRadius720) {
        const AntiWindupStickStep aw_clip = compute_reticle_anti_windup_step(
            stick_x, stick_y, next_sx - stick_x, next_sy - stick_y,
            1.0, 1.0, kMaxStickRadius720, kMaxStickRadius720);
        next_sx = aw_clip.next_sx;
        next_sy = aw_clip.next_sy;
        const bool v037_still_gliding =
            prof.fast_damped_first_jump &&
            (std::hypot(ex, ey) <= 18.0 || last_bobber_step_720 > 16.0 || !in_flight_moves.empty());
        if (!v037_still_gliding) {
            if (++edge_clamp_streak >= 2) {
                res.clamped = true;
                return AimFlow::BreakLoop;
            }
        } else {
            edge_clamp_streak = 0;
        }
    } else {
        edge_clamp_streak = 0;
    }
    const int ax = std::clamp(static_cast<int>(std::lround(cast_pt.x + next_sx * s)), safe_x0, safe_x1);
    const int ay = std::clamp(static_cast<int>(std::lround(cast_pt.y + next_sy * s)), safe_y0, safe_y1);
    (void)commit_stick_move(ax, ay, now);
    ctx.clock->sleep_s(eff_loop_sleep_s);
    return AimFlow::NextStep;
}

} // namespace aim_internal
} // namespace petit
