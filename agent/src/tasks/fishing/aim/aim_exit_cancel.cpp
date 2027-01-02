#include "aim_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"

namespace petit::aim_internal {

void AimSession::cancel_cast(bool already_invalid, double knob_red_pixels_720_hint) {
    const double cancel_t0 = ctx.clock->now_s();

    // 停止/异常路径保护：严禁任何拖滑，立刻抬指释放触点。
    if (ctx.should_stop() || capture_aborted) {
        if (!ctx.touch->up(0)) {
            ctx.touch->release_all();
        }
        res.cancelled = true;
        res.cast_released = false;
        telem.cancel_ms += std::max(0.0, (ctx.clock->now_s() - cancel_t0) * 1000.0);
        return;
    }

    // Step A：免拖豁免与防抬镜铁律
    // 1) never_saw_reticle（全程从未进抛竿圈且非红球态）或 zero_detect_cast_dropped：
    //    严禁向上拖滑（防止把右半屏视角抬成平视天空），直接抬指进入快检；
    // 2) already_invalid 且当前已在抛竿盘内明确处于强红球态（>=500px@720p）：直接抬指零损耗退出。
    const bool never_saw_reticle =
        !reticle_ever_seen && !knob_red_ever_seen &&
        (last_seen_state == BobberState::None) &&
        (res.final_bobber.x == 0 && res.final_bobber.y == 0);
    const double cur_knob_red_720 =
        (knob_red_pixels_720_hint >= 0.0) ? knob_red_pixels_720_hint : last_knob_red_pixels_720;
    const bool strong_knob_red_exempt =
        already_invalid && (cur_knob_red_720 >= kAimR82StrongKnobRedExemptPx720);
    bool skip_drag_to_cancel =
        never_saw_reticle || zero_detect_cast_dropped || strong_knob_red_exempt;

    // Step B：其余全部非抛竿取消退出，沿原 contact_id=0 分 3–4 段平滑拖入红球取消态。
    // - 鱼塘模式（透传 player_feet 且已见浮漂）：游戏无固定「取消按钮」，向上硬拖到 (1136,360) 若北侧是水域会直接抛入北水；
    //   改按「浮漂 -> 脚底背水岸」方向（叠加水陆掩膜择最干方向）拉回陆地变红球，零入水取消耗时由 ~3000ms 降至 ~260ms。
    // - 非鱼塘或未传脚位：保持兼容 cast_cancel (1136,360)。
    Point cancel_pt = ctx.mapper->has_point("cast_cancel")
                          ? ctx.mapper->point("cast_cancel")
                          : ctx.mapper->map_pt_720(1136.0, 360.0);
    std::vector<Point> extra_cancel_pts;
    bool dynamic_dry_shore_cancel = false;
    const int orig_ax = cur_ax;
    const int orig_ay = cur_ay;
    int feet_anchor_x = orig_ax;
    int feet_anchor_y = orig_ay;
    std::optional<Point> feet_exact_pt_opt;
    double feet_base_ang = 0.0;
    double feet_delta_r_720 = 0.0;
    bool use_clamp_invariant_feet = false;
    if (player_feet.has_value() && (res.final_bobber.x != 0 || res.final_bobber.y != 0)) {
        const double raw_dx = static_cast<double>(player_feet->x - res.final_bobber.x);
        const double raw_dy = static_cast<double>(player_feet->y - res.final_bobber.y);
        const double raw_len = std::hypot(raw_dx, raw_dy);
        if (raw_len >= 12.0 * s) {
            constexpr double kPi = 3.14159265358979323846;
            const double base_ang = std::atan2(raw_dy, raw_dx);
            const double raw_kx = active_kx();
            const double raw_ky = active_ky();
            const double k_avg = (std::isfinite(raw_kx) && std::isfinite(raw_ky))
                                     ? (0.5 * (raw_kx + raw_ky))
                                     : 1.0;
            const double k_est = std::clamp(k_avg, 0.70, 1.35);
            const int pin_tol = static_cast<int>(std::lround(12.0 * s));
            const bool stick_pinned_at_edge =
                (orig_ax >= drag_x1 - pin_tol || orig_ax <= drag_x0 + pin_tol ||
                 orig_ay >= drag_y1 - pin_tol || orig_ay <= drag_y0 + pin_tol);
            const bool has_valid_init_bob =
                res.initial_bobber.has_value() && res.initial_bobber->x > 0 && res.initial_bobber->y > 0;
            const double orig_stick_r_720 =
                std::hypot(static_cast<double>(orig_ax - cast_pt.x),
                           static_cast<double>(orig_ay - cast_pt.y)) / s;
            const double actual_bob_move_720 = has_valid_init_bob
                ? (std::hypot(static_cast<double>(res.final_bobber.x - res.initial_bobber->x),
                              static_cast<double>(res.final_bobber.y - res.initial_bobber->y)) / s)
                : 0.0;
            const bool stick_saturated_from_origin = is_aim_cancel_stick_saturated_from_origin(
                stick_pinned_at_edge, has_valid_init_bob, orig_stick_r_720, actual_bob_move_720, k_est);
            auto make_clamped_pt = [&](double ux, double uy, double abs_stick_r_720,
                                       bool& out_clipped, double& out_abs_proj_720) -> Point {
                // 基于 cast_pt 沿目标岸向给足全行程绝对拉杆半径（而非从深水端仅退小步），
                // 避免从深水/顶边回拉半途停在池中央水面导致未变红误抛入水。
                const double r_req = std::min(abs_stick_r_720, max_stick_radius_720);
                const double raw_tx = cast_pt.x + ux * r_req * s;
                const double raw_ty = cast_pt.y + uy * r_req * s;
                const int tx = std::clamp(static_cast<int>(std::lround(raw_tx)), drag_x0, drag_x1);
                const int ty = std::clamp(static_cast<int>(std::lround(raw_ty)), drag_y0, drag_y1);
                out_abs_proj_720 = ((tx - cast_pt.x) * ux + (ty - cast_pt.y) * uy) / s;
                out_clipped = (std::hypot(raw_tx - tx, raw_ty - ty) / s) > 35.0;
                return Point{tx, ty};
            };

            struct CancelRayCand {
                double score = 1e9;
                double ang = 0.0;
                Point pt{};
                int ray_idx = -1;
                bool reaches_dry = false;
            };
            std::vector<CancelRayCand> cands;
            std::optional<CancelRayCand> best_far_dry;
            const bool has_water_mask =
                !canal_mask_small.empty() && canal_mask_small.channels() == 1 && frame_w > 0 && frame_h > 0;
            if (has_water_mask) {
                const double sx_m = static_cast<double>(canal_mask_small.width()) / static_cast<double>(frame_w);
                const double sy_m = static_cast<double>(canal_mask_small.height()) / static_cast<double>(frame_h);
                const double dry_max_y = static_cast<double>(frame_h) * 0.86;
                auto is_dry_at = [&](double fx, double fy) -> bool {
                    // 排除底栏 HUD/摇杆遮挡带（>=86% 屏高），防止深水池底边被掩膜误判为干岸。
                    if (fx < 0.0 || fx >= static_cast<double>(frame_w) ||
                        fy < 0.0 || fy >= dry_max_y) {
                        return false;
                    }
                    const int mx = std::clamp(static_cast<int>(std::lround(fx * sx_m)),
                                              0, canal_mask_small.width() - 1);
                    const int my = std::clamp(static_cast<int>(std::lround(fy * sy_m)),
                                              0, canal_mask_small.height() - 1);
                    return *canal_mask_small.ptr(mx, my) == 0;
                };
                // 仅采纳 <=220px 近岸已验证陆地（巡逻掩膜进瞄后会缩放平移，严禁追 320px+ 幻影对岸拖进深水）。
                for (int i = 0; i < 8; ++i) {
                    const double cand_ang = base_ang + static_cast<double>(i) * (kPi * 0.25);
                    const double ux = std::cos(cand_ang);
                    const double uy = std::sin(cand_ang);
                    double dry_dist = -1.0;
                    for (double d720 = 28.0; d720 <= 220.0; d720 += 24.0) {
                        const bool d1 = is_dry_at(res.final_bobber.x + ux * d720 * s,
                                                  res.final_bobber.y + uy * d720 * s);
                        const bool d2 = is_dry_at(res.final_bobber.x + ux * (d720 + 32.0) * s,
                                                  res.final_bobber.y + uy * (d720 + 32.0) * s);
                        if (d1 && d2) {
                            dry_dist = d720;
                            break;
                        }
                    }
                    if (dry_dist < 0.0) continue;
                    // 检测窄石桥/隔堤（干岸后方 64..184px 再次入水）：落点定在桥面中段，禁止 360px 跨桥甩入另一侧水池。
                    double water_again_dist = -1.0;
                    for (double dc = dry_dist + 64.0; dc <= dry_dist + 184.0; dc += 32.0) {
                        const double cx_p = res.final_bobber.x + ux * dc * s;
                        const double cy_p = res.final_bobber.y + uy * dc * s;
                        if (cx_p < 0.0 || cx_p >= static_cast<double>(frame_w) ||
                            cy_p < 0.0 || cy_p >= dry_max_y) {
                            break;
                        }
                        if (!is_dry_at(cx_p, cy_p)) {
                            water_again_dist = dc;
                            break;
                        }
                    }
                    if (water_again_dist > 0.0) {
                        const double bridge_mid_720 = 0.5 * (dry_dist + water_again_dist);
                        double raw_tx = 0.0;
                        double raw_ty = 0.0;
                        if (stick_saturated_from_origin && has_valid_init_bob) {
                            // 摇杆已进圆盘饱和区时改以 cast_pt + (桥面目标 - initial_bobber)/k_est 定位窄堤中点，消除饱和漂移。
                            const double bx = res.final_bobber.x + ux * bridge_mid_720 * s;
                            const double by = res.final_bobber.y + uy * bridge_mid_720 * s;
                            raw_tx = static_cast<double>(cast_pt.x) + (bx - static_cast<double>(res.initial_bobber->x)) / k_est;
                            raw_ty = static_cast<double>(cast_pt.y) + (by - static_cast<double>(res.initial_bobber->y)) / k_est;
                        } else {
                            const double delta_r = std::clamp(bridge_mid_720 / k_est, 90.0, 260.0);
                            raw_tx = static_cast<double>(cur_ax) + ux * delta_r * s;
                            raw_ty = static_cast<double>(cur_ay) + uy * delta_r * s;
                        }
                        const int tx = std::clamp(static_cast<int>(std::lround(raw_tx)), drag_x0, drag_x1);
                        const int ty = std::clamp(static_cast<int>(std::lround(raw_ty)), drag_y0, drag_y1);
                        const double ach_delta_720 = compute_clamped_bridge_ach_delta_720(
                            stick_saturated_from_origin, has_valid_init_bob, cast_pt,
                            has_valid_init_bob ? *res.initial_bobber : Point{}, res.final_bobber,
                            cur_ax, cur_ay, tx, ty, ux, uy, s, k_est);
                        if (ach_delta_720 < 60.0) continue;
                        const bool bridge_clipped =
                            (std::hypot(raw_tx - static_cast<double>(tx), raw_ty - static_cast<double>(ty)) / s) > 35.0;
                        const double bridge_pen =
                            (ach_delta_720 * k_est < dry_dist + 20.0) ? 180.0 : (bridge_clipped ? 95.0 : 35.0);
                        cands.push_back(CancelRayCand{dry_dist + bridge_pen + (i == 0 ? -10.0 : 15.0),
                                                      cand_ang, Point{tx, ty}, i,
                                                      !bridge_clipped && (ach_delta_720 * k_est >= dry_dist + 20.0)});
                        continue;
                    }
                    const double req_abs_r = std::clamp((dry_dist + 160.0) / k_est, 285.0, 390.0);
                    bool clipped = false;
                    double abs_proj_720 = 0.0;
                    const Point pt = make_clamped_pt(ux, uy, req_abs_r, clipped, abs_proj_720);
                    if (abs_proj_720 < 100.0) continue;
                    // 仅当屏边截断未明显偏折原射线方向（<=10°）且实际可用拉杆行程足以越过干岸沿时，才确认可达干岸；
                    // 防止东北/东南斜向射线被右缘截断偏折回北/南深水后仍伪报 ray_reaches_dry=true 屏蔽远岸真干岸补扫。
                    const double actual_len_720 = std::hypot(
                        static_cast<double>(pt.x - cast_pt.x),
                        static_cast<double>(pt.y - cast_pt.y)) / s;
                    const double actual_ang = std::atan2(
                        static_cast<double>(pt.y - cast_pt.y),
                        static_cast<double>(pt.x - cast_pt.x));
                    const double ang_deflect = std::abs(std::remainder(actual_ang - cand_ang, 2.0 * kPi));
                    const bool ray_reaches_dry =
                        !clipped && (ang_deflect <= 0.18) && (actual_len_720 * k_est >= dry_dist + 30.0);
                    const bool feet_ray_reaches_dry =
                        (i == 0) && (ang_deflect <= 0.18) && (actual_len_720 * k_est >= dry_dist + 30.0);
                    const double clip_penalty = feet_ray_reaches_dry
                                                    ? (clipped ? 40.0 : 0.0)
                                                    : ((abs_proj_720 < 230.0) ? 220.0 : (clipped ? 80.0 : 0.0));
                    const double score = dry_dist + clip_penalty + (i == 0 ? -10.0 : 15.0);
                    cands.push_back(CancelRayCand{score, cand_ang, pt, i, ray_reaches_dry});
                }
                // Run 115/121/123：保水左侧时右缘可用行程仅 +131px，或顶边鱼仅 1 条近岸射线自报 reaches_dry 却因镜头偏移未触发红球（3.2s 落水收竿）；
                // 当近岸可达实干岸候选不足 2 条时，在真实水陆掩膜内向 224..460px 补扫异向已验证远干岸作为兜底槽位（严守 Run 91 绝不合成开阔水面兜底）。
                const int reachable_dry_count = static_cast<int>(std::count_if(
                    cands.begin(), cands.end(), [](const CancelRayCand& c) { return c.reaches_dry; }));
                std::optional<double> existing_reachable_ang;
                if (reachable_dry_count == 1) {
                    const auto it_r = std::find_if(
                        cands.begin(), cands.end(), [](const CancelRayCand& c) { return c.reaches_dry; });
                    if (it_r != cands.end()) {
                        existing_reachable_ang = it_r->ang;
                    }
                }
                if (reachable_dry_count < 2) {
                    for (int i = 0; i < 8; ++i) {
                        const double cand_ang = base_ang + static_cast<double>(i) * (kPi * 0.25);
                        if (existing_reachable_ang.has_value() &&
                            std::abs(std::remainder(cand_ang - *existing_reachable_ang, 2.0 * kPi)) < 0.75) {
                            continue;
                        }
                        const double ux = std::cos(cand_ang);
                        const double uy = std::sin(cand_ang);
                        double far_dry_dist = -1.0;
                        for (double d720 = 224.0; d720 <= 460.0; d720 += 28.0) {
                            const bool d1 = is_dry_at(res.final_bobber.x + ux * d720 * s,
                                                      res.final_bobber.y + uy * d720 * s);
                            const bool d2 = is_dry_at(res.final_bobber.x + ux * (d720 + 32.0) * s,
                                                      res.final_bobber.y + uy * (d720 + 32.0) * s);
                            if (d1 && d2) {
                                far_dry_dist = d720;
                                break;
                            }
                        }
                        if (far_dry_dist < 0.0) continue;
                        // Run 124：多塘网格保水右侧时，远距干岸常为宽 ~100-150px 的白线隔堤（其后紧邻另一水塘）；
                        // 若未检测隔堤后二次入水并直接加 +120px 满幅拉杆，会把浮漂跨堤甩进邻塘水面致 red_ok=0（3.4s 落水收竿）。
                        double far_water_again_dist = -1.0;
                        for (double dc = far_dry_dist + 56.0; dc <= far_dry_dist + 200.0; dc += 28.0) {
                            const double cx_p = res.final_bobber.x + ux * dc * s;
                            const double cy_p = res.final_bobber.y + uy * dc * s;
                            if (cx_p < 0.0 || cx_p >= static_cast<double>(frame_w) ||
                                cy_p < 0.0 || cy_p >= dry_max_y) {
                                break;
                            }
                            if (!is_dry_at(cx_p, cy_p)) {
                                far_water_again_dist = dc;
                                break;
                            }
                        }
                        if (far_water_again_dist > 0.0) {
                            const double bridge_mid_720 = 0.5 * (far_dry_dist + far_water_again_dist);
                            double raw_tx = 0.0;
                            double raw_ty = 0.0;
                            if (stick_saturated_from_origin && has_valid_init_bob) {
                                const double bx = res.final_bobber.x + ux * bridge_mid_720 * s;
                                const double by = res.final_bobber.y + uy * bridge_mid_720 * s;
                                raw_tx = static_cast<double>(cast_pt.x) + (bx - static_cast<double>(res.initial_bobber->x)) / k_est;
                                raw_ty = static_cast<double>(cast_pt.y) + (by - static_cast<double>(res.initial_bobber->y)) / k_est;
                            } else {
                                const double delta_r = std::clamp(bridge_mid_720 / k_est, 120.0, max_stick_radius_720);
                                raw_tx = static_cast<double>(cur_ax) + ux * delta_r * s;
                                raw_ty = static_cast<double>(cur_ay) + uy * delta_r * s;
                            }
                            const int tx = std::clamp(static_cast<int>(std::lround(raw_tx)), drag_x0, drag_x1);
                            const int ty = std::clamp(static_cast<int>(std::lround(raw_ty)), drag_y0, drag_y1);
                            const double ach_delta_720 = compute_clamped_bridge_ach_delta_720(
                                stick_saturated_from_origin, has_valid_init_bob, cast_pt,
                                has_valid_init_bob ? *res.initial_bobber : Point{}, res.final_bobber,
                                cur_ax, cur_ay, tx, ty, ux, uy, s, k_est);
                            if (ach_delta_720 >= 60.0 && ach_delta_720 * k_est >= far_dry_dist + 15.0) {
                                const double fscore = far_dry_dist + 25.0;
                                if (!best_far_dry.has_value() || fscore < best_far_dry->score) {
                                    best_far_dry = CancelRayCand{fscore, cand_ang, Point{tx, ty}, i, true};
                                }
                            }
                            continue;
                        }
                        const double req_abs_r = std::clamp((far_dry_dist + 120.0) / k_est, 300.0, max_stick_radius_720);
                        bool clipped = false;
                        double abs_proj_720 = 0.0;
                        const Point pt = make_clamped_pt(ux, uy, req_abs_r, clipped, abs_proj_720);
                        const double actual_len_720 = std::hypot(
                            static_cast<double>(pt.x - cast_pt.x),
                            static_cast<double>(pt.y - cast_pt.y)) / s;
                        const double actual_ang = std::atan2(
                            static_cast<double>(pt.y - cast_pt.y),
                            static_cast<double>(pt.x - cast_pt.x));
                        const double ang_deflect = std::abs(std::remainder(actual_ang - cand_ang, 2.0 * kPi));
                        if (ang_deflect > 0.18 || actual_len_720 * k_est < far_dry_dist + 15.0) continue;
                        const double fscore = far_dry_dist + (clipped ? 60.0 : 0.0);
                        if (!best_far_dry.has_value() || fscore < best_far_dry->score) {
                            best_far_dry = CancelRayCand{fscore, cand_ang, pt, i, true};
                        }
                    }
                    if (cands.empty() && best_far_dry.has_value()) {
                        cands.push_back(*best_far_dry);
                        best_far_dry.reset();
                    }
                }
            }
            bool base_clipped = false;
            double base_ach = 0.0;
            const Point base_feet_pt = make_clamped_pt(
                std::cos(base_ang), std::sin(base_ang), 360.0, base_clipped, base_ach);
            // Run 127 + 顶边/圆盘饱和抗漂移不变量：
            // 当摇杆顶死屏边或已超出游戏蓄力圆盘物理饱和半径（r>=180px 或摇杆位移明显超出浮漂实移 >=60px）时，
            // 按饱和 orig_ax/orig_ay 反推会把脚底点与 {0.65,1.35} 包络全部漂在深水区（R16/R17/R19 fb_drag=5）；
            // 此时统一改用绝对不变量 cast_pt + (player_feet - initial_bobber) / k_est 精准落回脚底干堤。
            feet_anchor_x = orig_ax;
            feet_anchor_y = orig_ay;
            feet_base_ang = base_ang;
            feet_delta_r_720 = std::clamp((raw_len / s) / k_est, 45.0, max_stick_radius_720);
            if (stick_saturated_from_origin && has_valid_init_bob) {
                const double init_dx = static_cast<double>(player_feet->x - res.initial_bobber->x);
                const double init_dy = static_cast<double>(player_feet->y - res.initial_bobber->y);
                const double init_len = std::hypot(init_dx, init_dy);
                if (init_len >= 12.0 * s) {
                    feet_anchor_x = cast_pt.x;
                    feet_anchor_y = cast_pt.y;
                    feet_base_ang = std::atan2(init_dy, init_dx);
                    feet_delta_r_720 = std::clamp((init_len / s) / k_est, 45.0, max_stick_radius_720);
                    use_clamp_invariant_feet = true;
                }
            }
            const Point feet_exact_pt{
                std::clamp(static_cast<int>(std::lround(static_cast<double>(feet_anchor_x) +
                                                        std::cos(feet_base_ang) * feet_delta_r_720 * s)),
                           drag_x0, drag_x1),
                std::clamp(static_cast<int>(std::lround(static_cast<double>(feet_anchor_y) +
                                                        std::sin(feet_base_ang) * feet_delta_r_720 * s)),
                           drag_y0, drag_y1),
            };
            feet_exact_pt_opt = feet_exact_pt;
            auto try_append_extra = [&](Point pt, double min_sep_720 = 65.0, std::size_t max_slots = 2u) {
                if (extra_cancel_pts.size() >= max_slots) return;
                if (std::hypot(static_cast<double>(pt.x - cancel_pt.x),
                               static_cast<double>(pt.y - cancel_pt.y)) < min_sep_720 * s) {
                    return;
                }
                for (const auto& ex : extra_cancel_pts) {
                    if (std::hypot(static_cast<double>(pt.x - ex.x),
                                   static_cast<double>(pt.y - ex.y)) < min_sep_720 * s) {
                        return;
                    }
                }
                extra_cancel_pts.push_back(pt);
            };
            if (!cands.empty()) {
                // 优先将未截断可达干岸（reaches_dry=true）排入主取消槽，避免右缘 +132px 截断射线
                // 仅凭近岸低 dry_dist 占据第一槽白耗一次完整拖拽甚至连环失手坠入 3.8s 落水收竿。
                std::sort(cands.begin(), cands.end(),
                          [](const CancelRayCand& a, const CancelRayCand& b) {
                              if (a.reaches_dry != b.reaches_dry) {
                                  return a.reaches_dry;
                              }
                              return a.score < b.score;
                          });
                if (!cands.front().reaches_dry && best_far_dry.has_value()) {
                    cands.insert(cands.begin(), *best_far_dry);
                    best_far_dry.reset();
                }
                cancel_pt = cands.front().pt;
                bool appended_verified_reachable_extra = cands.front().reaches_dry;
                // Run 116：近岸射线全不可达时，优先把已验证远岸干岸点放入 extra_cancel_pts 首位，
                // 防止多条不可达近岸射线占满 2 个槽位后静默丢弃 best_far_dry 退化为 3.4s 落水收竿。
                if (best_far_dry.has_value()) {
                    const std::size_t before_sz = extra_cancel_pts.size();
                    try_append_extra(best_far_dry->pt, 70.0);
                    if (extra_cancel_pts.size() > before_sz) {
                        appended_verified_reachable_extra = true;
                    }
                }
                // Run 142 实证：两遍筛选优先排入未截断可达干岸 (reaches_dry=true)，
                // 严防两条右缘截断不可达近岸射线凭低 dry_dist 占满 2 个槽位，把真实可达的对岸/上岸干地挤出队列。
                for (int pass = 0; pass < 2; ++pass) {
                    const bool want_reachable = (pass == 0);
                    for (std::size_t idx = 1; idx < cands.size(); ++idx) {
                        if (cands[idx].reaches_dry != want_reachable) continue;
                        const double ang_diff =
                            std::abs(std::remainder(cands[idx].ang - cands.front().ang, 2.0 * kPi));
                        if (ang_diff >= 0.75) {
                            const std::size_t before_sz = extra_cancel_pts.size();
                            try_append_extra(cands[idx].pt, 70.0);
                            if (extra_cancel_pts.size() > before_sz && cands[idx].reaches_dry) {
                                appended_verified_reachable_extra = true;
                            }
                        }
                    }
                }
                // 确保角色脚下背水干岸（base_ang）也在最多 3 段干岸序列内（前提是行程足够），避免放弃真实脚岸。
                if (cands.front().ray_idx != 0 && base_ach >= 100.0) {
                    try_append_extra(base_feet_pt, 70.0);
                }
                if (extra_cancel_pts.empty()) {
                    bool dummy_clip = false;
                    double dummy_ach = 0.0;
                    const Point deeper = make_clamped_pt(
                        std::cos(cands.front().ang), std::sin(cands.front().ang), max_stick_radius_720,
                        dummy_clip, dummy_ach);
                    try_append_extra(deeper, 36.0);
                }
                // 若主取消点被右下屏边顶死（保水左侧右缘仅 +132px 行程常拉不到干岸致 3.2s 落水收竿），
                // 仅当备选队列中尚无已验证可达长行程干岸点时，才插入右上干岸点 (drag_x1, cast_pt.y - 105)。
                if (!appended_verified_reachable_extra &&
                    cancel_pt.x >= drag_x1 - static_cast<int>(std::lround(24.0 * s)) &&
                    cancel_pt.y > cast_pt.y - static_cast<int>(std::lround(40.0 * s))) {
                    const Point right_up_pt{
                        drag_x1,
                        std::clamp(cast_pt.y - static_cast<int>(std::lround(105.0 * s)), drag_y0, drag_y1),
                    };
                    if (std::hypot(static_cast<double>(right_up_pt.x - cancel_pt.x),
                                   static_cast<double>(right_up_pt.y - cancel_pt.y)) >= 55.0 * s) {
                        if (extra_cancel_pts.size() >= 2u) {
                            extra_cancel_pts.back() = right_up_pt;
                        } else {
                            extra_cancel_pts.insert(extra_cancel_pts.begin(), right_up_pt);
                        }
                    }
                }
                if (extra_cancel_pts.empty() &&
                    (cancel_pt.x >= drag_x1 - static_cast<int>(std::lround(24.0 * s)) ||
                     cancel_pt.y >= drag_y1 - static_cast<int>(std::lround(24.0 * s)))) {
                    const Point open_north_pt{
                        std::clamp(cast_pt.x - static_cast<int>(std::lround(140.0 * s)), drag_x0, drag_x1),
                        std::clamp(cast_pt.y - static_cast<int>(std::lround(320.0 * s)), drag_y0, drag_y1),
                    };
                    try_append_extra(open_north_pt, 80.0);
                }
                // 追加精确脚位落点：顶边限幅退出时前置至第一备选槽防窄隔堤跨塘 fb_drag=5，其余场景维持第 3 备选槽零额外开销。
                if (use_clamp_invariant_feet &&
                    std::hypot(static_cast<double>(feet_exact_pt.x - cancel_pt.x),
                               static_cast<double>(feet_exact_pt.y - cancel_pt.y)) >= 48.0 * s) {
                    extra_cancel_pts.insert(extra_cancel_pts.begin(), feet_exact_pt);
                    if (extra_cancel_pts.size() > 3u) {
                        extra_cancel_pts.resize(3u);
                    }
                } else {
                    try_append_extra(feet_exact_pt, 48.0, 3u);
                }
            } else {
                cancel_pt = base_feet_pt;
                try_append_extra(feet_exact_pt, 48.0, 2u);
                const bool near_corner =
                    cancel_pt.x >= drag_x1 - static_cast<int>(std::lround(24.0 * s)) ||
                    cancel_pt.y >= drag_y1 - static_cast<int>(std::lround(24.0 * s));
                if (!has_water_mask || near_corner) {
                    const Point alt_pt{
                        std::clamp(cast_pt.x - static_cast<int>(std::lround((near_corner ? 260.0 : 220.0) * s)),
                                   drag_x0, drag_x1),
                        std::clamp(cast_pt.y - static_cast<int>(std::lround((near_corner ? 260.0 : 240.0) * s)),
                                   drag_y0, drag_y1),
                    };
                    try_append_extra(alt_pt, 80.0);
                }
            }
            dynamic_dry_shore_cancel = true;
        }
    }
    cancel_pt.x = std::clamp(cancel_pt.x, drag_x0, drag_x1);
    cancel_pt.y = std::clamp(cancel_pt.y, drag_y0, drag_y1);

    bool drag_ok = false;
    int fallback_drag_count = 0;
    bool cancel_red_confirmed = false;
    int red_confirm_polls = 0;

    // Run 86：鱼塘动态干岸取消拖拽前先快检当前帧是否已处强红球态（>=500px@720p），
    // 若浮标本就在干岸/墙面变红，严禁反向拖回水面变白落水，直接原位抬指零入水取消。
    if (!skip_drag_to_cancel && dynamic_dry_shore_cancel && !ctx.should_stop() && ctx.frames) {
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            const auto pre_chk = BobberDetector::detect_cast_knob_red_invalid(
                pre_cap.value.view(), *ctx.mapper, cast_pt);
            if (pre_chk.red_pixels_720 >= kAimR82StrongKnobRedExemptPx720) {
                skip_drag_to_cancel = true;
                cancel_red_confirmed = true;
            }
        }
    }

