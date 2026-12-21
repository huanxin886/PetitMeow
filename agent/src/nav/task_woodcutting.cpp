#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>

#include "../chop_tile_ai.hpp"
#include "../chop_viewgen_ai.hpp"
#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/task_recovery.hpp"
#include "woodcut_hold.hpp"

namespace petit {
namespace {

using Config = nav::AutoWoodcuttingConfig;
constexpr double kPi = std::numbers::pi;
constexpr int kMaxUnchangedFrames = 3;
// 低纹理土路 VO 返回 Unknown 时，只要帧已真实刷新且白线连续可跟进，允许按白线位移与有界步数兜底 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr int kMaxOfftrackReacquireSteps = 5;
constexpr int kMaxGuideBackSteps = 5;
constexpr int kTurnHintDecayFrames = 10;
constexpr double kPivotExitDeg = 18.0;

enum class HarvestOutcome {
    Done,
    SkippedStation,
    Fatal,
};

class WoodRun {
public:
    WoodRun(TaskContext& c, const Config& config)
        : ctx(c),
          cfg(config),
          joy(*c.touch, *c.mapper, *c.clock),
          safe(c.mapper->safe_rect()),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          scale(safe.h / 720.0),
          deadline(now() + 60.0 * cfg.effective_max_total_minutes()),
          station_deadline(now() + cfg.nav_timeout_per_tree_s) {
        joy.set_external_stop_probe([this] { return stopped(); });
    }

