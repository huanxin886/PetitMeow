#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/task_recovery.hpp"
#include "petit/task_woodcut_pickup.hpp"
#include "petit/woodcutting_tuning_profile.hpp"
#include "woodcut_hold.hpp"
#include "woodcut_low_angle.hpp"
#include "woodcut_wl_hooks.hpp"

namespace petit::nav {

namespace {

std::mutex g_pickup_on_move_mu;
std::unordered_map<const WoodcutHooks*, PickupOnMoveGuard> g_pickup_on_move_guards;

} // namespace

PickupOnMoveSkipReason PickupOnMoveGuard::evaluate(int forward_steps,
                                                   int trip_steps,
                                                   int eff_max_steps,
                                                   int step_budget_no_tree,
                                                   int last_tree_step) const noexcept {
    if (!enabled) {
        return PickupOnMoveSkipReason::Disabled;
    }
    if (bag_full_latched) {
        return PickupOnMoveSkipReason::BagFullLatched;
    }
    if (eff_max_steps > 0 && trip_steps >= eff_max_steps) {
        return PickupOnMoveSkipReason::StepBudgetReached;
    }
    if (step_budget_no_tree > 0 && (trip_steps - last_tree_step) >= step_budget_no_tree) {
        return PickupOnMoveSkipReason::NoTreeBudgetReached;
    }
    if (max_pickups_per_run > 0 && attempts_total >= max_pickups_per_run) {
        return PickupOnMoveSkipReason::MaxPickupsReached;
    }
    const int min_gap = std::max(1, min_forward_step_gap);
    if (forward_steps < cooldown_until_forward_step ||
        (forward_steps - last_attempt_forward_step) < min_gap) {
        return PickupOnMoveSkipReason::CooldownActive;
    }
    return PickupOnMoveSkipReason::Allowed;
}

void PickupOnMoveGuard::record_attempt(int forward_steps,
                                       int picked_actions,
                                       bool bag_full) noexcept {
    last_attempt_forward_step = forward_steps;
    ++attempts_total;
    if (bag_full) {
        bag_full_latched = true;
    }
    const int min_gap = std::max(1, min_forward_step_gap);
    if (picked_actions > 0) {
        pickups_completed += picked_actions;
        consecutive_empty_attempts = 0;
        cooldown_until_forward_step = forward_steps + min_gap;
    } else {
        ++consecutive_empty_attempts;
        cooldown_until_forward_step =
            forward_steps + std::max(min_gap, kDefaultConsecutiveEmptyCooldownSteps);
    }
}

void PickupOnMoveGuard::reset_transient() noexcept {
    consecutive_empty_attempts = 0;
    last_attempt_forward_step = -1000;
    cooldown_until_forward_step = 0;
}

namespace detail {

void init_pickup_on_move_guard(const WoodcutHooks* owner, bool enabled) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    if (!enabled) {
        g_pickup_on_move_guards.erase(owner);
        return;
    }
    if (g_pickup_on_move_guards.size() >= 64u &&
        g_pickup_on_move_guards.find(owner) == g_pickup_on_move_guards.end()) {
        g_pickup_on_move_guards.clear();
    }
    PickupOnMoveGuard guard{};
    guard.enabled = true;
    g_pickup_on_move_guards[owner] = guard;
}

PickupOnMoveGuard snapshot_pickup_on_move_guard(const WoodcutHooks* owner) {
    if (owner == nullptr) return {};
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    const auto it = g_pickup_on_move_guards.find(owner);
    if (it == g_pickup_on_move_guards.end()) {
        return {};
    }
    return it->second;
}

void update_pickup_on_move_guard(const WoodcutHooks* owner,
                                 int forward_steps,
                                 int picked_actions,
                                 bool bag_full) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    const auto it = g_pickup_on_move_guards.find(owner);
    if (it == g_pickup_on_move_guards.end()) return;
    it->second.record_attempt(forward_steps, picked_actions, bag_full);
}

void reset_pickup_on_move_guard_transient(const WoodcutHooks* owner) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    const auto it = g_pickup_on_move_guards.find(owner);
    if (it == g_pickup_on_move_guards.end()) return;
    it->second.reset_transient();
}

void clear_pickup_on_move_guard(const WoodcutHooks* owner) {
    if (owner == nullptr) return;
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    g_pickup_on_move_guards.erase(owner);
}

bool has_pickup_on_move_guard_entry(const WoodcutHooks* owner) {
    if (owner == nullptr) return false;
    std::lock_guard<std::mutex> lock(g_pickup_on_move_mu);
    return g_pickup_on_move_guards.find(owner) != g_pickup_on_move_guards.end();
}

} // namespace detail

