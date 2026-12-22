#pragma once

#include <functional>

#include "petit/virtual_joystick.hpp"

namespace petit::nav {

// 水平分块转镜配置：所有分段严格通过 VirtualJoystick::drag_camera / TouchGuard 执行，
// 绝不绕过 TouchGuard 手写 0ms 防吞重复 sleep。
struct SegmentedYawConfig {
    double max_seg_px = 260.0;        // 单段最大 720p 水平像素
    double min_rem_px = 1.0;          // 剩余位移绝对值低于该阈值时停止（像素）
    int steps = 8;                    // 传给 drag_camera 的插值步数
    double step_dt_s = 0.018;         // 传给 drag_camera 的步间时长
    double inter_seg_wait_s = 0.0;    // 分段间渲染稳定等待（0 表示不额外等待）
    bool wait_after_last = false;     // 最后一段完成后是否同样等待 inter_seg_wait_s
    bool release_before = false;      // 开始前是否先 release_all(release_reason)
    TouchReleaseReason release_reason = TouchReleaseReason::SharpTurn;
    bool resume_move = false;         // 传给 drag_camera 的 resume_move
    bool stop_on_drag_fail = true;    // drag_camera 返回 false 时是否立即中止
    bool even_split = false;          // true: 均分多段；false: 贪心按 max_seg_px 钳位
    int min_segments = 1;             // even_split 时的最少分段数
    int max_segments = 0;             // 最大分段数上限（<=0 表示不设上限）
};

struct SegmentedYawResult {
    bool completed = false;           // 未被取消且无 drag_camera 失败中断地走完目标位移
    double applied_dx_720 = 0.0;      // 成功发出的累计 720p 水平像素增量
    double remaining_dx_720 = 0.0;    // 未发出的剩余 720p 水平像素增量
    int segments_executed = 0;        // 实际尝试执行的分段数
    int segments_succeeded = 0;       // drag_camera 返回 true 的分段数
};

// 通用水平分块转镜：按配置将 total_dx_720 拆段并委托 VirtualJoystick::drag_camera 执行。
// - stop_probe: 可选取消回调，返回 true 时立刻中止；
// - wait_fn: 可选等待回调（为空时不额外等待）；
// - on_segment: 可选分段记账回调 on_segment(seg_dx_720, drag_ok)，每段 drag_camera 后触发。
SegmentedYawResult drag_yaw_segmented(
    VirtualJoystick& joy,
    double total_dx_720,
    const SegmentedYawConfig& cfg = {},
    const std::function<bool()>& stop_probe = {},
    const std::function<void(double)>& wait_fn = {},
    const std::function<void(double, bool)>& on_segment = {});

// 标定曲线水平转镜参数（死区补偿 + 分块慢推）：
// dx = eff_dz + per_chunk_deg * px_per_deg（小角 <45° 平滑收紧死区防过冲，单拍 <=275px < kMaxCameraSegDx720）。
// 注意：px_per_deg 单位为「720p 像素 / 度」（clamp [0.45, 2.50]），与 WhiteLineNavigator::adaptive_yaw_px_per_deg_ 一致。
struct CalibratedYawConfig {
    double deadzone_px = 110.0;
    double px_per_deg = 1.05;
    double min_yaw_deg = 12.0;
    double multi_chunk_deg = 120.0;
    double chunk_span_deg = 95.0;
    int max_chunks = 4;
    double min_chunk_px = 130.0;
    double max_chunk_px = 275.0;
    int steps = 8;
    double step_dt_s = 0.012;
    double inter_seg_wait_s = 0.08;
    bool wait_after_last = true;
    bool release_before = true;
    TouchReleaseReason release_reason = TouchReleaseReason::SharpTurn;
};

SegmentedYawResult drag_yaw_calibrated_ex(
    VirtualJoystick& joy,
    double yaw_deg,
    const CalibratedYawConfig& cfg,
    const std::function<bool()>& stop_probe = {},
    const std::function<void(double)>& wait_fn = {},
    const std::function<void(double, bool)>& on_segment = {});

// 标定曲线水平转镜快捷入口（死区补偿 + 委托 drag_yaw_segmented），供 white_line_yaw 与各业务共用。
SegmentedYawResult drag_yaw_calibrated(
    VirtualJoystick& joy,
    double yaw_deg,
    double deadzone_px = 110.0,
    double px_per_deg = 1.05,
    const std::function<bool()>& stop_probe = {},
    const std::function<void(double)>& wait_fn = {},
    const std::function<void(double, bool)>& on_segment = {});

// 按固定线性标定曲线计算单次拐角水平转镜像素量（供采花/鱼塘等单拍估算复用）。
[[nodiscard]] double compute_linear_yaw_dx_720(double yaw_deg,
                                               double deadzone_px,
                                               double px_per_deg,
                                               double min_yaw_deg = 12.0,
                                               double min_px = 130.0,
                                               double max_px = 275.0) noexcept;

// 按「度 / 720p 像素（deg_per_px）」将目标水平角度转换为像素增量并委托 drag_yaw_segmented 执行。
// 若 deg_per_px <= 0，则自动使用 joy.effective_deg_per_camera_px720()。
SegmentedYawResult drag_yaw_degrees(
    VirtualJoystick& joy,
    double yaw_deg,
    double deg_per_px,
    const SegmentedYawConfig& cfg = {},
    const std::function<bool()>& stop_probe = {},
    const std::function<void(double)>& wait_fn = {},
    const std::function<void(double, bool)>& on_segment = {});

} // namespace petit::nav
