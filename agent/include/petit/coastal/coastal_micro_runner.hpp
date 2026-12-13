#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit::coastal {

inline constexpr std::string_view kPetitConfigAckPrefix = "@@PETIT:CONFIG_ACK@@ ";
inline constexpr std::string_view kPetitRiskPrefix = "@@PETIT:RISK@@ ";
inline constexpr std::string_view kPetitStampJsonKey = "_petit_stamp";

// 保留既有 V9 配置回执接口与实现不动（S1 增强回执由 @patrol 在 tasks_v2.hpp / maa_agent_main.cpp 独立落盘）。
std::optional<std::string> format_pi_config_ack_line(std::string_view action_name,
                                                     std::string_view custom_action_param_json);

bool emit_pi_config_ack_if_present(const TaskContext& ctx,
                                   std::string_view action_name,
                                   std::string_view custom_action_param_json);

struct GenericConfigAckV2Result {
    bool has_stamp = false;
    bool accepted = true;
    std::string semantic_hash;
    std::string reject_code;
    std::string reject_reason;
    std::string ack_line;
};

// 通用非巡逻 Action 的 v2 配置语义哈希校验与回执构造（18 排除键 + 递归嵌套键 ASCII 升序，与 Kotlin 端逐字节一致）。
GenericConfigAckV2Result evaluate_generic_config_ack_v2(std::string_view action_name,
                                                        std::string_view custom_action_param_json);

// 发送通用 v2 配置回执；若存在 `_petit_stamp.semanticHash` 且与本端计算不符则输出 accepted=false 并返回 false 阻断首触。
bool emit_generic_config_ack_v2_if_present(const TaskContext& ctx,
                                           std::string_view action_name,
                                           std::string_view custom_action_param_json);

// 输出 `@@PETIT:RISK@@ <category>: <detail>` 并立刻释放全触点、触发 MaaTasker 停机熔断。
void emit_risk_circuit_breaker(const TaskContext& ctx,
                               std::string_view category,
                               std::string_view detail);

enum class CoastalMicroMode {
    FishingSlice,
    BeachcombingSlice,
};

struct CoastalMicroConfig {
    CoastalMicroMode mode = CoastalMicroMode::FishingSlice;
    double max_slice_s = 18.0; // 受控短周期切片时长，保证管线中断可及时响应。
    int max_ticks = 0;         // 离线确定性单测拍数上限（0 表示不限）。
    double tick_interval_s = 0.12;
    double desired_offset_px_720 = 55.0;
    bool use_contour_2d = true;
    bool enable_tongs = true;
    bool patrol_only = false; // 为 true 时跳过鱼影检测与抛竿，专供纯沿岸巡逻。
    bool use_onnx = false;    // 移动端默认静态 CV 优先，按需开启 ONNX。
    int thermal_infer_stride = 1;
    std::string target_quality = "all";
    int stall_trigger_ticks = 6;
    OceanSide initial_ocean_side = OceanSide::None;

    // S4 连续外圈满推、抖动迟滞与跨切片会话标识参数（全带向后兼容默认值）。
    bool preserve_outer_ring_cruise = true;
    double jitter_hysteresis_s = 0.36;
    double stale_frame_limit_s = 1.00;
    double lease_timeout_s = 1.50;
    std::string session_id;
    std::string task_instance_id;
    std::string run_id;
    std::uint64_t task_generation = 0;

    static CoastalMicroConfig from_json(std::string_view json_text);
};

enum class CoastalMicroOutcome {
    SlicePatrolled,
    TongsCaught,
    FishCastTriggered,
    FishCastCancelled,
    ObstacleCleared,
    TurnedAround,
    OceanLostNeedNav,
    Stopped,
    CaptureFailed,
};

const char* coastal_micro_outcome_to_string(CoastalMicroOutcome outcome) noexcept;

struct CoastalMicroResult {
    bool ok = true;
    CoastalMicroOutcome outcome = CoastalMicroOutcome::SlicePatrolled;
    OceanSide active_ocean_side = OceanSide::None;
    int ticks_executed = 0;
    int tongs_caught = 0;
    int fish_verified = 0;
    int casts_released = 0;
    int casts_cancelled = 0;
    int obstacle_bypasses = 0;
    int turnarounds = 0;
    double elapsed_s = 0.0;
    bool move_held_across_slice = false;
    TouchReleaseReason last_release_reason = TouchReleaseReason::None;
    std::string message;
};