    bool run() {
        if (cfg.route_style == "orchard_select") {
            return nav::run_woodcut_orchard_route(ctx, cfg);
        }
        if (cfg.route_style == "low_angle_backward") {
            return run_low_angle_backward();
        }
        if (cfg.route_style == "white_line" && cfg.line_walk == "side") {
            return nav::run_woodcut_side_route(ctx, cfg);
        }
        const bool want_ai_line = (cfg.line_detector == "ai");
        inland_ai = (want_ai_line && ctx.coastal_ai != nullptr)
                        ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
                        : nullptr;
        chop_tile_ai_.reset();
        tile_tracker_.reset();
        if (want_ai_line && ctx.resolver != nullptr) {
            std::vector<std::string> tile_warnings;
            std::string tile_file;
            const int threads = (ctx.coastal_ai != nullptr)
                                    ? std::max(1, ctx.coastal_ai->load_report().inference.single_model_threads())
                                    : 1;
            if (chop_tile_ai_.load_from_resolver(*ctx.resolver, "auto", threads, &tile_warnings, &tile_file)) {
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
        const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
        if (live_runtime && !stopped()) {
            (void)lock_top_down_pitch(ctx, joy, 5);
            if (!stopped()) {
                detail::emit_info(ctx, "白线砍树：开局已自动压至俯视角");
                wait(0.15);
            }
            Image startup_frame = capture();
            if (!startup_frame.empty() && !ensure_axe_equipped(startup_frame)) {
                return fail("自动切换「镐斧」失败，请确认工具栏中包含镐斧后重试");
            }
        }
        Image previous;
        int unchanged = 0;
        int low_texture_steps = 0;
        int lost = 0;
        int still = 0;
        int clear_steps = 0;
        int steps_since_harvest = 0;
        int offtrack_steps = 0;
        int guide_back_steps = 0;
        int turn_hint_sign = 0;
        int turn_hint_decay = 0;
        bool pivot_turn_active = false;
        double still_since = 0.0;
        double total_turn = 0.0;
        bool leaving = false;
        bool moved = false;
        bool startup_aligned = false;
        bool startup_flipped_180 = false;
        bool has_prev_route = false;
        Point prev_nearest{};
        double prev_heading = heading;
        int trip_steps = 0;
        int last_tree_step = 0; // 上次成功砍倒树木时的步数；连续无树步数预算从此处重新起算（PR #829）。
        double last_auto_jump_s = -1e9;
        const int eff_max_trees = cfg.effective_max_trees();
        const int eff_max_steps = cfg.effective_max_steps();
        const int step_budget_no_tree =
            cfg.max_steps_without_tree > 0 ? std::max(1, cfg.max_steps_without_tree) : 0;
        enum class StepStopKind { None, MaxSteps, NoTreeBudget };
        auto advance_and_check_steps = [&]() -> StepStopKind {
            ++trip_steps;
            if (eff_max_steps > 0 && trip_steps >= eff_max_steps) {
                return StepStopKind::MaxSteps;
            }
            if (step_budget_no_tree > 0 && (trip_steps - last_tree_step) >= step_budget_no_tree) {
                return StepStopKind::NoTreeBudget;
            }
            return StepStopKind::None;
        };
        auto finish_step_stop = [&](StepStopKind kind) -> bool {
            joy.release_all();
            if (kind == StepStopKind::MaxSteps) {
                return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
            }
            return fail("连续 " + std::to_string(step_budget_no_tree) +
                        " 步没有砍到树，自动砍树停止（共完成 " + std::to_string(done) +
                        " 处砍树点）。请检查角色是否走偏了路线，或路线是否首尾相连成环。");
        };

        while (!stopped()) {
            if (now() >= station_deadline) {
                return fail("寻找下一站超时，已停止移动");
            }
            Image frame = capture();
            if (frame.empty()) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("截图失败或显示区域已改变");
            }
            if (cfg.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
                JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) {
                (void)joy.tap_slot("jump_button", 0.04);
                last_auto_jump_s = now();
            }
            if (const auto nr = net_guard_.check_throttled(
                    ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                !nr.ok_to_continue()) {
                return false;
            } else if (nr.recovered()) {
                previous = {};
                unchanged = 0;
                lost = 0;
                still = 0;
                continue;
            }
            bool pending_low_texture_verify = false;
            bool step_progressed = false;
            if (!previous.empty()) {
                const auto motion = route_motion_detail(previous.view(), frame.view());
                if (!motion.frame_changed) {
                    // 缓存/静止帧：保持移动前帧作为基准，不重复推杆。
                    still = 0;
                    if (++unchanged >= kMaxUnchangedFrames) {
                        const auto nr = net_guard_.check_and_recover(
                            ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                        if (!nr.ok_to_continue()) {
                            return false;
                        }
                        if (nr.recovered()) {
                            previous = {};
                            unchanged = 0;
                            lost = 0;
                            still = 0;
                            continue;
                        }
                        return fail("移动后无法确认画面更新，已停止推杆");
                    }
                    wait(0.12);
                    continue;
                }
                unchanged = 0;
                if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
                    // 画面已变但低纹理土路 VO 不可信：先观察白线连续性，再决定是否按白线兜底续走 ([H-05])。
                    still = 0;
                    pending_low_texture_verify = true;
                } else if (motion.status == RouteMotionStatus::NoProgress) {
                    low_texture_steps = 0;
                    if (++still == 1) still_since = now();
                    if (still == 2) {
                        // 连续两次无进展时先主动释放摇杆重置触点，防止虚拟摇杆漂移卡死。
                        joy.release_all();
                        wait(0.10);
                    }
                    if (still >= 3 && now() - still_since >= 2.5) {
                        return fail("连续移动后确认受阻");
                    }
                    previous = {};
                } else {
                    still = 0;
                    low_texture_steps = 0;
                    step_progressed = true;
                    previous = {};
                }
            }

            Image recovery_wl;
            BehindRevealPick behind_reveal{};
            bool tile_ahead = false;
            bool has_opposite_pair = false;
            auto route = observe(frame.view(),
                                 leaving,
                                 &recovery_wl,
                                 /*include_tiles=*/!leaving,
                                 &behind_reveal,
                                 &tile_ahead,
                                 &has_opposite_pair);
            // 起步阶段（尚未锁定前进方向）：若默认朝上(-PI/2)未检出有效前进白线或偏角>=45°，
            // 扫描四个正交方向并按前方扇区白线像素量择优（防止站在路端时误选极短残段），
            // 再按上游 LineRouteNavigator.startup 旋转镜头让主白线朝屏幕上方(-PI/2)延伸。
            const bool need_startup_probe =
                !moved && live_runtime && !startup_aligned &&
                (route.status == RouteStatus::Lost || route.status == RouteStatus::End ||
                 (route.status == RouteStatus::Follow &&
                  std::abs(std::remainder(route.heading - (-kPi * 0.5), 2.0 * kPi)) >= 0.78));
            if (need_startup_probe) {
                startup_aligned = true;
                constexpr double kStartHeadings[4] = {-kPi * 0.5, kPi, 0.0, kPi * 0.5};
                const Image& wl_probe =
                    recovery_wl.empty()
                        ? extract_soil_sandwich_white_line(frame.view(), {}, ctx.mapper)
                        : recovery_wl;
                auto count_forward_wl = [&](double dir_rad, const Point& origin) -> int {
                    if (wl_probe.empty()) return 0;
                    const int step = std::max(2, static_cast<int>(std::lround(3.0 * scale)));
                    const double r_min = 18.0 * scale;
                    const double r_max = 320.0 * scale;
                    const int w = wl_probe.width();
                    const int h = wl_probe.height();
                    const int x0 = std::max(0, static_cast<int>(origin.x - r_max));
                    const int x1 = std::min(w - 1, static_cast<int>(origin.x + r_max));
                    const int y0 = std::max(0, static_cast<int>(origin.y - r_max));
                    const int y1 = std::min(h - 1, static_cast<int>(origin.y + r_max));
                    const ImageView v = wl_probe.view();
                    int hits = 0;
                    for (int py = y0; py <= y1; py += step) {
                        const uint8_t* row = v.row(py);
                        for (int px = x0; px <= x1; px += step) {
                            if (row[px] == 0) continue;
                            const double dx = static_cast<double>(px) - origin.x;
                            const double dy = static_cast<double>(py) - origin.y;
                            const double dist = std::hypot(dx, dy);
                            if (dist < r_min || dist > r_max) continue;
                            if (std::abs(std::remainder(std::atan2(dy, dx) - dir_rad, 2.0 * kPi)) <= 0.65) {
                                ++hits;
                            }
                        }
                    }
                    return hits;
                };
                const double saved_heading = heading;
                bool found_alt = false;
                double best_h = saved_heading;
                int best_score = -1;
                for (double cand_h : kStartHeadings) {
                    heading = cand_h;
                    Image cand_wl;
                    BehindRevealPick cand_behind{};
                    auto cand_route = observe(frame.view(), false, &cand_wl, /*include_tiles=*/false, &cand_behind);
                    if (cand_route.status == RouteStatus::Follow) {
                        const int score = count_forward_wl(cand_route.heading, cand_route.feet);
                        if (!found_alt || score > best_score) {
                            found_alt = true;
                            best_score = score;
                            best_h = cand_route.heading;
                        }
                    }
                }
                heading = saved_heading;
                if (found_alt) {
                    const double yaw_deg =
                        std::remainder(best_h - (-kPi * 0.5), 2.0 * kPi) * (180.0 / kPi);
                    if (std::abs(yaw_deg) >= 25.0) {
                        const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
                        const double total_dx = yaw_deg / deg_per_px;
                        const int chunks = std::clamp(
                            static_cast<int>(std::ceil(std::abs(total_dx) / 140.0)), 2, 6);
                        const double chunk_dx = total_dx / static_cast<double>(chunks);
                        joy.release_all(TouchReleaseReason::SharpTurn);
                        for (int ci = 0; ci < chunks && !stopped(); ++ci) {
                            (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.018, /*resume_move=*/false);
                            wait(0.05);
                        }
                        detail::emit_info(
                            ctx, "白线砍树：起步检测到主白线偏角 " +
                                     std::to_string(static_cast<int>(std::lround(yaw_deg))) +
                                     "°，已转镜将白线对齐至屏幕上方");
                        heading = -kPi * 0.5;
                        previous = {};
                        lost = 0;
                        wait(0.18);
                        continue;
                    }
                }
            }
            if (route.status != RouteStatus::Follow &&
                !(route.status == RouteStatus::End && route.station_side && !leaving)) {
                still = 0;
                // 拐弯冲出草地、砍树偏移或起步微偏白线（对齐上游 PR #777 起步回线）时，
                // 优先尝试有界脱线重获与宽窗回线，避免起步偏半步或直角弯过早判死路。
                const bool allow_startup_reacquire = (!moved && live_runtime);
                if ((moved || allow_startup_reacquire) && !route.station_side &&
                    (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
                    if (offtrack_steps < kMaxOfftrackReacquireSteps) {
                        const Image& wl_mask =
                            recovery_wl.empty()
                                ? extract_soil_sandwich_white_line(frame.view(), {}, ctx.mapper)
                                : recovery_wl;
                        if (const auto reacq = check_offtrack_reacquire(
                                wl_mask.view(), route.feet, scale, heading, turn_hint_sign, ctx.mapper);
                            reacq.has_value() && reacq->found &&
                            (allow_startup_reacquire ||
                             std::abs(std::remainder(reacq->angle - heading, 2.0 * kPi)) <= 2.35)) {
                            ++offtrack_steps;
                            lost = 0;
                            if (reacq->side_sign != 0) {
                                turn_hint_sign = reacq->side_sign;
                                turn_hint_decay = kTurnHintDecayFrames;
                            }
                            if (stopped() || !joy.step_move(reacq->angle, 0.72, 0.16, true)) {
                                if (custom_deadline_reached()) {
                                    joy.release_all();
                                    return complete("已达自定义最长时长");
                                }
                                return fail("脱线重获触控未完成");
                            }
                            if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
                                return finish_step_stop(stop_kind);
                            }
                            wait(0.10);
                            previous = std::move(frame);
                            continue;
                        }
                    }
                    if (guide_back_steps < kMaxGuideBackSteps) {
                        if (const auto gb = guide_back_to_line(
                                frame.view(),
                                *ctx.mapper,
                                route,
                                heading,
                                "white_line",
                                {},
                                server_minute(),
                                cfg.sunrise,
                                cfg.sunset,
                                recovery_wl.empty() ? ImageView{} : recovery_wl.view());
                            gb.has_value() && gb->found &&
                            (allow_startup_reacquire ||
                             std::abs(std::remainder(gb->angle - heading, 2.0 * kPi)) <= 2.35)) {
                            ++guide_back_steps;
                            lost = 0;
                            if (stopped() || !route_step(ctx, joy, gb->synthetic)) {
                                if (custom_deadline_reached()) {
                                    joy.release_all();
                                    return complete("已达自定义最长时长");
                                }
                                return fail("回线引导触控未完成");
                            }
                            if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
                                return finish_step_stop(stop_kind);
                            }
                            wait(0.10);
                            previous = std::move(frame);
                            continue;
                        }
                    }
                }
                if (++lost < 3) {
                    wait(0.14);
                    continue;
                }
                if (const auto nr = net_guard_.check_and_recover(
                        ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                    !nr.ok_to_continue()) {
                    return false;
                } else if (nr.recovered()) {
                    previous = {};
                    unchanged = 0;
                    lost = 0;
                    still = 0;
                    continue;
                }
                if (route.status == RouteStatus::End && done == 0 && live_runtime && !startup_flipped_180) {
                    const double saved_heading = heading;
                    heading = std::remainder(saved_heading + kPi, 2.0 * kPi);
                    Image back_wl;
                    BehindRevealPick back_behind{};
                    const auto back_route = observe(frame.view(), false, &back_wl, /*include_tiles=*/false, &back_behind);
                    heading = saved_heading;
                    if (back_route.status == RouteStatus::Follow) {
                        startup_flipped_180 = true;
                        const double yaw_deg =
                            std::remainder(back_route.heading - (-kPi * 0.5), 2.0 * kPi) * (180.0 / kPi);
                        const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
                        const double total_dx = (std::abs(yaw_deg) >= 25.0 ? yaw_deg : 180.0) / deg_per_px;
                        const int chunks = std::clamp(
                            static_cast<int>(std::ceil(std::abs(total_dx) / 140.0)), 2, 6);
                        const double chunk_dx = total_dx / static_cast<double>(chunks);
                        joy.release_all(TouchReleaseReason::SharpTurn);
                        for (int ci = 0; ci < chunks && !stopped(); ++ci) {
                            (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.018, /*resume_move=*/false);
                            wait(0.05);
                        }
                        detail::emit_info(ctx, "白线砍树：起点朝向死路，已自动掉头 180° 对齐身后白线");
                        heading = -kPi * 0.5;
                        previous = {};
                        lost = 0;
                        wait(0.18);
                        continue;
                    }
                }
                if (route.status == RouteStatus::End && moved) {
                    return done > 0 ? complete("已到开放路线尽头")
                                    : fail("已到尽头，未确认任何砍树站点");
                }
                return fail(route.status == RouteStatus::Ambiguous
                                ? "白线分叉或两侧站点有歧义"
                                : "无法确认脚下白线，请站在单宽土路起点并对准前方");
            }
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;

            if (pending_low_texture_verify) {
                const bool route_progressed =
                    route.station_side != 0 ||
                    (has_prev_route &&
                     (std::hypot(route.nearest.x - prev_nearest.x, route.nearest.y - prev_nearest.y) >= 2.0 * scale ||
                      std::abs(std::remainder(route.heading - prev_heading, 2.0 * kPi)) >= 0.03));
                if (route_progressed) {
                    low_texture_steps = 0;
                    step_progressed = true;
                } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
                    return fail("低纹理路段连续移动未确认进展，已停止推杆");
                }
                previous = {};
            }

            // 弯向记忆（TURN_HINT）与转正退出门限：为直角弯脱线重获提供优先弯向。
            if (route.status == RouteStatus::Follow) {
                const double turn_rad = std::remainder(route.angle - heading, 2.0 * kPi);
                const double turn_deg = std::abs(turn_rad) * (180.0 / kPi);
                if (route.bend || turn_deg >= 32.0) {
                    turn_hint_sign = (turn_rad >= 0.0) ? 1 : -1;
                    turn_hint_decay = kTurnHintDecayFrames;
                    pivot_turn_active = true;
                } else if (pivot_turn_active && turn_deg <= kPivotExitDeg) {
                    pivot_turn_active = false;
                } else if (turn_hint_decay > 0 && --turn_hint_decay == 0) {
                    turn_hint_sign = 0;
                }
            }

            if (leaving) {
                // 每次采收后必须真实推进至少 2 步并重新经过普通白线，防止静止/抖动帧或离站跳过 tile 推理时过早解除冷却导致同站复砍。
                if (route.station_side ||
                    std::hypot(route.nearest.x - route.feet.x, route.nearest.y - route.feet.y) > 22.0 * scale) {
                    clear_steps = 0;
                } else if (steps_since_harvest >= 2 && step_progressed && ++clear_steps >= 2) {
                    leaving = false;
                    chopped_row_side_mask_ = 0;
                }
            }

            // #762 密集树冠下身后晚露点位短距回退补砍（单次有界 <= 1.50s，且须远离刚砍站点 >= 6 步避免倒退复砍死循环）。
            if (behind_reveal.found && !route.station_side && !leaving && moved &&
                !backtrack_used_ && steps_since_last_harvest_ >= 6) {
                backtrack_used_ = true;
                const double back_angle = std::remainder(heading + kPi, 2.0 * kPi);
                const double back_s = std::clamp(
                    behind_reveal.back_dist_720 / 220.0, 0.22, ChopTileThresholds::kBehindRevealMaxBackS);
                if (!stopped() && joy.step_move(back_angle, 0.72, back_s, true)) {
                    joy.release_all();
                    wait(0.12);
                    previous = {};
                    continue;
                }
            }
            if (route.station_side && !leaving) {
                still = 0;
                low_texture_steps = 0;
                const int side_bit = (route.station_side < 0) ? 1 : 2;
                const HarvestOutcome outcome = harvest(route, frame);
                if (outcome == HarvestOutcome::Fatal) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return false;
                }
                if (outcome == HarvestOutcome::Done) {
                    ++done;
                    chopped_row_side_mask_ |= side_bit;
                    last_tree_step = trip_steps;
                    detail::emit_woodcutting_progress(ctx, done, "confirmed");
                    detail::emit_info(ctx, "站点命中已确认，本次完成 " + std::to_string(done) + " 棵");
                    if (eff_max_trees > 0 && done >= eff_max_trees) {
                        return complete(cfg.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限");
                    }
                    if (route.status == RouteStatus::End && (!has_opposite_pair || chopped_row_side_mask_ == 3)) {
                        return complete("已完成开放路线末站");
                    }
                } else if (route.status == RouteStatus::End) {
                    return done > 0 ? complete("已到开放路线尽头")
                                    : fail("已到尽头，未确认任何砍树站点");
                }
                station_deadline = now() + cfg.nav_timeout_per_tree_s;
                // 双侧对称沙土站点（左右同行两棵树）：砍完一侧后留在同行并屏蔽已砍侧，直接砍对侧树，不再跳过对侧。
                if (outcome == HarvestOutcome::Done && has_opposite_pair && chopped_row_side_mask_ != 3) {
                    leaving = false;
                } else {
                    leaving = true;
                    chopped_row_side_mask_ = 0;
                }
                clear_steps = 0;
                steps_since_harvest = 0;
                steps_since_last_harvest_ = 0;
                pivot_turn_active = false;
                has_prev_route = false;
                previous = {};
                continue;
            }

            // 拐角转镜对齐（对齐上游 PR #1047 LineRouteNavigator._advance_corner 灵敏度自适应闭环转向）：
            // 当白线航向偏离屏幕上方(-PI/2) >= 66° 时，使用闭环四分之一转镜 + 180° 过冲防回绕检查，
            // 避免高鼠标/触控灵敏度下开环大拖拽过冲成 180° 调头。
            if (live_runtime && moved && route.status == RouteStatus::Follow && !route.station_side) {
                const double off_up_rad = std::remainder(route.heading - (-kPi * 0.5), 2.0 * kPi);
                if (std::abs(off_up_rad) >= 1.15) {
                    const int k = (off_up_rad >= 0.0) ? +1 : -1;
                    auto skew_fn = [this](const ImageView& f) {
                        return estimate_route_yaw_deg(f, ctx.mapper);
                    };
                    joy.release_all(TouchReleaseReason::SharpTurn);
                    const auto turned_skew = turn_quarter_closed_loop(ctx, joy, k, yaw_cal_, skew_fn);
                    Image after_turn = capture();
                    if (!after_turn.empty()) {
                        const Image wl_after = extract_soil_sandwich_white_line(
                            after_turn.view(), {}, ctx.mapper);
                        if (!wl_after.empty()) {
                            const Point feet = route.feet;
                            const ImageView wlv = wl_after.view();
                            auto max_extent_along = [&](double dir_x, double dir_y) -> double {
                                double best = 0.0;
                                for (double r = 20.0 * scale; r <= 240.0 * scale; r += 6.0 * scale) {
                                    int hits = 0;
                                    for (double off = -18.0 * scale; off <= 18.0 * scale; off += 6.0 * scale) {
                                        const int px = static_cast<int>(std::lround(feet.x + dir_x * r - dir_y * off));
                                        const int py = static_cast<int>(std::lround(feet.y + dir_y * r + dir_x * off));
                                        if (px >= 0 && px < wlv.width() && py >= 0 && py < wlv.height() &&
                                            wlv.row(py)[px] != 0) {
                                            ++hits;
                                        }
                                    }
                                    if (hits >= 2) best = r / scale;
                                }
                                return best;
                            };
                            const double ahead_px = max_extent_along(0.0, -1.0);
                            const double behind_px = max_extent_along(0.0, 1.0);
                            const double left_px = max_extent_along(-1.0, 0.0);
                            const double right_px = max_extent_along(1.0, 0.0);
                            const bool opposite_branch = (k > 0 ? left_px : right_px) >= 55.0;
                            const bool expected_back_branch = (k > 0 ? right_px : left_px) >= 55.0;
                            if (looks_like_corner_180_overshoot(
                                    ahead_px, behind_px, opposite_branch, expected_back_branch, k)) {
                                detail::emit_warn(
                                    ctx, "白线砍树：检测到拐角疑似 180° 过冲，重置转向灵敏度并反向纠偏 90°");
                                yaw_cal_.reset();
                                (void)turn_quarter_closed_loop(ctx, joy, -k, yaw_cal_, skew_fn);
                            }
                        }
                    }
                    detail::emit_info(
                        ctx, "白线砍树：拐角闭环转镜 90°（残余偏角=" +
                                 (turned_skew.has_value()
                                      ? std::to_string(static_cast<int>(std::lround(*turned_skew))) + "°"
                                      : std::string("未知")) +
                                 "），重新对齐白线朝屏幕上方");
                    heading = -kPi * 0.5;
                    pivot_turn_active = false;
                    has_prev_route = false;
                    previous = {};
                    wait(0.18);
                    continue;
                }
            }

            total_turn += std::remainder(route.heading - heading, 2.0 * kPi);
            if (std::abs(total_turn) > 1.96 * kPi) {
                return fail("路线疑似成环，防止重复采集");
            }
            LineObservation step_route = route;
            if (pivot_turn_active || tile_ahead) {
                // 转正退出门限（<= 18°）达成前或前方接近沙土砍树点时保持小步稳进，避免冲出窄路或跨过砍树点。
                step_route.bend = true;
            }
            if (stopped() || !route_step(ctx, joy, step_route)) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("移动触控未完成");
            }
            if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
                return finish_step_stop(stop_kind);
            }
            if (leaving) {
                ++steps_since_harvest;
            }
            if (steps_since_last_harvest_ < 100) {
                ++steps_since_last_harvest_;
            }
            if (steps_since_last_harvest_ >= 6) {
                backtrack_used_ = false;
            }
            // 修复 [H-05]：推杆结束后补齐 >= 0.10s 画面结算等待，避免紧贴抬指截到移动前缓存帧。
            wait(0.10);
            prev_nearest = route.nearest;
            prev_heading = route.heading;
            has_prev_route = true;
            heading = route.heading;
            moved = true;
            previous = std::move(frame);
        }
        if (custom_deadline_reached()) {
            joy.release_all();
            return complete("已达自定义最长时长");
        }
        return fail("运行时间已到");
    }

private:
    double now() const { return ctx.clock->now_s(); }
    bool stopped() const {
        return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
               ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
    }
    bool custom_deadline_reached() const {
        return cfg.custom_stop && !ctx.should_stop() && now() >= deadline &&
               ctx.mapper->safe_rect() == safe && ctx.mapper->frame_width() == width &&
               ctx.mapper->frame_height() == height;
    }
    bool fail(std::string_view what) {
        if (!ctx.should_stop() && !custom_deadline_reached()) {
            detail::emit_err(ctx, "白线砍树：" + std::string(what));
        }
        return false;
    }
    bool complete(const std::string& reason) {
        if (ctx.should_stop()) return false;
        detail::emit_ok(ctx, "白线砍树：" + reason + "，完成 " + std::to_string(done) + " 棵");
        return true;
    }
    void wait(double duration) {
        for (double left = duration; left > 1e-5 && !stopped(); left -= 0.05) {
            ctx.clock->sleep_s(std::min(0.05, left));
        }
    }
    Image capture() {
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }
    int server_minute() const {
        return cfg.now_epoch_sec_override > 0
                   ? static_cast<int>(((cfg.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                   : -1;
    }
    LineObservation observe(const ImageView& frame,
                            bool returning = false,
                            Image* out_recovery_wl = nullptr,
                            bool include_tiles = true,
                            BehindRevealPick* out_behind_reveal = nullptr,
                            bool* out_tile_ahead = nullptr,
                            bool* out_has_opposite_pair = nullptr) {
        if (out_tile_ahead != nullptr) *out_tile_ahead = false;
        if (out_has_opposite_pair != nullptr) *out_has_opposite_pair = false;
        const int minute = server_minute();
        std::optional<ChopTileSegResult> tile_seg;
        // 非找树控制帧（如离开刚砍站点/回线重居中）跳过 chop_tile_seg 推理以降低 CPU 耗时（对齐上游 #777）。
        if (include_tiles && !returning && chop_tile_ai_.ready()) {
            tile_seg = chop_tile_ai_.segment(
                frame, frame.width(), frame.height(),
                ChopTileSegmenterAI::kDefaultTileThr,
                ChopTileSegmenterAI::kDefaultSoilThr,
                /*mask_hud_and_player=*/true,
                ctx.mapper,
                ChopTileSegmenterAI::kDefaultGrowThr);
        }
        const bool use_ai_tiles = tile_seg.has_value() && !tile_seg->tile_mask.empty();

        LineObservation obs{};
        bool observed = false;
        if (inland_ai != nullptr) {
            if (auto seg = inland_ai->segment(frame, frame.width(), frame.height());
                seg.has_value() && !seg->white_line_mask.empty()) {
                obs = observe_route(frame,
                                    *ctx.mapper,
                                    heading,
                                    "white_line",
                                    {},
                                    minute,
                                    cfg.sunrise,
                                    cfg.sunset,
                                    /*wood_stations=*/include_tiles && !use_ai_tiles,
                                    returning,
                                    seg->white_line_mask.view(),
                                    seg->water_mask_small.view(),
                                    seg->soil_mask.view(),
                                    /*prefer_neural_white_line=*/true);
                if (obs.status == RouteStatus::Lost) {
                    const auto fallback_obs = observe_route(frame,
                                                            *ctx.mapper,
                                                            heading,
                                                            "white_line",
                                                            {},
                                                            minute,
                                                            cfg.sunrise,
                                                            cfg.sunset,
                                                            /*wood_stations=*/include_tiles && !use_ai_tiles,
                                                            returning,
                                                            seg->white_line_mask.view(),
                                                            seg->water_mask_small.view(),
                                                            seg->soil_mask.view(),
                                                            /*prefer_neural_white_line=*/false);
                    if (fallback_obs.status == RouteStatus::Follow || fallback_obs.status == RouteStatus::End) {
                        obs = fallback_obs;
                    }
                }
                if (out_recovery_wl != nullptr &&
                    (obs.status == RouteStatus::Lost || obs.status == RouteStatus::End)) {
                    *out_recovery_wl = fuse_inland_white_line_mask(frame,
                                                                   seg->white_line_mask.view(),
                                                                   seg->water_mask_small.view(),
                                                                   ctx.mapper,
                                                                   /*include_soil_sandwich=*/true,
                                                                   seg->soil_mask.view());
                }
                observed = true;
            }
        }
        if (!observed) {
            obs = observe_route(frame,
                                *ctx.mapper,
                                heading,
                                "white_line",
                                {},
                                minute,
                                cfg.sunrise,
                                cfg.sunset,
                                /*wood_stations=*/include_tiles && !use_ai_tiles,
                                returning);
        }

        if (use_ai_tiles && include_tiles && !returning &&
            (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
            const auto fresh = extract_chop_tile_candidates(
                tile_seg->tile_mask.view(), obs.feet, obs.heading, scale, /*using_ai=*/true);
            auto trusted = tile_tracker_.update_and_filter(
                fresh, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
            if (chopped_row_side_mask_ != 0) {
                trusted.erase(std::remove_if(trusted.begin(),
                                             trusted.end(),
                                             [&](const ChopTileCandidate& t) {
                                                 if (std::abs(t.along_720) > 62.0) return false;
                                                 const int bit = (t.side < 0) ? 1 : (t.side > 0 ? 2 : 0);
                                                 return (chopped_row_side_mask_ & bit) != 0;
                                             }),
                              trusted.end());
            }
            constexpr double kReadyAlongTol720 = 54.0;
            const auto pick = pick_trusted_chop_station(
                trusted, kReadyAlongTol720, /*allow_opposite_pair=*/true);
            if (pick.ambiguous) {
                obs.status = RouteStatus::Ambiguous;
                obs.station_side = 0;
                obs.station = {};
            } else if (pick.found) {
                obs.station_side = pick.side;
                obs.station = pick.station;
                if (out_has_opposite_pair != nullptr) {
                    *out_has_opposite_pair = pick.has_opposite_pair;
                }
            } else {
                if (out_tile_ahead != nullptr) {
                    for (const auto& t : trusted) {
                        if (t.along_720 > kReadyAlongTol720 && t.along_720 <= 135.0) {
                            *out_tile_ahead = true;
                            break;
                        }
                    }
                }
                if (out_behind_reveal != nullptr) {
                    const bool recently_chopped = (steps_since_last_harvest_ < 8);
                    *out_behind_reveal = pick_behind_reveal_station(trusted, recently_chopped);
                }
            }
        }
        return obs;
    }
    bool capture_settled(Image& frame, double delay, bool require_change) {
        wait(delay);
        if (stopped()) return false;
        if (!require_change) {
            auto next = capture();
            if (next.empty()) return false;
            frame = std::move(next);
            return true;
        }
        for (int i = 0; i < 3 && !stopped(); ++i) {
            auto next = capture();
            if (next.empty()) return false;
            if (route_frame_changed(frame.view(), next.view())) {
                frame = std::move(next);
                return true;
            }
            wait(0.10);
        }
        return false;
    }
    bool has_pickup_pill(const ImageView& frame) {
        if (!ctx.ocr || stopped()) return false;
        for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx.mapper)) {
            if (stopped()) return false;
            const auto hits = detail::ocr_roi(ctx, frame, box);
            if (nav::is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) {
                return true;
            }
        }
        return false;
    }

    std::optional<nav::TrunkCandidate> trunk(const ImageView& f,
                                             const LineObservation& r,
                                             bool close) {
        const double factor = close ? 1.40 : 2.0;
        const double x = r.feet.x + (r.station.x - r.feet.x) * factor;
        const double y = r.feet.y + (r.station.y - r.feet.y) * factor;
        const Rect box{
            static_cast<int>(x - 78.0 * scale),
            static_cast<int>(y - 230.0 * scale),
            static_cast<int>(156.0 * scale),
            static_cast<int>(289.0 * scale),
        };
        const auto t = nav::detect_3d_tree_trunk(f, box, false);
        if (!t || std::abs(t->base_y - y) > 65.0 * scale || t->height < 36.0 * scale ||
            t->width > 88.0 * scale || t->height < t->width * 1.3) {
            return std::nullopt;
        }
        const double dx = t->cx - r.feet.x;
        const double dy = t->base_y - r.feet.y;
        if (dx * (r.station.x - r.feet.x) + dy * (r.station.y - r.feet.y) <= 0.0 ||
            std::hypot(dx, dy) > (close ? 155.0 : 222.0) * scale) {
            return std::nullopt;
        }
        return t;
    }

    bool interact(Image& frame, bool shake) {
        if (!ctx.ocr) return !stopped();
        bool retried_first_pickup = false;
        int holds = 0;
        const int max_taps = shake ? 1 : 4;
        for (int i = 0; i < max_taps && !stopped(); ++i) {
            bool clicked = false;
            for (const Rect& box :
                 PickupDetector::detect_dark_interact_pills(frame.view(), *ctx.mapper)) {
                if (stopped()) return false;
                const auto hits = detail::ocr_roi(ctx, frame.view(), box);
                if (!nav::is_woodcut_interact_pill_allowed(hits, shake)) {
                    continue;
                }
                // 小胶囊消失可能不触发全屏大面积差异，点击后按定时结算重新抓帧继续校验，防止假报错中断。
                if (stopped() || !joy.tap_action(box.center(), 0.05, false) ||
                    !capture_settled(frame, 0.30, /*require_change=*/false)) {
                    return false;
                }
                ++holds;
                clicked = true;
                break;
            }
            if (!clicked) {
                // #1113：砍树收刀后掉落物可能延迟出现，首次未见「拾取」胶囊时等待 0.12s 复抓一次再判；
                // 若仍未确认「拾取」提示（如附近存在友邻导致交互为对话或无掉落），不按交互直接跳过。
                if (!shake && holds == 0 && !retried_first_pickup) {
                    retried_first_pickup = true;
                    if (!capture_settled(frame, nav::kWoodcutPickupRetryWaitS, /*require_change=*/false)) {
                        return false;
                    }
                    --i;
                    continue;
                }
                if (!shake && holds == 0) {
                    detail::emit_info(ctx, "砍树后未确认拾取提示（可能附近存在友邻或无掉落），跳过交互继续巡逻");
                }
                break;
            }
        }
        return !stopped();
    }

    bool ensure_axe_equipped(Image& frame) {
        if (frame.empty() || stopped()) return false;
        if (route_axe_ready(ctx, frame.view())) return true;
        if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
            return false;
        }
        // 非实机单元测试（无 resolver/coastal_ai）不自动点工具轮，保持原报错路径以免破坏既有单测。
        const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
        if (!live_runtime) {
            return false;
        }

        // #1063/#1052：移动停步瞬间可能出现斧头图标瞬时模糊/遮挡；先放开摇杆并复查 2 次确认真未持斧，
        // 避免误展开工具轮切换斧头或原地挥空偏移。
        joy.release_all(TouchReleaseReason::Interact);
        for (int recheck = 0; recheck < nav::kWoodcutAxeConfirmRechecks && !stopped(); ++recheck) {
            wait(nav::kWoodcutAxeConfirmDelayS);
            if (stopped()) return false;
            Image settled = capture();
            if (!settled.empty()) {
                frame = std::move(settled);
                if (route_axe_ready(ctx, frame.view())) {
                    return true;
                }
            }
        }

        // 复用移动端长按右侧工具切换圆钮 (1165,360) 展开微弧工具栏，再通过 OCR 或兜底坐标切换「镐斧」。
        constexpr double kExpandDiffThreshold = 18.0;
        constexpr int kMaxAttempts = 2;
        const Point wheel = ctx.mapper->point("tool_wheel");
        const Rect panel_roi = ctx.mapper->map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0});
        const Rect bar_roi = ctx.mapper->map_roi({Anchor::TopRight, -400.0, 10.0, 310.0, 630.0});
        const Point fallback_axe = ctx.mapper->map_point({Anchor::TopRight, -260.0, 288.0});

        Image before_gray = to_gray8(frame.view().subview(panel_roi));
        detail::emit_info(ctx, "白线砍树：当前未手持斧头，正在长按右侧工具钮展开工具栏自动切换「镐斧」……");

        for (int attempt = 1; attempt <= kMaxAttempts && !stopped(); ++attempt) {
            if (attempt > 1) {
                Image bc = capture();
                if (!bc.empty()) {
                    if (route_axe_ready(ctx, bc.view())) {
                        frame = std::move(bc);
                        return true;
                    }
                    before_gray = to_gray8(bc.view().subview(panel_roi));
                }
            }
            (void)detail::hold_click_action(ctx, wheel, 0.65);
            wait(0.45);
            if (stopped()) return false;

            Image wc = capture();
            if (wc.empty()) continue;
            if (route_axe_ready(ctx, wc.view())) {
                frame = std::move(wc);
                return true;
            }

            Point axe_pt = fallback_axe;
            bool ocr_found = false;
            if (ctx.ocr != nullptr) {
                if (auto hit = detail::find_ocr_roi(ctx, wc.view(), bar_roi, {"镐斧", "鎬斧", "斧头", "斧頭"});
                    hit.has_value()) {
                    axe_pt = hit->box.center();
                    ocr_found = true;
                } else if (auto hit2 = detail::find_ocr_roi(ctx, wc.view(), bar_roi, {"斧"});
                           hit2.has_value()) {
                    axe_pt = hit2->box.center();
                    ocr_found = true;
                }
            }

            const Image after_gray = to_gray8(wc.view().subview(panel_roi));
            double diff = 0.0;
            if (!before_gray.empty() && before_gray.width() == after_gray.width() &&
                before_gray.height() == after_gray.height()) {
                diff = mean_absdiff_gray(before_gray.view(), after_gray.view());
            }

            if (ocr_found || diff >= kExpandDiffThreshold) {
                detail::emit_info(ctx, ocr_found
                                           ? "白线砍树：OCR 已识别工具栏「镐斧」，点击切换"
                                           : ("白线砍树：已确认工具栏展开（帧差=" +
                                              std::to_string(static_cast<int>(std::lround(diff))) +
                                              "），点击回退坐标切换「镐斧」"));
                (void)ctx.touch->click(axe_pt.x, axe_pt.y);
                wait(0.80);
                for (int check = 0; check < 2 && !stopped(); ++check) {
                    Image after = capture();
                    if (!after.empty() && route_axe_ready(ctx, after.view())) {
                        frame = std::move(after);
                        detail::emit_info(ctx, "白线砍树：已自动切换为「镐斧」");
                        return true;
                    }
                    wait(0.40);
                }
            } else {
                detail::emit_warn(ctx, "白线砍树：第 " + std::to_string(attempt) + "/" +
                                           std::to_string(kMaxAttempts) +
                                           " 次未确认工具栏展开（帧差=" +
                                           std::to_string(static_cast<int>(std::lround(diff))) +
                                           "），准备重试");
            }
            before_gray = after_gray;
        }
        return false;
    }

