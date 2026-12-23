#include "petit/nav/camera_control.hpp"

#include <algorithm>
#include <cmath>

#include "petit/common/runtime/op_tracer.hpp"

namespace petit::nav {

namespace {

inline bool is_stopped(const std::function<bool()>& stop_probe) {
    return stop_probe && stop_probe();
}

} // namespace

SegmentedYawResult drag_yaw_segmented(
    VirtualJoystick& joy,
    double total_dx_720,
    const SegmentedYawConfig& cfg,
    const std::function<bool()>& stop_probe,
    const std::function<void(double)>& wait_fn,
    const std::function<void(double, bool)>& on_segment) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "yaw_segmented");
    SegmentedYawResult res{};
    if (!std::isfinite(total_dx_720)) {
        return res;
    }

    const double min_rem = std::max(1e-6, cfg.min_rem_px);
    if (std::abs(total_dx_720) < min_rem) {
        res.remaining_dx_720 = total_dx_720;
        res.completed = !is_stopped(stop_probe);
        return res;
    }

    if (cfg.release_before) {
        joy.release_all(cfg.release_reason);
    }

    const double max_seg = std::max(1.0, cfg.max_seg_px);
    double rem = total_dx_720;
    bool drag_failed = false;

    if (cfg.even_split) {
        int chunks = std::max(1, static_cast<int>(std::ceil(std::abs(total_dx_720) / max_seg)));
        if (cfg.min_segments > 1) {
            chunks = std::max(chunks, cfg.min_segments);
        }
        if (cfg.max_segments > 0) {
            chunks = std::min(chunks, cfg.max_segments);
        }
        const double chunk_dx = total_dx_720 / static_cast<double>(chunks);
        for (int ci = 0; ci < chunks && !is_stopped(stop_probe); ++ci) {
            const bool ok = joy.drag_camera(
                chunk_dx, 0.0, cfg.steps, cfg.step_dt_s, cfg.resume_move);
            ++res.segments_executed;
            if (ok) {
                ++res.segments_succeeded;
                res.applied_dx_720 += chunk_dx;
            }
            if (on_segment) {
                on_segment(chunk_dx, ok);
            }
            if (!ok && cfg.stop_on_drag_fail) {
                drag_failed = true;
                break;
            }
            rem -= chunk_dx;
            const bool need_wait = cfg.wait_after_last || (ci + 1 < chunks);
            if (need_wait && wait_fn && cfg.inter_seg_wait_s > 0.0 && !is_stopped(stop_probe)) {
                wait_fn(cfg.inter_seg_wait_s);
            }
        }
        res.remaining_dx_720 = (std::abs(rem) < 1e-6) ? 0.0 : rem;
        res.completed = !drag_failed && !is_stopped(stop_probe) &&
                        res.segments_executed == chunks;
        return res;
    }

    for (int iter = 0;
         (cfg.max_segments <= 0 || iter < cfg.max_segments) &&
         std::abs(rem) >= min_rem &&
         !is_stopped(stop_probe);
         ++iter) {
        const double seg_dx = std::clamp(rem, -max_seg, max_seg);
        const bool ok = joy.drag_camera(
            seg_dx, 0.0, cfg.steps, cfg.step_dt_s, cfg.resume_move);
        ++res.segments_executed;
        if (ok) {
            ++res.segments_succeeded;
            res.applied_dx_720 += seg_dx;
        }
        if (on_segment) {
            on_segment(seg_dx, ok);
        }
        if (!ok && cfg.stop_on_drag_fail) {
            drag_failed = true;
            break;
        }
        rem -= seg_dx;
        const bool has_more =
            (std::abs(rem) >= min_rem) &&
            (cfg.max_segments <= 0 || iter + 1 < cfg.max_segments);
        const bool need_wait = cfg.wait_after_last || has_more;
        if (need_wait && wait_fn && cfg.inter_seg_wait_s > 0.0 && !is_stopped(stop_probe)) {
            wait_fn(cfg.inter_seg_wait_s);
        }
    }

    res.remaining_dx_720 = (std::abs(rem) < 1e-6) ? 0.0 : rem;
    res.completed = !drag_failed && !is_stopped(stop_probe) && (std::abs(rem) < min_rem);
    return res;
}

