#include "pond_cast_gate.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

#include "petit/pond.hpp"
#include "pond_water_edge.hpp"

namespace petit {

const char* pond_cast_gate_reason_name(PondCastGateReason reason) noexcept {
    switch (reason) {
        case PondCastGateReason::Allowed:
            return "allowed";
        case PondCastGateReason::TooFar:
            return "too_far";
        case PondCastGateReason::Occluded:
            return "occluded";
        case PondCastGateReason::AngleOutOfRange:
            return "angle_out_of_range";
    }
    return "unknown";
}

double pond_cast_reach_limit_px_720(double dy_720, bool opposite_side) noexcept {
    if (opposite_side) {
        return (dy_720 < 0.0) ? 330.0 : 360.0;
    }
    if (dy_720 < -50.0) {
        return std::max(360.0, 480.0 - (-dy_720 - 50.0) * 0.35);
    }
    if (dy_720 < 0.0) {
        return 480.0;
    }
    if (dy_720 < 50.0) {
        return 515.0;
    }
    if (dy_720 < 120.0) {
        return 535.0;
    }
    return 515.0;
}

PondCastGateDecision evaluate_pond_cast_gate(const FishShadow& fish,
                                             Size frame_size,
                                             Point feet,
                                             const ImageView& water_mask,
                                             double scale,
                                             int locked_water_side,
                                             bool water_edge_mode,
                                             const CastGainPair* calibrated_gain) {
    PondCastGateDecision out;
    const int fw = std::max(1, frame_size.width);
    const int fh = std::max(1, frame_size.height);
    const double sx = static_cast<double>(fw) / 1280.0;
    const double sy = static_cast<double>(fh) / 720.0;
    const Point target{fish.box.x + fish.box.w / 2, fish.box.y + fish.box.h / 2};
    const double cy_720 = static_cast<double>(target.y) / sy;
    const double dx_720 = (static_cast<double>(target.x) - kPondReachAnchorX720 * sx) / sx;
    const double dy_720 = (static_cast<double>(target.y) - kPondReachAnchorY720 * sy) / sy;

    out.dx_720 = dx_720;
    out.dy_720 = dy_720;

    // 1. 陆桥/半岛遮挡检查（跨水面-陆地-水面或入水前陆地跨度过大）
    if (!water_mask.empty() && !detail::pond_has_single_shore(water_mask, frame_size, feet, target, scale)) {
        out.allowed = false;
        out.reason = PondCastGateReason::Occluded;
        out.detail = "land_barrier_or_peninsula";
        return out;
    }

    // 2. 角度/方位超限检查：贴岸模式下需鱼影行进至齐平带内（dy >= -55px），同时过滤过高天际线与极低脚后盲区目标。
    if (cy_720 < 95.0 || dy_720 > 220.0) {
        out.allowed = false;
        out.reason = PondCastGateReason::AngleOutOfRange;
        out.detail = (cy_720 < 95.0) ? "above_horizon_band" : "behind_feet_blindspot";
        return out;
    }
    if (water_edge_mode && dy_720 < -kWaterEdgeFishAlignTolYPx720) {
        out.allowed = false;
        out.reason = PondCastGateReason::AngleOutOfRange;
        out.detail = "ahead_of_bank_align_band";
        return out;
    }

    // 3. 出杆可达几何包络检查（协同 cast_calibration 稳定倍率微调边缘容差，不另建倍率表）。
    const bool opposite =
        (locked_water_side < 0 && dx_720 > 0.0) || (locked_water_side > 0 && dx_720 < 0.0);
    double limit = pond_cast_reach_limit_px_720(dy_720, opposite);
    if (calibrated_gain != nullptr && calibrated_gain->has_any()) {
        out.used_calibrated_gain = true;
        // 若已有稳定校准倍率，仅在 [0.94, 1.05] 窄带内平滑映射，避免激进外推或重复学习。
        const double kx = calibrated_gain->kx.value_or(2.2);
        const double factor = std::clamp(1.0 + (kx - 2.2) * 0.02, 0.94, 1.05);
        limit *= factor;
    }
    out.reach_limit_720 = limit;
    if (std::abs(dx_720) > limit) {
        out.allowed = false;
        out.reason = PondCastGateReason::TooFar;
        std::ostringstream oss;
        oss << "dx=" << static_cast<int>(std::lround(std::abs(dx_720)))
            << "px>limit=" << static_cast<int>(std::lround(limit)) << "px";
        out.detail = oss.str();
        return out;
    }

    out.allowed = true;
    out.reason = PondCastGateReason::Allowed;
    return out;
}

bool PondFastAimWindow::eligible(const FishShadow& target, Size frame_size) noexcept {
    if (target.is_gold) return false;
    const double sy = static_cast<double>(std::max(1, frame_size.height)) / 720.0;
    const double sx = static_cast<double>(std::max(1, frame_size.width)) / 1280.0;
    const double cx_720 = static_cast<double>(target.box.x + target.box.w / 2) / sx;
    const double cy_720 = static_cast<double>(target.box.y + target.box.h / 2) / sy;
    const double dist_720 = std::hypot(cx_720 - kPondReachAnchorX720, cy_720 - kPondReachAnchorY720);
    // 仅对常规可及区（非贴底边、非金边鱼）启用自适应快速窗口。
    return dist_720 <= 460.0 && cy_720 < 560.0;
}

double PondFastAimWindow::timeout_s(const FishShadow& target,
                                    Size frame_size,
                                    double default_timeout_s) const noexcept {
    if (!eligible(target, frame_size) || recent_.size() < 4) {
        return default_timeout_s;
    }
    double max_recent = 0.0;
    for (const double v : recent_) {
        max_recent = std::max(max_recent, v);
    }
    return std::min(default_timeout_s, std::max(3.0, max_recent + 1.0));
}

void PondFastAimWindow::observe(const FishShadow& target,
                                Size frame_size,
                                bool hit_cast,
                                bool timed_out,
                                double elapsed_s) {
    if (timed_out) {
        recent_.clear();
        return;
    }
    if (eligible(target, frame_size) && hit_cast && elapsed_s > 0.0) {
        if (recent_.size() >= 6) {
            recent_.pop_front();
        }
        recent_.push_back(elapsed_s);
    }
}

}  // namespace petit
