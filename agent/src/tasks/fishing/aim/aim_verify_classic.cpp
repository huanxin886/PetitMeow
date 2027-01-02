#include "aim_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>

namespace petit::aim_internal {

AimFlow AimSession::run_hit_verify_classic_fallback(AimTickState& ts) {
    const double centered_hit_dist_720 = verify_step_prof.centered_hit_dist_720;
    const double refine_fallback_dist_720 = verify_step_prof.refine_fallback_dist_720;
    const double hit_refine_budget_s = verify_step_prof.hit_refine_budget_s;

    const BobberHit& bh = ts.bh;
    const double now = ts.now;
    const double d_body_720 = ts.d_body_720;
    const double d_center_720 = ts.d_center_720;
    const double p_solid_now = ts.p_solid_now;

    // 非 verify2 模式（经典 V034/FlickCast）：实线偏心收心 + 精调放行路径
    const bool solid_occluding_fish = ever_saw_real_fish && should_exempt_solid_occlusion(
        bh.ai_used, p_solid_now, d_body_720, now - last_real_fish_obs_t, fish_miss_ticks);
    const bool stale_fish_obs =
        has_live_fish_fn && !solid_occluding_fish &&
        ((!ever_saw_real_fish && fish_miss_ticks >= 2) ||
         (fish_miss_ticks >= 6) || ((now - last_real_fish_obs_t) > 2.2));
    const bool mirage_far_empty =
        (has_live_fish_fn && (fish_miss_ticks >= 4) && (d_body_720 > 130.0)) || stale_fish_obs;
    if (!mirage_far_empty) {
        lost_hit_recover_tries = 0;
        if (coastal_lower_left_allow_center_nudge(guard_lower_left, lower_left_lost_frames) &&
            solid_center_nudges < prof.max_solid_center_nudges && bh.ai_used &&
            reticle_aim_calib().total_samples() >= 2) {
            const double edge_dx = (ts.cur_fx - bh.center.x) / s;
            const double edge_dy = (ts.cur_fy - bh.center.y) / s;
            const double edge_dist = std::hypot(edge_dx, edge_dy);
            if (edge_dist > prof.solid_nudge_min_edge_720 && edge_dist <= prof.solid_nudge_max_edge_720) {
                ++solid_center_nudges;
                const double frac =
                    std::min(prof.solid_nudge_cap_px_720, edge_dist * prof.solid_nudge_frac) / edge_dist;
                if (try_commit_anti_windup_nudge(
                        edge_dx * frac, edge_dy * frac,
                        std::max(1.0, reticle_aim_calib().live_kx()),
                        std::max(1.0, reticle_aim_calib().live_ky()),
                        prof.solid_nudge_max_stick_step, 2.0, now)) {
                    detail::emit_info(ctx, "抛竿圈已实线但偏心 " +
                                               std::to_string(static_cast<int>(std::lround(edge_dist))) +
                                               "px，向鱼心滑动收心一次");
                    ctx.clock->sleep_s(prof.solid_nudge_sleep_s);
                    return AimFlow::ContinueTick;
                }
            }
        }
        if (d_center_720 <= 48.0 &&
            (best_hit_t < 0.0 || (now - best_hit_t) > 0.80 || d_center_720 <= best_hit_d + 2.0)) {
            best_hit_sx = stick_x;
            best_hit_sy = stick_y;
            best_hit_d = d_center_720;
            best_hit_t = now;
        }
    }
    if (strict_hit && stale_fish_obs && (now - last_real_fish_obs_t) > 3.0) {
        detail::emit_info(ctx, "瞄准期间鱼影持续缺失超过 3 秒，放弃本次陈旧亮圈并取消抛竿");
        return AimFlow::BreakLoop;
    }
    if (hit_refine_started_s < 0.0) {
        hit_refine_started_s = now;
        hit_refine_ticks = 0;
    }
    ++hit_refine_ticks;
    const double hit_refine_elapsed = now - hit_refine_started_s;
    const bool centered_now = (d_center_720 <= centered_hit_dist_720);
    const bool refined_close_enough =
        (d_center_720 <= refine_fallback_dist_720) &&
        (hit_refine_elapsed >= hit_refine_budget_s && hit_refine_ticks >= 3);
    const bool high_conf_solid =
        (p_solid_now >= 0.80) || (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.82);
    const bool stick_near_edge_solid =
        high_conf_solid && (std::hypot(stick_x, stick_y) >= max_stick_radius_720 * 0.85);
    const bool ll_hit_ok =
        coastal_lower_left_hit_allowed(guard_lower_left, d_body_720, lower_left_lost_frames);
    const bool close_enough_for_ai_solid =
        ll_hit_ok &&
        (!prof.require_ai_solid_dist_gate ||
         (d_body_720 <= (high_conf_solid ? 96.0 : 64.0)) || solid_occluding_fish ||
         stick_near_edge_solid ||
         (hit_refine_ticks >= 4 && d_body_720 <= 96.0));
    const bool ai_solid_confirmed =
        bh.ai_used && ts.reticle_solid_verified && close_enough_for_ai_solid &&
        (!has_live_fish_fn || fish_miss_ticks <= 2 || solid_occluding_fish) &&
        (p_solid_now >= 0.78 || (bh.ai_label == ReticleClass::Solid && bh.ai_confidence >= 0.80));

    if (!mirage_far_empty && ts.reticle_solid_verified && ll_hit_ok &&
        (ai_solid_confirmed || centered_now || refined_close_enough)) {
        if (ai_solid_confirmed || ++hit_confirm_streak >= 2) {
            if (bh.ai_used) {
                detail::emit_info(ctx, "抛竿圈居中锁定鱼身 [reticle_cls=" +
                                           std::string(reticle_class_to_string(bh.ai_label)) +
                                           " solid=" + std::to_string(static_cast<int>(std::lround(p_solid_now * 100.0))) +
                                           "% dist=" + std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px ellip=" + std::to_string(static_cast<int>(std::lround(d_center_720))) +
                                           "px pos=(" + std::to_string(bh.center.x) + "," + std::to_string(bh.center.y) +
                                           ") body=(" + std::to_string(res.final_fish.x) + "," + std::to_string(res.final_fish.y) +
                                           ")]，松手抛竿");
            } else {
                detail::emit_info(ctx, "抛竿圈居中连续 2 帧视觉确认实线命中（dist=" +
                                           std::to_string(static_cast<int>(std::lround(d_body_720))) +
                                           "px），松手抛竿");
            }
            ts.fp_scope.reset();
            res = finish_hit_cast(bh.center, std::move(ts.frame));
            return AimFlow::ReturnOutcome;
        }
        last_sent_dx = 0.0;
        last_sent_dy = 0.0;
        ctx.clock->sleep_s(0.05);
        return AimFlow::ContinueTick;
    }
    hit_confirm_streak = 0;
    return AimFlow::NextStep;
}

} // namespace petit::aim_internal
