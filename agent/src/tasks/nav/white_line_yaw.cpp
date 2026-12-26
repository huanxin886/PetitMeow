#include "white_line_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit::nav {

using namespace wl_detail;

WhiteLineNavigator::WhiteLineNavigator(TaskContext& ctx,
                                       WhiteLineNavConfig cfg,
                                       IWhiteLineTaskHooks* hooks)
    : ctx_(ctx),
      cfg_(std::move(cfg)),
      hooks_(hooks),
      joy_(*ctx.touch, *ctx.mapper, *ctx.clock),
      safe_(ctx.mapper->safe_rect()),
      width_(ctx.mapper->frame_width()),
      height_(ctx.mapper->frame_height()),
      scale_(ctx.mapper->scale()),
      deadline_(ctx.clock->now_s() + cfg_.max_total_minutes * 60.0),
      stall_guard_(cfg_.stall_cfg) {
    joy_.set_external_stop_probe([this] { return stopped(); });
    load_hot_reload_tuning();
    // 若会话或全域已有实测转镜灵敏度标定，按比例缩放自适应初值，避免高敏设备首拍即 180° 过冲。
    if (const auto cal_dpp = global_calibrated_deg_per_camera_px720();
        cal_dpp.has_value() && std::isfinite(*cal_dpp) && *cal_dpp > 0.05) {
        const double ratio = kCameraBaseDegPerPx720 / (*cal_dpp);
        adaptive_yaw_px_per_deg_ = std::clamp(adaptive_yaw_px_per_deg_ * ratio, 0.55, 1.85);
        yaw_cal_ = YawSensitivity(1.0 / (*cal_dpp));
    }
    CornerTurnGateConfig gate_cfg{};
    gate_cfg.cooldown_s = cfg_.corner_cooldown_s;
    gate_cfg.opposite_bounce_lock_s = cfg_.opposite_bounce_lock_s;
    gate_cfg.opposite_bounce_min_steps = 2;
    gate_cfg.repeat_spot_lock_s = 2.2;
    gate_cfg.repeat_spot_min_steps = 1;
    gate_cfg.post_turn_exit_steps = cfg_.post_turn_exit_steps;
    gate_cfg.burst_reset_window_s = 0.0;
    corner_gate_ = CornerTurnGate(gate_cfg);
    if (cfg_.line_detector == "ai" && ctx_.coastal_ai != nullptr) {
        inland_ai_ = ctx_.coastal_ai->resolve_inland_segmenter("v7", ctx_.resolver);
    }
}

double WhiteLineNavigator::now() const { return ctx_.clock->now_s(); }
bool WhiteLineNavigator::stopped() const {
    return ctx_.should_stop() || now() >= deadline_ ||
           ctx_.mapper->safe_rect() != safe_ ||
           ctx_.mapper->frame_width() != width_ ||
           ctx_.mapper->frame_height() != height_;
}
void WhiteLineNavigator::wait(double s) {
    for (double left = s; left > 1e-5 && !stopped(); left -= 0.05) {
        ctx_.clock->sleep_s(std::min(0.05, left));
    }
}

Image WhiteLineNavigator::capture() {
    if (stopped()) return {};
    auto f = ctx_.frames->capture();
    if (!f.ok() || f.value.empty() || f.value.width() != width_ || f.value.height() != height_) {
        return {};
    }
    return std::move(f.value);
}

WhiteLineSnapshot WhiteLineNavigator::observe_snapshot(const ImageView& frame, bool line_only) {
    // 补齐转向/起步对齐/大角回正等独立抓帧子路径的 ScopedFramePerception 缺口；外层已绑定同帧时零开销复用。
    perception::FramePerception local_fp;
    std::optional<perception::onnx::ScopedFramePerception> local_fp_scope;
    if (!frame.empty() && !perception::onnx::ScopedFramePerception::matches_frame(frame)) {
        local_fp.reset_for_frame(frame, 0u);
        local_fp_scope.emplace(local_fp, /*detach_on_exit=*/true);
    }
    if (hooks_ != nullptr) {
        auto custom = line_only ? hooks_->custom_observe_line_only(frame, heading_)
                                : hooks_->custom_observe(frame, heading_);
        if (custom.has_value()) {
            return std::move(*custom);
        }
    }
    WhiteLineSnapshot snap{};
    snap.illum = estimate_ground_illumination(frame, safe_);

    Image nn_wl;
    Image nn_water;
    Image nn_soil;
    if (inland_ai_ != nullptr) {
        if (const auto seg = inland_ai_->segment(frame, frame.width(), frame.height());
            seg.has_value()) {
            if (!seg->white_line_mask.empty()) nn_wl = seg->white_line_mask.clone();
            if (!seg->water_mask_small.empty()) nn_water = seg->water_mask_small.clone();
            if (!seg->soil_mask.empty()) nn_soil = seg->soil_mask.clone();
        }
    }

    // 全时段融合掩膜（AI 语义 + 光照不变脊线 + 神经种子门控，完全不依赖时钟）
    snap.fused_mask = fuse_all_day_white_line_mask(
        frame, nn_wl.view(), nn_water.view(), ctx_.mapper, nn_soil.view());
    snap.water_mask = std::move(nn_water);
    snap.soil_mask = std::move(nn_soil);

    // 将全时段融合掩膜直接作为 neural_white_line_mask 喂给 observe_route（prefer_neural=true），
    // 这样 observe_route 复用统一的骨架追踪、躯干自遮挡桥接、弯道判定；
    // 同时以画面实时亮度（而非系统时钟）驱动 observe_route 内部沙土站点光照分支，彻底消除对系统时间的依赖。
    const int pixel_light_minute = (snap.illum.mean_luma >= 95.0) ? 720 : 1320;
    const bool detect_wood_stations = cfg_.wood_stations && !line_only;
    auto obs = observe_route(frame,
                             *ctx_.mapper,
                             heading_,
                             "white_line",
                             {},
                             /*server_minute=*/pixel_light_minute,
                             420,
                             960,
                             detect_wood_stations,
                             /*returning=*/false,
                             snap.fused_mask.view(),
                             snap.water_mask.view(),
                             snap.soil_mask.view(),
                             /*prefer_neural_white_line=*/!snap.fused_mask.empty());
    if (obs.status == RouteStatus::Lost && !snap.fused_mask.empty()) {
        const auto wide_obs = observe_route(frame,
                                            *ctx_.mapper,
                                            heading_,
                                            "white_line",
                                            {},
                                            /*server_minute=*/pixel_light_minute,
                                            420,
                                            960,
                                            detect_wood_stations,
                                            /*returning=*/true,
                                            snap.fused_mask.view(),
                                            snap.water_mask.view(),
                                            snap.soil_mask.view(),
                                            /*prefer_neural_white_line=*/true);
        if (wide_obs.status == RouteStatus::Follow || wide_obs.status == RouteStatus::End) {
            obs = wide_obs;
        }
    }

    snap.route = std::move(obs);
    populate_white_line_snapshot_arms(snap, scale_);
    return snap;
}

