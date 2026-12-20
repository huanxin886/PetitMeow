#pragma once

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

struct TaskContext;

// 常驻探索自动疾跑（对齐上游 #146 8d3ade7f，并增强摇杆外圈驻留与低体力/室内/钓鱼自动抑制）。
enum class AutoSprintSuppressReason {
    None,
    Disabled,
    DialogueGuard,
    Fishing,
    Indoor,
    LowStamina,
    NotMainWorldHud,
    NotOuterRing,
    DwellNotElapsed,
    AlreadySprinting,
    WalkingConfirmPending,
    PollInterval,
    Cooldown,
};

const char* auto_sprint_suppress_reason_to_string(AutoSprintSuppressReason reason) noexcept;

struct ExploreAutoSprintConfig {
    bool enabled = false;             // 默认关闭（待实机调优与用户显式开启）
    double outer_ring_dwell_s = 0.25; // 摇杆持续推至外圈 >= 0.25s 才补疾跑，避免干扰手动微调
    double outer_ring_min_ratio = 0.85;
    double poll_interval_s = 0.20;    // 对齐 #146 AUTO_SPRINT_INTERVAL = 0.20s
    double cooldown_s = 1.80;         // 对齐 #146 AUTO_SPRINT_COOLDOWN = 1.80s
    double dialogue_guard_s = 0.55;   // 对齐 #146 对话退出后 0.55s 保护期
    int min_walking_confirm_frames = 2; // 对齐 #1048：连续确认步行帧数后再切疾跑，防单帧漏检反把疾跑关掉
};

struct ExploreAutoSprintObservation {
    double now_s = 0.0;
    bool movement_outer_ring_active = false;
    bool is_sprinting = false;
    bool in_dialogue_guard = false;
    bool is_fishing = false;
    bool is_indoor = false;
    bool low_stamina = false;
    bool has_main_world_hud = true;
};

struct ExploreAutoSprintDecision {
    bool should_tap_sprint = false;
    bool should_release_sprint = false;
    AutoSprintSuppressReason reason = AutoSprintSuppressReason::None;
};

// 判断 VirtualJoystick 时间线样本是否处于外圈持续推杆态。
bool is_joystick_sample_outer_ring(const TouchTimelineSample& sample,
                                   double min_ratio = 0.85) noexcept;

// 从当前帧画面检测左下角虚拟摇杆滑块是否被推至外圈区域。
bool detect_joystick_outer_ring_active(const ImageView& frame_bgr,
                                       const CoordMapper& mapper,
                                       double outer_ring_min_ratio = 0.85) noexcept;

class ExploreAutoSprintController {
public:
    explicit ExploreAutoSprintController(ExploreAutoSprintConfig cfg = {}) noexcept;

    [[nodiscard]] const ExploreAutoSprintConfig& config() const noexcept { return cfg_; }
    [[nodiscard]] bool sprint_engaged() const noexcept { return sprint_engaged_; }
    [[nodiscard]] double outer_ring_since_s() const noexcept { return outer_ring_since_s_; }
    [[nodiscard]] double last_tap_s() const noexcept { return last_tap_s_; }
    [[nodiscard]] int total_taps() const noexcept { return total_taps_; }

    void reset() noexcept;

    [[nodiscard]] ExploreAutoSprintDecision evaluate(const ExploreAutoSprintObservation& obs) noexcept;

    // 便捷调用点：按调用方给定的外部状态采样摇杆外圈与疾跑光环，满足条件时点按 sprint_button；
    // 触控失败时回滚冷却与锁存态；低体力等抑制触发释放时仅在当前确为疾跑态下点按一次取消。
    ExploreAutoSprintDecision step_and_maybe_tap(TaskContext& ctx,
                                                 const ImageView& frame_bgr,
                                                 double now_s,
                                                 bool in_dialogue_guard,
                                                 bool is_fishing,
                                                 bool is_indoor,
                                                 bool low_stamina,
                                                 bool has_main_world_hud);

    // 探索辅助主循环调用点：与持竿 HUD 探针解耦，按需检测主世界界面、钓鱼、对话保护期与低体力。
    ExploreAutoSprintDecision step_assist_frame(TaskContext& ctx,
                                                const ImageView& frame_bgr,
                                                double now_s,
                                                double dlg_exit_t,
                                                double last_fish_t,
                                                bool in_eat_guard);

private:
    ExploreAutoSprintDecision apply_decision(TaskContext& ctx,
                                             const ImageView& frame_bgr,
                                             const ExploreAutoSprintObservation& obs);

    ExploreAutoSprintConfig cfg_{};
    double last_poll_s_ = -1e9;
    double last_tap_s_ = -1e9;
    double outer_ring_since_s_ = -1.0;
    double last_dialogue_seen_s_ = -1e9;
    int walking_confirm_streak_ = 0;
    int total_taps_ = 0;
    bool sprint_engaged_ = false;
};

} // namespace petit
