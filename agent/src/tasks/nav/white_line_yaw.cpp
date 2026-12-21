#include "white_line_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <vector>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/json_lite.hpp"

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
    if (cfg_.line_detector == "ai" && ctx_.coastal_ai != nullptr) {
        inland_ai_ = ctx_.coastal_ai->resolve_inland_segmenter("v7", ctx_.resolver);
    }
}

double WhiteLineNavigator::now() const { return ctx_.clock->now_s(); }
bool WhiteLineNavigator::stopped() const { return ctx_.should_stop() || now() >= deadline_; }
void WhiteLineNavigator::wait(double s) { ctx_.clock->sleep_s(s); }

Image WhiteLineNavigator::capture() {
    auto f = ctx_.frames->capture();
    if (!f.ok() || f.value.empty() || f.value.width() != width_ || f.value.height() != height_) {
        return {};
    }
    return std::move(f.value);
}

WhiteLineSnapshot WhiteLineNavigator::observe_snapshot(const ImageView& frame) {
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
    auto obs = observe_route(frame,
                             *ctx_.mapper,
                             heading_,
                             "white_line",
                             {},
                             /*server_minute=*/pixel_light_minute,
                             420,
                             960,
                             cfg_.wood_stations,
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
                                            cfg_.wood_stations,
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
    const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();
    if (!pm.empty()) {
        snap.up_px = count_arm_pixels(pm, snap.route.feet, scale_, kUpHeadingRad);
        snap.left_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad - kPi * 0.5));
        snap.right_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad + kPi * 0.5));
        snap.down_px = count_arm_pixels(pm, snap.route.feet, scale_, wrap_angle(kUpHeadingRad + kPi));
    }
    snap.heading_err_deg = rad_to_deg(wrap_angle(snap.route.heading - kUpHeadingRad));
    return snap;
}

void drag_camera_yaw_calibrated(VirtualJoystick& joy,
                                double yaw_deg,
                                double deadzone_px,
                                double px_per_deg,
                                const std::function<bool()>& stop_probe,
                                const std::function<void(double)>& wait_fn) {
    if (!std::isfinite(yaw_deg) || std::abs(yaw_deg) < 12.0) return;
    const double sign = (yaw_deg >= 0.0) ? 1.0 : -1.0;
    const double abs_deg = std::abs(yaw_deg);
    const double dz = std::clamp(deadzone_px, 80.0, 230.0);
    const double k = std::clamp(px_per_deg, 0.45, 2.50);
    // 自适应镜头水平转镜曲线：dx = eff_dz + |deg| * k（小角 <45° 平滑收紧死区防止微调过冲；>120° 才拆多拍，
    // 单拍 dx 严格 <= 275px < kMaxCameraSegDx720(280)，避免 drag_camera 内部静默拆成 2 段导致过转与双倍耗时）。
    const int chunks = (abs_deg > 120.0)
                           ? std::clamp(static_cast<int>(std::ceil(abs_deg / 95.0)), 2, 4)
                           : 1;
    const double per_chunk_deg = abs_deg / static_cast<double>(chunks);
    const double eff_dz = (per_chunk_deg < 45.0)
                              ? (dz * (0.82 + 0.18 * (per_chunk_deg / 45.0)))
                              : dz;
    const double chunk_dx = sign * std::clamp(eff_dz + per_chunk_deg * k, 130.0, 275.0);
    joy.release_all(TouchReleaseReason::SharpTurn);
    for (int ci = 0; ci < chunks && (!stop_probe || !stop_probe()); ++ci) {
        (void)joy.drag_camera(chunk_dx, 0.0, 8, 0.012, /*resume_move=*/false);
        if (wait_fn) wait_fn(0.08); // 纯镜头旋转渲染稳定节拍，触控跨指防吞由 L0 TouchGuard 统一保障
    }
}

