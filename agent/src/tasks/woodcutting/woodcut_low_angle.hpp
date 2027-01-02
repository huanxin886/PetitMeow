#pragma once

#include "petit/nav/task_nav_actions.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/tasks.hpp"

namespace petit::nav {

// PR #1890 避坑收紧常量：
// 上游旧版连续 3 次 0.16s 盲探会越过终点 1.68-2.23 格导致拾取衔接丢失 rail_x；
// 改为最多 1 次有界短探步（0.05-0.08s）+ 像素余量硬门控，且丢线后严禁继续盲探。
inline constexpr int kLowAngleMaxEndProbes = 1;
inline constexpr double kLowAngleEndProbeMinStepS = 0.05;
inline constexpr double kLowAngleEndProbeMaxStepS = 0.08;
inline constexpr double kLowAngleEndProbeMaxYawDeg = 15.0;
inline constexpr double kLowAngleEndProbeMaxTotalPx = 28.0;
inline constexpr double kLowAngleEndProbeMinRemainingPx = 12.0;
inline constexpr int kLowAngleEndProbeMinWlYMax720 = 630;

struct LowAngleEndProbeDecision {
    bool allow_probe = false;
    double step_s = 0.0;
    double expected_progress_px = 0.0;
};

// 低俯角倒走终点有界短探步决策（纯逻辑可测，防止越界破坏拾取路线）。
[[nodiscard]] LowAngleEndProbeDecision evaluate_low_angle_end_probe(
    const LowAngleObs& obs,
    LowAngleRouteEndKind end_kind,
    int probes_used,
    double probed_px_total) noexcept;

// 低俯角倒走砍树（PR #787 / #1253 / #1890 避坑）：统一通过 L1 ModelRegistry 复用 chop_viewgen_seg。
bool run_woodcut_low_angle_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg);

} // namespace petit::nav