void drag_camera_yaw_calibrated(VirtualJoystick& joy,
                                double yaw_deg,
                                double deadzone_px,
                                double px_per_deg,
                                const std::function<bool()>& stop_probe,
                                const std::function<void(double)>& wait_fn) {
    (void)drag_yaw_calibrated(joy, yaw_deg, deadzone_px, px_per_deg, stop_probe, wait_fn);
}

void WhiteLineNavigator::drag_yaw_calibrated(double yaw_deg) {
    drag_camera_yaw_calibrated(
        joy_, yaw_deg, adaptive_yaw_deadzone_px_, adaptive_yaw_px_per_deg_,
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
}


namespace wl_detail {

// 统一罗盘臂扫描原语：遍历候选角度集合（相对正上方 -PI/2），返回最强白线方向（度）与臂像素数。
std::pair<double, int> find_best_arm_deg(const ImageView& mask,
                                         Point feet,
                                         double scale,
                                         std::span<const double> angles_deg,
                                         int prefer_sign) {
    if (mask.empty() || angles_deg.empty()) return {0.0, 0};
    int best_px = 0;
    double best_deg = 0.0;
    for (double deg : angles_deg) {
        const double ang = wrap_angle(kUpHeadingRad + deg * (kPi / 180.0));
        const int px = count_arm_pixels(mask, feet, scale, ang);
        const bool tie_prefer =
            (px == best_px && px > 0 && prefer_sign != 0 &&
             ((prefer_sign < 0 && deg < 0.0) || (prefer_sign > 0 && deg > 0.0)));
        if (px > best_px || tie_prefer) {
            best_px = px;
            best_deg = deg;
        }
    }
    return {best_deg, best_px};
}

} // namespace wl_detail

namespace {

// 测量脚底沿指定单位方向 (dir_x, dir_y) 的白线延伸距离（归一化至 720p 像素，供 PR #1047 180° 过冲判定复用）。
double measure_white_line_extent_720(const ImageView& mask,
                                     Point feet,
                                     double scale,
                                     double dir_x,
                                     double dir_y) noexcept {
    if (mask.empty() || mask.channels() != 1 || scale <= 0.0) return 0.0;
    double best = 0.0;
    for (double r = 20.0 * scale; r <= 240.0 * scale; r += 6.0 * scale) {
        int hits = 0;
        for (double off = -18.0 * scale; off <= 18.0 * scale; off += 3.0 * scale) {
            const int px = static_cast<int>(std::lround(feet.x + dir_x * r - dir_y * off));
            const int py = static_cast<int>(std::lround(feet.y + dir_y * r + dir_x * off));
            if (px >= 0 && px < mask.width() && py >= 0 && py < mask.height() &&
                mask.row(py)[px] != 0) {
                ++hits;
            }
        }
        if (hits >= 2) best = r / scale;
    }
    return best;
}

} // namespace

void WhiteLineNavigator::rotate_camera_to_vertical(double initial_turn_deg) {
    double turn_deg = initial_turn_deg;
    const int init_sign = (initial_turn_deg >= 0.0) ? 1 : -1;
    const bool is_quarter_turn =
        std::isfinite(initial_turn_deg) &&
        std::abs(initial_turn_deg) >= 65.0 && std::abs(initial_turn_deg) <= 115.0;
    bool overshoot_corrected = false;
    int final_up_px = 0;
    int final_status = -1;
    int final_rem_deg = 0;
    // 严格垂直回正模式（砍树开启）：
    // - 90° 拐角优先走自适应闭环 turn_quarter_closed_loop，彻底摆脱 182px 历史死区欠转/高敏 180° 过冲；
    // - 非 90° 缓弯/斜角按实测 px/deg 无死区转镜 + 闭环精调至正上方 ±align_tol_deg。
    if (cfg_.strict_vertical_align && !stopped()) {
        if (is_quarter_turn) {
            auto skew_fn_4fold = [this](const ImageView& fv) -> std::optional<double> {
                const auto probe_snap = observe_snapshot(fv, /*line_only=*/true);
                if (probe_snap.has_rail_angle && probe_snap.leg_rows >= 40) {
                    return probe_snap.rail_heading_err_deg;
                }
                return estimate_route_yaw_deg(fv, ctx_.mapper, /*clock_free=*/true);
            };
            joy_.release_all();
            (void)turn_quarter_closed_loop(
                ctx_, joy_, init_sign, yaw_cal_, skew_fn_4fold, {}, /*pitch_restore=*/false);
            heading_ = kUpHeadingRad;
            wait(0.14);

            if (!stopped()) {
                if (Image post = capture(); !post.empty()) {
                    WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
                    const ImageView pm = post_snap.fused_mask.empty() ? post_snap.route.mask.view()
                                                                      : post_snap.fused_mask.view();
                    Image fallback_wl;
                    ImageView ov_mask = pm;
                    if (ov_mask.empty()) {
                        fallback_wl = extract_soil_sandwich_white_line(post.view(), {}, ctx_.mapper);
                        ov_mask = fallback_wl.view();
                    }
                    if (!ov_mask.empty()) {
                        const double ahead_px =
                            measure_white_line_extent_720(ov_mask, post_snap.route.feet, scale_, 0.0, -1.0);
                        const double behind_px =
                            measure_white_line_extent_720(ov_mask, post_snap.route.feet, scale_, 0.0, 1.0);
                        const double left_px =
                            measure_white_line_extent_720(ov_mask, post_snap.route.feet, scale_, -1.0, 0.0);
                        const double right_px =
                            measure_white_line_extent_720(ov_mask, post_snap.route.feet, scale_, 1.0, 0.0);
                        const bool opposite_branch = (init_sign > 0 ? left_px : right_px) >= 55.0;
                        const bool expected_back_branch = (init_sign > 0 ? right_px : left_px) >= 55.0;
                        if (looks_like_corner_180_overshoot(
                                ahead_px, behind_px, opposite_branch, expected_back_branch, init_sign)) {
                            detail::emit_warn(
                                ctx_,
                                cfg_.task_label + "：闭环拐角检测到疑似 180° 过冲，自动反向纠偏 90°");
                            yaw_cal_.reset();
                            (void)turn_quarter_closed_loop(
                                ctx_, joy_, -init_sign, yaw_cal_, skew_fn_4fold, {},
                                /*pitch_restore=*/false);
                            wait(0.14);
                            if (Image re_post = capture(); !re_post.empty()) {
                                post = std::move(re_post);
                                post_snap = observe_snapshot(post.view(), /*line_only=*/true);
                            }
                        }
                    }
                    (void)try_fine_vertical_align(post, post_snap, /*max_iters=*/3, "转角后");
                    final_up_px = post_snap.up_px;
                    final_status = static_cast<int>(post_snap.route.status);
                    if (const auto sk = measure_line_skew_deg(post_snap, post.view()); sk.has_value()) {
                        final_rem_deg = static_cast<int>(std::lround(*sk));
                    }
                }
            }
            ++corner_turns_;
            stall_guard_.mark_non_cruise_event();
            const double eff_ppd = yaw_cal_.px_per_deg().value_or(
                1.0 / std::max(0.05, joy_.effective_deg_per_camera_px720()));
            detail::emit_info(
                ctx_,
                cfg_.task_label + "：闭环拐角转镜完成（初角=" +
                    std::to_string(static_cast<int>(std::lround(initial_turn_deg))) +
                    "°，转后状态=" + std::to_string(final_status) +
                    " 前臂=" + std::to_string(final_up_px) +
                    " 残余偏角=" + std::to_string(final_rem_deg) +
                    "° 标定ppd=" + std::to_string(static_cast<int>(std::lround(eff_ppd * 10.0)) / 10) +
                    "." + std::to_string(std::abs(static_cast<int>(std::lround(eff_ppd * 10.0))) % 10) +
                    "px/°）");
            return;
        }

        // 非 90° 缓弯/斜角转镜：按无死区标定灵敏度分块直推 + 前向锥补齐 + 闭环垂直精调。
        if (std::isfinite(initial_turn_deg) && std::abs(initial_turn_deg) >= cfg_.align_trigger_deg) {
            const double ppd = yaw_cal_.px_per_deg().value_or(
                1.0 / std::max(0.05, joy_.effective_deg_per_camera_px720()));
            SegmentedYawConfig seg_cfg{};
            seg_cfg.max_seg_px = 220.0;
            seg_cfg.min_rem_px = 0.5;
            seg_cfg.steps = 6;
            seg_cfg.step_dt_s = 0.018;
            seg_cfg.inter_seg_wait_s = 0.055;
            seg_cfg.wait_after_last = true;
            seg_cfg.release_before = true;
            seg_cfg.release_reason = TouchReleaseReason::SharpTurn;
            seg_cfg.stop_on_drag_fail = false;
            (void)drag_yaw_segmented(
                joy_, initial_turn_deg * ppd, seg_cfg,
                [this]() { return stopped(); },
                [this](double s) { wait(s); });
            heading_ = kUpHeadingRad;
            wait(0.16);
            if (!stopped()) {
                if (Image post = capture(); !post.empty()) {
                    WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
                    const ImageView pm = post_snap.fused_mask.empty() ? post_snap.route.mask.view()
                                                                      : post_snap.fused_mask.view();
                    if (!pm.empty()) {
                        const auto [fwd_deg, fwd_px] = find_best_arm_deg(
                            pm, post_snap.route.feet, scale_, kForwardCone75AnglesDeg, init_sign);
                        if (fwd_px >= 24 && std::abs(fwd_deg) > 42.0) {
                            (void)drag_yaw_segmented(
                                joy_, fwd_deg * 0.85 * ppd, seg_cfg,
                                [this]() { return stopped(); },
                                [this](double s) { wait(s); });
                            wait(0.16);
                            if (Image re_post = capture(); !re_post.empty()) {
                                post = std::move(re_post);
                                post_snap = observe_snapshot(post.view(), /*line_only=*/true);
                            }
                        }
                    }
                    (void)try_fine_vertical_align(post, post_snap, /*max_iters=*/4, "弯道转镜后");
                    final_up_px = post_snap.up_px;
                    final_status = static_cast<int>(post_snap.route.status);
                    if (const auto sk = measure_line_skew_deg(post_snap, post.view()); sk.has_value()) {
                        final_rem_deg = static_cast<int>(std::lround(*sk));
                    }
                }
            }
            ++corner_turns_;
            stall_guard_.mark_non_cruise_event();
            detail::emit_info(
                ctx_,
                cfg_.task_label + "：弯道闭环转镜完成（初角=" +
                    std::to_string(static_cast<int>(std::lround(initial_turn_deg))) +
                    "°，转后状态=" + std::to_string(final_status) +
                    " 前臂=" + std::to_string(final_up_px) +
                    " 残余偏角=" + std::to_string(final_rem_deg) + "°）");
            return;
        }
    }

    for (int iter = 0; iter < 3 && !stopped(); ++iter) {
        if (!std::isfinite(turn_deg) || std::abs(turn_deg) < 15.0) break;
        drag_yaw_calibrated(turn_deg);
        heading_ = kUpHeadingRad;
        wait(0.16);
        if (stopped()) break;

        Image f = capture();
        if (f.empty()) break;
        const auto snap = observe_snapshot(f.view(), /*line_only=*/true);
        final_up_px = snap.up_px;
        final_status = static_cast<int>(snap.route.status);
        const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();

        // PR #1047 L 形拐角 180° 过冲结构特征检测（必须先于 up_px >= 90 早退）：
        // 若高敏设备首拍转镜过冲 ~180° 对准旧来路，正前方虽有长直白线，但原拐角腿会出现在反侧且预期侧无线；
        // 命中时立刻收紧自适应灵敏度并反向纠偏 90°，防止原路走回。
        if (iter == 0 && is_quarter_turn && !overshoot_corrected) {
            Image fallback_wl;
            ImageView ov_mask = pm;
            if (ov_mask.empty()) {
                fallback_wl = extract_soil_sandwich_white_line(f.view(), {}, ctx_.mapper);
                ov_mask = fallback_wl.view();
            }
            if (!ov_mask.empty()) {
                const double ahead_px = measure_white_line_extent_720(ov_mask, snap.route.feet, scale_, 0.0, -1.0);
                const double behind_px = measure_white_line_extent_720(ov_mask, snap.route.feet, scale_, 0.0, 1.0);
                const double left_px = measure_white_line_extent_720(ov_mask, snap.route.feet, scale_, -1.0, 0.0);
                const double right_px = measure_white_line_extent_720(ov_mask, snap.route.feet, scale_, 1.0, 0.0);
                const bool opposite_branch = (init_sign > 0 ? left_px : right_px) >= 55.0;
                const bool expected_back_branch = (init_sign > 0 ? right_px : left_px) >= 55.0;
                if (looks_like_corner_180_overshoot(
                        ahead_px, behind_px, opposite_branch, expected_back_branch, init_sign)) {
                    overshoot_corrected = true;
                    adaptive_yaw_px_per_deg_ = std::clamp(adaptive_yaw_px_per_deg_ * 0.55, 0.55, 1.05);
                    adaptive_yaw_deadzone_px_ = std::clamp(adaptive_yaw_deadzone_px_ * 0.85, 110.0, 182.0);
                    adaptive_yaw_samples_ = 0;
                    detail::emit_warn(
                        ctx_, cfg_.task_label + "：检测到拐角疑似 180° 过冲，重置转向灵敏度并反向纠偏 90°");
                    turn_deg = -static_cast<double>(init_sign) * 90.0;
                    continue;
                }
            }
        }

        // 在线自适应灵敏度标定（抗发散保护）：
        // 仅在首拍 70°~105° 转镜后处于清晰 Follow 态（up_px >= 40 且 |残余偏角| <= 35°）时更新，
        // 严禁在 Ambiguous/Lost 态或粗分箱罗盘上更新导致正反馈发散；|残余偏角| <= 8° 视为已精准落入死区不抖动。
        if (iter == 0 && std::abs(initial_turn_deg) >= 70.0 && std::abs(initial_turn_deg) <= 105.0 &&
            snap.route.status == RouteStatus::Follow && snap.up_px >= 40 &&
            std::abs(snap.heading_err_deg) >= 8.0 && std::abs(snap.heading_err_deg) <= 35.0) {
            const double target_abs = std::abs(initial_turn_deg);
            const double actual_deg =
                target_abs - static_cast<double>(init_sign) * snap.heading_err_deg;
            if (actual_deg >= 55.0 && actual_deg <= 125.0) {
                const double ratio = std::clamp(target_abs / actual_deg, 0.82, 1.22);
                const double alpha_k = (adaptive_yaw_samples_ < 3) ? 0.28 : 0.18;
                const double alpha_dz = (adaptive_yaw_samples_ < 3) ? 0.08 : 0.05;
                adaptive_yaw_px_per_deg_ = std::clamp(
                    adaptive_yaw_px_per_deg_ * (1.0 - alpha_k + alpha_k * ratio), 0.65, 1.65);
                adaptive_yaw_deadzone_px_ = std::clamp(
                    adaptive_yaw_deadzone_px_ * (1.0 - alpha_dz + alpha_dz * ratio), 140.0, 210.0);
                ++adaptive_yaw_samples_;
            }
        }

        // 正上方直臂强劲且不弱于左右侧臂时立即结束，无需多拍补转
        if (snap.up_px >= 90 && snap.up_px >= std::max(snap.left_px, snap.right_px)) {
            final_rem_deg = (snap.route.status == RouteStatus::Follow)
                                ? static_cast<int>(std::lround(snap.heading_err_deg))
                                : 0;
            heading_ = (snap.route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) <= 26.0)
                           ? snap.route.heading
                           : kUpHeadingRad;
            break;
        }
        if (snap.route.status == RouteStatus::Follow) {
            final_rem_deg = static_cast<int>(std::lround(snap.heading_err_deg));
            // 残余偏角 <= 26° 且前臂清晰时直接交由连续直行摇杆边走边纠偏，避免停步二次微调过冲
            if (std::abs(snap.heading_err_deg) <= 26.0 && snap.up_px >= 45) {
                heading_ = snap.route.heading;
                break;
            }
            if (std::abs(snap.heading_err_deg) <= 65.0 && iter < 2) {
                const double damp = (std::abs(snap.heading_err_deg) < 45.0) ? 0.80 : 0.92;
                turn_deg = snap.heading_err_deg * damp;
                continue;
            }
        }
        // 非 Follow 态或偏角仍大时，仅在前半平面 [-75°, +75°] 闭环微调至正上方 12 点钟，
        // 严禁扫到身后 ±120°~180° 旧来路导致过早退出或反向回转。
        if (iter < 2 && !pm.empty()) {
            const auto [fwd_deg, fwd_px] =
                find_best_arm_deg(pm, snap.route.feet, scale_, kForwardCone75AnglesDeg, init_sign);
            if (fwd_px >= 24 && std::abs(fwd_deg) >= 18.0) {
                final_rem_deg = static_cast<int>(std::lround(fwd_deg));
                const double damp = (std::abs(fwd_deg) < 45.0) ? 0.80 : 0.92;
                turn_deg = fwd_deg * damp;
                continue;
            }
        }
        if (snap.up_px >= 45 && snap.up_px >= std::max(snap.left_px, snap.right_px)) {
            heading_ = kUpHeadingRad;
            break;
        }
        break;
    }
    ++corner_turns_;
    stall_guard_.mark_non_cruise_event();
    if (cfg_.strict_vertical_align && !stopped()) {
        if (Image post = capture(); !post.empty()) {
            WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
            if (try_fine_vertical_align(post, post_snap, /*max_iters=*/3, "转角后")) {
                final_up_px = post_snap.up_px;
                final_status = static_cast<int>(post_snap.route.status);
                if (const auto sk = measure_line_skew_deg(post_snap, post.view()); sk.has_value()) {
                    final_rem_deg = static_cast<int>(std::lround(*sk));
                }
            }
        }
    }
    const int k_x100 = static_cast<int>(std::lround(adaptive_yaw_px_per_deg_ * 100.0));
    detail::emit_info(
        ctx_,
        cfg_.task_label + "：转镜校准完成（初角=" +
            std::to_string(static_cast<int>(std::lround(initial_turn_deg))) +
            "°，转后状态=" + std::to_string(final_status) +
            " 前臂=" + std::to_string(final_up_px) +
            " 残余偏角=" + std::to_string(final_rem_deg) +
            "° 自适应dz=" + std::to_string(static_cast<int>(std::lround(adaptive_yaw_deadzone_px_))) +
            "px k=" + std::to_string(k_x100 / 100) + "." +
            (k_x100 % 100 < 10 ? "0" : "") + std::to_string(k_x100 % 100) + "）");
}

