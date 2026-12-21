#include "side_internal.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../../task_internal.hpp"
#include "../woodcut_hold.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/woodcutting_vision.hpp"

namespace petit::nav {
namespace side_detail {

bool SideWoodRun::return_to_road() {
    for (int i = 0; i < 6 && !stopped(); ++i) {
        Image f = capture();
        if (f.empty()) return false;
        const auto sg = see_side_frame(f.view());
        if (!sg.road.has_value()) {
            step_vertical(-60.0, 0.18, 0.35);
            wait(0.10);
            continue;
        }
        const double dy = sg.road->dy();
        if (std::abs(dy) <= kSideReturnTolPx) {
            break_vo();
            return true;
        }
        step_vertical(-dy, 0.10, 0.50);
        wait(0.10);
    }
    break_vo();
    return false;
}

SideWoodRun::StepOutcome SideWoodRun::chop_tile(SideTileRec* tile) {
    state.stuck = 0;
    // 向前靠向砍树砖（屏幕上方 = -kPi/2）
    (void)joy.step_move(-kPi * 0.5, 0.80, kSideStepFirstS, true);
    Image frame;
    double fix_min = kSideStepFixMinS;
    std::optional<double> last_off;
    for (int i = 0; i < 3 && !stopped(); ++i) {
        wait(0.12);
        frame = capture();
        if (frame.empty()) {
            fail("砍树前截图失败");
            return StepOutcome::Failed;
        }
        const auto sg = see_side_frame(frame.view());
        if (!sg.road.has_value()) break;
        const double off = sg.road->dy();
        if ((off >= kSideStepOnLoPx && off <= kSideStepOnHiPx) || i == 2) break;
        if (last_off.has_value() && std::abs(off - *last_off) < 5.0) {
            fix_min += kSideStepFixMoreS;
        }
        last_off = off;
        step_vertical(kSideStepOnPx - off, fix_min, 0.40);
    }
    if (frame.empty()) {
        frame = capture();
        if (frame.empty()) {
            fail("砍树前无法获取画面");
            return StepOutcome::Failed;
        }
    }
    if (cfg.chop_mode == "hold") {
        const int roi_x = std::clamp(width / 2 - static_cast<int>(160.0 * scale), 0, width);
        const int roi_y = std::clamp(height / 2 - static_cast<int>(180.0 * scale), 0, height);
        const Rect feedback_roi{
            roi_x,
            roi_y,
            std::clamp(static_cast<int>(320.0 * scale), 0, width - roi_x),
            std::clamp(static_cast<int>(300.0 * scale), 0, height - roi_y),
        };
        HoldChopOptions hold_opts{};
        hold_opts.duration_s = cfg.hold_chop_seconds;
        hold_opts.auto_eat = cfg.auto_eat;

        HoldChopCallbacks hold_cb{};
        hold_cb.is_stopped = [this]() { return stopped(); };
        hold_cb.capture_frame = [this]() { return capture(); };
        hold_cb.has_trunk = [](const ImageView&) { return true; };
        hold_cb.has_pickup_pill = [this](const ImageView& view) {
            if (!ctx.ocr || stopped()) return false;
            for (const Rect& box : PickupDetector::detect_dark_interact_pills(view, *ctx.mapper)) {
                const auto hits = petit::detail::ocr_roi(ctx, view, box);
                if (is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) return true;
            }
            return false;
        };
        hold_cb.is_axe_ready = [](const ImageView&) { return true; };
        hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
            return detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
        };
        hold_cb.is_low_stamina = [this](const ImageView& view) {
            if (!ctx.food) return false;
            const auto fs = ctx.food->inspect(view, *ctx.mapper);
            return fs.hunger_zero || fs.low_stamina_toast;
        };
        hold_cb.try_auto_eat = [this](Image& cur) {
            const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
            if (eat.outcome != EatOutcome::AteRestored && eat.outcome != EatOutcome::NotNeeded) {
                return false;
            }
            wait(0.10);
            Image next = capture();
            if (next.empty()) return false;
            cur = std::move(next);
            return true;
        };
        hold_cb.is_bag_full = [this](const ImageView& view) -> bool {
            return ctx.ocr != nullptr &&
                   petit::detail::find_ocr_roi(ctx,
                                               view,
                                               ctx.mapper->roi("center_toast"),
                                               {"背包已满", "背包空间不足", "行囊已满"})
                       .has_value();
        };
        const auto hr = run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
        if (!hr.ok()) {
            fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason);
            return StepOutcome::Failed;
        }
    } else {
        for (int h = 0; h < cfg.hits_per_tree && !stopped(); ++h) {
            if (!joy.tap_slot("action_primary", 0.05)) {
                fail("挥斧点击失败");
                return StepOutcome::Failed;
            }
            wait(0.45);
        }
    }
    if (cfg.auto_pickup && ctx.ocr && !stopped()) {
        wait(0.12);
        Image pf = capture();
        if (!pf.empty()) {
            for (int p = 0; p < 3 && !stopped(); ++p) {
                bool clicked = false;
                for (const Rect& box : PickupDetector::detect_dark_interact_pills(pf.view(), *ctx.mapper)) {
                    const auto hits = petit::detail::ocr_roi(ctx, pf.view(), box);
                    if (is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) {
                        (void)ctx.touch->click(box.x + box.w / 2, box.y + box.h / 2);
                        clicked = true;
                        wait(0.20);
                        break;
                    }
                }
                if (!clicked) break;
                pf = capture();
                if (pf.empty()) break;
            }
        }
    }