// 跨切片持杆所有权身份凭证：对齐 S0.5/S1 实例与任务代次，防止跨任务误继承悬空触点。
struct CoastalSessionIdentity {
    std::string session_id;
    std::string task_instance_id;
    std::string run_id;
    std::uint64_t task_generation = 1;
    double lease_timeout_s = 1.50;

    bool matches_owner(const CoastalSessionIdentity& other) const noexcept {
        return session_id == other.session_id &&
               task_instance_id == other.task_instance_id &&
               run_id == other.run_id &&
               task_generation == other.task_generation;
    }
};

// 会话级 RAII 触控所有权守卫（单一执行者）：
// - 持有唯一 VirtualJoystick，允许同一受控任务内跨同向切片保持外圈持杆不断触；
// - 强校验 session_id / task_instance_id / run_id / task_generation 与 lease_timeout_s 超时释放；
// - 析构与取消/风险/超时路径强制释放全部触点，严禁移除析构释放裸留悬空触点。
class CoastalTouchSession {
public:
    CoastalTouchSession(TouchGuard& touch,
                        const CoordMapper& mapper,
                        IClock& clock,
                        CoastalSessionIdentity identity,
                        double joystick_radius_720 = VirtualJoystick::kDefaultRadius720);
    ~CoastalTouchSession() noexcept;

    CoastalTouchSession(const CoastalTouchSession&) = delete;
    CoastalTouchSession& operator=(const CoastalTouchSession&) = delete;

    VirtualJoystick& joystick() noexcept { return joy_; }
    const VirtualJoystick& joystick() const noexcept { return joy_; }
    CoastalContourTracker& tracker() noexcept { return tracker_; }
    const CoastalContourTracker& tracker() const noexcept { return tracker_; }
    VisionHysteresisGuard& hysteresis() noexcept { return hysteresis_; }

    const CoastalSessionIdentity& identity() const noexcept { return identity_; }
    bool is_holding_move() const noexcept { return joy_.is_moving() && touch_.is_pressed(VirtualJoystick::kMoveContact); }
    bool is_stopped() const noexcept { return joy_.is_stop_locked(); }
    int slice_transitions() const noexcept { return slice_transitions_; }
    double last_heartbeat_s() const noexcept { return last_heartbeat_s_; }
    TouchReleaseReason last_release_reason() const noexcept { return joy_.last_release_reason(); }

    // 切片进入前校验身份代次与租约；不匹配或超时则立刻强制释放旧触点并拒绝延续。
    bool validate_and_renew_lease(const CoastalSessionIdentity& expected,
                                  double now_s,
                                  std::string* out_reject_reason = nullptr);

    // 租约超时自动释放守卫（可由外层看门狗或下一切片入口调用）；超时返回 true 并释放全部触点。
    bool enforce_lease_timeout(double now_s) noexcept;

    // 取消/用户停止/风险熔断：立刻释放全部触点并锁止（后续零 MOVE）。
    void cancel_and_release(TouchReleaseReason reason = TouchReleaseReason::UserStop) noexcept;

    // 显式切换新任务代次：强制先释放旧触点再接管新代次。
    void reset_for_new_generation(CoastalSessionIdentity next_identity, double now_s) noexcept;

    void touch_heartbeat(double now_s) noexcept;
    void record_slice_transition() noexcept { ++slice_transitions_; }

private:
    TouchGuard& touch_;
    [[maybe_unused]] IClock& clock_;
    CoastalSessionIdentity identity_;
    VirtualJoystick joy_;
    CoastalContourTracker tracker_;
    VisionHysteresisGuard hysteresis_;
    double last_heartbeat_s_ = 0.0;
    bool lease_active_ = false;
    bool lease_expired_ = false;
    int slice_transitions_ = 0;
};

// 既有单切片入口（向后兼容 V9 单测：局部 RAII 会话退出时必定释放全部触点）。
CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx, const CoastalMicroConfig& cfg);

// 受控会话级巡航切片入口：在同一会话与有效租约下跨同向切片连续满推不断触，异常/停止/急弯/交互/过期显式释放。
CoastalMicroResult run_coastal_micro_slice(TaskContext& ctx,
                                           const CoastalMicroConfig& cfg,
                                           CoastalTouchSession& session,
                                           const CoastalSessionIdentity* expected_identity = nullptr);

} // namespace petit::coastal