SegmentedYawResult drag_yaw_calibrated_ex(
    VirtualJoystick& joy,
    double yaw_deg,
    const CalibratedYawConfig& cfg,
    const std::function<bool()>& stop_probe,
    const std::function<void(double)>& wait_fn,
    const std::function<void(double, bool)>& on_segment) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "yaw_segmented");
    SegmentedYawResult res{};
    if (!std::isfinite(yaw_deg) || std::abs(yaw_deg) < cfg.min_yaw_deg) {
        res.completed = !is_stopped(stop_probe);
        return res;
    }

    const double sign = (yaw_deg >= 0.0) ? 1.0 : -1.0;
    const double abs_deg = std::abs(yaw_deg);
    const double dz = std::clamp(cfg.deadzone_px, 80.0, 230.0);
    const double k = std::clamp(cfg.px_per_deg, 0.45, 2.50);
    // 自适应镜头水平转镜曲线：dx = eff_dz + |deg| * k（小角 <45° 平滑收紧死区防微调过冲；
    // >multi_chunk_deg 才拆多拍，单拍 <=max_chunk_px < kMaxCameraSegDx720 防止 drag_camera 静默二次拆段）。
    const int chunks = (abs_deg > cfg.multi_chunk_deg)
                           ? std::clamp(static_cast<int>(std::ceil(abs_deg / std::max(1.0, cfg.chunk_span_deg))),
                                        2,
                                        std::max(2, cfg.max_chunks))
                           : 1;
    const double per_chunk_deg = abs_deg / static_cast<double>(chunks);
    const double eff_dz = (per_chunk_deg < 45.0)
                              ? (dz * (0.82 + 0.18 * (per_chunk_deg / 45.0)))
                              : dz;
    const double chunk_dx =
        sign * std::clamp(eff_dz + per_chunk_deg * k, cfg.min_chunk_px, cfg.max_chunk_px);

    SegmentedYawConfig seg_cfg{};
    seg_cfg.max_seg_px = std::max(1.0, std::abs(chunk_dx));
    seg_cfg.min_rem_px = 0.5;
    seg_cfg.steps = cfg.steps;
    seg_cfg.step_dt_s = cfg.step_dt_s;
    seg_cfg.inter_seg_wait_s = cfg.inter_seg_wait_s;
    seg_cfg.wait_after_last = cfg.wait_after_last;
    seg_cfg.release_before = cfg.release_before;
    seg_cfg.release_reason = cfg.release_reason;
    seg_cfg.resume_move = false;
    seg_cfg.stop_on_drag_fail = false;
    seg_cfg.even_split = true;
    seg_cfg.min_segments = chunks;
    seg_cfg.max_segments = chunks;

    return drag_yaw_segmented(
        joy, chunk_dx * static_cast<double>(chunks), seg_cfg, stop_probe, wait_fn, on_segment);
}

SegmentedYawResult drag_yaw_calibrated(
    VirtualJoystick& joy,
    double yaw_deg,
    double deadzone_px,
    double px_per_deg,
    const std::function<bool()>& stop_probe,
    const std::function<void(double)>& wait_fn,
    const std::function<void(double, bool)>& on_segment) {
    CalibratedYawConfig cfg{};
    cfg.deadzone_px = deadzone_px;
    cfg.px_per_deg = px_per_deg;
    return drag_yaw_calibrated_ex(joy, yaw_deg, cfg, stop_probe, wait_fn, on_segment);
}

double compute_linear_yaw_dx_720(double yaw_deg,
                                 double deadzone_px,
                                 double px_per_deg,
                                 double min_yaw_deg,
                                 double min_px,
                                 double max_px) noexcept {
    if (!std::isfinite(yaw_deg) || std::abs(yaw_deg) < min_yaw_deg) {
        return 0.0;
    }
    const double sign = (yaw_deg >= 0.0) ? 1.0 : -1.0;
    return sign * std::clamp(deadzone_px + std::abs(yaw_deg) * px_per_deg, min_px, max_px);
}

SegmentedYawResult drag_yaw_degrees(
    VirtualJoystick& joy,
    double yaw_deg,
    double deg_per_px,
    const SegmentedYawConfig& cfg,
    const std::function<bool()>& stop_probe,
    const std::function<void(double)>& wait_fn,
    const std::function<void(double, bool)>& on_segment) {
    if (!std::isfinite(yaw_deg)) {
        return {};
    }
    const double eff_dpp = (std::isfinite(deg_per_px) && deg_per_px > 1e-6)
                               ? deg_per_px
                               : std::max(0.05, joy.effective_deg_per_camera_px720());
    return drag_yaw_segmented(
        joy, yaw_deg / eff_dpp, cfg, stop_probe, wait_fn, on_segment);
}

} // namespace petit::nav
