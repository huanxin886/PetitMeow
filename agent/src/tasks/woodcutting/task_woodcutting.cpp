#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>

#include "chop_tile_ai.hpp"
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
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/task_recovery.hpp"
#include "woodcut_hold.hpp"
#include "woodcut_low_angle.hpp"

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
            return nav::run_woodcut_low_angle_route(ctx, cfg);
        }
        if (cfg.route_style == "white_line" && cfg.line_walk == "side") {
            return nav::run_woodcut_side_route(ctx, cfg);
        }
        const bool want_ai_line = (cfg.line_detector == "ai");
        inland_ai = (want_ai_line && ctx.coastal_ai != nullptr)
                        ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
                        : nullptr;
        chop_tile_ai = nullptr;
        tile_tracker_.reset();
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
            bool has_unmasked_row_cand = false;
            if (!leaving && chopped_row_side_mask_ != 0 &&
                chopped_row_mask_step_ >= 0 && (trip_steps - chopped_row_mask_step_) >= 2) {
                chopped_row_side_mask_ = 0;
                chopped_row_mask_step_ = -1;
            }
            auto route = observe(frame.view(),
                                 leaving,
                                 &recovery_wl,
                                 /*include_tiles=*/!leaving,
                                 &behind_reveal,
                                 &tile_ahead,
                                 &has_opposite_pair,
                                 &has_unmasked_row_cand);
            if (!leaving && chopped_row_side_mask_ != 0 && !route.station_side && !has_unmasked_row_cand) {
                chopped_row_side_mask_ = 0;
                chopped_row_mask_step_ = -1;
            }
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
                    chopped_row_mask_step_ = -1;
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
                    chopped_row_mask_step_ = trip_steps;
                } else {
                    leaving = true;
                    chopped_row_side_mask_ = 0;
                    chopped_row_mask_step_ = -1;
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
            } else if (chopped_row_side_mask_ != 0 &&
                       chopped_row_mask_step_ >= 0 && (trip_steps - chopped_row_mask_step_) >= 2) {
                chopped_row_side_mask_ = 0;
                chopped_row_mask_step_ = -1;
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
    static services::AutoEatServiceConfig make_woodcut_eat_config() noexcept {
        services::AutoEatServiceConfig ecfg{};
        // 对齐白线砍树既有语义：挥斧动作期间 is_idle_hud 可能短暂为 false，不按空闲 HUD 强拒进食。
        ecfg.require_idle_hud = false;
        return ecfg;
    }
    bool is_bag_or_tool_stopped(const ImageView& view) const {
        if (ctx.ocr == nullptr || ctx.mapper == nullptr || view.empty()) return false;
        const auto hits = detail::ocr_roi(ctx, view, ctx.mapper->roi("center_toast"));
        return perception::default_ui_lexicon().is_bag_or_tool_stop(perception::extract_ocr_texts(hits));
    }
    services::ServiceContext make_service_context() {
        services::ServiceContext sctx = detail::make_service_context(ctx);
        sctx.capture_frame = [this]() -> Result<Image> {
            Image f = capture();
            if (f.empty()) {
                return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, "白线砍树抓帧失败");
            }
            return Result<Image>::success(std::move(f));
        };
        sctx.is_stopping = [this]() { return stopped(); };
        return sctx;
    }
    services::GuardPolicy make_eat_policy(bool allow_eat_flag) {
        // 砍树场景严格禁止打开工具轮盘（allow_tool_wheel=false），进食前由策略钩子安全松开摇杆。
        services::GuardPolicy policy = services::GuardPolicy::woodcutting();
        policy.allow_eat = allow_eat_flag;
        policy.release_joystick = [this]() { joy.release_all(TouchReleaseReason::Interact); };
        return policy;
    }
    bool is_low_stamina_now(const ImageView& view) {
        if (!ctx.food || view.empty()) return false;
        eat_service_.bag_backoff() = ctx.food->bag_backoff();
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(view, ++observe_frame_seq_);
        const auto v = eat_service_.evaluate_stamina(sctx, fp, make_eat_policy(/*allow_eat_flag=*/true), now());
        if (v.decision == services::StaminaDecision::LatchSuppressed ||
            v.decision == services::StaminaDecision::CooldownActive) {
            return false;
        }
        return v.hunger_zero || v.low_stamina_toast;
    }
    bool try_safe_woodcut_eat(Image& cur) {
        if (!ctx.food || cur.empty()) return false;
        auto& backoff = ctx.food->bag_backoff();
        eat_service_.bag_backoff() = backoff;
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(cur.view(), ++observe_frame_seq_);
        const services::GuardPolicy policy = make_eat_policy(cfg.auto_eat);
        const auto er = eat_service_.execute_eat(sctx, fp, policy, now(), /*force_attempt=*/false);
        backoff = eat_service_.bag_backoff();
        if (er.outcome == services::EatOutcome::AteRestored || er.outcome == services::EatOutcome::NotNeeded) {
            return capture_settled(cur, 0.10, /*require_change=*/false);
        }
        // 冷却退避或挥斧期间食物槽短暂隐藏超时（零错误、非 HUD 阻塞）：按暂缓续跑处理，严禁误判 Fatal 停机。
        if (er.outcome == services::EatOutcome::Deferred && !er.hud_pre_blocked) {
            detail::emit_info(ctx, "白线砍树暂缓本轮补食（" + er.message + "），继续挥斧流程");
            return capture_settled(cur, 0.08, /*require_change=*/false);
        }
        const std::string_view diag_code = er.diagnostics.code();
        std::string diag_msg = "白线砍树补食未确认";
        if (!diag_code.empty()) {
            diag_msg += " [" + std::string(diag_code) + "]";
        }
        if (!er.message.empty()) {
            diag_msg += "：" + er.message;
        }
        detail::emit_warn(ctx, diag_msg);
        return false;
    }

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
                            bool* out_has_opposite_pair = nullptr,
                            bool* out_has_unmasked_row_cand = nullptr) {
        if (out_tile_ahead != nullptr) *out_tile_ahead = false;
        if (out_has_opposite_pair != nullptr) *out_has_opposite_pair = false;
        if (out_has_unmasked_row_cand != nullptr) *out_has_unmasked_row_cand = false;
        // 绑定单帧 FramePerception 缓存：同帧 chop_tile_seg 与 inland_seg_v7 共享唯一一次 1280x720->480x288 缩放。
        frame_perception_.reset_for_frame(frame, ++observe_frame_seq_);
        perception::onnx::ScopedFramePerception frame_scope(frame_perception_);

        const int minute = server_minute();
        std::optional<ChopTileSegResult> tile_seg;
        // 非找树控制帧（如离开刚砍站点/回线重居中）跳过 chop_tile_seg 推理以降低 CPU 耗时（对齐上游 #777）。
        if (include_tiles && !returning && chop_tile_ai != nullptr && chop_tile_ai->ready()) {
            tile_seg = chop_tile_ai->segment(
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
                if (out_has_unmasked_row_cand != nullptr) {
                    for (const auto& t : fresh) {
                        if (std::abs(t.along_720) <= 62.0) {
                            const int bit = (t.side < 0) ? 1 : (t.side > 0 ? 2 : 0);
                            if (bit != 0 && (chopped_row_side_mask_ & bit) == 0) {
                                *out_has_unmasked_row_cand = true;
                                break;
                            }
                        }
                    }
                }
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
        return nav::has_woodcut_pickup_pill(ctx, frame, [this]() { return stopped(); });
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
        return nav::interact_woodcut_pill(
            ctx,
            joy,
            frame,
            shake,
            [this]() { return stopped(); },
            [this](Image& f, double d, bool req) { return capture_settled(f, d, req); });
    }

    bool ensure_axe_equipped(Image& frame) {
        return nav::ensure_woodcut_axe_equipped(
            ctx,
            joy,
            frame,
            [this]() { return stopped(); },
            [this](double s) { wait(s); },
            [this]() { return capture(); });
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
        const bool ai_station_mode = (chop_tile_ai != nullptr && chop_tile_ai->ready());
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
                return is_low_stamina_now(view);
            };
            hold_cb.try_auto_eat = [this](Image& cur) {
                return try_safe_woodcut_eat(cur);
            };
            hold_cb.is_bag_full = [this](const ImageView& view) {
                return is_bag_or_tool_stopped(view);
            };

            const auto hr = nav::run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return HarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                if (is_low_stamina_now(frame.view())) {
                    if (!cfg.auto_eat || stopped()) {
                        fail("体力不足，已停手");
                        return HarvestOutcome::Fatal;
                    }
                    if (!try_safe_woodcut_eat(frame)) {
                        fail("补食未确认，已停手");
                        return HarvestOutcome::Fatal;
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
                if (is_bag_or_tool_stopped(frame.view())) {
                    fail("背包已满或工具耐久耗尽");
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
    const ChopTileSegmenterAI* chop_tile_ai = nullptr;
    perception::FramePerception frame_perception_{};
    std::uint64_t observe_frame_seq_ = 0;
    ChopTileTrustTracker tile_tracker_{};
    bool backtrack_used_ = false;
    int steps_since_last_harvest_ = 100;
    int chopped_row_side_mask_ = 0;
    int chopped_row_mask_step_ = -1;
    NetworkReconnectGuard net_guard_{};
    YawSensitivity yaw_cal_{};
    services::AutoEatService eat_service_{make_woodcut_eat_config()};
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
    return WoodRun(ctx, cfg).run();
}

} // namespace petit
