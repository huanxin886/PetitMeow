#pragma once

#include <deque>
#include <string>

#include "petit/cast_calibration.hpp"
#include "petit/image.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// 上游 #727 (b706fb1e) 1280x720 基准抛竿可达包络锚点（角色脚位中心附近）。
inline constexpr double kPondReachAnchorX720 = 640.0;
inline constexpr double kPondReachAnchorY720 = 450.0;

enum class PondCastGateReason {
    Allowed,
    TooFar,
    Occluded,
    AngleOutOfRange,
};

const char* pond_cast_gate_reason_name(PondCastGateReason reason) noexcept;

struct PondCastGateStats {
    int allowed = 0;
    int rejected_too_far = 0;
    int rejected_occluded = 0;
    int rejected_angle = 0;

    void record(PondCastGateReason reason) noexcept {
        switch (reason) {
            case PondCastGateReason::Allowed:
                ++allowed;
                break;
            case PondCastGateReason::TooFar:
                ++rejected_too_far;
                break;
            case PondCastGateReason::Occluded:
                ++rejected_occluded;
                break;
            case PondCastGateReason::AngleOutOfRange:
                ++rejected_angle;
                break;
        }
    }

    int total_rejected() const noexcept {
        return rejected_too_far + rejected_occluded + rejected_angle;
    }
};

struct PondCastGateDecision {
    bool allowed = false;
    PondCastGateReason reason = PondCastGateReason::Allowed;
    double dx_720 = 0.0;
    double dy_720 = 0.0;
    double reach_limit_720 = 0.0;
    bool used_calibrated_gain = false;
    std::string detail;
};

// 上游 #727 经验可达包络：按目标相对脚位的纵偏 dy（1280x720 像素）与是否对岸返回最大水平可达距离 |dx|。
double pond_cast_reach_limit_px_720(double dy_720, bool opposite_side = false) noexcept;

// 出杆可达几何门控：分原因判定允许/太远/被遮挡/角度超限；
// 与本仓 cast_calibration 稳定倍率协同（只读取外部已有倍率，绝不另起一套倍率表）。
PondCastGateDecision evaluate_pond_cast_gate(const FishShadow& fish,
                                             Size frame_size,
                                             Point feet,
                                             const ImageView& water_mask,
                                             double scale,
                                             int locked_water_side = 0,
                                             bool water_edge_mode = false,
                                             const CastGainPair* calibrated_gain = nullptr);

// 上游 #665/#727 快速闭环瞄准自适应窗口：连续快速命中后收缩普通鱼影瞄准超时，超时后立即清空回退保守上限。
class PondFastAimWindow {
public:
    static bool eligible(const FishShadow& target, Size frame_size) noexcept;
    double timeout_s(const FishShadow& target, Size frame_size, double default_timeout_s = 4.5) const noexcept;
    void observe(const FishShadow& target, Size frame_size, bool hit_cast, bool timed_out, double elapsed_s);
    std::size_t sample_count() const noexcept { return recent_.size(); }

private:
    std::deque<double> recent_;
};

}  // namespace petit