void WhiteLineNavigator::rotate_camera_180() {
    if (cfg_.strict_vertical_align && !stopped()) {
        auto skew_fn_4fold = [this](const ImageView& fv) -> std::optional<double> {
            const auto probe_snap = observe_snapshot(fv, /*line_only=*/true);
            if (probe_snap.has_rail_angle && probe_snap.leg_rows >= 40) {
                return probe_snap.rail_heading_err_deg;
            }
            return estimate_route_yaw_deg(fv, ctx_.mapper, /*clock_free=*/true);
        };
        joy_.release_all();
        (void)turn_quarter_closed_loop(
            ctx_, joy_, 2, yaw_cal_, skew_fn_4fold, {}, /*pitch_restore=*/false);
    } else {
        drag_yaw_calibrated(180.0);
    }
    wait(0.18);
    heading_ = kUpHeadingRad;
    ++uturns_;
    stall_guard_.mark_non_cruise_event();
    if (cfg_.strict_vertical_align && !stopped()) {
        if (Image post = capture(); !post.empty()) {
            WhiteLineSnapshot post_snap = observe_snapshot(post.view(), /*line_only=*/true);
            (void)try_fine_vertical_align(post, post_snap, /*max_iters=*/3, "掉头后");
        }
    }
    if (hooks_ != nullptr) {
        hooks_->on_corner_turned(2);
    }
}

