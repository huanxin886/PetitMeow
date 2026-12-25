#pragma once

#include <cstdint>
#include <optional>

#include "petit/line_route.hpp"
#include "petit/pond.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::pond_internal {

// #1630 鱼塘白线巡逻多层台地自动跳跃与接续常量（纯触控移动端，零键盘依赖）。
inline constexpr double kPondJumpCooldownS = 1.5;
inline constexpr double kPondJumpForwardS = 0.35;
inline constexpr double kPondJumpLandingS = 1.0;
inline constexpr double kPondJumpRejoinTimeoutS = 2.5;
inline constexpr double kPondJumpRetryDelayS = 2.5;
inline constexpr double kPondJumpAdvanceFreshWindowS = 1.0;  // 对齐上游 CORNER_PAUSE_S
inline constexpr double kPondJumpPollTickS = 0.12;           // 对齐上游 PATROL_TICK_S
inline constexpr int kPondJumpPromptMisses = 2;
inline constexpr int kPondJumpRejoinFrames = 2;
inline constexpr double kPondJumpRejoinBearingDeg = 40.0;
inline constexpr double kPondJumpMaxStraightHeadingDeg = 12.0;
inline constexpr double kPondJumpMaxStraightPreviewDeg = 18.0;
inline constexpr int kPondJumpBlindWalkTicks = 2;            // 对齐上游 BLIND_WALK_TICKS

// 仅在标准「白线寻路」模式启用巡逻自动跳跃（排除内岸/水缘/旧版白线/铺装材质）。
[[nodiscard]] bool is_pond_patrol_jump_enabled(const PondFishingConfig& cfg,
                                               bool inner_bank_enabled,
                                               bool water_edge_enabled) noexcept;

enum class PondJumpLandingStatus {
    Inactive,
    Waiting,
    Rejoined,
    TimedOut,
};

struct PondJumpRouteQuery {
    RouteStatus status = RouteStatus::Lost;
    bool pivoting = false;
    bool at_corner = false;
    bool corner_deferred = false;
    bool guiding_back = false;
    bool bypass_active = false;
    int lost_frames = 0;
    bool last_seen_straight = false;
    bool after_pause = false;
    double heading_err_deg = 0.0;
    double preview_err_deg = 0.0;
    bool upcoming_corner = false;
    bool has_fish_candidate = false;
};

// #1630 单次提示周期与落地白线接续状态机：
// - 同一黄色跳跃提示周期默认只跳 1 次；沿白线直行且提示持续 >= 2.5s 时最多补跳 1 次；
// - 提示连续 2 帧消失（且角色确实完成直行步进，避免终点闪烁误重置）才重新武装；
// - 起跳后进入 recovering 落地期，压制抛竿与转向，并给予 HUD 隐藏保护窗直至 2.5s 超时。
struct PondPatrolJumpState {
    bool enabled = false;
    double last_jump_at_s = -1e9;
    bool consumed = false;
    bool retried = false;
    bool recovering = false;
    std::optional<double> last_advance_at_s;
    std::uint64_t generation = 0;
    int missing_count = 0;
    int visible_count = 0;
    int aligned_count = 0;

    void interrupt() noexcept;
    [[nodiscard]] bool can_jump(double now_s) const noexcept;
    [[nodiscard]] bool in_hud_grace_window(double now_s) const noexcept;
    void mark_straight_advance(double now_s) noexcept;

    [[nodiscard]] bool observe(bool prompt_visible,
                               double now_s,
                               bool stopped,
                               std::uint64_t cur_generation = 0) noexcept;

    [[nodiscard]] PondJumpLandingStatus evaluate_landing(bool route_found,
                                                         bool at_dead_end,
                                                         double bearing_deg,
                                                         double now_s) noexcept;

    [[nodiscard]] bool can_jump_on_route(const PondJumpRouteQuery& q) const noexcept;

    // 纯触控前推摇杆并副指点按跳跃键，保持 0.35s 前进后必定由 RAII 松杆（零键盘依赖）。
    bool execute_jump_forward(TaskContext& ctx,
                              VirtualJoystick& stick,
                              double forward_angle_rad);
};

}  // namespace petit::pond_internal
