#include "woodcut_wl_hooks.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

#include "../task_internal.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"

namespace petit::nav {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kUpHeadingRad = -kPi * 0.5;
// 低纹理土路 VO 返回 Unknown 时，只要帧已真实刷新且白线连续可跟进，允许按白线位移与有界步数兜底 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr int kTurnHintDecayFrames = 10;
constexpr double kPivotExitDeg = 18.0;

SegmentedYawConfig make_woodcut_startup_yaw_config() noexcept {
    SegmentedYawConfig cfg{};
    cfg.max_seg_px = 140.0;
    cfg.steps = 6;
    cfg.step_dt_s = 0.018;
    cfg.inter_seg_wait_s = 0.05;
    cfg.wait_after_last = true;
    cfg.release_before = true;
    cfg.release_reason = TouchReleaseReason::SharpTurn;
    cfg.resume_move = false;
    cfg.stop_on_drag_fail = false;
    cfg.even_split = true;
    cfg.min_segments = 2;
    cfg.max_segments = 6;
    return cfg;
}

} // namespace

services::AutoEatServiceConfig WoodcutHooks::make_woodcut_eat_config() noexcept {
    services::AutoEatServiceConfig ecfg{};
    // 对齐白线砍树既有语义：挥斧动作期间 is_idle_hud 可能短暂为 false，不按空闲 HUD 强拒进食。
    ecfg.require_idle_hud = false;
    return ecfg;
}

WoodcutHooks::WoodcutHooks(TaskContext& ctx,
                           const AutoWoodcuttingConfig& cfg,
                           const InlandSegmenterAI* inland_ai,
                           const ChopTileSegmenterAI* chop_tile_ai)
    : ctx_(ctx),
      cfg_(cfg),
      inland_ai_(inland_ai),
      chop_tile_ai_(chop_tile_ai),
      safe_(ctx.mapper->safe_rect()),
      width_(ctx.mapper->frame_width()),
      height_(ctx.mapper->frame_height()),
      scale_(safe_.h / 720.0),
      deadline_(ctx.clock->now_s() + 60.0 * cfg.effective_max_total_minutes()),
      station_deadline_(ctx.clock->now_s() + cfg.nav_timeout_per_tree_s),
      eff_max_trees_(cfg.effective_max_trees()),
      eff_max_steps_(cfg.effective_max_steps()),
      step_budget_no_tree_(cfg.max_steps_without_tree > 0 ? std::max(1, cfg.max_steps_without_tree) : 0) {
    tile_tracker_.reset();
}

double WoodcutHooks::now() const { return ctx_.clock->now_s(); }