namespace {

constexpr double kStartRailMaxPx720 = 70.0;
constexpr double kStartRecenterMaxPx720 = 170.0;
constexpr double kStartBranchMaxDyPx720 = 95.0;
constexpr int kStartOrthoProbeMinPx720 = 600;
constexpr double kLegGoesOnPx720 = 40.0;
constexpr double kLineYawFallbackDeg = 10.0;
constexpr int kLineSkewMinRows = 60;
constexpr int kLineYawRecoveryMinPx = 600;
constexpr int kLineYawRecoveryMaxIters = 4;
constexpr int kLineYawRecoveryMaxAttempts = 2;

bool has_aligned_startup_leg(const WhiteLineSnapshot& snap, int dead_end_up_max_px) noexcept {
    const bool on_leg =
        snap.rail_x_720.has_value() && std::abs(snap.lateral_offset_720) <= kStartRailMaxPx720;
    const bool goes_on =
        snap.ahead_px_720 >= kLegGoesOnPx720 || snap.up_px >= dead_end_up_max_px;
    if (snap.route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) < 38.0) {
        return !snap.rail_x_720.has_value() || std::abs(snap.lateral_offset_720) <= kStartRailMaxPx720;
    }
    return on_leg && goes_on;
}

} // namespace

bool WhiteLineNavigator::try_startup_recenter_off_line(Image& frame,
                                                       WhiteLineSnapshot& snap,
                                                       std::string_view log_tag,
                                                       bool log_offset) {
    const bool visible_leg =
        snap.ahead_px_720 >= kLegGoesOnPx720 ||
        snap.behind_px_720 >= kLegGoesOnPx720 ||
        snap.up_px >= cfg_.dead_end_up_max_px;
    if (!snap.rail_x_720.has_value() || !visible_leg) {
        return false;
    }
    const double abs_off = std::abs(snap.lateral_offset_720);
    if (abs_off <= kStartRailMaxPx720 || abs_off > kStartRecenterMaxPx720) {
        return false;
    }
    if (log_offset) {
        detail::emit_info(
            ctx_,
            cfg_.task_label + "：启动位置偏离白线 " +
                std::to_string(static_cast<int>(std::lround(snap.lateral_offset_720))) +
                "px，先横移回到线上。");
    }
    bool pulsed = false;
    for (int pulse = 0; pulse < 2 && !stopped(); ++pulse) {
        if (!snap.rail_x_720.has_value()) break;
        const double lat = snap.lateral_offset_720;
        if (std::abs(lat) <= kStartRailMaxPx720 || std::abs(lat) > kStartRecenterMaxPx720) {
            break;
        }
        const double move_ang = (lat > 0.0) ? 0.0 : kPi;
        const double dur = std::clamp((std::abs(lat) - 20.0) / 260.0, 0.14, 0.42);
        joy_.release_all();
        if (!joy_.step_move(move_ang, 0.78, dur, /*release_after=*/true)) {
            break;
        }
        pulsed = true;
        wait(0.10);
        if (Image next = capture(); !next.empty()) {
            frame = std::move(next);
            snap = observe_snapshot(frame.view(), /*line_only=*/true);
        } else {
            break;
        }
    }
    if (pulsed && !log_tag.empty()) {
        detail::emit_info(
            ctx_,
            cfg_.task_label + "：" + std::string(log_tag) + "横移回线完成（残余偏移=" +
                std::to_string(static_cast<int>(std::lround(snap.lateral_offset_720))) + "px）");
    }
    return pulsed;
}