std::optional<TrunkCandidate> WoodcutHooks::detect_trunk(const ImageView& frame,
                                                         const LineObservation& route,
                                                         bool close) const {
    const double factor = close ? 1.40 : 2.0;
    const double x = route.feet.x + (route.station.x - route.feet.x) * factor;
    const double y = route.feet.y + (route.station.y - route.feet.y) * factor;
    const Rect box{
        static_cast<int>(x - 78.0 * scale_),
        static_cast<int>(y - 230.0 * scale_),
        static_cast<int>(156.0 * scale_),
        static_cast<int>(289.0 * scale_),
    };
    const auto t = detect_3d_tree_trunk(frame, box, false);
    if (!t || std::abs(t->base_y - y) > 65.0 * scale_ || t->height < 36.0 * scale_ ||
        t->width > 88.0 * scale_ || t->height < t->width * 1.3) {
        return std::nullopt;
    }
    const double dx = t->cx - route.feet.x;
    const double dy = t->base_y - route.feet.y;
    if (dx * (route.station.x - route.feet.x) + dy * (route.station.y - route.feet.y) <= 0.0 ||
        std::hypot(dx, dy) > (close ? 155.0 : 222.0) * scale_) {
        return std::nullopt;
    }
    return t;
}

WoodcutHooks::HarvestOutcome WoodcutHooks::harvest(const LineObservation& route,
                                                   Image& frame,
                                                   VirtualJoystick& joy,
                                                   double cur_heading) {
    auto fatal = [&](std::string_view msg) {
        last_fatal_reason_ = std::string(msg);
        return HarvestOutcome::Fatal;
    };

    const bool blind_canopy_station = pending_harvest_blind_canopy_;
    pending_harvest_blind_canopy_ = false;
    joy.release_all(TouchReleaseReason::Interact);
    if (!capture_settled(frame, 0.08, /*require_change=*/false)) {
        return fatal("停步后无法获取最新画面");
    }
    // capture_settled 原地覆写 frame：仅在停步复核 observe_internal 作用域内挂载 ScopedFramePerception，
    // 退出后立即解绑并 detach_frame()，防止后续 capture_settled 覆写 frame 时残留悬空视图。
    LineObservation check = [&] {
        frame_perception_.reset_for_frame(frame.view(), ops_.next_frame_seq());
        perception::onnx::ScopedFramePerception harvest_fp_scope(frame_perception_, /*detach_on_exit=*/true);
        return observe_internal(frame.view(), cur_heading, /*returning=*/false);
    }();
    // 修复 [H-08]：停步惯性微滑导致 Follow -> End 时，只要复核到有效沙土站点（含双侧对称站点）即视为复核通过；
    // 对于已确认的树冠隐匿站点或晚露退步站点，停步复核白线有效但砖面仍被树冠遮挡时保留估算进站位（#762/#777）。
    const bool check_status_ok =
        (check.status == RouteStatus::Follow || check.status == RouteStatus::End);
    if (check_status_ok && check.station_side == 0 && blind_canopy_station && route.station_side != 0) {
        check.station_side = route.station_side;
        check.station = route.station;
    }
    if (!check_status_ok || check.station_side == 0) {
        petit::detail::emit_info(ctx_, "白线砍树：停步复核未确认沙土站点，按误停跳过继续巡走");
        return HarvestOutcome::SkippedStation;
    }
    const bool ai_station_mode = (chop_tile_ai_ != nullptr && chop_tile_ai_->ready());
    if (!ai_station_mode && !detect_trunk(frame.view(), check, false)) {
        petit::detail::emit_info(ctx_, "白线砍树：站点外侧未见可砍树干，跳过该站点继续巡走");
        return HarvestOutcome::SkippedStation;
    }
    if (!ops_.ensure_axe_equipped(frame, joy)) {
        return fatal("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
    }

    const double inv_scale = 1.0 / std::max(0.25, scale_);
    const std::optional<double> pre_chop_rail_x_720 =
        (check.nearest.x > 0) ? std::optional<double>(static_cast<double>(check.nearest.x) * inv_scale)
                              : std::nullopt;

    const double approach =
        std::atan2(check.station.y - check.feet.y, check.station.x - check.feet.x);
    const double station_dist_720 =
        std::hypot(static_cast<double>(check.station.x - check.feet.x),
                   static_cast<double>(check.station.y - check.feet.y)) /
        std::max(0.25, scale_);
    const double approach_dur =
        ai_station_mode
            ? std::clamp(0.26 + std::max(0.0, station_dist_720 - 110.0) / 420.0, 0.26, 0.40)
            : (joy.is_multitouch() ? 0.125 : 0.18);
    const bool ok = !stopped() && joy.step_move(approach, 0.80, approach_dur, /*release_after=*/true);
    joy.release_all(TouchReleaseReason::Interact);
    if (!ok || !capture_settled(frame, 0.14, /*require_change=*/!ai_station_mode)) {
        return fatal("靠近树干后无画面回执");
    }
    if (cfg_.species_mode == "shake_then_chop" && !ops_.interact_pill(frame, joy, true)) {
        return fatal("摇树操作未确认");
    }

    bool hit = false;
    if (cfg_.chop_mode == "hold") {
        const auto init_trunk = detect_trunk(frame.view(), check, true);
        if ((!ai_station_mode && !init_trunk) || !ops_.probe_axe_ready(frame.view())) {
            return fatal("未能复核近处树干和斧头");
        }
        const Rect feedback_roi = init_trunk ? init_trunk->bbox : ops_.default_feedback_roi();

        HoldChopOptions hold_opts{};
        hold_opts.duration_s = cfg_.hold_chop_seconds;
        hold_opts.auto_eat = cfg_.auto_eat;

        const HoldChopCallbacks hold_cb = ops_.make_hold_chop_callbacks(
            joy,
            [this, &check, ai_station_mode](const ImageView& view) {
                return ai_station_mode ? true : detect_trunk(view, check, true).has_value();
            },
            feedback_roi,
            /*check_axe_ready=*/true,
            /*log_unconfirmed_eat=*/true);

        const auto hr = run_woodcut_hold_chop(ctx_, joy, frame, hold_opts, hold_cb);
        PETIT_DBG_LOG(ctx_, "[WOODCUT] hold_chop ok=" + std::to_string(hr.ok() ? 1 : 0) +
                                " hit=" + std::to_string(hr.hit_confirmed ? 1 : 0) +
                                " ai_station=" + std::to_string(ai_station_mode ? 1 : 0));
        if (!hr.ok()) {
            return fatal(hr.reason.empty() ? "长按挥斧中止" : hr.reason);
        }
        hit = hr.hit_confirmed;
    } else {
        for (int i = 0; i < cfg_.hits_per_tree && !stopped(); ++i) {
            bool ate_this_hit = false;
            if (ops_.is_low_stamina_now(frame.view(), joy)) {
                if (!cfg_.auto_eat || stopped()) {
                    return fatal("体力不足，已停手");
                }
                if (!ops_.try_safe_eat(frame, joy, /*log_unconfirmed=*/true)) {
                    return fatal("补食未确认，已停手");
                }
                ate_this_hit = true;
            }
            bool axe_ok = ops_.probe_axe_ready(frame.view());
            if (!axe_ok && ate_this_hit) {
                // 进食结束瞬间右下工具图标可能短暂淡出，等待 0.25s（可中断）重抓复核后再判失败。
                if (!common::sleep_interruptible(ctx_.clock, 0.25, [this]() { return stopped(); }, 0.05)) {
                    return fatal("到达时限或显示区域改变");
                }
                if (Image recheck = capture(); !recheck.empty()) {
                    frame = std::move(recheck);
                }
                axe_ok = ops_.probe_axe_ready(frame.view());
            }
            const auto t = detect_trunk(frame.view(), check, true);
            if (!t && hit) break;
            if (!t || !axe_ok) {
                return fatal("未能复核近处树干和斧头");
            }
            const bool had_pickup_before = ops_.has_pickup_pill(frame.view());
            if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                return fatal("挥斧触控未受理");
            }
            Image before = frame.clone();
            if (!capture_settled(frame, 0.42, /*require_change=*/true)) {
                return fatal("挥斧后画面无更新");
            }
            if (ops_.is_bag_or_tool_stopped(frame.view())) {
                return fatal("背包已满或工具耐久耗尽");
            }
            const auto feedback = detect_chop_hit_feedback(before.view(), frame.view(), t->bbox, false);
            const bool new_pickup_appeared = !had_pickup_before && ops_.has_pickup_pill(frame.view());
            PETIT_DBG_LOG(ctx_, "[WOODCUT] tap_chop idx=" + std::to_string(i + 1) + "/" +
                                    std::to_string(cfg_.hits_per_tree) + " hit=" +
                                    std::to_string(feedback.hit ? 1 : 0) + " new_pickup=" +
                                    std::to_string(new_pickup_appeared ? 1 : 0));
            if (!feedback.hit && !new_pickup_appeared) {
                return fatal("树干未响应，停止补砍");
            }
            hit = true;
            // 挥斧冷却窗口无需强制要求站立帧再次发生画面抖动，避免多斧连砍在低波动画面假失败。
            if (i + 1 < cfg_.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                return fatal("未确认下一次挥斧窗口");
            }
        }
    }

    // 抽离采收后对称退回 + 闭环视觉回中 + #1803 失线有界横向找回逻辑：
    // 1) 记录跳过/失败原因，不再在白线缺失时静默退出；
    // 2) 首次抓帧未见白线时先稳帧重抓，进入横向找回前先做 0.10s 无移动稳帧复测（含俯角恢复 0.20s 稳帧与偏航重试），
    //    若复测直接可见白线则就地回中，不消耗有界横向找线预算；
    // 3) 若俯角恢复后仍缺失 rail_x 或主腿偏角 |skew_deg| > 12°，触发偏航重对准重试；
    // 4) 仅在最终仍未确认白线或横向偏离 > kRailOffRoadPx(34px) 时挂载残余提示与 260px 限幅记忆对账锚点。
    auto retreat_and_recenter_to_white_line = [&]() {
        missing_line_recovery_side_ = 0;
        missing_line_recovery_budget_ = 0;
        detail::clear_post_chop_mem_rail_x(this);
        // 进站撞到树干常提前停步，无遮挡反向退回缩短至 0.18s 防止反穿白线，再由闭环视觉精确拉中。
        if (ai_station_mode && !stopped()) {
            const double retreat = common::wrap_rad_pi(approach + common::kPi);
            (void)joy.step_move(retreat, 0.78, 0.18, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            wait(0.08);
        }
        if (stopped()) {
            return;
        }
        const int line_side_hint = (check.station_side < 0) ? 1 : (check.station_side > 0 ? -1 : 0);
        const Point feet = route_feet(*ctx_.mapper);
        const double feet_x_720 = static_cast<double>(feet.x) * inv_scale;
        const bool live_runtime = (ctx_.resolver != nullptr || ctx_.coastal_ai != nullptr);

        struct RecenterProbe {
            bool ok = false;
            Image wl_mask;
            WhiteLineGeometryMetrics geom{};
        };
        auto analyze_frame_recenter = [&](const ImageView& fv) -> RecenterProbe {
            RecenterProbe out{};
            Image wl_mask;
            if (inland_ai_ != nullptr && inland_ai_->ready()) {
                std::shared_ptr<const InlandSegResult> seg;
                {
                    frame_perception_.reset_for_frame(fv, ops_.next_frame_seq());
                    perception::onnx::ScopedFramePerception rc_fp_scope(
                        frame_perception_, /*detach_on_exit=*/true);
                    seg = scene_cache_.get_or_compute_line(
                        fv, fv.width(), fv.height(),
                        [&]() -> std::shared_ptr<const InlandSegResult> {
                            if (auto s = inland_ai_->segment(fv, fv.width(), fv.height());
                                s.has_value() && !s->white_line_mask.empty()) {
                                return std::make_shared<InlandSegResult>(std::move(*s));
                            }
                            return nullptr;
                        });
                }
                if (seg != nullptr && !seg->white_line_mask.empty()) {
                    wl_mask = fuse_inland_white_line_mask(
                        fv, seg->white_line_mask.view(), seg->water_mask_small.view(),
                        ctx_.mapper, /*include_soil_sandwich=*/(seg->white_line_px < 120), seg->soil_mask.view());
                }
            } else {
                wl_mask = extract_adaptive_white_line_ridge(fv, {}, ctx_.mapper);
            }
            if (wl_mask.empty()) {
                return out;
            }
            out.geom = analyze_white_line_geometry(wl_mask.view(), feet, scale_);
            out.ok = true;
            out.wl_mask = std::move(wl_mask);
            return out;
        };

        auto probe_recenter_view = [&](bool retry_missing) -> RecenterProbe {
            RecenterProbe out{};
            const int max_tries = retry_missing ? 2 : 1;
            for (int t = 0; t < max_tries && !stopped(); ++t) {
                const double settle_d = (t == 0) ? 0.06 : 0.12;
                if (!capture_settled(frame, settle_d, /*require_change=*/false)) {
                    return out;
                }
                RecenterProbe cur = analyze_frame_recenter(frame.view());
                if (!cur.ok) {
                    continue;
                }
                out = std::move(cur);
                if (out.geom.rail_x_720.has_value() && out.geom.leg_rows_720 >= 25) {
                    return out;
                }
            }
            return out;
        };

        YawSensitivity recenter_yaw_cal{};
        if (const auto cal_dpp = global_calibrated_deg_per_camera_px720();
            cal_dpp.has_value() && std::isfinite(*cal_dpp) && *cal_dpp > 0.05) {
            recenter_yaw_cal = YawSensitivity(1.0 / (*cal_dpp));
        }

        auto try_yaw_realign = [&](const RecenterProbe& pr, bool after_pitch_restore) -> bool {
            if (!live_runtime || stopped()) {
                return false;
            }
            const bool has_rail = pr.geom.rail_x_720.has_value() && pr.geom.leg_rows_720 >= 25;
            const std::optional<double> skew_opt =
                pr.geom.has_rail_angle ? std::optional<double>(pr.geom.rail_heading_err_deg) : std::nullopt;
            if (!needs_post_chop_yaw_realign(
                    has_rail, pr.geom.leg_rows_720, pr.geom.line_px_720, skew_opt, after_pitch_restore)) {
                return false;
            }
            int max_iters = 3;
            if (!has_rail) {
                const auto est = estimate_route_yaw_deg(frame.view(), ctx_.mapper, /*clock_free=*/true);
                if (!est.has_value() || std::abs(*est) <= kLineYawFallbackDeg) {
                    return false;
                }
                max_iters = 4;
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_yaw_realign missing_rail est_deg=" +
                                        std::to_string(static_cast<int>(std::lround(*est))));
            } else {
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_yaw_realign skewed_deg=" +
                                        std::to_string(static_cast<int>(std::lround(*skew_opt))));
            }
            auto skew_fn = [&](const ImageView& fv) -> std::optional<double> {
                const RecenterProbe sp = analyze_frame_recenter(fv);
                if (sp.ok && sp.geom.has_rail_angle && sp.geom.leg_rows_720 >= 40) {
                    return sp.geom.rail_heading_err_deg;
                }
                return estimate_route_yaw_deg(fv, ctx_.mapper, /*clock_free=*/true);
            };
            joy.release_all(TouchReleaseReason::SharpTurn);
            (void)align_camera_to_line_closed_loop(
                ctx_, joy, recenter_yaw_cal, skew_fn, max_iters, kYawAlignTolDeg, {},
                /*pitch_restore=*/false);
            wait(0.10);
            return !stopped();
        };

        std::optional<double> final_lat_720;
        std::optional<double> final_rail_x_720;
        bool saw_rail = false;
        int lateral_rec_steps = 0;
        int recenter_pulses = 0;
        int yaw_realign_attempts = 0;
        bool did_initial_no_move_recheck = false;
        bool did_pitch_restore = false;

        for (int rc = 0; rc < 6 && !stopped(); ++rc) {
            RecenterProbe pr = probe_recenter_view(/*retry_missing=*/(rc == 0));
            if (!pr.ok) {
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_recenter probe_empty iter=" + std::to_string(rc));
                break;
            }
            if (pr.geom.rail_x_720.has_value() && pr.geom.leg_rows_720 >= 25) {
                if (yaw_realign_attempts < 2 && try_yaw_realign(pr, /*after_pitch_restore=*/false)) {
                    ++yaw_realign_attempts;
                    continue;
                }
                saw_rail = true;
                final_lat_720 = pr.geom.lateral_offset_720;
                final_rail_x_720 = pr.geom.rail_x_720;
                const double lat = pr.geom.lateral_offset_720;
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_recenter iter=" + std::to_string(rc) +
                                        " lat=" + std::to_string(static_cast<int>(std::lround(lat))) +
                                        " rows=" + std::to_string(pr.geom.leg_rows_720));
                if (std::abs(lat) <= 18.0) {
                    PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_recenter skipped_centered lat=" +
                                            std::to_string(static_cast<int>(std::lround(lat))));
                    break;
                }
                if (std::abs(lat) <= 185.0 && recenter_pulses < 3) {
                    // 计入角色原地转向启动耗时（~0.14s）与实步速度（~480px/s），避免原地不动或单步反穿白线。
                    const double move_ang = (lat > 0.0) ? 0.0 : common::kPi;
                    const double dur = std::clamp(0.14 + std::max(0.0, std::abs(lat) - 8.0) / 480.0, 0.16, 0.34);
                    ++recenter_pulses;
                    if (!joy.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
                        break;
                    }
                    joy.release_all(TouchReleaseReason::Interact);
                    wait(0.08);
                    continue;
                }
                break;
            }
            if (const auto re = check_offtrack_reacquire(
                    pr.wl_mask.view(), feet, scale_, cur_heading, line_side_hint, ctx_.mapper);
                re.has_value() && re->found && recenter_pulses < 3) {
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_reacquire iter=" + std::to_string(rc) +
                                        " side=" + std::to_string(re->side_sign));
                ++recenter_pulses;
                if (!joy.step_move(re->angle, 0.78, 0.22, /*release_after=*/true)) {
                    break;
                }
                joy.release_all(TouchReleaseReason::Interact);
                wait(0.08);
                continue;
            }
            // #1803：白线不可见且常规脱线重获无果时，消耗横向步数前先执行一次无移动稳帧复测（0.10s / 俯角恢复 0.20s）
            // 与偏航重试；复测若重新看见白线则直接回中，绝不白耗横向找线预算。
            if (line_side_hint != 0 && lateral_rec_steps < kPostChopLateralRecoveryMaxSteps) {
                if (!did_initial_no_move_recheck) {
                    did_initial_no_move_recheck = true;
                    if (live_runtime && !did_pitch_restore && pr.geom.line_px_720 < 80) {
                        did_pitch_restore = true;
                        petit::detail::emit_info(
                            ctx_, "白线砍树：砍树后回正未识别到白线，先恢复俯视角并稳帧复测");
                        (void)::petit::lock_top_down_pitch(ctx_, joy, 2);
                        wait(kPostChopFocusSettleS);
                    } else {
                        wait(kPostChopNoMoveRecheckS);
                    }
                    if (stopped()) {
                        break;
                    }
                    RecenterProbe rc_pr = probe_recenter_view(/*retry_missing=*/true);
                    if (rc_pr.ok) {
                        const std::optional<double> rc_skew =
                            rc_pr.geom.has_rail_angle
                                ? std::optional<double>(rc_pr.geom.rail_heading_err_deg)
                                : std::nullopt;
                        const PostChopRecheckDecision dec = evaluate_post_chop_initial_recheck(
                            rc_pr.geom.rail_x_720,
                            feet_x_720,
                            rc_pr.geom.leg_rows_720,
                            rc_pr.geom.line_px_720,
                            rc_skew,
                            live_runtime && yaw_realign_attempts < 2);
                        if ((dec.action == PostChopRecheckAction::NeedsYawRealign ||
                             (!rc_pr.geom.rail_x_720.has_value() && did_pitch_restore)) &&
                            yaw_realign_attempts < 2 &&
                            try_yaw_realign(rc_pr, did_pitch_restore)) {
                            ++yaw_realign_attempts;
                            rc_pr = probe_recenter_view(/*retry_missing=*/true);
                        }
                        if (rc_pr.ok && rc_pr.geom.rail_x_720.has_value() && rc_pr.geom.leg_rows_720 >= 25) {
                            saw_rail = true;
                            final_lat_720 = rc_pr.geom.lateral_offset_720;
                            final_rail_x_720 = rc_pr.geom.rail_x_720;
                            const double lat = rc_pr.geom.lateral_offset_720;
                            PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_no_move_recheck_hit lat=" +
                                                    std::to_string(static_cast<int>(std::lround(lat))));
                            if (std::abs(lat) <= kRailOffRoadPx) {
                                break;
                            }
                            if (std::abs(lat) <= 185.0 && recenter_pulses < 3) {
                                const double move_ang = (lat > 0.0) ? 0.0 : common::kPi;
                                const double dur =
                                    std::clamp(0.14 + std::max(0.0, std::abs(lat) - 8.0) / 480.0, 0.16, 0.34);
                                ++recenter_pulses;
                                if (!joy.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
                                    break;
                                }
                                joy.release_all(TouchReleaseReason::Interact);
                                wait(0.08);
                                continue;
                            }
                            break;
                        }
                    }
                }
                PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_lateral_recovery step=" +
                                        std::to_string(lateral_rec_steps + 1) + "/" +
                                        std::to_string(kPostChopLateralRecoveryMaxSteps) +
                                        " side=" + std::to_string(line_side_hint));
                const double lat_ang = (line_side_hint > 0) ? 0.0 : common::kPi;
                ++lateral_rec_steps;
                if (!joy.step_move(lat_ang, 0.78, 0.22, /*release_after=*/true)) {
                    break;
                }
                joy.release_all(TouchReleaseReason::Interact);
                wait(0.10);
                continue;
            }
            PETIT_DBG_LOG(ctx_, "[WOODCUT] post_harvest_recenter rail_missing line_px=" +
                                    std::to_string(pr.geom.line_px_720));
            break;
        }

        // #1803：仅在最终仍未确认白线或横向仍偏离 > kRailOffRoadPx(34px) 时挂载残余横向提示给主循环；
        // 已居中确认时必须保持清零，避免树冠遮挡引发多余横移。
        if (!stopped() && line_side_hint != 0) {
            if (!saw_rail) {
                const int rem = std::max(0, kPostChopLateralRecoveryMaxSteps - lateral_rec_steps);
                if (rem > 0) {
                    missing_line_recovery_side_ = line_side_hint;
                    missing_line_recovery_budget_ = rem;
                }
            } else if (final_lat_720.has_value() && std::abs(*final_lat_720) > kRailOffRoadPx) {
                missing_line_recovery_side_ = (*final_lat_720 > 0.0) ? 1 : -1;
                missing_line_recovery_budget_ = 2;
            }
        }
        // #1803：记录砍树后未确认/仍偏线时的白线记忆锚点，待后续重见白线时做 <= 260px 限幅横向对账。
        if (!stopped() && (!saw_rail || missing_line_recovery_side_ != 0)) {
            const std::optional<double> mem_anchor =
                final_rail_x_720.has_value() ? final_rail_x_720 : pre_chop_rail_x_720;
            detail::set_post_chop_mem_rail_x(this, mem_anchor);
        } else {
            detail::clear_post_chop_mem_rail_x(this);
        }
    };

    if (stopped()) {
        return fatal("到达时限或显示区域改变");
    }
    if (!hit) {
        if (ai_station_mode) {
            petit::detail::emit_info(
                ctx_, "白线砍树：该沙土站点未确认命中（可能已砍过/冷却中或无树），退回白线并跳过继续巡走");
            retreat_and_recenter_to_white_line();
            return HarvestOutcome::EmptyOrCooldown;
        }
        return fatal("未能确认命中");
    }

    if (cfg_.auto_pickup) {
        int picked_count = 0;
        if (!ops_.interact_pill(frame, joy, false, /*quiet_if_missing=*/false, &picked_count)) {
            return fatal("拾取未确认");
        }
        // 若原地长按未能吸完（如掉落物滚落到树干外侧较远处），仅在树干已倒下时向前轻迈一小步补吸一次并退回。
        if (!stopped() && ctx_.ocr && picked_count == 0 &&
            !detect_trunk(frame.view(), check, true)) {
            const double pickup_step_s = joy.is_multitouch() ? 0.09 : 0.12;
            const bool step_ok = joy.step_move(approach, 0.55, pickup_step_s, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            if (step_ok) {
                const bool settled = capture_settled(frame, 0.14, /*require_change=*/false);
                if (settled && !ops_.interact_pill(frame, joy, false, /*quiet_if_missing=*/true)) {
                    return fatal("前移拾取未确认");
                }
                if (!stopped()) {
                    const double retreat = common::wrap_rad_pi(approach + common::kPi);
                    (void)joy.step_move(retreat, 0.55, pickup_step_s, /*release_after=*/true);
                    joy.release_all(TouchReleaseReason::Interact);
                    wait(0.08);
                }
            }
        }
    }
    retreat_and_recenter_to_white_line();
    return HarvestOutcome::Done;
}

} // namespace petit::nav