    if (tile != nullptr) tile->chopped = true;
    state.trees += 1;
    state.chop_step = state.steps;
    state.stuck = 0;
    petit::detail::emit_woodcutting_progress(ctx, state.trees, "confirmed");
    (void)return_to_road();
    const int eff_max_trees = cfg.effective_max_trees();
    if (eff_max_trees > 0 && state.trees >= eff_max_trees) {
        complete(cfg.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限");
        return StepOutcome::Completed;
    }
    return StepOutcome::Continue;
}

bool SideWoodRun::run() {
    const std::string side_zh = (state.ahead > 0) ? "左" : "右";
    const std::string dir_zh = (state.ahead > 0) ? "右移" : "左移";
    petit::detail::emit_info(
        ctx,
        "白线路线 · 侧向平移：树在前进方向" + side_zh + "侧，沿路" + dir_zh +
            "巡走（支持超长直线段与闭环灵敏度自适应转向）。");
    petit::detail::emit_woodcutting_progress(ctx, 0, "confirmed");

    if (!startup()) {
        return finish_stop_if_deadline();
    }

    const int eff_max_steps = cfg.effective_max_steps();
    const int budget =
        cfg.max_steps_without_tree > 0 ? std::max(1, cfg.max_steps_without_tree) : 0;

    while (!stopped()) {
        const StepOutcome st = step();
        if (st == StepOutcome::Completed) {
            joy.release_all();
            return true;
        }
        if (st == StepOutcome::Failed) {
            joy.release_all();
            return false;
        }
        if (eff_max_steps > 0 && state.steps >= eff_max_steps) {
            joy.release_all();
            return complete("已达单趟最大步数保护上限（" + std::to_string(state.steps) + " 步）");
        }
        if (budget > 0 && (state.steps - state.chop_step) >= budget) {
            joy.release_all();
            return fail("连续 " + std::to_string(budget) +
                        " 步没有砍到树，自动砍树停止（共完成 " +
                        std::to_string(state.trees) + " 处砍树点）。");
        }
    }
    joy.release_all();
    return finish_stop_if_deadline();
}

SideWoodRun::StepOutcome SideWoodRun::do_turn(const SideEndRec& corner) {
    const int k = ((corner.kind == "up") ? -1 : +1) * state.ahead;
    state.corners += 1;
    state.stuck = 0;
    state.turn_d = corner.u - state.track.s();
    petit::detail::emit_info(
        ctx,
        "侧向平移：第 " + std::to_string(state.corners) + " 个拐角（" +
            (corner.kind == "up" ? "上拐" : "下拐") + "），闭环旋转 90°");
    state.pending_turn = SidePendingTurn{state.track, corner, k};
    state.turn_bad = 0;
    quarter_turn(k);
    state.track = SideLegTrack(state.ahead);
    state.walk_mark_base = 0.0;
    align_yaw(6);
    return StepOutcome::Continue;
}

SideWoodRun::StepOutcome SideWoodRun::verify_turn(bool ok) {
    if (ok) {
        state.pending_turn.reset();
        state.turn_bad = 0;
        wait(0.02);
        return StepOutcome::Continue;
    }
    state.turn_bad += 1;
    if (state.turn_bad < kSideTurnVerifyFrames) {
        wait(0.20);
        return StepOutcome::Continue;
    }
    const auto pt = *state.pending_turn;
    state.pending_turn.reset();
    state.turn_bad = 0;
    petit::detail::emit_warn(
        ctx,
        "侧向平移：转弯后连续 " + std::to_string(kSideTurnVerifyFrames) +
            " 帧脚下无前进白线，判定拐角误认，镜头转回 90°");
    state.corners = std::max(0, state.corners - 1);
    state.stuck = 0;
    quarter_turn(-pt.k);
    SideLegTrack restored = pt.old_track;
    if (std::abs(state.turn_d) <= 2.0 * kSideCornerTolPx + 20.0) {
        restored.veto(pt.corner);
    }
    state.track = std::move(restored);
    state.walk_mark_base = state.track.walked();
    align_yaw(6);
    return StepOutcome::Continue;
}

SideWoodRun::StepOutcome SideWoodRun::step() {
    Image frame = capture();
    if (frame.empty()) {
        fail("截图失败");
        return StepOutcome::Failed;
    }
    if (const auto nr = net_guard_.check_throttled(
            ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
        !nr.ok_to_continue()) {
        return StepOutcome::Failed;
    } else if (nr.recovered()) {
        petit::detail::emit_info(ctx, "侧向平移：网络恢复后清理转弯/路线瞬态状态并重新对正镜头");
        (void)lock_top_down_pitch(ctx, joy, 4);
        state.reset_on_network_recovered();
        break_vo();
        align_yaw(6);
        return StepOutcome::Continue;
    }
    if (ctx.food) {
        const auto fs = ctx.food->inspect(frame.view(), *ctx.mapper);
        if (fs.hunger_zero || fs.low_stamina_toast) {
            if (!cfg.auto_eat) {
                complete("体力不足且未开启自动补食，自动砍树停止");
                return StepOutcome::Completed;
            }
            const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
            if (eat.outcome != EatOutcome::AteRestored && eat.outcome != EatOutcome::NotNeeded) {
                complete("体力不足且没有可吃的食物，自动砍树停止");
                return StepOutcome::Completed;
            }
            break_vo();
            wait(0.10);
            frame = capture();
            if (frame.empty()) return StepOutcome::Failed;
        }
    }

    state.steps += 1;
    const SideSight sight = see_side_frame(frame.view());
    if (!prev_frame_.empty()) {
        double shift_x = 0.0;
        bool vo_ok = false;
        const auto gs = side_ground_shift(prev_frame_.view(), frame.view());
        if (gs.confidence > 0.0) {
            shift_x = -gs.dx;
            vo_ok = true;
        } else if (prev_sight_.has_value()) {
            std::vector<std::pair<double, double>> prev_pts;
            for (const auto& t : prev_sight_->tiles_on(1)) prev_pts.emplace_back(t.x, t.y);
            std::vector<std::pair<double, double>> cur_pts;
            for (const auto& t : sight.tiles_on(1)) cur_pts.emplace_back(t.x, t.y);
            const int dir = has_last_walk_ ? ((last_walk_px_ >= 0.0) ? +1 : -1) : 0;
            if (const auto ts = side_tile_shift(prev_pts, cur_pts, dir); ts.has_value()) {
                shift_x = -(*ts);
                vo_ok = true;
            }
        }
        if (vo_ok) {
            state.track.moved(shift_x);
        }
        learn_speed(shift_x, vo_ok);
    }
    prev_frame_ = std::move(frame);
    prev_sight_ = sight;

    (void)state.track.observe(sight, state.steps);
    count_walked();
    bool saw_tile_this_step = false;
    for (const auto& t : state.track.tiles()) {
        if (t.last_step == state.steps) {
            saw_tile_this_step = true;
            break;
        }
    }
    if (saw_tile_this_step) {
        state.no_tile_px = 0.0;
    } else if (state.no_tile_px > kSideNoTileStopPx) {
        complete("连续走了超过 32 格未见到砍树点，按路线走完处理");
        return StepOutcome::Completed;
    }

    bool end_wait_kept = false;
    auto finish_decide = [&](StepOutcome out) {
        if (!end_wait_kept) state.end_waits = 0;
        return out;
    };

    // 0. 脚下无路
    if (!sight.road.has_value()) {
        state.no_road += 1;
        if (state.pending_turn.has_value()) {
            return finish_decide(verify_turn(false));
        }
        const auto* stop = state.track.stop_at();
        if (stop != nullptr && stop->kind != "stop") {
            const double fwd = state.track.fwd(stop->u);
            if (fwd >= -60.0 && fwd <= kSideBlindCornerPx && state.no_road <= kSideLostStop + 2) {
                const double d = stop->u - state.track.s();
                if (std::abs(d) <= 2.0 * kSideCornerTolPx) {
                    state.no_road = 0;
                    return finish_decide(do_turn(*stop));
                }
                walk_lateral(d);
                return finish_decide(StepOutcome::Continue);
            }
        }
        if (state.no_road >= kSideLostStop) {
            fail("连续 " + std::to_string(state.no_road) + " 步未识别到脚下白线，已停止");
            return finish_decide(StepOutcome::Failed);
        }
        wait(0.20);
        return finish_decide(StepOutcome::Continue);
    }
    state.no_road = 0;
    const auto& road = *sight.road;

    // 1. 镜头偏角闭环回正
    if (const auto sk = sight_skew(sight); sk.has_value() && std::abs(*sk) > kSideYawTolDeg) {
        const bool flip = state.last_skew.has_value() && ((*sk) * (*state.last_skew) < 0.0);
        state.yaw_flips = flip ? (state.yaw_flips + 1) : 0;
        state.last_skew = *sk;
        if (state.yaw_flips < kSideYawFlipGiveup) {
            (void)drag_yaw_deg((*sk) * (flip ? 0.5 : 1.0), /*damped=*/true);
            break_vo();
            return finish_decide(StepOutcome::Continue);
        }
        state.yaw_flips = 0;
        state.last_skew.reset();
    } else {
        state.last_skew.reset();
        state.yaw_flips = 0;
    }

    // 2. 转弯后验证
    if (state.pending_turn.has_value()) {
        const auto& e = road.end(state.ahead > 0 ? "right" : "left");
        const bool ok =
            (e.x.has_value() && std::abs(*e.x - kSideOx) >= kSideTurnAheadPx) || e.reason == "edge";
        return finish_decide(verify_turn(ok));
    }

    // 3. 上下偏离白线回正（注意：按 PR #1038，不设单段 60 格距离上限）
    const double road_dy = road.dy();
    const double tol =
        (state.last_rail != 0.0 && state.last_rail * road_dy < 0.0) ? kSideRailFlipTolPx : kSideRailTolPx;
    if (std::abs(road_dy) > tol) {
        step_vertical(-road_dy, 0.10, 0.45);
        break_vo();
        state.last_rail = road_dy;
        return finish_decide(StepOutcome::Continue);
    }
    state.last_rail = 0.0;

    // 4. 砍树点对准与挥斧
    const auto* stop = state.track.stop_at();
    auto* tgt = state.track.target(stop, kSideBackPx);
    if (tgt != nullptr) {
        const double d = tgt->u - state.track.s();
        if (std::abs(d) <= kSideAlignTolPx ||
            (state.align_tries >= kSideAlignTries && std::abs(d) <= kSideAlignAcceptPx) ||
            (state.stuck >= kSideStuckTries && std::abs(d) <= kSideStuckChopPx)) {
            state.align_tries = 0;
            state.stuck = 0;
            return finish_decide(chop_tile(tgt));
        }
        if (std::abs(d) <= 2.0 * kSideAlignAcceptPx) {
            state.align_tries += 1;
            if (state.align_tries > kSideAlignTries + 2) {
                tgt->chopped = true;
                state.align_tries = 0;
                return finish_decide(StepOutcome::Continue);
            }
        }
        walk_lateral(std::clamp(d, -kSideWalkCapPx, kSideWalkCapPx));
        return finish_decide(StepOutcome::Continue);
    }
    state.align_tries = 0;

    // 5. 拐角或尽头
    if (stop != nullptr) {
        const double d = stop->u - state.track.s();
        if (stop->kind == "stop") {
            const auto [reason, far] = state.track.ahead_end(sight);
            const bool goes_on =
                (reason == "edge") ||
                (far.has_value() && *far > state.track.fwd(stop->u) + kSidePassMarginPx);
            if (state.track.fwd(stop->u) <= kSideEndNearPx &&
                stop->seen >= kSideEndConfirm && !goes_on) {
                complete("走到路线尽头");
                return finish_decide(StepOutcome::Completed);
            }
            if (goes_on && state.track.fwd(stop->u) <= kSideEndNearPx) {
                walk_lateral(kSideCreepPx * static_cast<double>(state.ahead));
                return finish_decide(StepOutcome::Continue);
            }
            if (state.track.fwd(stop->u) > kSideEndNearPx - 40.0) {
                const double step_px =
                    d - (kSideEndNearPx - 60.0) * static_cast<double>(state.ahead);
                walk_lateral(std::clamp(step_px, -kSideWalkCapPx, kSideWalkCapPx));
                return finish_decide(StepOutcome::Continue);
            }
            state.end_waits += 1;
            if (state.end_waits > kSideEndWaitMax) {
                state.end_waits = 0;
                walk_lateral(kSideCreepPx * static_cast<double>(state.ahead));
                return finish_decide(StepOutcome::Continue);
            }
            end_wait_kept = true;
            wait(0.15);
            return finish_decide(StepOutcome::Continue);
        }

        const bool feet_has_kind =
            std::find(road.feet_turn.begin(), road.feet_turn.end(), stop->kind) != road.feet_turn.end();
        if (state.stuck >= kSideStuckTries && feet_has_kind &&
            std::abs(d) <= 3.0 * kSideCornerTolPx + 60.0) {
            state.stuck = 0;
            state.corner_tries = 0;
            return finish_decide(do_turn(*stop));
        }
        std::optional<double> fx;
        if (feet_has_kind) {
            if (const auto it = road.feet_x.find(stop->kind); it != road.feet_x.end()) {
                fx = it->second;
            }
        }
        if (fx.has_value() && std::abs(d) <= 3.0 * kSideCornerTolPx + 60.0) {
            const double dx = *fx - kSideOx;
            if (std::abs(dx) <= kSideCornerTolPx || state.corner_tries >= kSideCornerTries) {
                state.corner_tries = 0;
                return finish_decide(do_turn(*stop));
            }
            state.corner_tries += 1;
            walk_lateral(dx);
            return finish_decide(StepOutcome::Continue);
        }
        if (std::abs(d) <= kSideCornerTolPx) {
            if (state.corner_tries >= kSideCornerTries) {
                state.corner_tries = 0;
                return finish_decide(do_turn(*stop));
            }
            state.corner_tries += 1;
            walk_lateral(kSideCornerNudgePx * static_cast<double>(state.ahead));
            return finish_decide(StepOutcome::Continue);
        }
        const double go =
            (std::abs(d) > 2.0 * kSideCornerShortPx)
                ? (d - kSideCornerShortPx * static_cast<double>(state.ahead))
                : d;
        walk_lateral(std::clamp(go, -kSideCornerWalkCapPx, kSideCornerWalkCapPx));
        return finish_decide(StepOutcome::Continue);
    }
    state.corner_tries = 0;

    // 6. 单次看到的拐角候选：靠过去再看一眼
    SideEndRec* best_unsure = nullptr;
    double best_unsure_dist = std::numeric_limits<double>::infinity();
    for (auto& e : state.track.ends()) {
        if (!e.unsure() || e.kind == "stop" || e.looks >= kSideUnsureLooks) continue;
        const double f = state.track.fwd(e.u);
        if (f >= -150.0 && f <= kSideCruisePx + 100.0 && std::abs(f) < best_unsure_dist) {
            best_unsure_dist = std::abs(f);
            best_unsure = &e;
        }
    }
    if (best_unsure != nullptr) {
        const double d = best_unsure->u - state.track.s();
        if (std::abs(d) <= kSideCornerTolPx) {
            best_unsure->looks += 1;
            wait(0.15);
            return finish_decide(StepOutcome::Continue);
        }
        walk_lateral(std::clamp(d, -kSideWalkCapPx, kSideWalkCapPx));
        return finish_decide(StepOutcome::Continue);
    }

    // 7. 巡航推进
    const auto [reason, far] = state.track.ahead_end(sight);
    if ((reason == "hidden" || reason == "stop" || reason == "none") &&
        (!far.has_value() || *far < kSideCruisePx + 100.0)) {
        const double step_px =
            (!far.has_value() || *far < 160.0) ? kSideCreepPx : std::max(kSideCreepPx, *far - 120.0);
        walk_lateral(step_px * static_cast<double>(state.ahead));
        return finish_decide(StepOutcome::Continue);
    }
    walk_lateral(kSideCruisePx * static_cast<double>(state.ahead));
    return finish_decide(StepOutcome::Continue);
}

} // namespace side_detail

bool run_woodcut_side_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    side_detail::SideWoodRun runner(ctx, cfg);
    return runner.run();
}

} // namespace petit::nav