bool WhiteLineNavigator::run_startup_align(Image& frame, WhiteLineSnapshot& snap) {
    // 1. 优先尝试业务自定义起步对齐（如砍树四向主白线探测）；转镜后自动复查是否偏离白线 70..170px。
    const auto custom_align =
        hooks_ ? hooks_->on_startup_align(frame.view(), snap, joy_, heading_) : std::nullopt;
    if (custom_align.has_value() && *custom_align) {
        if (Image post = capture(); !post.empty()) {
            frame = std::move(post);
            snap = observe_snapshot(frame.view(), /*line_only=*/true);
            (void)try_startup_recenter_off_line(frame, snap, "启动转角后", /*log_offset=*/false);
            if (cfg_.strict_vertical_align) {
                (void)try_fine_vertical_align(frame, snap, /*max_iters=*/4, "起步转角后");
            }
        }
        stall_guard_.mark_non_cruise_event();
        return true;
    }

    // 2. 起步恢复 1：人物站在白线旁侧 70..170px（例如站在砍树沙土砖上）-> 最多 2 次横移脉冲回到线上。
    if (!has_aligned_startup_leg(snap, cfg_.dead_end_up_max_px)) {
        if (try_startup_recenter_off_line(frame, snap, "启动", /*log_offset=*/true)) {
            stall_guard_.mark_non_cruise_event();
            return true;
        }
    }

    // 3. 起步恢复 2：前方无直腿时，先检查 |dy| <= 95px 水平近分支并转向；
    //    若无竖直主腿且总白线像素 >= 600，则正交试探 +90°（试探后可横移回线，未找到前向主腿则回滚 -90°）。
    if (!has_aligned_startup_leg(snap, cfg_.dead_end_up_max_px) && cfg_.allow_corner_turns) {
        if (snap.has_near_branch && snap.near_branch_side != 0 &&
            std::abs(snap.near_branch_dy_720) <= kStartBranchMaxDyPx720) {
            const double turn_deg = static_cast<double>(snap.near_branch_side) * 90.0;
            detail::emit_info(
                ctx_,
                cfg_.task_label + "：起步前方无直腿但在脚下 " +
                    std::to_string(static_cast<int>(std::lround(snap.near_branch_dy_720))) +
                    "px 处检测到水平分支，转镜 " + (snap.near_branch_side < 0 ? "左转 90°" : "右转 90°"));
            rotate_camera_to_vertical(turn_deg);
            if (Image post = capture(); !post.empty()) {
                frame = std::move(post);
                snap = observe_snapshot(frame.view(), /*line_only=*/true);
                (void)try_startup_recenter_off_line(frame, snap, "启动转角后", /*log_offset=*/false);
            }
            stall_guard_.mark_non_cruise_event();
            return true;
        }
        const int eff_line_px = std::max(snap.line_px, snap.route.line_px);
        if (!snap.rail_x_720.has_value() && eff_line_px >= kStartOrthoProbeMinPx720) {
            joy_.release_all();
            drag_yaw_calibrated(90.0);
            heading_ = kUpHeadingRad;
            wait(0.16);
            Image probe_frame = capture();
            WhiteLineSnapshot probe_snap{};
            bool found_leg = false;
            if (!probe_frame.empty()) {
                probe_snap = observe_snapshot(probe_frame.view(), /*line_only=*/true);
                if (!has_aligned_startup_leg(probe_snap, cfg_.dead_end_up_max_px)) {
                    (void)try_startup_recenter_off_line(
                        probe_frame, probe_snap, "启动转角后", /*log_offset=*/false);
                }
                found_leg = has_aligned_startup_leg(probe_snap, cfg_.dead_end_up_max_px);
            }
            if (found_leg) {
                frame = std::move(probe_frame);
                snap = std::move(probe_snap);
                ++corner_turns_;
                stall_guard_.mark_non_cruise_event();
                detail::emit_info(ctx_, cfg_.task_label + "：起步正交试探 +90° 已锁定前向白线");
                return true;
            }
            // 未找到有效前向主腿，立即回转 -90° 恢复原视角避免把镜头甩偏。
            drag_yaw_calibrated(-90.0);
            heading_ = kUpHeadingRad;
            wait(0.16);
            detail::emit_info(ctx_, cfg_.task_label + "：起步正交试探 +90° 未见前向白线，已回转 -90° 复原");
        }
    }

    // 4. 默认 12 扇区罗盘对齐兜底（仅当业务钩子未接管 custom_align 且起步尚无正前主腿时启用，
    //    防止已基本对正但正前/身后对称满长时被排在首位的 -180° 抢平局误倒转 180°）。
    if (!has_aligned_startup_leg(snap, cfg_.dead_end_up_max_px) &&
        !custom_align.has_value() && cfg_.allow_corner_turns) {
        const int pref = hooks_ ? hooks_->preferred_turn_sign() : 0;
        const ImageView am = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();
        const auto [best_deg, best_px] =
            find_best_arm_deg(am, snap.route.feet, scale_, kDominantCompassAnglesDeg, pref);
        if (best_px >= 12 && std::abs(best_deg) >= 25.0) {
            detail::emit_info(
                ctx_,
                cfg_.task_label + "：起步白线偏离正上方 " +
                    std::to_string(static_cast<int>(std::lround(best_deg))) +
                    "°，主动转镜对齐……");
            rotate_camera_to_vertical(best_deg);
            if (Image post = capture(); !post.empty()) {
                frame = std::move(post);
                snap = observe_snapshot(frame.view(), /*line_only=*/true);
                (void)try_startup_recenter_off_line(frame, snap, "启动转角后", /*log_offset=*/false);
            }
            stall_guard_.mark_non_cruise_event();
            return true;
        }
    }

    // 5. 严格垂直回正模式兜底：起步白线处于 7°..46° 中小倾斜区间时，直接闭环转正至正上方 12 点 ±align_tol_deg。
    if (cfg_.strict_vertical_align &&
        try_fine_vertical_align(frame, snap, /*max_iters=*/4, "起步")) {
        return true;
    }
    return false;
}