    HarvestOutcome harvest(const LineObservation& r, Image& frame) {
        joy.release_all(TouchReleaseReason::Interact);
        if (!capture_settled(frame, 0.08, /*require_change=*/false)) {
            fail("停步后无法获取最新画面");
            return HarvestOutcome::Fatal;
        }
        const auto check = observe(frame.view());
        // 修复 [H-08]：停步惯性微滑导致 Follow -> End 时，只要复核到有效沙土站点（含双侧对称站点）即视为复核通过。
        const bool check_status_ok =
            (check.status == RouteStatus::Follow || check.status == RouteStatus::End);
        if (!check_status_ok || check.station_side == 0) {
            detail::emit_info(ctx, "白线砍树：停步复核未确认沙土站点，按误停跳过继续巡走");
            return HarvestOutcome::SkippedStation;
        }
        const bool ai_station_mode = chop_tile_ai_.ready();
        if (!ai_station_mode && !trunk(frame.view(), check, false)) {
            detail::emit_info(ctx, "白线砍树：站点外侧未见可砍树干，跳过该站点继续巡走");
            return HarvestOutcome::SkippedStation;
        }
        if (!ensure_axe_equipped(frame)) {
            fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
            return HarvestOutcome::Fatal;
        }

        const double approach =
            std::atan2(check.station.y - check.feet.y, check.station.x - check.feet.x);
        const double approach_dur =
            ai_station_mode ? 0.26 : (joy.is_multitouch() ? 0.125 : 0.18);
        const bool ok =
            !stopped() && joy.step_move(approach, 0.80, approach_dur, true);
        joy.release_all(TouchReleaseReason::Interact);
        if (!ok || !capture_settled(frame, 0.14, /*require_change=*/!ai_station_mode)) {
            fail("靠近树干后无画面回执");
            return HarvestOutcome::Fatal;
        }
        if (cfg.species_mode == "shake_then_chop" && !interact(frame, true)) {
            fail("摇树操作未确认");
            return HarvestOutcome::Fatal;
        }

        bool hit = false;
        if (cfg.chop_mode == "hold") {
            const auto init_trunk = trunk(frame.view(), check, true);
            if ((!ai_station_mode && !init_trunk) || !route_axe_ready(ctx, frame.view())) {
                fail("未能复核近处树干和斧头");
                return HarvestOutcome::Fatal;
            }
            const Rect feedback_roi = init_trunk
                                          ? init_trunk->bbox
                                          : Rect{
                                                std::max(0, width / 2 - static_cast<int>(160.0 * scale)),
                                                std::max(0, height / 2 - static_cast<int>(180.0 * scale)),
                                                std::min(width, static_cast<int>(320.0 * scale)),
                                                std::min(height, static_cast<int>(300.0 * scale)),
                                            };

            nav::HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            nav::HoldChopCallbacks hold_cb{};
            hold_cb.is_stopped = [this]() { return stopped(); };
            hold_cb.capture_frame = [this]() { return capture(); };
            hold_cb.has_trunk = [this, &check, ai_station_mode](const ImageView& view) {
                return ai_station_mode ? true : trunk(view, check, true).has_value();
            };
            hold_cb.has_pickup_pill = [this](const ImageView& view) {
                return has_pickup_pill(view);
            };
            hold_cb.is_axe_ready = [this](const ImageView& view) {
                return route_axe_ready(ctx, view);
            };
            hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before,
                                                      const ImageView& after) {
                return nav::detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
            };
            hold_cb.is_low_stamina = [this](const ImageView& view) {
                if (!ctx.food) return false;
                const auto fs = ctx.food->inspect(view, *ctx.mapper);
                return fs.hunger_zero || fs.low_stamina_toast;
            };
            hold_cb.try_auto_eat = [this](Image& cur) {
                const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                return (eat.outcome == EatOutcome::AteRestored ||
                        eat.outcome == EatOutcome::NotNeeded) &&
                       capture_settled(cur, 0.10, /*require_change=*/false);
            };
            hold_cb.is_bag_full = [this](const ImageView& view) {
                return ctx.ocr != nullptr &&
                       detail::find_ocr_roi(ctx,
                                            view,
                                            ctx.mapper->roi("center_toast"),
                                            {"背包已满", "背包空间不足", "行囊已满"});
            };

            const auto hr = nav::run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return HarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                if (ctx.food) {
                    const auto fs = ctx.food->inspect(frame.view(), *ctx.mapper);
                    if (fs.hunger_zero || fs.low_stamina_toast) {
                        if (!cfg.auto_eat || stopped()) {
                            fail("体力不足，已停手");
                            return HarvestOutcome::Fatal;
                        }
                        const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                        if ((eat.outcome != EatOutcome::AteRestored &&
                             eat.outcome != EatOutcome::NotNeeded) ||
                            !capture_settled(frame, 0.10, /*require_change=*/false)) {
                            fail("补食未确认，已停手");
                            return HarvestOutcome::Fatal;
                        }
                    }
                }
                const auto t = trunk(frame.view(), check, true);
                if (!t && hit) break;
                if (!t || !route_axe_ready(ctx, frame.view())) {
                    fail("未能复核近处树干和斧头");
                    return HarvestOutcome::Fatal;
                }
                const bool had_pickup_before = has_pickup_pill(frame.view());
                if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                    fail("挥斧触控未受理");
                    return HarvestOutcome::Fatal;
                }
                Image before = frame.clone();
                if (!capture_settled(frame, 0.42, /*require_change=*/true)) {
                    fail("挥斧后画面无更新");
                    return HarvestOutcome::Fatal;
                }
                if (ctx.ocr && detail::find_ocr_roi(ctx,
                                                    frame.view(),
                                                    ctx.mapper->roi("center_toast"),
                                                    {"背包已满", "背包空间不足", "行囊已满"})) {
                    fail("背包已满");
                    return HarvestOutcome::Fatal;
                }
                const auto feedback =
                    nav::detect_chop_hit_feedback(before.view(), frame.view(), t->bbox, false);
                const bool new_pickup_appeared = !had_pickup_before && has_pickup_pill(frame.view());
                if (!feedback.hit && !new_pickup_appeared) {
                    fail("树干未响应，停止补砍");
                    return HarvestOutcome::Fatal;
                }
                hit = true;
                // 挥斧冷却窗口无需强制要求站立帧再次发生画面抖动，避免多斧连砍在低波动画面假失败。
                if (i + 1 < cfg.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                    fail("未确认下一次挥斧窗口");
                    return HarvestOutcome::Fatal;
                }
            }
        }
        if (stopped()) {
            fail("到达时限或显示区域改变");
            return HarvestOutcome::Fatal;
        }
        if (!hit) {
            fail("未能确认命中");
            return HarvestOutcome::Fatal;
        }
        if (cfg.auto_pickup) {
            if (!interact(frame, false)) {
                fail("拾取未确认");
                return HarvestOutcome::Fatal;
            }
            // 树干已倒下时向前轻迈一小步拾取散落前方的木头/果实，拾取后反向退回一小步贴近白线，避免单宽土路连续外移脱线。
            if (!stopped() && ctx.ocr && r.status != RouteStatus::End && !trunk(frame.view(), check, true)) {
                const double pickup_step_s = joy.is_multitouch() ? 0.09 : 0.12;
                const bool step_ok = joy.step_move(approach, 0.55, pickup_step_s, true);
                joy.release_all(TouchReleaseReason::Interact);
                if (step_ok) {
                    const bool settled = capture_settled(frame, 0.12, /*require_change=*/false);
                    if (settled && !interact(frame, false)) {
                        fail("前移拾取未确认");
                        return HarvestOutcome::Fatal;
                    }
                    if (!stopped()) {
                        const double retreat = std::remainder(approach + kPi, 2.0 * kPi);
                        (void)joy.step_move(retreat, 0.55, pickup_step_s, true);
                        joy.release_all(TouchReleaseReason::Interact);
                        wait(0.08);
                    }
                }
            }
        }
        // AI 模式下侧步进站踩砖挥斧后，主动反向退回白线中心，防止连续外移脱线。
        if (ai_station_mode && !stopped()) {
            const double retreat = std::remainder(approach + kPi, 2.0 * kPi);
            (void)joy.step_move(retreat, 0.78, std::clamp(approach_dur * 0.90, 0.16, 0.28), true);
            joy.release_all(TouchReleaseReason::Interact);
            wait(0.10);
        }
        return HarvestOutcome::Done;
    }

    HarvestOutcome harvest_low_angle_tile(const LowAngleTile& tile, Image& frame) {
        joy.release_all(TouchReleaseReason::Interact);
        if (!ensure_axe_equipped(frame)) {
            fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
            return HarvestOutcome::Fatal;
        }

        // 1. 侧步进站踩砖（对齐 PR #787 _SIDE_STEP_ON_TILE_MIN_PX=95 / _SIDE_STEP_OVERSHOOT_PX=245）。
        const double step_angle = (tile.side < 0) ? kPi : 0.0;
        const double target_px = std::clamp(std::abs(tile.dx_from_feet), 95.0, 245.0);
        const double side_dur_s = std::clamp(target_px / 440.0, 0.34, 0.48);
        if (stopped() || !joy.step_move(step_angle, 0.85, side_dur_s, true)) {
            fail("低俯角侧步进站未完成");
            return HarvestOutcome::Fatal;
        }
        joy.release_all(TouchReleaseReason::Interact);
        if (!capture_settled(frame, 0.14, /*require_change=*/false)) {
            fail("低俯角进站后无法获取画面");
            return HarvestOutcome::Fatal;
        }

        if (cfg.species_mode == "shake_then_chop" && !interact(frame, true)) {
            fail("摇树操作未确认");
            return HarvestOutcome::Fatal;
        }

        // 2. 执行挥斧（复用长按 / 计次双模式与体力/背包保护）。
        bool hit = false;
        if (cfg.chop_mode == "hold") {
            if (!route_axe_ready(ctx, frame.view())) {
                fail("进站后未复核斧头图标");
                return HarvestOutcome::Fatal;
            }
            nav::HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            const Rect feedback_roi{
                std::max(0, width / 2 - static_cast<int>(160.0 * scale)),
                std::max(0, height / 2 - static_cast<int>(180.0 * scale)),
                std::min(width, static_cast<int>(320.0 * scale)),
                std::min(height, static_cast<int>(300.0 * scale)),
            };
            nav::HoldChopCallbacks hold_cb{};
            hold_cb.is_stopped = [this]() { return stopped(); };
            hold_cb.capture_frame = [this]() { return capture(); };
            hold_cb.has_trunk = [](const ImageView&) { return true; };
            hold_cb.has_pickup_pill = [this](const ImageView& view) {
                return has_pickup_pill(view);
            };
            hold_cb.is_axe_ready = [this](const ImageView& view) {
                return route_axe_ready(ctx, view);
            };
            hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
                return nav::detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
            };
            hold_cb.is_low_stamina = [this](const ImageView& view) {
                if (!ctx.food) return false;
                const auto fs = ctx.food->inspect(view, *ctx.mapper);
                return fs.hunger_zero || fs.low_stamina_toast;
            };
            hold_cb.try_auto_eat = [this](Image& cur) {
                const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                return (eat.outcome == EatOutcome::AteRestored ||
                        eat.outcome == EatOutcome::NotNeeded) &&
                       capture_settled(cur, 0.10, /*require_change=*/false);
            };
            hold_cb.is_bag_full = [this](const ImageView& view) {
                return ctx.ocr != nullptr &&
                       detail::find_ocr_roi(ctx,
                                            view,
                                            ctx.mapper->roi("center_toast"),
                                            {"背包已满", "背包空间不足", "行囊已满"});
            };

            const auto hr = nav::run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return HarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                if (ctx.food) {
                    const auto fs = ctx.food->inspect(frame.view(), *ctx.mapper);
                    if (fs.hunger_zero || fs.low_stamina_toast) {
                        if (!cfg.auto_eat || stopped()) {
                            fail("体力不足，已停手");
                            return HarvestOutcome::Fatal;
                        }
                        const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                        if ((eat.outcome != EatOutcome::AteRestored &&
                             eat.outcome != EatOutcome::NotNeeded) ||
                            !capture_settled(frame, 0.10, /*require_change=*/false)) {
                            fail("补食未确认，已停手");
                            return HarvestOutcome::Fatal;
                        }
                    }
                }
                if (!route_axe_ready(ctx, frame.view())) {
                    fail("未能复核斧头图标");
                    return HarvestOutcome::Fatal;
                }
                if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                    fail("挥斧触控未受理");
                    return HarvestOutcome::Fatal;
                }
                if (!capture_settled(frame, 0.42, /*require_change=*/false)) {
                    fail("挥斧后无法获取画面");
                    return HarvestOutcome::Fatal;
                }
                if (ctx.ocr && detail::find_ocr_roi(ctx,
                                                    frame.view(),
                                                    ctx.mapper->roi("center_toast"),
                                                    {"背包已满", "背包空间不足", "行囊已满"})) {
                    fail("背包已满");
                    return HarvestOutcome::Fatal;
                }
                hit = true;
                if (i + 1 < cfg.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                    fail("未确认下一次挥斧窗口");
                    return HarvestOutcome::Fatal;
                }
            }
        }
        if (stopped() || !hit) {
            fail("低俯角挥斧未完成");
            return HarvestOutcome::Fatal;
        }

        // 3. 掉落物拾取与退回白线中心（_RETURN_RAIL_TOL_PX = 52）。
        wait(0.25);
        (void)capture_settled(frame, 0.05, /*require_change=*/false);
        if (cfg.auto_pickup && !interact(frame, false)) {
            fail("拾取未确认");
            return HarvestOutcome::Fatal;
        }

        const double return_angle = (tile.side < 0) ? 0.0 : kPi;
        for (int attempt = 0; attempt < 4 && !stopped(); ++attempt) {
            const double dur = (attempt == 0) ? std::clamp(side_dur_s * 0.85, 0.20, 0.40) : 0.11;
            if (!joy.step_move(return_angle, 0.80, dur, true)) {
                break;
            }
            joy.release_all(TouchReleaseReason::Interact);
            if (!capture_settled(frame, 0.10, /*require_change=*/false)) {
                break;
            }
            const auto seg = chop_viewgen_ai_.segment(
                frame.view(), 1280, 720,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
            if (!seg.has_value()) break;
            const LowAngleObs check_obs = analyze_low_angle_masks(
                seg->white_line_mask.view(), seg->soil_mask.view(), seg->chop_tile_mask.view(), nullptr);
            if ((check_obs.valid_rail || check_obs.has_stub) &&
                std::abs(check_obs.rail_x_at_feet - 640.0) <= 52.0) {
                break;
            }
        }
        return HarvestOutcome::Done;
    }

    bool run_low_angle_backward() {
        chop_viewgen_ai_.reset();
        if (ctx.resolver == nullptr) {
            return fail("低俯角倒走砍树需要资源解析器以加载 chop_viewgen_seg.onnx");
        }
        std::vector<std::string> vg_warnings;
        std::string vg_file;
        const int threads = (ctx.coastal_ai != nullptr)
                                ? std::max(1, ctx.coastal_ai->load_report().inference.single_model_threads())
                                : 1;
        if (!chop_viewgen_ai_.load_from_resolver(*ctx.resolver, "auto", threads, &vg_warnings, &vg_file)) {
            return fail("低俯角倒走砍树模型 chop_viewgen_seg.onnx 未找到或加载失败");
        }
        detail::emit_info(
            ctx, "白线砍树（低俯角倒走模式）：已加载 5 类视角泛化分割模型 " + vg_file +
                     "，启用防重砍记忆与 90° 拐角自动转向。");

        // 归一化俯仰角初始化（u = 0.0 表示保持用户当前手动视角）。
        if (cfg.low_angle_pitch_u > 0.0 && !stopped()) {
            for (int i = 0; i < 3 && !stopped(); ++i) {
                (void)joy.drag_camera(0.0, +180.0, 6, 0.020, /*resume_move=*/false);
                wait(0.06);
            }
            const double total_up_dy = -cfg.low_angle_pitch_u * 380.0;
            constexpr int kPitchChunks = 3;
            const double chunk_dy = total_up_dy / static_cast<double>(kPitchChunks);
            for (int i = 0; i < kPitchChunks && !stopped(); ++i) {
                (void)joy.drag_camera(0.0, chunk_dy, 6, 0.020, /*resume_move=*/false);
                wait(0.06);
            }
            wait(0.15);
        }
        {
            Image startup_frame = capture();
            if (!startup_frame.empty() && !ensure_axe_equipped(startup_frame)) {
                return fail("自动切换「镐斧」失败，请确认工具栏中包含镐斧后重试");
            }
        }

        BackwardChopMemory mem{};
        int lost_frames = 0;
        int dead_end_hits = 0;
        int end_probe_count = 0;
        int consec_recenters = 0;
        int consec_yaw_trims = 0;
        int consec_recoveries = 0;
        int trip_steps = 0;
        double last_auto_jump_s = -1e9;
        constexpr int kMaxEndProbes = 3;
        constexpr double kEndProbeStepS = 0.16;
        constexpr double kEndProbeMaxYawDeg = 15.0;
        const int eff_max_trees = cfg.effective_max_trees();
        const int eff_max_steps = cfg.effective_max_steps();
        auto hit_step_limit = [&]() -> bool {
            ++trip_steps;
            return eff_max_steps > 0 && trip_steps >= eff_max_steps;
        };
        auto drag_yaw_deg = [&](double yaw_deg) {
            const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
            const double total_dx = yaw_deg / deg_per_px;
            const int chunks = std::clamp(static_cast<int>(std::ceil(std::abs(total_dx) / 130.0)), 1, 6);
            const double chunk_dx = total_dx / static_cast<double>(chunks);
            for (int ci = 0; ci < chunks && !stopped(); ++ci) {
                (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                wait(0.04);
            }
        };
        auto probe_low_angle_frame = [&](Image* out_frame,
                                         std::optional<ChopViewGenSegResult>* out_seg,
                                         LowAngleObs* out_obs) -> bool {
            Image f = capture();
            if (f.empty()) return false;
            auto s = chop_viewgen_ai_.segment(
                f.view(), 1280, 720,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
            if (!s.has_value()) return false;
            LowAngleObs o = analyze_low_angle_masks(
                s->white_line_mask.view(), s->soil_mask.view(), s->chop_tile_mask.view(), &mem);
            if (out_frame != nullptr) *out_frame = std::move(f);
            if (out_seg != nullptr) *out_seg = std::move(s);
            if (out_obs != nullptr) *out_obs = o;
            return true;
        };
        auto recover_low_angle_rail = [&](const ChopViewGenSegResult& last_seg) -> bool {
            joy.release_all(TouchReleaseReason::SharpTurn);
            // 1) 若画面下半部偏左/偏右可见明显白线（例如砍树回轨偏出 kRailXMin..kRailXMax），先横移回线。
            if (!last_seg.white_line_mask.empty() && last_seg.white_line_mask.channels() == 1) {
                int cnt = 0;
                double sum_x = 0.0;
                const int w = last_seg.white_line_mask.width();
                const int h = last_seg.white_line_mask.height();
                for (int y = std::max(0, h * 500 / 720); y < std::min(h, h * 718 / 720); ++y) {
                    const std::uint8_t* row = last_seg.white_line_mask.row(y);
                    for (int x = std::max(0, w * 120 / 1280); x < std::min(w, w * 1160 / 1280); ++x) {
                        if (row[x] != 0) {
                            sum_x += static_cast<double>(x);
                            ++cnt;
                        }
                    }
                }
                if (cnt >= 120) {
                    const double mean_x = sum_x / static_cast<double>(cnt);
                    const double err_x = mean_x - 640.0;
                    if (std::abs(err_x) >= 65.0) {
                        const double step_angle = (err_x > 0.0) ? 0.0 : kPi;
                        for (int step = 0; step < 2 && !stopped(); ++step) {
                            (void)joy.step_move(step_angle, 0.78, 0.20, true);
                            joy.release_all(TouchReleaseReason::Interact);
                            wait(0.10);
                            LowAngleObs ro{};
                            if (probe_low_angle_frame(nullptr, nullptr, &ro) &&
                                (ro.valid_rail || ro.has_stub || ro.ready_tile.has_value())) {
                                detail::emit_info(ctx, "白线砍树（低俯角倒走）：横移回线已找回白线");
                                return true;
                            }
                        }
                    }
                }
            }

            // 2) 左右交替扩角转动视角扫描白线，一旦找回立即复位继续。
            detail::emit_info(ctx, "白线砍树（低俯角倒走）：林下暂时丢失白线，正在左右转动视角扫描复位……");
            constexpr double kSweepDeltasDeg[] = {-28.0, +56.0, -84.0, +112.0, -140.0, +168.0, -210.0, +252.0};
            for (double delta_deg : kSweepDeltasDeg) {
                if (stopped()) return false;
                drag_yaw_deg(delta_deg);
                wait(0.12);
                LowAngleObs ro{};
                if (probe_low_angle_frame(nullptr, nullptr, &ro) && (ro.valid_rail || ro.has_stub)) {
                    if (ro.valid_rail && std::abs(ro.rail_angle_deg) > 6.0) {
                        const double trim = std::clamp(ro.rail_angle_deg, -25.0, 25.0);
                        drag_yaw_deg(trim);
                        wait(0.10);
                    }
                    detail::emit_info(ctx, "白线砍树（低俯角倒走）：转镜扫描已找回白线，重新复位继续倒走");
                    return true;
                }
            }

            // 3) 若俯仰角因树冠碰撞偏移导致白线被挡，重压俯仰至低俯角后再小幅复扫一次。
            if (!stopped()) {
                for (int i = 0; i < 3 && !stopped(); ++i) {
                    (void)joy.drag_camera(0.0, +180.0, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                const double pitch_u = (cfg.low_angle_pitch_u > 0.0) ? cfg.low_angle_pitch_u : 0.55;
                const double chunk_dy = (-pitch_u * 380.0) / 3.0;
                for (int i = 0; i < 3 && !stopped(); ++i) {
                    (void)joy.drag_camera(0.0, chunk_dy, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                wait(0.15);
                constexpr double kPitchRecheckDeg[] = {0.0, -35.0, +70.0};
                for (double d : kPitchRecheckDeg) {
                    if (stopped()) return false;
                    if (std::abs(d) > 1.0) {
                        drag_yaw_deg(d);
                        wait(0.12);
                    }
                    LowAngleObs ro{};
                    if (probe_low_angle_frame(nullptr, nullptr, &ro) && (ro.valid_rail || ro.has_stub)) {
                        detail::emit_info(ctx, "白线砍树（低俯角倒走）：重新校准低俯角后已找回白线");
                        return true;
                    }
                }
            }
            return false;
        };

        while (!stopped()) {
            if (now() >= station_deadline) {
                return fail("低俯角倒走寻找下一站超时，已停止移动");
            }
            Image frame = capture();
            if (frame.empty()) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("截图失败或显示区域已改变");
            }
            if (cfg.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
                JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) {
                (void)joy.tap_slot("jump_button", 0.04);
                last_auto_jump_s = now();
            }
            if (const auto nr = net_guard_.check_throttled(
                    ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                !nr.ok_to_continue()) {
                return false;
            } else if (nr.recovered()) {
                lost_frames = 0;
                dead_end_hits = 0;
                continue;
            }

            const auto seg = chop_viewgen_ai_.segment(
                frame.view(), 1280, 720,
                ChopViewGenSegmenterAI::kDefaultWhiteLineThr,
                ChopViewGenSegmenterAI::kDefaultWaterThr,
                ChopViewGenSegmenterAI::kDefaultSoilThr,
                ChopViewGenSegmenterAI::kDefaultTileThr,
                /*apply_roi_and_hud=*/true,
                nullptr);
            if (!seg.has_value()) {
                return fail("chop_viewgen_seg 推理失败");
            }

            const LowAngleObs obs = analyze_low_angle_masks(
                seg->white_line_mask.view(), seg->soil_mask.view(), seg->chop_tile_mask.view(), &mem);
            mem.observe(obs.tiles);

            // 1. 同行沙土砍树点就绪 -> 侧步进站挥斧拾取并回轨。
            if (obs.ready_tile.has_value()) {
                lost_frames = 0;
                dead_end_hits = 0;
                end_probe_count = 0;
                consec_recenters = 0;
                consec_yaw_trims = 0;
                consec_recoveries = 0;
                const HarvestOutcome ho = harvest_low_angle_tile(*obs.ready_tile, frame);
                if (ho == HarvestOutcome::Fatal) {
                    return false;
                }
                if (ho == HarvestOutcome::Done) {
                    ++done;
                    mem.remember_chopped(*obs.ready_tile);
                    station_deadline = now() + cfg.nav_timeout_per_tree_s;
                    if (eff_max_trees > 0 && done >= eff_max_trees) {
                        joy.release_all();
                        return complete("已完成目标砍树数量（低俯角倒走）");
                    }
                }
                continue;
            }

            // 2. 终点检测（PR #1253：区分真终点与底部掉落物遮挡，仅明确空地连续 2 帧才判终点，否则最多短步复核 3 次）。
            if (obs.dead_end) {
                const LowAngleRouteEndKind end_kind = classify_low_angle_route_end(frame.view(), obs);
                if (end_kind == LowAngleRouteEndKind::ClearEnd) {
                    if (++dead_end_hits >= 2) {
                        joy.release_all();
                        return complete("已到达白线终点（低俯角倒走）");
                    }
                    wait(0.14);
                    continue;
                }
                dead_end_hits = 0;
                const bool yaw_trusted = (!obs.valid_rail || std::abs(obs.rail_angle_deg) <= kEndProbeMaxYawDeg);
                if (end_probe_count < kMaxEndProbes && yaw_trusted) {
                    ++end_probe_count;
                    if (end_probe_count == 1) {
                        detail::emit_info(
                            ctx, "白线砍树（低俯角倒走）：白线底部疑似被掉落物遮挡，短步倒退复核延续……");
                    }
                    if (stopped() || !joy.step_move(kPi * 0.5, 0.85, kEndProbeStepS, true)) {
                        if (custom_deadline_reached()) {
                            joy.release_all();
                            return complete("已达自定义最长时长");
                        }
                        return fail("低俯角倒走终点复核触控未完成");
                    }
                    mem.advance_backward(42.0);
                    consec_recenters = 0;
                    consec_yaw_trims = 0;
                    if (hit_step_limit()) {
                        joy.release_all();
                        return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                    }
                    wait(0.10);
                    continue;
                }
                joy.release_all();
                return complete("白线底部复核后未见延续，已到达终点（低俯角倒走）");
            }
            dead_end_hits = 0;

            // 3. 90° 拐角分支检测 -> 平滑转动视角约 90°。
            if (obs.branch_side != 0 && !obs.bottom_continues) {
                lost_frames = 0;
                end_probe_count = 0;
                consec_recenters = 0;
                consec_yaw_trims = 0;
                joy.release_all(TouchReleaseReason::SharpTurn);
                const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
                const double total_dx = (90.0 / deg_per_px) * static_cast<double>(obs.turn_sign);
                constexpr int kTurnChunks = 4;
                const double chunk_dx = total_dx / static_cast<double>(kTurnChunks);
                for (int i = 0; i < kTurnChunks && !stopped(); ++i) {
                    (void)joy.drag_camera(chunk_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                    wait(0.05);
                }
                wait(0.15);
                continue;
            }

            // 4. 沿白线倒走（横向居中 -> 航向微调 -> 倒退步进）。
            if (obs.valid_rail || obs.has_stub) {
                lost_frames = 0;
                if (obs.bottom_continues) {
                    end_probe_count = 0;
                }
                consec_recoveries = 0;
                const double lat_err = obs.rail_x_at_feet - 640.0;
                if (std::abs(lat_err) > 56.0 && consec_recenters < 1) {
                    const double recenter_angle = (lat_err > 0.0) ? 0.0 : kPi;
                    const double dur = (std::abs(lat_err) > 68.0) ? 0.16 : 0.11;
                    if (stopped() || !joy.step_move(recenter_angle, 0.72, dur, true)) {
                        return fail("低俯角横向回中触控未完成");
                    }
                    ++consec_recenters;
                    consec_yaw_trims = 0;
                    wait(0.08);
                    continue;
                }
                if (obs.valid_rail && std::abs(lat_err) <= 60.0 &&
                    std::abs(obs.rail_angle_deg) > 5.5 && consec_yaw_trims < 2) {
                    const double raw_dx = std::clamp(std::abs(obs.rail_angle_deg) * 3.5, 12.0, 90.0);
                    const double signed_dx = (obs.rail_angle_deg > 0.0) ? raw_dx : -raw_dx;
                    (void)joy.drag_camera(signed_dx, 0.0, 6, 0.020, /*resume_move=*/false);
                    ++consec_yaw_trims;
                    consec_recenters = 0;
                    wait(0.08);
                    continue;
                }

                // 倒退走（+PI/2 为摇杆向下）；前方存在待进站砍树砖时缩短步长确保落入 [530, 574]。
                const bool approaching = obs.approach_tile.has_value();
                const double step_s = approaching ? 0.13 : 0.20;
                if (stopped() || !joy.step_move(kPi * 0.5, 0.85, step_s, true)) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return fail("低俯角倒走触控未完成");
                }
                mem.advance_backward(approaching ? 42.0 : BackwardChopMemory::kStepBackwardProgressPx);
                consec_recenters = 0;
                consec_yaw_trims = 0;
                if (hit_step_limit()) {
                    joy.release_all();
                    return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                }
                wait(0.09);
                continue;
            }

            // 5. 连续丢失白线保护：若正处于掉落物遮挡短步复核中，允许在限额内继续短步探查；
            // 否则先尝试横移回线 + 左右扩角转镜扫描 + 俯仰复位找回白线，再判定失败。
            if (end_probe_count > 0 && end_probe_count < kMaxEndProbes) {
                ++end_probe_count;
                if (stopped() || !joy.step_move(kPi * 0.5, 0.85, kEndProbeStepS, true)) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return fail("低俯角倒走终点复核触控未完成");
                }
                mem.advance_backward(42.0);
                if (hit_step_limit()) {
                    joy.release_all();
                    return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                }
                wait(0.10);
                continue;
            }
            if (++lost_frames >= 2) {
                if (consec_recoveries < 3 && recover_low_angle_rail(*seg)) {
                    ++consec_recoveries;
                    lost_frames = 0;
                    dead_end_hits = 0;
                    end_probe_count = 0;
                    consec_recenters = 0;
                    consec_yaw_trims = 0;
                    continue;
                }
                if (lost_frames >= 4 || consec_recoveries >= 3) {
                    if (const auto nr = net_guard_.check_and_recover(
                            ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                        !nr.ok_to_continue()) {
                        return false;
                    } else if (nr.recovered()) {
                        lost_frames = 0;
                        consec_recoveries = 0;
                        end_probe_count = 0;
                        continue;
                    }
                    if (end_probe_count > 0) {
                        return fail("低俯角倒走终点复核期间丢失白线，终点未确认，已停止移动");
                    }
                    return fail("低俯角倒走连续丢失白线，已停止移动");
                }
            }
            wait(0.14);
        }

        joy.release_all();
        if (custom_deadline_reached()) {
            return complete("已达自定义最长时长");
        }
        return false;
    }

    TaskContext& ctx;
    const Config& cfg;
    VirtualJoystick joy;
    Rect safe;
    int width;
    int height;
    double scale;
    double deadline;
    double station_deadline;
    double heading = -kPi / 2.0;
    int done = 0;
    const InlandSegmenterAI* inland_ai = nullptr;
    ChopTileSegmenterAI chop_tile_ai_{};
    ChopViewGenSegmenterAI chop_viewgen_ai_{};
    ChopTileTrustTracker tile_tracker_{};
    bool backtrack_used_ = false;
    int steps_since_last_harvest_ = 100;
    int chopped_row_side_mask_ = 0;
    NetworkReconnectGuard net_guard_{};
    YawSensitivity yaw_cal_{};
};

} // namespace

bool run_auto_woodcutting(TaskContext& ctx) {
    return run_auto_woodcutting(ctx, Config{});
}

bool run_auto_woodcutting(TaskContext& ctx, const Config& cfg) {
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
    if (cfg.route_style != "white_line" && cfg.route_style != "low_angle_backward") {
        detail::emit_err(ctx, "白线砍树巡线方案无效（仅支持 white_line 或 low_angle_backward）");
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
    return WoodRun(ctx, cfg).run();
}

} // namespace petit