void WhiteLineNavigator::drag_yaw_calibrated(double yaw_deg) {
    drag_camera_yaw_calibrated(
        joy_, yaw_deg, adaptive_yaw_deadzone_px_, adaptive_yaw_px_per_deg_,
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
}


namespace wl_detail {

// 12 扇区（30° 步进）罗盘臂探测：在拐角/歧义/丢线态仍能精准读出最强白线延伸方向
std::pair<double, int> find_dominant_arm_deg(const ImageView& mask,
                                             Point feet,
                                             double scale,
                                             int prefer_sign) {
    if (mask.empty()) return {0.0, 0};
    int best_px = -1;
    double best_deg = 0.0;
    for (int k = 0; k < 12; ++k) {
        const double deg = -180.0 + static_cast<double>(k) * 30.0;
        const double ang = wrap_angle(kUpHeadingRad + deg * (kPi / 180.0));
        const int px = count_arm_pixels(mask, feet, scale, ang);
        const bool tie_prefer =
            (px == best_px && prefer_sign != 0 &&
             ((prefer_sign < 0 && deg < 0.0) || (prefer_sign > 0 && deg > 0.0)));
        if (px > best_px || tie_prefer) {
            best_px = px;
            best_deg = deg;
        }
    }
    return {best_deg, std::max(0, best_px)};
}

// 非后向宽角罗盘探测：扫描 [-105°, -30°] 与 [+30°, +105°]（排除 ±120°~180° 身后来路），
// 防止因相机残余偏角导致 90° 拐角落在 ±100°~±110° 时被狭角 left_px/right_px 漏检，同时不把真尽头的来路误判为拐角
std::pair<double, int> find_side_compass_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 int prefer_sign) {
    if (mask.empty()) return {0.0, 0};
    constexpr double kAnglesDeg[] = {-105.0, -90.0, -60.0, -30.0, 30.0, 60.0, 90.0, 105.0};
    int best_px = 0;
    double best_deg = 0.0;
    for (double deg : kAnglesDeg) {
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

// 前半平面罗盘臂探测（仅扫描 [-max_abs_deg, +max_abs_deg]，步进 15°，绝不看身后来路 ±120°~180°）：
// 防止转镜未转满 90° 时因透视下身后来路像素面积更大而误选 ±150° 提前放弃校准。
std::pair<double, int> find_forward_cone_arm_deg(const ImageView& mask,
                                                 Point feet,
                                                 double scale,
                                                 double max_abs_deg,
                                                 int prefer_sign) {
    if (mask.empty()) return {0.0, 0};
    int best_px = 0;
    double best_deg = 0.0;
    const int steps = std::max(1, static_cast<int>(std::floor(max_abs_deg / 15.0)));
    for (int k = -steps; k <= steps; ++k) {
        const double deg = static_cast<double>(k) * 15.0;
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

void WhiteLineNavigator::rotate_camera_to_vertical(double initial_turn_deg) {
    double turn_deg = initial_turn_deg;
    const int init_sign = (initial_turn_deg >= 0.0) ? 1 : -1;
    int final_up_px = 0;
    int final_status = -1;
    int final_rem_deg = 0;
    for (int iter = 0; iter < 3 && !stopped(); ++iter) {
        if (!std::isfinite(turn_deg) || std::abs(turn_deg) < 15.0) break;
        drag_yaw_calibrated(turn_deg);
        heading_ = kUpHeadingRad;
        wait(0.16);
        if (stopped()) break;

        Image f = capture();
        if (f.empty()) break;
        const auto snap = observe_snapshot(f.view());
        final_up_px = snap.up_px;
        final_status = static_cast<int>(snap.route.status);
        const ImageView pm = snap.fused_mask.empty() ? snap.route.mask.view() : snap.fused_mask.view();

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
                find_forward_cone_arm_deg(pm, snap.route.feet, scale_, 75.0, init_sign);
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
    drag_yaw_calibrated(180.0);
    wait(0.18);
    heading_ = kUpHeadingRad;
    ++uturns_;
    stall_guard_.mark_non_cruise_event();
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
    // 无障碍单指或显式步进模式：加长单步推杆时长 (>= 0.26s)，避免 < 0.1s 微步
    const double dur = step_route.bend ? 0.26 : 0.34;
    const double mag = step_route.bend ? 0.84 : 1.0;
    const bool moved = joy_.step_move(step_route.angle, mag, dur, /*release_after=*/true);
    return moved && !stopped();
}

void WhiteLineNavigator::load_hot_reload_tuning() {
    if (cfg_.hot_reload_path.empty()) return;
    std::ifstream in(cfg_.hot_reload_path);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    const auto parsed = parse_json(ss.str());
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
    detail::emit_err(ctx_, cfg_.task_label + "中止：" + std::string(reason));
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