std::optional<double> WhiteLineNavigator::measure_line_skew_deg(const WhiteLineSnapshot& snap,
                                                                const ImageView& frame) const {
    if (snap.has_rail_angle && snap.leg_rows >= 40) {
        return snap.rail_heading_err_deg;
    }
    // 脱离竖直 RANSAC 斜率窗（>21.8°）时优先取无历史平滑滞后的瞬时 4 折路网偏角，缺测时回退局部航向偏角。
    if (!frame.empty()) {
        if (const auto est = estimate_route_yaw_deg(frame, ctx_.mapper, /*clock_free=*/true);
            est.has_value() && std::isfinite(*est)) {
            return *est;
        }
    }
    if (snap.route.status == RouteStatus::Follow && snap.up_px >= 20 &&
        std::abs(snap.heading_err_deg) <= 48.0) {
        return snap.heading_err_deg;
    }
    if (snap.route.status == RouteStatus::Follow && std::abs(snap.heading_err_deg) <= 48.0) {
        return snap.heading_err_deg;
    }
    return std::nullopt;
}

bool WhiteLineNavigator::try_fine_vertical_align(Image& frame,
                                                 WhiteLineSnapshot& snap,
                                                 int max_iters,
                                                 std::string_view phase_label) {
    if (!cfg_.strict_vertical_align || !cfg_.allow_corner_turns || stopped() || frame.empty()) {
        return false;
    }
    const auto init_skew = measure_line_skew_deg(snap, frame.view());
    if (!init_skew.has_value() || !std::isfinite(*init_skew)) {
        return false;
    }
    const double abs_init = std::abs(*init_skew);
    if (abs_init < cfg_.align_trigger_deg || abs_init > 46.0) {
        return false;
    }
    detail::emit_info(
        ctx_,
        cfg_.task_label + "：" + std::string(phase_label) + "检测到白线倾斜 " +
            std::to_string(static_cast<int>(std::lround(*init_skew))) +
            "°，闭环转正视角至屏幕正上方……");
    joy_.release_all();
    auto skew_fn = [this](const ImageView& fv) -> std::optional<double> {
        const auto probe_snap = observe_snapshot(fv, /*line_only=*/true);
        return measure_line_skew_deg(probe_snap, fv);
    };
    (void)align_camera_to_line_closed_loop(
        ctx_, joy_, yaw_cal_, skew_fn, std::max(1, max_iters), cfg_.align_tol_deg, {},
        /*pitch_restore=*/false);
    heading_ = kUpHeadingRad;
    stall_guard_.mark_non_cruise_event();
    last_fine_align_s_ = now();
    fine_align_tilt_frames_ = 0;
    fine_align_tilt_sign_ = 0;

    if (Image refreshed = capture(); !refreshed.empty()) {
        frame = std::move(refreshed);
        snap = observe_snapshot(frame.view(), /*line_only=*/false);
        const auto post_skew = measure_line_skew_deg(snap, frame.view());
        const double post_abs =
            (post_skew.has_value() && std::isfinite(*post_skew)) ? std::abs(*post_skew) : abs_init;
        if (post_abs <= cfg_.align_tol_deg + 1.5 || (abs_init - post_abs) >= 2.5) {
            fine_align_fail_streak_ = 0;
        } else {
            ++fine_align_fail_streak_;
        }
        PETIT_DBG_LOG(ctx_, "[WHITELINE] fine_align phase=" + std::string(phase_label) +
                                " before=" + std::to_string(static_cast<int>(std::lround(*init_skew))) +
                                " after=" +
                                (post_skew.has_value()
                                     ? std::to_string(static_cast<int>(std::lround(*post_skew)))
                                     : std::string("na")) +
                                " fail_streak=" + std::to_string(fine_align_fail_streak_));
    }
    return true;
}