namespace petit {

bool run_auto_woodcutting(TaskContext& ctx) {
    return run_auto_woodcutting(ctx, nav::AutoWoodcuttingConfig{});
}

bool run_auto_woodcutting(TaskContext& ctx, const nav::AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    if (!cfg.valid || cfg.hits_per_tree < 1 || cfg.hits_per_tree > 8 || cfg.max_trees < 0 ||
        !std::isfinite(cfg.max_total_minutes) || !std::isfinite(cfg.nav_timeout_per_tree_s)) {
        detail::emit_err(ctx, "白线砍树参数无效，请检查日照设置与次数");
        return false;
    }
    if (cfg.species_mode != "all" && cfg.species_mode != "shake_then_chop") {
        detail::emit_err(ctx, "白线不区分树种，不会把仅摇果或限定树种改为全部砍伐。请检查旧计划。");
        return false;
    }
    if (cfg.route_style != "white_line" && cfg.route_style != "low_angle_backward" &&
        cfg.route_style != "orchard_select") {
        detail::emit_err(ctx, "白线砍树巡线方案无效（仅支持 white_line、low_angle_backward 或 orchard_select）");
        return false;
    }
    if (!is_valid_low_angle_pitch_u(cfg.low_angle_pitch_u)) {
        detail::emit_err(ctx, "白线砍树低俯角俯仰参数无效（需为 0.0 保持手动或 0.15~0.95）");
        return false;
    }
    if (cfg.line_detector != "cv" && cfg.line_detector != "ai") {
        detail::emit_err(ctx, "白线砍树白线检测后端无效（仅支持 cv 或 ai）");
        return false;
    }
    if ((cfg.chop_mode != "tap" && cfg.chop_mode != "hold") ||
        !nav::is_valid_hold_chop_seconds(cfg.hold_chop_seconds)) {
        detail::emit_err(ctx, "白线砍树挥斧模式或长按时长无效（时长需在 1.0~15.0 秒）");
        return false;
    }

    // 在伐木任务入口一次加载 woodcutting.json 并绑定线程局部热更快照，全子路线与帧热路径零重复 JSON 解析。
    ScopedWoodcuttingProfile woodcut_profile_scope(ctx.resolver);

    // 统一起步：启用「地图寻路到开始点」或「初始化导航点」时，先标定或导航至伐木开始点并自动走上白线，
    // 返回后 NavSession 自动销毁，彻底停用地图寻路，按下方设定启动白线/低俯角/选树砍树。
    if (cfg.map_nav_to_start || cfg.init_start_point) {
        VirtualJoystick nav_joy(*ctx.touch, *ctx.mapper, *ctx.clock);
        nav::StartPointNavConfig sp_cfg{};
        sp_cfg.map_nav_to_start = cfg.map_nav_to_start;
        sp_cfg.init_start_point = cfg.init_start_point;
        sp_cfg.auto_nav_to_coast = false;
        sp_cfg.map_checkpoint_density = cfg.map_checkpoint_density;
        sp_cfg.timeout_s = std::clamp(cfg.map_nav_timeout_s, 15.0, 600.0);
        sp_cfg.task_tag = "woodcutting";
        sp_cfg.island_id = cfg.island_id;
        sp_cfg.pi_root = cfg.pi_root;
        sp_cfg.auto_jump = cfg.auto_jump;
        sp_cfg.seek_white_line_on_arrival = (cfg.route_style != "orchard_select");
        sp_cfg.route_material = "white_line";
        sp_cfg.line_detector = cfg.line_detector;
        sp_cfg.sunrise = cfg.sunrise;
        sp_cfg.sunset = cfg.sunset;
        sp_cfg.now_epoch_sec_override = cfg.now_epoch_sec_override;
        (void)nav::navigate_to_task_start_point(ctx, nav_joy, sp_cfg);
        if (ctx.should_stop()) {
            return false;
        }
    }

    PETIT_DBG_LOG(ctx, "[WOODCUT] dispatch route=" + cfg.route_style + " walk=" + cfg.line_walk +
                           " detector=" + cfg.line_detector + " chop=" + cfg.chop_mode +
                           " pickup_on_move=" + std::to_string(cfg.pickup_on_move ? 1 : 0));
    if (cfg.route_style == "orchard_select") {
        return nav::run_woodcut_orchard_route(ctx, cfg);
    }
    if (cfg.route_style == "low_angle_backward") {
        return nav::run_woodcut_low_angle_route(ctx, cfg);
    }
    if (cfg.route_style == "white_line" && cfg.line_walk == "side") {
        return nav::run_woodcut_side_route(ctx, cfg);
    }

    const bool want_ai_line = (cfg.line_detector == "ai");
    const InlandSegmenterAI* inland_ai =
        (want_ai_line && ctx.coastal_ai != nullptr)
            ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
            : nullptr;
    const ChopTileSegmenterAI* chop_tile_ai = nullptr;
    if (want_ai_line && ctx.coastal_ai != nullptr) {
        std::vector<std::string> tile_warnings;
        std::string tile_file;
        chop_tile_ai = ctx.coastal_ai->resolve_chop_tile_segmenter(ctx.resolver, &tile_warnings, &tile_file);
        if (chop_tile_ai != nullptr) {
            detail::emit_info(
                ctx, "白线砍树：已启用砍树点 AI 语义分割模型（" + tile_file + "），支持树冠遮挡半块砖两帧复核进站。");
        } else {
            detail::emit_warn(
                ctx, "白线砍树：砍树点 AI 语义分割模型未就绪，砍树点识别自动回退传统颜色规则。");
        }
    }
    if (want_ai_line && inland_ai != nullptr) {
        detail::emit_info(
            ctx, "白线砍树（AI 增强模式）：复用 4 类 inland_seg 识别白线与耕土，结合砍树点 AI 模型停步。不开地图，不写旧岛屿进度。");
    } else {
        if (want_ai_line) {
            detail::emit_warn(
                ctx, "白线砍树：已选 AI 白线但 inland_seg 模型未就绪，自动回退传统 CV 白线检测。");
        }
        detail::emit_info(
            ctx, "白线砍树：从路线起点向前，靠原始沙土站点停步。不开地图，不写旧岛屿进度。");
    }
    detail::emit_woodcutting_progress(ctx, 0, "confirmed");

    nav::WoodcutHooks hooks(ctx, cfg, inland_ai, chop_tile_ai);

    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    nav::WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = "白线砍树";
    nav_cfg.line_detector = cfg.line_detector;
    nav_cfg.dead_end_mode = "stop";
    nav_cfg.auto_lock_pitch = true;
    nav_cfg.auto_jump = cfg.auto_jump;
    nav_cfg.wood_stations = true;
    nav_cfg.continuous_cruise = false;
    nav_cfg.complete_on_timeout = cfg.custom_stop;
    nav_cfg.use_stall_guard = false;
    nav_cfg.use_route_step_primitive = true;
    nav_cfg.allow_corner_turns = live_runtime;
    nav_cfg.max_unchanged_frames = 3;
    nav_cfg.post_step_wait_s = 0.10;
    nav_cfg.server_minute = hooks.server_minute();
    nav_cfg.sunrise = cfg.sunrise;
    nav_cfg.sunset = cfg.sunset;
    nav_cfg.max_total_minutes = cfg.effective_max_total_minutes();
    nav_cfg.max_steps = 0; // 由 WoodcutHooks 统一按 trip_steps（含脱线/回线步）执行步数与无树预算保护
    nav_cfg.straight_steer_clamp_deg = 0.0;
    nav_cfg.hot_reload_path.clear();
    // 砍树显式清空 profile_rel_path，防止 WhiteLineNavigator 静默加载钓鱼白线配置
    // （把 continuous_cruise=false / straight_steer_clamp_deg=0.0 覆写为持续持杆与 ±22° 裁角）。
    nav_cfg.profile_rel_path.clear();
    nav_cfg.profile_section.clear();
    // 砍树全程开启严格视角垂直回正（起步 / 拐角或掉头后 / 巡线中持续倾斜 >= 7° 时闭环拉直在 ±3.5° 内），
    // 确保左右砍树点投影与回中横移方向严格正交。
    nav_cfg.strict_vertical_align = live_runtime;
    nav_cfg.align_trigger_deg = 7.0;
    nav_cfg.align_tol_deg = 3.5;
    nav_cfg.align_cooldown_s = 2.5;

    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    if (!stats.completed) {
        return false;
    }
    if (ctx.should_stop()) {
        return false;
    }
    detail::emit_ok(
        ctx,
        "白线砍树：" + stats.reason + "，完成 " + std::to_string(hooks.done_count()) + " 棵");
    return true;
}

} // namespace petit