    auto drag_and_confirm_red = [&](Point target_pt) -> bool {
        const int start_x = cur_ax;
        const int start_y = cur_ay;
        const double drag_dist = std::hypot(
            static_cast<double>(target_pt.x - start_x),
            static_cast<double>(target_pt.y - start_y));
        const int drag_steps = (drag_dist >= 180.0 * s) ? 5 : ((drag_dist >= 80.0 * s) ? 4 : 3);
        bool moved_ok = true;
        for (int step = 1; step <= drag_steps; ++step) {
            if (ctx.should_stop()) {
                moved_ok = false;
                break;
            }
            const double frac = static_cast<double>(step) / static_cast<double>(drag_steps);
            const int mx = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(start_x) +
                                             static_cast<double>(target_pt.x - start_x) * frac)),
                drag_x0, drag_x1);
            const int my = std::clamp(
                static_cast<int>(std::lround(static_cast<double>(start_y) +
                                             static_cast<double>(target_pt.y - start_y) * frac)),
                drag_y0, drag_y1);
            if (!ctx.touch->move(0, mx, my)) {
                moved_ok = false;
                break;
            }
            cur_ax = mx;
            cur_ay = my;
            stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
            stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
            if (step < drag_steps) {
                ctx.clock->sleep_s(0.014);
            }
        }
        if (!moved_ok) {
            return false;
        }
        if (!ctx.should_stop() && ctx.frames) {
            // 严守 Run 96/100 防边界回弹不变量：鱼塘干岸取消保持连续 3 帧红球确认与上限 7 帧，
            // 仅将轮询节拍微调至 36ms（略高于 30 FPS 单帧 33.3ms）以缩短合法取消尾延迟。
            const int max_polls = dynamic_dry_shore_cancel ? 7 : 3;
            const int req_red_streak = dynamic_dry_shore_cancel ? 3 : 1;
            constexpr double kCancelRedPollSleepS = 0.036;
            int red_streak = 0;
            bool saw_red_this_drag = false;
            for (int poll = 0; poll < max_polls && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(kCancelRedPollSleepS);
                if (ctx.should_stop()) {
                    break;
                }
                ++red_confirm_polls;
                auto rcap = ctx.frames->capture();
                if (!rcap.ok() || rcap.value.empty()) {
                    red_streak = 0;
                    if (dynamic_dry_shore_cancel &&
                        ((!saw_red_this_drag && poll >= 3) || ((max_polls - 1 - poll) + red_streak < req_red_streak))) {
                        break;
                    }
                    continue;
                }
                const auto cast_chk = BobberDetector::detect_cast_knob_red_invalid(
                    rcap.value.view(), *ctx.mapper, cast_pt);
                const bool cast_red = (dynamic_dry_shore_cancel && cast_chk.is_red_invalid) ||
                                      (cast_chk.red_pixels_720 >= kAimR82StrongKnobRedExemptPx720);
                bool frame_red = cast_red;
                // 鱼塘动态干岸取消时红球仅钳位在 cast_pt 摇杆盘附近，严禁扫描 target_pt 防止右上角 HUD/场景红像素假阳性。
                if (!frame_red && !dynamic_dry_shore_cancel) {
                    const auto cancel_chk = BobberDetector::detect_cast_knob_red_invalid(
                        rcap.value.view(), *ctx.mapper, target_pt);
                    frame_red = cancel_chk.is_red_invalid;
                }
                if (frame_red) {
                    saw_red_this_drag = true;
                    if (++red_streak >= req_red_streak) {
                        cancel_red_confirmed = true;
                        break;
                    }
                } else {
                    red_streak = 0;
                    if (dynamic_dry_shore_cancel &&
                        ((!saw_red_this_drag && poll >= 3) || ((max_polls - 1 - poll) + red_streak < req_red_streak))) {
                        break;
                    }
                }
            }
        }
        return true;
    };

    if (!skip_drag_to_cancel) {
        int right_edge_fail_count = 0;
        const int right_edge_margin = static_cast<int>(std::lround(12.0 * s));
        auto track_edge_fail = [&](const Point& pt) {
            if (!cancel_red_confirmed && pt.x >= drag_x1 - right_edge_margin) {
                ++right_edge_fail_count;
            }
        };
        drag_ok = drag_and_confirm_red(cancel_pt);
        track_edge_fail(cancel_pt);
        for (const Point& alt_pt : extra_cancel_pts) {
            if (!dynamic_dry_shore_cancel || !drag_ok || cancel_red_confirmed || ctx.should_stop()) {
                break;
            }
            ++fallback_drag_count;
            drag_ok = drag_and_confirm_red(alt_pt);
            track_edge_fail(alt_pt);
        }
        // Run 127/128/132 实机验证终极防落水收竿：保持 {0.65, 1.35} 双向短距包络扫红（Run 128 将 red_ok=0 从 6 次压至 1 次）；
        // 严禁收紧 poll>=2 或砍掉 1.35x / 抬高至 320px（Run 129/131/132 证实会导致 red_ok=0 反弹至 3–6 次、每次烧 3.6s）。
        if (dynamic_dry_shore_cancel && drag_ok && !cancel_red_confirmed &&
            feet_exact_pt_opt.has_value() && feet_delta_r_720 >= 45.0 && !ctx.should_stop()) {
            const double cos_b = std::cos(feet_base_ang);
            const double sin_b = std::sin(feet_base_ang);
            constexpr double kBracketScales[2] = {0.65, 1.35};
            for (const double sc : kBracketScales) {
                if (!drag_ok || cancel_red_confirmed || ctx.should_stop()) break;
                const double r_b = std::clamp(feet_delta_r_720 * sc, 35.0, max_stick_radius_720);
                const Point bracket_pt{
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(feet_anchor_x) + cos_b * r_b * s)),
                               drag_x0, drag_x1),
                    std::clamp(static_cast<int>(std::lround(static_cast<double>(feet_anchor_y) + sin_b * r_b * s)),
                               drag_y0, drag_y1),
                };
                if (std::hypot(static_cast<double>(bracket_pt.x - cur_ax),
                               static_cast<double>(bracket_pt.y - cur_ay)) < 28.0 * s) {
                    continue;
                }
                if (should_skip_redundant_right_edge_cancel_bracket(
                        bracket_pt.x, drag_x1, s, right_edge_fail_count)) {
                    continue;
                }
                ++fallback_drag_count;
                drag_ok = drag_and_confirm_red(bracket_pt);
                track_edge_fail(bracket_pt);
            }
            // R20 L7075 / R17 L529 兜底：若 {0.65, 1.35} 仍因底缘 drag_y1 截断或进瞄缩镜左移角色脚位而偏短未触红，
            // 仅在干岸方向具有明确横向分量（|cos_b|>=0.45）时沿纯干岸横向深拉一次（r=320px, dy=0），直达角色站立干岸。
            if (drag_ok && !cancel_red_confirmed && !ctx.should_stop() && std::abs(cos_b) >= 0.45) {
                const double r_135 = std::clamp(feet_delta_r_720 * 1.35, 35.0, max_stick_radius_720);
                const double raw_135_y = static_cast<double>(feet_anchor_y) + sin_b * r_135 * s;
                const bool vertical_clipped =
                    raw_135_y > static_cast<double>(drag_y1) + 12.0 * s ||
                    raw_135_y < static_cast<double>(drag_y0) - 12.0 * s;
                if (vertical_clipped || r_135 < 290.0) {
                    const double lateral_sign = (cos_b >= 0.0) ? 1.0 : -1.0;
                    const double deep_r = std::min(320.0, max_stick_radius_720);
                    const Point deep_dry_pt{
                        std::clamp(static_cast<int>(std::lround(static_cast<double>(cast_pt.x) + lateral_sign * deep_r * s)),
                                   drag_x0, drag_x1),
                        std::clamp(cast_pt.y, drag_y0, drag_y1),
                    };
                    if (std::hypot(static_cast<double>(deep_dry_pt.x - cur_ax),
                                   static_cast<double>(deep_dry_pt.y - cur_ay)) >= 28.0 * s &&
                        !should_skip_redundant_right_edge_cancel_bracket(
                            deep_dry_pt.x, drag_x1, s, right_edge_fail_count)) {
                        ++fallback_drag_count;
                        drag_ok = drag_and_confirm_red(deep_dry_pt);
                        track_edge_fail(deep_dry_pt);
                    }
                }
            }
        }
    }

    const bool had_stick_displaced = std::hypot(stick_x, stick_y) >= 1.0;
    if (should_recenter_initial_red_rescue_before_up(
            already_invalid, skip_drag_to_cancel, reticle_ever_seen, had_stick_displaced,
            ctx.should_stop(), knob_red_rescue_tried)) {
        const int sx = cur_ax;
        const int sy = cur_ay;
        for (int step = 1; step <= 2 && !ctx.should_stop(); ++step) {
            const double frac = static_cast<double>(step) / 2.0;
            const int mx = static_cast<int>(
                std::lround(static_cast<double>(sx) + static_cast<double>(cast_pt.x - sx) * frac));
            const int my = static_cast<int>(
                std::lround(static_cast<double>(sy) + static_cast<double>(cast_pt.y - sy) * frac));
            if (!ctx.touch->move(0, mx, my)) {
                break;
            }
            cur_ax = mx;
            cur_ay = my;
            stick_x = static_cast<double>(cur_ax - cast_pt.x) / s;
            stick_y = static_cast<double>(cur_ay - cast_pt.y) / s;
            if (step < 2) {
                ctx.clock->sleep_s(0.012);
            }
        }
        // 归中回 cast_pt 后至少等待 75ms（>2 个 30 FPS 渲染帧）确保游戏将落点圈拉回干岸红球态，
        // 避免 12ms 短等与 up(0) 落在同一帧导致起手红球挽救失败抬指时意外抛竿入水（act_fish=1 烧 2.5s）。
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.075);
        }
    }

    const double up_ts = ctx.clock->now_s();
    if (!ctx.touch->up(0)) {
        ctx.touch->release_all();
    }

    // Step D：抬指后先在快检窗内轮询 is_idle_hud，覆盖游戏 ~0.42–0.50s HUD 渐显耗时以避免误坠 0.90s 盲睡；
    // 若 already_invalid && skip_drag_to_cancel（红球原地取消），先跑满 1.15s 纯空闲轮询严守零误点；
    // 仅当红球挽救曾拉偏摇杆且完整 1.15s 后仍滞留非空闲态（Run 138 r=67 意外落水）时才允许兜底安全收竿。
    if (!ctx.should_stop() && ctx.frames && ctx.hud_probe) {
        const bool red_knob_no_cast = already_invalid && skip_drag_to_cancel;
        const bool stick_displaced = had_stick_displaced;
        bool idle_restored = false;
        int polls_used = 0;
        const CancelIdlePollBudget idle_budget =
            resolve_cancel_idle_poll_budget(red_knob_no_cast, cancel_red_confirmed);
        const int idle_fast_poll_max = idle_budget.max_polls;
        const double idle_fast_poll_budget_s = idle_budget.budget_s;
        ctx.clock->sleep_s(0.06);
        Image last_after_cap;
        int idle_after_window_streak = 0;
        for (int poll = 0; poll < idle_fast_poll_max && !ctx.should_stop(); ++poll) {
            ++polls_used;
            if (auto after_cap = ctx.frames->capture(); after_cap.ok() && !after_cap.value.empty()) {
                const double since_up_s = ctx.clock->now_s() - up_ts;
                if (ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                    const bool past_guard =
                        !dynamic_dry_shore_cancel || red_knob_no_cast || cancel_red_confirmed ||
                        since_up_s >= kAimCancelUnconfirmedRedIdleMinS;
                    if (past_guard) {
                        ++idle_after_window_streak;
                    }
                    if (should_accept_cancel_idle_frame(
                            dynamic_dry_shore_cancel, red_knob_no_cast, cancel_red_confirmed,
                            since_up_s, idle_after_window_streak)) {
                        idle_restored = true;
                        break;
                    }
                } else {
                    idle_after_window_streak = 0;
                }
                last_after_cap = std::move(after_cap.value);
            }
            if (poll + 1 < idle_fast_poll_max && (ctx.clock->now_s() - up_ts) < idle_fast_poll_budget_s) {
                ctx.clock->sleep_s(0.045);
            } else {
                break;
            }
        }
        // 抬指后完整跑满空闲轮询预算仍未恢复空闲时，先排除明显弹窗（地图/来电/好友总结/对话）；
        // - 当红球原地取消（red_knob_no_cast && !stick_displaced）或已确认红球取消（cancel_red_confirmed）时，
        //   仅采信强正向活跃垂钓证据（咬钩图标或 is_positive_active_fishing_hud），绝不放行弱顶角暖色兜底防反甩空竿；
        // - 未确认红球且曾拉偏摇杆分支沿用兼容检测，且弹窗态一律禁止兜底点击收竿。
        const bool popup_visible_after_cancel =
            !last_after_cap.empty() &&
            (is_map_overlay_frame(last_after_cap.view()) ||
             detect_incoming_call_popup(last_after_cap.view(), *ctx.mapper).has_value() ||
             detect_friend_summary_popup(last_after_cap.view(), *ctx.mapper).has_value() ||
             (ctx.dialogue != nullptr && ctx.dialogue->detect(last_after_cap.view(), *ctx.mapper).has_value()) ||
             DialogueDetector::has_cream_bubble_body(last_after_cap.view(), *ctx.mapper));
        const bool bite_visible_after_cancel =
            !idle_restored && !last_after_cap.empty() && !popup_visible_after_cancel &&
            ctx.bite != nullptr && ctx.bite->ready() &&
            ctx.bite->detect(last_after_cap.view(), *ctx.mapper).has_value();
        const bool strict_positive_only = (red_knob_no_cast && !stick_displaced) || cancel_red_confirmed;
        const bool active_hud_after_cancel =
            !idle_restored && !last_after_cap.empty() && !popup_visible_after_cancel &&
            (strict_positive_only
                 ? TemplateHudProbe::is_positive_active_fishing_hud(last_after_cap.view(), *ctx.mapper)
                 : TemplateHudProbe::is_active_fishing_hud_signature(last_after_cap.view(), *ctx.mapper));
        const bool confirmed_active_fishing_hud =
            bite_visible_after_cancel || active_hud_after_cancel;
        if (should_retract_after_cancel_idle_timeout(
                idle_restored, red_knob_no_cast, stick_displaced, confirmed_active_fishing_hud) &&
            !popup_visible_after_cancel && !ctx.should_stop()) {
            const int retract_max_attempts = (red_knob_no_cast && !stick_displaced) ? 1 : 3;
            if (red_knob_no_cast && !stick_displaced && confirmed_active_fishing_hud) {
                PETIT_DBG_LOG(
                    ctx, "[AIM] cancel_cast red_knob_no_cast active_fishing_fallback: confirmed active fishing HUD after idle timeout, retracting (max_attempts=1)");
            }
            const double elapsed_since_up = ctx.clock->now_s() - up_ts;
            if (elapsed_since_up < 0.90) {
                ctx.clock->sleep_s(0.90 - elapsed_since_up);
            }
            if (!ctx.should_stop()) {
                auto apply_retract_outcome = [&](const ImageView& view) {
                    const RetractLineOutcome rc =
                        retract_line_if_active_detailed(ctx, view, 0.0, nullptr, retract_max_attempts);
                    idle_restored = (rc == RetractLineOutcome::AlreadyIdle ||
                                     rc == RetractLineOutcome::RetractedToIdle);
                };
                if (auto final_cap = ctx.frames->capture();
                    final_cap.ok() && !final_cap.value.empty()) {
                    if (ctx.hud_probe->is_idle_hud(final_cap.value.view(), *ctx.mapper)) {
                        idle_restored = true;
                    } else {
                        apply_retract_outcome(final_cap.value.view());
                    }
                } else if (!last_after_cap.empty()) {
                    apply_retract_outcome(last_after_cap.view());
                }
            }
        }
        (void)polls_used;
        (void)red_confirm_polls;
        (void)cancel_red_confirmed;
        (void)fallback_drag_count;
        PETIT_DBG_LOG(
            ctx, "[AIM] cancel_cast already_invalid=" + std::to_string(already_invalid ? 1 : 0) +
                     " skip_drag=" + std::to_string(skip_drag_to_cancel ? 1 : 0) +
                     " drag_ok=" + std::to_string(drag_ok ? 1 : 0) +
                     " fb_drag=" + std::to_string(fallback_drag_count) +
                     " red_ok=" + std::to_string(cancel_red_confirmed ? 1 : 0) +
                     " red_polls=" + std::to_string(red_confirm_polls) +
                     " polls=" + std::to_string(polls_used) +
                     " idle=" + std::to_string(idle_restored ? 1 : 0) +
                     " act_fish=" + std::to_string(confirmed_active_fishing_hud ? 1 : 0) +
                     " dt_ms=" + std::to_string(static_cast<int>(std::lround((ctx.clock->now_s() - cancel_t0) * 1000.0))));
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

    // 取消前 2 帧 55ms 实线复核共享辅助（供 ClampedSolidRelease 与 PreCancelSolidRelease 共用）。
    auto try_two_frame_precancel_solid_recheck =
        [&](double dist_720, bool inner_shore_near, double req_conf2_wide, Image& out_frame) -> bool {
        auto fin_cap = ctx.frames->capture();
        if (!fin_cap.ok() || fin_cap.value.empty()) {
            return false;
        }
        const ImageView fv1 = fin_cap.value.view();
        perception::FramePerception fin_fp1;
        fin_fp1.reset_for_frame(fv1, ++aim_frame_seq);
        perception::onnx::ScopedFramePerception fin_scope1(fin_fp1, /*detach_on_exit=*/true);
        const BobberHit cbh = detect_bobber_now(fv1, res.final_bobber);
        const double p_ms1 = cbh.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
        const double req_conf1 =
            (!inner_shore_near && dist_720 > hot.solid_edge_saturated_max_dist_720) ? 0.95 : 0.88;
        if (cbh.state != BobberState::Hit || !cbh.ai_used ||
            cbh.ai_label != ReticleClass::Solid || p_ms1 >= 0.15 ||
            cbh.ai_confidence < req_conf1) {
            return false;
        }
        ctx.clock->sleep_s(0.055);
        if (ctx.should_stop()) {
            return false;
        }
        auto fin_cap2 = ctx.frames->capture();
        if (!fin_cap2.ok() || fin_cap2.value.empty()) {
            return false;
        }
        {
            const ImageView fv2 = fin_cap2.value.view();
            perception::FramePerception fin_fp2;
            fin_fp2.reset_for_frame(fv2, ++aim_frame_seq);
            perception::onnx::ScopedFramePerception fin_scope2(fin_fp2, /*detach_on_exit=*/true);
            const BobberHit cbh2 = detect_bobber_now(fv2, cbh.center);
            const double p_ms2 = cbh2.ai_probs[static_cast<std::size_t>(ReticleClass::Miss)];
            const double req_conf2 =
                (!inner_shore_near && dist_720 > hot.solid_edge_saturated_max_dist_720) ? req_conf2_wide : 0.85;
            if (cbh2.state != BobberState::Hit || !cbh2.ai_used ||
                cbh2.ai_label != ReticleClass::Solid || p_ms2 >= 0.15 ||
                cbh2.ai_confidence < req_conf2) {
                return false;
            }
            res.final_bobber = cbh2.center;
            if (authorize_release && !authorize_release(fv2, res.final_bobber)) {
                return false;
            }
        }
        out_frame = std::move(fin_cap2.value);
        return true;
    };

    if (ctx.should_stop()) {
        if (!ctx.touch->up(0)) ctx.touch->release_all();
        set_cancelled(AimCastStatus::Stopped);
    } else if (capture_aborted) {
        if (!ctx.touch->up(0)) ctx.touch->release_all();
        set_cancelled(AimCastStatus::CaptureFailed);
    } else if (res.clamped) {
        bool release_solid_clamped = false;
        // Run 78 坐标系隔离：启用实时检鱼但全程未见过缩放帧真鱼时，严禁拿巡逻态 target_xy 与缩放后 final_bobber 直比放行。
        const bool has_same_coord_fish_ref = !has_live_fish_fn || ever_saw_real_fish;
        const Point clamp_fish_ref =
            (res.final_fish.x > 0 && res.final_fish.y > 0) ? res.final_fish : target_xy;
        const double clamp_dist_720 =
            (has_same_coord_fish_ref && res.final_bobber.x > 0 && res.final_bobber.y > 0)
                ? (std::hypot(static_cast<double>(res.final_bobber.x - clamp_fish_ref.x),
                              static_cast<double>(res.final_bobber.y - clamp_fish_ref.y)) /
                   std::max(0.5, s))
                : 1e9;
        // 仅在 strict_hit 模式下，若触边受限时落点圈已稳定实心锁中核心区（<=solid_edge_saturated_max_dist_720
        // 或贴岸近脚鱼内限饱和 <=solid_inner_edge_max_dist_720），经 2 帧 55ms 实线复核直接放行；
        // 超出该距离的远水外限偏抛仍严格拦截。
        const bool clamp_inner_shore_near =
            is_inner_shore_near_feet(res.final_bobber, clamp_fish_ref, clamp_dist_720);
        const double clamp_abs_dy_720 =
            std::abs(static_cast<double>(res.final_bobber.y - clamp_fish_ref.y)) / std::max(0.5, s);
        const double clamp_high_conf_cap = resolve_edge_saturated_solid_max_dist_720(
            hot.solid_edge_saturated_max_dist_720, 0.98, clamp_abs_dy_720);
        const bool solid_hit_clamped_near =
            (last_seen_state == BobberState::Hit &&
             coastal_lower_left_hit_allowed(guard_lower_left, clamp_dist_720, lower_left_lost_frames) &&
             (clamp_dist_720 <= clamp_high_conf_cap || clamp_inner_shore_near));
        Image release_frame;
        if (strict_hit && solid_hit_clamped_near && !dashed_cancel_abort) {
            release_solid_clamped = try_two_frame_precancel_solid_recheck(
                clamp_dist_720, clamp_inner_shore_near, /*req_conf2_wide=*/0.95, release_frame);
        }
        if (release_solid_clamped && !ctx.should_stop() && ctx.touch->up(0)) {
            res.clamped = false;
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            res.last_frame = std::move(release_frame);
            finalize_trial(true, "");
            detail::emit_info(ctx, "抛竿圈实线2帧确认松手(限幅近鱼) [dist=" +
                                       std::to_string(static_cast<int>(std::lround(clamp_dist_720))) + "px]");
            PETIT_DBG_LOG(ctx, "[AIM] ClampedSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ") dist=" +
                                   std::to_string(static_cast<int>(std::lround(clamp_dist_720))));
        } else if (ctx.should_stop()) {
            if (!ctx.touch->up(0)) ctx.touch->release_all();
            set_cancelled(AimCastStatus::Stopped);
        } else {
            cancel_cast(/*already_invalid=*/false);
            res.status = AimCastStatus::Clamped;
        }
    } else if (last_seen_state == BobberState::Red) {
        double red_px_720 = -1.0;
        if (auto fin_cap = ctx.frames->capture(); fin_cap.ok() && !fin_cap.value.empty()) {
            if (check_aim_toasts(fin_cap.value.view(), /*allow_ocr=*/true, nullptr)) {
                res = abort_stamina(fin_cap.value);
                return true;
            }
            const auto knob_chk =
                BobberDetector::detect_cast_knob_red_invalid(fin_cap.value.view(), *ctx.mapper, cast_pt);
            red_px_720 = knob_chk.red_pixels_720;
        }
        cancel_cast(/*already_invalid=*/true, red_px_720);
        res.cast_rejected = true;
        res.status = AimCastStatus::CastRejected;
    } else if (strict_hit || dashed_cancel_abort || zero_detect_cast_dropped ||
               (has_live_fish_fn &&
                (fish_miss_ticks >= 6 || (ctx.clock->now_s() - last_real_fish_obs_t) > 2.2))) {
        const bool never_saw_reticle =
            !reticle_ever_seen && !knob_red_ever_seen &&
            (last_seen_state == BobberState::None) &&
            (res.final_bobber.x == 0 && res.final_bobber.y == 0);
        bool precancel_solid_release = false;
        Image release_frame;
        // Run 78 坐标系隔离：启用实时检鱼但全程未见过缩放帧真鱼时，禁止跨坐标系直比巡逻态 target_xy。
        const bool has_same_coord_pre_ref = !has_live_fish_fn || ever_saw_real_fish;
        const Point pre_fish_ref =
            (res.final_fish.x > 0 && res.final_fish.y > 0) ? res.final_fish : target_xy;
        const double pre_dist_720 =
            (has_same_coord_pre_ref && res.final_bobber.x > 0 && res.final_bobber.y > 0)
                ? (std::hypot(static_cast<double>(res.final_bobber.x - pre_fish_ref.x),
                              static_cast<double>(res.final_bobber.y - pre_fish_ref.y)) /
                   std::max(0.5, s))
                : 1e9;
        const bool pre_inner_shore_near =
            is_inner_shore_near_feet(res.final_bobber, pre_fish_ref, pre_dist_720);
        const double pre_abs_dy_720 =
            std::abs(static_cast<double>(res.final_bobber.y - pre_fish_ref.y)) / std::max(0.5, s);
        const double pre_high_conf_cap = resolve_edge_saturated_solid_max_dist_720(
            hot.solid_edge_saturated_max_dist_720, 0.98, pre_abs_dy_720);
        if (!never_saw_reticle && !dashed_cancel_abort && !zero_detect_cast_dropped &&
            last_seen_state == BobberState::Hit &&
            coastal_lower_left_hit_allowed(guard_lower_left, pre_dist_720, lower_left_lost_frames) &&
            (pre_dist_720 <= pre_high_conf_cap || pre_inner_shore_near) &&
            res.final_bobber.x > 0 && res.final_bobber.y > 0) {
            precancel_solid_release = try_two_frame_precancel_solid_recheck(
                pre_dist_720, pre_inner_shore_near, /*req_conf2_wide=*/0.85, release_frame);
        }
        if (precancel_solid_release && !ctx.should_stop() && ctx.touch->up(0)) {
            res.cast_released = true;
            res.hit_fish = true;
            res.status = AimCastStatus::Released;
            res.last_frame = std::move(release_frame);
            finalize_trial(true, "");
            detail::emit_info(ctx, "抛竿圈实线2帧确认松手(取消前复核) [dist=" +
                                       std::to_string(static_cast<int>(std::lround(pre_dist_720))) + "px]");
            PETIT_DBG_LOG(ctx, "[AIM] PreCancelSolidRelease bob=(" + std::to_string(res.final_bobber.x) + "," +
                                   std::to_string(res.final_bobber.y) + ") dist=" +
                                   std::to_string(static_cast<int>(std::lround(pre_dist_720))));
        } else if (ctx.should_stop()) {
            if (!ctx.touch->up(0)) ctx.touch->release_all();
            set_cancelled(AimCastStatus::Stopped);
        } else if (zero_detect_cast_dropped) {
            // 零检出抬手时已确认浮漂落水（触点已抬起），仅补足至落水后 >=0.90s 再单次干净收竿止损。
            const double cancel_t0 = ctx.clock->now_s();
            if (!ctx.should_stop() && ctx.frames && ctx.hud_probe) {
                const double elapsed_since_drop =
                    (zero_detect_drop_ts > 0.0) ? (ctx.clock->now_s() - zero_detect_drop_ts) : 0.0;
                if (elapsed_since_drop < 0.90) {
                    ctx.clock->sleep_s(0.90 - elapsed_since_drop);
                }
                if (!ctx.should_stop()) {
                    if (auto after_cap = ctx.frames->capture();
                        after_cap.ok() && !after_cap.value.empty() &&
                        !ctx.hud_probe->is_idle_hud(after_cap.value.view(), *ctx.mapper)) {
                        const RetractLineOutcome rc =
                            retract_line_if_active_detailed(ctx, after_cap.value.view(), 0.0);
                        if (rc == RetractLineOutcome::RetractFailed) {
                            PETIT_DBG_LOG(ctx, "[AIM] zero_detect_cast_dropped retract_line_if_active_detailed failed");
                        }
                    }
                }
            }
            set_cancelled(AimCastStatus::Cancelled);
            telem.cancel_ms += std::max(0.0, (ctx.clock->now_s() - cancel_t0) * 1000.0);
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

} // namespace petit::aim_internal