bool WhiteLineNavigator::try_diagonal_yaw_recovery(Image& frame, WhiteLineSnapshot& snap) {
    if (!cfg_.allow_corner_turns || stopped() || frame.empty() ||
        diag_yaw_recoveries_ >= kLineYawRecoveryMaxAttempts) {
        return false;
    }
    const int eff_line_px = std::max(snap.line_px, snap.route.line_px);
    const int eff_leg_rows = std::max(snap.leg_rows, snap.route.leg_rows);
    const bool branches_visible =
        snap.has_near_branch ||
        snap.left_px >= cfg_.corner_arm_min_px ||
        snap.right_px >= cfg_.corner_arm_min_px;
    const bool lost_leg =
        (snap.route.status == RouteStatus::Lost) || !snap.rail_x_720.has_value();
    if (branches_visible || eff_line_px < kLineYawRecoveryMinPx ||
        (!lost_leg && eff_leg_rows >= kLineSkewMinRows)) {
        return false;
    }

    const auto est = estimate_route_yaw_deg(frame.view(), ctx_.mapper, /*clock_free=*/true);
    if (!est.has_value() || !std::isfinite(*est) || std::abs(*est) <= kLineYawFallbackDeg) {
        return false;
    }

    ++diag_yaw_recoveries_;
    detail::emit_info(
        ctx_,
        cfg_.task_label + "：白线大幅偏斜（" +
            std::to_string(static_cast<int>(std::lround(*est))) +
            "°），按任意角估算闭环回正镜头（第 " +
            std::to_string(diag_yaw_recoveries_) + "/" +
            std::to_string(kLineYawRecoveryMaxAttempts) + " 次）……");
    joy_.release_all();
    auto skew_fn = [this](const ImageView& fv) -> std::optional<double> {
        const auto probe_snap = observe_snapshot(fv, /*line_only=*/true);
        return measure_line_skew_deg(probe_snap, fv);
    };
    (void)align_camera_to_line_closed_loop(
        ctx_, joy_, yaw_cal_, skew_fn, kLineYawRecoveryMaxIters, kYawAlignTolDeg, {}, /*pitch_restore=*/false);
    heading_ = kUpHeadingRad;
    stall_guard_.mark_non_cruise_event();

    bool converged = false;
    if (Image refreshed = capture(); !refreshed.empty()) {
        frame = std::move(refreshed);
        snap = observe_snapshot(frame.view(), /*line_only=*/false);
        const int post_leg_rows = std::max(snap.leg_rows, snap.route.leg_rows);
        if (snap.route.status == RouteStatus::Follow && post_leg_rows >= kLineSkewMinRows) {
            converged = true;
        } else {
            const auto post_est = estimate_route_yaw_deg(frame.view(), ctx_.mapper, /*clock_free=*/true);
            if (post_est.has_value() && std::isfinite(*post_est) &&
                std::abs(*post_est) <= kLineYawFallbackDeg) {
                converged = true;
            }
        }
    }
    return converged;
}

