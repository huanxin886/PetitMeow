#include "woodcut_wl_hooks.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "../task_internal.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/nav/camera_control.hpp"

namespace petit::nav {
namespace {

constexpr double kUpHeadingRad = -common::kPi * 0.5;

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

std::optional<bool> WoodcutHooks::on_startup_align(const ImageView& frame,
                                                   const WhiteLineSnapshot& snap,
                                                   VirtualJoystick& joy,
                                                   double& heading) {
    if (snap.route.status == RouteStatus::Follow &&
        std::abs(common::wrap_rad_pi(snap.route.heading - kUpHeadingRad)) < 0.78) {
        return false;
    }
    constexpr double kStartHeadings[4] = {-common::kPi * 0.5, common::kPi, 0.0, common::kPi * 0.5};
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
    // 四向起步探测对同一帧循环调 observe_internal：若外层尚未绑定同帧缓存，在循环外统一绑定避免重复降采样。
    std::optional<perception::onnx::ScopedFramePerception> align_fp_scope;
    if (!perception::onnx::ScopedFramePerception::matches_frame(frame)) {
        frame_perception_.reset_for_frame(frame, ops_.next_frame_seq());
        align_fp_scope.emplace(frame_perception_, /*detach_on_exit=*/true);
    }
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
    const double yaw_deg = common::wrap_rad_pi(best_h - kUpHeadingRad) * (180.0 / common::kPi);
    if (std::abs(yaw_deg) < 25.0) {
        return false;
    }
    const double deg_per_px = std::max(0.05, joy.effective_deg_per_camera_px720());
    (void)drag_yaw_degrees(
        joy, yaw_deg, deg_per_px, make_woodcut_startup_yaw_config(),
        [this]() { return stopped(); },
        [this](double s) { wait(s); });
    heading = kUpHeadingRad;
    wait(0.18);

    petit::detail::emit_info(
        ctx_,
        "白线砍树：起步检测到主白线偏角 " +
            std::to_string(static_cast<int>(std::lround(yaw_deg))) +
            "°，已转镜将白线对齐至屏幕上方");
    return true;
}

std::optional<bool> WoodcutHooks::on_startup_flip_180(const ImageView& frame,
                                                      const WhiteLineSnapshot& snap,
                                                      VirtualJoystick& joy,
                                                      double& heading) {
    if (snap.route.status != RouteStatus::End || done_ != 0) {
        return false;
    }
    const double back_h = common::wrap_rad_pi(heading + common::kPi);
    const auto back_route = observe_internal(frame, back_h, /*returning=*/false, nullptr, /*include_tiles=*/false);
    if (back_route.status != RouteStatus::Follow) {
        return false;
    }
    const double yaw_deg = common::wrap_rad_pi(back_route.heading - kUpHeadingRad) * (180.0 / common::kPi);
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

} // namespace petit::nav