int WoodcutHooks::server_minute() const noexcept {
    return cfg_.now_epoch_sec_override > 0
               ? static_cast<int>(((cfg_.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
               : -1;
}

bool WoodcutHooks::stopped() const {
    return ctx_.should_stop() || now() >= deadline_ ||
           ctx_.mapper->safe_rect() != safe_ ||
           ctx_.mapper->frame_width() != width_ ||
           ctx_.mapper->frame_height() != height_;
}

bool WoodcutHooks::custom_deadline_reached() const {
    return cfg_.custom_stop && !ctx_.should_stop() && now() >= deadline_ &&
           ctx_.mapper->safe_rect() == safe_ &&
           ctx_.mapper->frame_width() == width_ &&
           ctx_.mapper->frame_height() == height_;
}

void WoodcutHooks::wait(double duration) {
    for (double left = duration; left > 1e-5 && !stopped(); left -= 0.05) {
        ctx_.clock->sleep_s(std::min(0.05, left));
    }
}

Image WoodcutHooks::capture() {
    if (stopped()) return {};
    auto f = ctx_.frames->capture();
    if (!f.ok() || stopped() || f.value.width() != width_ || f.value.height() != height_ ||
        f.value.channels() < 3) {
        return {};
    }
    return std::move(f.value);
}

bool WoodcutHooks::capture_settled(Image& frame, double delay, bool require_change) {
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

WoodcutHooks::StepStopKind WoodcutHooks::advance_and_check_steps() noexcept {
    ++trip_steps_;
    if (eff_max_steps_ > 0 && trip_steps_ >= eff_max_steps_) {
        return StepStopKind::MaxSteps;
    }
    if (step_budget_no_tree_ > 0 && (trip_steps_ - last_tree_step_) >= step_budget_no_tree_) {
        return StepStopKind::NoTreeBudget;
    }
    return StepStopKind::None;
}

WhiteLineHookResult WoodcutHooks::make_step_stop_result(StepStopKind kind) const {
    if (kind == StepStopKind::MaxSteps) {
        return {HookDecision::Complete,
                "已达单趟最大步数保护上限（" + std::to_string(trip_steps_) + " 步）"};
    }
    return {HookDecision::Abort,
            "连续 " + std::to_string(step_budget_no_tree_) +
                " 步没有砍到树，自动砍树停止（共完成 " + std::to_string(done_) +
                " 处砍树点）。请检查角色是否走偏了路线，或路线是否首尾相连成环。"};
}

WhiteLineHookResult WoodcutHooks::on_pitch_locked(VirtualJoystick& joy) {
    Image startup_frame = capture();
    if (!startup_frame.empty() && !ensure_axe_equipped(startup_frame, joy)) {
        return {HookDecision::Abort, "自动切换「镐斧」失败，请确认工具栏中包含镐斧后重试"};
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_tick_begin() {
    step_progressed_ = false;
    pending_low_texture_verify_ = false;
    if (now() >= station_deadline_) {
        return {HookDecision::Abort, "寻找下一站超时，已停止移动"};
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_frame_motion(const ImageView& prev,
                                                  const ImageView& cur,
                                                  bool frame_changed,
                                                  VirtualJoystick& joy) {
    if (!frame_changed) {
        still_ = 0;
        step_progressed_ = false;
        pending_low_texture_verify_ = false;
        return {};
    }
    const auto motion = route_motion_detail(prev, cur);
    if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
        // 画面已变但低纹理土路 VO 不可信：先观察白线连续性，再决定是否按白线兜底续走 ([H-05])。
        still_ = 0;
        pending_low_texture_verify_ = true;
    } else if (motion.status == RouteMotionStatus::NoProgress) {
        low_texture_steps_ = 0;
        if (++still_ == 1) still_since_ = now();
        if (still_ == 2) {
            // 连续两次无进展时先主动释放摇杆重置触点，防止虚拟摇杆漂移卡死。
            joy.release_all();
            wait(0.10);
        }
        if (still_ >= 3 && now() - still_since_ >= 2.5) {
            return {HookDecision::Abort, "连续移动后确认受阻"};
        }
    } else {
        still_ = 0;
        low_texture_steps_ = 0;
        step_progressed_ = true;
    }
    return {};
}

void WoodcutHooks::on_network_recovered() {
    still_ = 0;
}

LineObservation WoodcutHooks::observe_internal(const ImageView& frame,
                                               double query_heading,
                                               bool returning,
                                               Image* out_recovery_wl,
                                               bool include_tiles,
                                               BehindRevealPick* out_behind_reveal,
                                               bool* out_tile_ahead,
                                               bool* out_has_opposite_pair,
                                               bool* out_has_unmasked_row_cand) {
    if (out_tile_ahead != nullptr) *out_tile_ahead = false;
    if (out_has_opposite_pair != nullptr) *out_has_opposite_pair = false;
    if (out_has_unmasked_row_cand != nullptr) *out_has_unmasked_row_cand = false;
    // 绑定单帧 FramePerception 缓存：同帧 chop_tile_seg 与 inland_seg_v7 共享唯一一次 1280x720->480x288 缩放。
    frame_perception_.reset_for_frame(frame, ++observe_frame_seq_);
    perception::onnx::ScopedFramePerception frame_scope(frame_perception_);

    const int minute = server_minute();
    std::optional<ChopTileSegResult> tile_seg;
    // 非找树控制帧（如离开刚砍站点/回线重居中）跳过 chop_tile_seg 推理以降低 CPU 耗时（对齐上游 #777）。
    if (include_tiles && !returning && chop_tile_ai_ != nullptr && chop_tile_ai_->ready()) {
        tile_seg = chop_tile_ai_->segment(
            frame, frame.width(), frame.height(),
            ChopTileSegmenterAI::kDefaultTileThr,
            ChopTileSegmenterAI::kDefaultSoilThr,
            /*mask_hud_and_player=*/true,
            ctx_.mapper,
            ChopTileSegmenterAI::kDefaultGrowThr);
    }
    const bool use_ai_tiles = tile_seg.has_value() && !tile_seg->tile_mask.empty();

    LineObservation obs{};
    bool observed = false;
    if (inland_ai_ != nullptr) {
        if (auto seg = inland_ai_->segment(frame, frame.width(), frame.height());
            seg.has_value() && !seg->white_line_mask.empty()) {
            obs = observe_route(frame,
                                *ctx_.mapper,
                                query_heading,
                                "white_line",
                                {},
                                minute,
                                cfg_.sunrise,
                                cfg_.sunset,
                                /*wood_stations=*/include_tiles && !use_ai_tiles,
                                returning,
                                seg->white_line_mask.view(),
                                seg->water_mask_small.view(),
                                seg->soil_mask.view(),
                                /*prefer_neural_white_line=*/true);
            if (obs.status == RouteStatus::Lost) {
                const auto fallback_obs = observe_route(frame,
                                                        *ctx_.mapper,
                                                        query_heading,
                                                        "white_line",
                                                        {},
                                                        minute,
                                                        cfg_.sunrise,
                                                        cfg_.sunset,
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
                                                               ctx_.mapper,
                                                               /*include_soil_sandwich=*/true,
                                                               seg->soil_mask.view());
            }
            observed = true;
        }
    }
    if (!observed) {
        obs = observe_route(frame,
                            *ctx_.mapper,
                            query_heading,
                            "white_line",
                            {},
                            minute,
                            cfg_.sunrise,
                            cfg_.sunset,
                            /*wood_stations=*/include_tiles && !use_ai_tiles,
                            returning);
    }

    if (use_ai_tiles && include_tiles && !returning &&
        (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
        const auto fresh = extract_chop_tile_candidates(
            tile_seg->tile_mask.view(), obs.feet, obs.heading, scale_, /*using_ai=*/true);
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

std::optional<WhiteLineSnapshot> WoodcutHooks::custom_observe(const ImageView& frame, double heading) {
    observed_heading_ = heading;
    behind_reveal_ = {};
    tile_ahead_ = false;
    has_opposite_pair_ = false;
    bool has_unmasked_row_cand = false;
    if (!leaving_ && chopped_row_side_mask_ != 0 &&
        chopped_row_mask_step_ >= 0 && (trip_steps_ - chopped_row_mask_step_) >= 2) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }

    WhiteLineSnapshot snap{};
    Image recovery_wl;
    snap.route = observe_internal(frame,
                                  heading,
                                  leaving_,
                                  &recovery_wl,
                                  /*include_tiles=*/!leaving_,
                                  &behind_reveal_,
                                  &tile_ahead_,
                                  &has_opposite_pair_,
                                  &has_unmasked_row_cand);
    if (!leaving_ && chopped_row_side_mask_ != 0 && !snap.route.station_side && !has_unmasked_row_cand) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    // 非 Follow 且非可进站末端 End（包括 Lost / Ambiguous / leaving 中的 End）清零停滞计数，对齐原版语义。
    if (snap.route.status != RouteStatus::Follow &&
        !(snap.route.status == RouteStatus::End && snap.route.station_side != 0 && !leaving_)) {
        still_ = 0;
    }
    if (!recovery_wl.empty()) {
        snap.fused_mask = std::move(recovery_wl);
    } else if (snap.route.status == RouteStatus::Lost || snap.route.status == RouteStatus::End) {
        snap.fused_mask = extract_soil_sandwich_white_line(frame, {}, ctx_.mapper);
    }
    populate_white_line_snapshot_arms(snap, scale_);
    return snap;
}

std::optional<bool> WoodcutHooks::on_startup_align(const ImageView& frame,
                                                   const WhiteLineSnapshot& snap,
                                                   VirtualJoystick& joy,
                                                   double& heading) {
    if (snap.route.status == RouteStatus::Follow &&
        std::abs(common::wrap_rad_pi(snap.route.heading - kUpHeadingRad)) < 0.78) {
        return false;
    }
    constexpr double kStartHeadings[4] = {-kPi * 0.5, kPi, 0.0, kPi * 0.5};
    const Image wl_probe =
        snap.fused_mask.empty()
            ? extract_soil_sandwich_white_line(frame, {}, ctx_.mapper)
            : snap.fused_mask.clone();
    auto count_forward_wl = [&](double dir_rad, const Point& origin) -> int {
        if (wl_probe.empty()) return 0;
        const int step = std::max(2, static_cast<int>(std::lround(3.0 * scale_)));
        const double r_min = 18.0 * scale_;
        const double r_max = 320.0 * scale_;
        const int w = wl_probe.width();
        const int h = wl_probe.height();
        const int x0 = std::max(0, static_cast<int>(origin.x - r_max));
        const int x1 = std::min(w - 1, static_cast<int>(origin.x + r_max));
        const int y0 = std::max(0, static_cast<int>(origin.y - r_max));
        const int y1 = std::min(h - 1, static_cast<int>(origin.y + r_max));
        const ImageView v = wl_probe.view();
        int hits = 0;
        for (int py = y0; py <= y1; py += step) {
            const std::uint8_t* row = v.row(py);
            for (int px = x0; px <= x1; px += step) {
                if (row[px] == 0) continue;
                const double dx = static_cast<double>(px) - origin.x;
                const double dy = static_cast<double>(py) - origin.y;
                const double dist = std::hypot(dx, dy);
                if (dist < r_min || dist > r_max) continue;
                if (std::abs(common::wrap_rad_pi(std::atan2(dy, dx) - dir_rad)) <= 0.65) {
                    ++hits;
                }
            }
        }
        return hits;
    };

    bool found_alt = false;
    double best_h = heading;
    int best_score = -1;
    for (double cand_h : kStartHeadings) {
        const auto cand_route = observe_internal(frame, cand_h, /*returning=*/false, nullptr, /*include_tiles=*/false);
        if (cand_route.status == RouteStatus::Follow) {
            const int score = count_forward_wl(cand_route.heading, cand_route.feet);
            if (!found_alt || score > best_score) {
                found_alt = true;
                best_score = score;
                best_h = cand_route.heading;
            }
        }
    }
    if (!found_alt) {
        return false;
    }
    const double yaw_deg = common::wrap_rad_pi(best_h - kUpHeadingRad) * (180.0 / kPi);
    if (std::abs(yaw_deg) < 25.0) {
        return false;
    }
    const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
    (void)drag_yaw_degrees(
        joy, yaw_deg, deg_per_px, make_woodcut_startup_yaw_config(),
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
    petit::detail::emit_info(
        ctx_,
        "白线砍树：起步检测到主白线偏角 " +
            std::to_string(static_cast<int>(std::lround(yaw_deg))) +
            "°，已转镜将白线对齐至屏幕上方");
    heading = kUpHeadingRad;
    wait(0.18);
    return true;
}

std::optional<bool> WoodcutHooks::on_startup_flip_180(const ImageView& frame,
                                                      const WhiteLineSnapshot& snap,
                                                      VirtualJoystick& joy,
                                                      double& heading) {
    if (snap.route.status != RouteStatus::End || done_ != 0) {
        return false;
    }
    const double back_h = common::wrap_rad_pi(heading + kPi);
    const auto back_route = observe_internal(frame, back_h, /*returning=*/false, nullptr, /*include_tiles=*/false);
    if (back_route.status != RouteStatus::Follow) {
        return false;
    }
    const double yaw_deg = common::wrap_rad_pi(back_route.heading - kUpHeadingRad) * (180.0 / kPi);
    const double turn_deg = (std::abs(yaw_deg) >= 25.0) ? yaw_deg : 180.0;
    const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
    (void)drag_yaw_degrees(
        joy, turn_deg, deg_per_px, make_woodcut_startup_yaw_config(),
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
    petit::detail::emit_info(ctx_, "白线砍树：起点朝向死路，已自动掉头 180° 对齐身后白线");
    heading = kUpHeadingRad;
    wait(0.18);
    return true;
}

WhiteLineHookResult WoodcutHooks::on_frame_observed(Image& /*frame*/,
                                                    int forward_steps,
                                                    const WhiteLineSnapshot& snap,
                                                    VirtualJoystick& joy) {
    const auto& route = snap.route;
    if (route.status == RouteStatus::End && (!route.station_side || leaving_)) {
        still_ = 0;
        return {};
    }

    if (pending_low_texture_verify_) {
        const bool route_progressed =
            route.station_side != 0 ||
            (has_prev_route_ &&
             (std::hypot(route.nearest.x - prev_nearest_.x, route.nearest.y - prev_nearest_.y) >= 2.0 * scale_ ||
              std::abs(common::wrap_rad_pi(route.heading - prev_heading_)) >= 0.03));
        if (route_progressed) {
            low_texture_steps_ = 0;
            step_progressed_ = true;
        } else if (++low_texture_steps_ > kMaxLowTextureFallbackSteps) {
            return {HookDecision::Abort, "低纹理路段连续移动未确认进展，已停止推杆"};
        }
    }

    // 弯向记忆（TURN_HINT）与转正退出门限：为直角弯脱线重获提供优先弯向。
    if (route.status == RouteStatus::Follow) {
        const double turn_rad = common::wrap_rad_pi(route.angle - observed_heading_);
        const double turn_deg = std::abs(turn_rad) * (180.0 / kPi);
        if (route.bend || turn_deg >= 32.0) {
            turn_hint_sign_ = (turn_rad >= 0.0) ? 1 : -1;
            turn_hint_decay_ = kTurnHintDecayFrames;
            pivot_turn_active_ = true;
        } else if (pivot_turn_active_ && turn_deg <= kPivotExitDeg) {
            pivot_turn_active_ = false;
        } else if (turn_hint_decay_ > 0 && --turn_hint_decay_ == 0) {
            turn_hint_sign_ = 0;
        }
    }

    if (leaving_) {
        // 每次采收后必须真实推进至少 2 步并重新经过普通白线，防止静止/抖动帧或离站跳过 tile 推理时过早解除冷却导致同站复砍。
        if (route.station_side ||
            std::hypot(route.nearest.x - route.feet.x, route.nearest.y - route.feet.y) > 22.0 * scale_) {
            clear_steps_ = 0;
        } else if (steps_since_harvest_ >= 2 && step_progressed_ && ++clear_steps_ >= 2) {
            leaving_ = false;
            chopped_row_side_mask_ = 0;
            chopped_row_mask_step_ = -1;
        }
    }

    // #762 密集树冠下身后晚露点位短距回退补砍（单次有界 <= 1.50s，且须远离刚砍站点 >= 6 步避免倒退复砍死循环）。
    if (behind_reveal_.found && !route.station_side && !leaving_ && forward_steps > 0 &&
        !backtrack_used_ && steps_since_last_harvest_ >= 6) {
        backtrack_used_ = true;
        const double back_angle = common::wrap_rad_pi(observed_heading_ + kPi);
        const double back_s = std::clamp(
            behind_reveal_.back_dist_720 / 220.0, 0.22, ChopTileThresholds::kBehindRevealMaxBackS);
        if (!stopped() && joy.step_move(back_angle, 0.72, back_s, /*release_after=*/true)) {
            joy.release_all();
            wait(0.12);
            return {HookDecision::SkipStep, ""};
        }
    }

    if (route.station_side && !leaving_) {
        still_ = 0;
        low_texture_steps_ = 0;
        pending_harvest_route_ = route;
        return {HookDecision::PauseAndAct, ""};
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_pause_act(Image& frame,
                                               double heading,
                                               VirtualJoystick& joy) {
    const LineObservation route = pending_harvest_route_;
    const int side_bit = (route.station_side < 0) ? 1 : 2;
    last_fatal_reason_.clear();
    const HarvestOutcome outcome = harvest(route, frame, joy, heading);
    if (outcome == HarvestOutcome::Fatal) {
        if (custom_deadline_reached()) {
            joy.release_all();
            return {HookDecision::Complete, "已达自定义最长时长"};
        }
        return {HookDecision::Abort, last_fatal_reason_};
    }
    if (outcome == HarvestOutcome::Done) {
        ++done_;
        chopped_row_side_mask_ |= side_bit;
        last_tree_step_ = trip_steps_;
        petit::detail::emit_woodcutting_progress(ctx_, done_, "confirmed");
        petit::detail::emit_info(ctx_, "站点命中已确认，本次完成 " + std::to_string(done_) + " 棵");
        if (eff_max_trees_ > 0 && done_ >= eff_max_trees_) {
            return {HookDecision::Complete,
                    cfg_.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限"};
        }
        if (route.status == RouteStatus::End && (!has_opposite_pair_ || chopped_row_side_mask_ == 3)) {
            return {HookDecision::Complete, "已完成开放路线末站"};
        }
    } else if (route.status == RouteStatus::End) {
        return (done_ > 0)
                   ? WhiteLineHookResult{HookDecision::Complete, "已到开放路线尽头"}
                   : WhiteLineHookResult{HookDecision::Abort, "已到尽头，未确认任何砍树站点"};
    }
    station_deadline_ = now() + cfg_.nav_timeout_per_tree_s;
    // 双侧对称沙土站点（左右同行两棵树）：砍完一侧后留在同行并屏蔽已砍侧，直接砍对侧树，不再跳过对侧。
    if (outcome == HarvestOutcome::Done && has_opposite_pair_ && chopped_row_side_mask_ != 3) {
        leaving_ = false;
        chopped_row_mask_step_ = trip_steps_;
    } else {
        leaving_ = true;
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    clear_steps_ = 0;
    steps_since_harvest_ = 0;
    steps_since_last_harvest_ = 0;
    pivot_turn_active_ = false;
    has_prev_route_ = false;
    return {};
}

WhiteLineHookResult WoodcutHooks::on_step_progress(int /*forward_steps*/,
                                                   const WhiteLineSnapshot& snap) {
    // 仅在真正向前跨步推进后累加有效航向变化（避开 State 1 两帧转角确认重算导致连转两个 90° 弯误报成环）。
    if (snap.route.status == RouteStatus::Follow) {
        total_turn_ += common::wrap_rad_pi(snap.route.heading - observed_heading_);
        if (std::abs(total_turn_) > 1.96 * kPi) {
            return {HookDecision::Abort, "路线疑似成环，防止重复采集"};
        }
    }
    if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
        return make_step_stop_result(stop_kind);
    }
    if (leaving_) {
        ++steps_since_harvest_;
    } else if (chopped_row_side_mask_ != 0 &&
               chopped_row_mask_step_ >= 0 && (trip_steps_ - chopped_row_mask_step_) >= 2) {
        chopped_row_side_mask_ = 0;
        chopped_row_mask_step_ = -1;
    }
    if (steps_since_last_harvest_ < 100) {
        ++steps_since_last_harvest_;
    }
    if (steps_since_last_harvest_ >= 6) {
        backtrack_used_ = false;
    }
    prev_nearest_ = snap.route.nearest;
    prev_heading_ = snap.route.heading;
    has_prev_route_ = true;
    return {};
}

WhiteLineHookResult WoodcutHooks::on_recovery_step(int side_sign) {
    if (side_sign != 0) {
        turn_hint_sign_ = side_sign;
        turn_hint_decay_ = kTurnHintDecayFrames;
    }
    if (const auto stop_kind = advance_and_check_steps(); stop_kind != StepStopKind::None) {
        return make_step_stop_result(stop_kind);
    }
    return {};
}

WhiteLineHookResult WoodcutHooks::on_corner_before_turn(Image& /*frame*/,
                                                        double /*heading*/,
                                                        VirtualJoystick& /*joy*/) {
    pivot_turn_active_ = false;
    has_prev_route_ = false;
    return {};
}

WhiteLineHookResult WoodcutHooks::on_dead_end(int /*uturn_count*/,
                                              Image& /*frame*/,
                                              double /*heading*/,
                                              VirtualJoystick& /*joy*/) {
    return (done_ > 0)
               ? WhiteLineHookResult{HookDecision::Complete, "已到开放路线尽头"}
               : WhiteLineHookResult{HookDecision::Abort, "已到尽头，未确认任何砍树站点"};
}

} // namespace petit::nav