bool WhiteLineNavigator::advance_step_or_cruise(const LineObservation& step_route, bool force_step) {
    if (stopped()) return false;
    if (cfg_.continuous_cruise && joy_.is_multitouch() && !force_step) {
        // 持续持杆巡航：不松手、不重复吃 65ms 落指驻留，彻底消除微步停顿与受阻误报
        if (!route_cruise(ctx_, joy_, step_route, /*smooth_bend_mode=*/step_route.bend,
                          /*sprint_requested=*/false)) {
            return false;
        }
        wait(step_route.bend ? 0.16 : 0.22);
        return !stopped();
    }
    if (cfg_.use_route_step_primitive) {
        const bool moved = route_step(ctx_, joy_, step_route);
        return moved && !stopped();
    }
    // 无障碍单指或显式步进模式：加长单步推杆时长 (>= 0.26s)，避免 < 0.1s 微步
    const double dur = step_route.bend ? 0.26 : 0.34;
    const double mag = step_route.bend ? 0.84 : 1.0;
    const bool moved = joy_.step_move(step_route.angle, mag, dur, /*release_after=*/true);
    return moved && !stopped();
}

void WhiteLineNavigator::load_hot_reload_tuning() {
    // 1. 优先加载 TaskProfile（base -> hotfix -> overrides），按任务来源选择 fishing.json 或 flower.json 对应节。
    if (ctx_.resolver != nullptr) {
        if (cfg_.profile_rel_path == "task_profiles/flower.json") {
            if (const auto prof = load_flower_tuning_profile(ctx_.resolver); prof != nullptr && prof->has_data) {
                apply_white_line_tuning_profile(prof->white_line, cfg_);
                stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
            }
        } else if (cfg_.profile_rel_path == "task_profiles/fishing.json") {
            if (const auto prof = load_fishing_tuning_profile(ctx_.resolver); prof != nullptr && prof->has_data) {
                const WhiteLineTuningProfile& wl =
                    (cfg_.profile_section == "pond_white_line") ? prof->pond_white_line : prof->white_line;
                apply_white_line_tuning_profile(wl, cfg_);
                stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
            }
        }
    }

    // 2. 可选本地调试覆盖文件（有界读取，避免大文件 OOM）。
    if (cfg_.hot_reload_path.empty()) return;
    constexpr std::size_t kMaxWhiteLineTuningBytes = 256u * 1024u;
    std::string text;
    if (!common::read_bounded_file(cfg_.hot_reload_path, kMaxWhiteLineTuningBytes, text)) return;
    const auto parsed = parse_json(text);
    if (!parsed.ok() || !parsed.value.is_object()) return;
    const JsonValue& o = parsed.value;
    if (const auto* v = o.find("dead_end_mode")) cfg_.dead_end_mode = v->as_string_or(cfg_.dead_end_mode);
    if (const auto* v = o.find("max_steps")) cfg_.max_steps = std::max(0, v->as_int(cfg_.max_steps));
    if (const auto* v = o.find("continuous_cruise")) cfg_.continuous_cruise = v->as_bool(cfg_.continuous_cruise);
    if (const auto* v = o.find("corner_arm_min_px")) {
        cfg_.corner_arm_min_px = std::clamp(v->as_int(cfg_.corner_arm_min_px), 8, 80);
    }
    if (const auto* v = o.find("up_straight_guard_px")) {
        cfg_.up_straight_guard_px = std::clamp(v->as_int(cfg_.up_straight_guard_px), 6, 80);
    }
    if (const auto* v = o.find("yaw_deadzone_px")) {
        cfg_.yaw_deadzone_px = std::clamp(v->as_double(cfg_.yaw_deadzone_px), 0.0, 200.0);
    }
    if (const auto* v = o.find("yaw_deg_per_px")) {
        cfg_.yaw_deg_per_px = std::clamp(v->as_double(cfg_.yaw_deg_per_px), 0.10, 1.00);
    }
    if (const auto* v = o.find("stall_min_window_s")) {
        cfg_.stall_cfg.min_window_s = std::clamp(v->as_double(cfg_.stall_cfg.min_window_s), 0.8, 5.0);
        stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
    }
    if (const auto* v = o.find("stall_confirm_s")) {
        cfg_.stall_cfg.stall_confirm_s = std::clamp(v->as_double(cfg_.stall_cfg.stall_confirm_s), 1.5, 8.0);
        stall_guard_ = SlidingWindowStallGuard(cfg_.stall_cfg);
    }
}

WhiteLineRunStats WhiteLineNavigator::finish_ok(std::string_view reason) {
    joy_.release_all();
    WhiteLineRunStats st{};
    st.completed = true;
    st.reason = std::string(reason);
    st.forward_steps = forward_steps_;
    st.corner_turns = corner_turns_;
    st.uturns = uturns_;
    st.pause_actions = pause_actions_;
    return st;
}

WhiteLineRunStats WhiteLineNavigator::finish_err(std::string_view reason) {
    joy_.release_all();
    if (!reason.empty() && !ctx_.should_stop()) {
        detail::emit_err(ctx_, cfg_.task_label + "中止：" + std::string(reason));
    }
    WhiteLineRunStats st{};
    st.completed = false;
    st.reason = std::string(reason);
    st.forward_steps = forward_steps_;
    st.corner_turns = corner_turns_;
    st.uturns = uturns_;
    st.pause_actions = pause_actions_;
    return st;
}


} // namespace petit::nav
