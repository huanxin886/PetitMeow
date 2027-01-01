#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/common/math/angle.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/corner_turn_gate.hpp"
#include "petit/network_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {
class InlandSegmenterAI;
} // namespace petit

namespace petit::nav {

// 全时段自适应白线寻路状态机（鱼塘 / 砍树 / 采花共用同一内核）
enum class WhiteLineNavState {
    AlignStart,
    CruiseStraight,
    CornerTurn,
    CornerExit,
    Recover,
    DeadEnd,
};

// 全时段光照统计（每帧自动估计地面色温与对比度，无任何时钟/时段硬编码）
struct IlluminationStats {
    double gain_b = 1.0;
    double gain_g = 1.0;
    double gain_r = 1.0;
    double mean_luma = 128.0;
    double luma_std = 32.0;
};

// 帧内地面灰世界色温归一化：抹平早晨暖金、白天高曝、黄昏橙红、夜晚冷蓝的全局色偏。
IlluminationStats estimate_ground_illumination(const ImageView& bgr_frame,
                                               const Rect& safe_rect);

// 返回色温归一化后的 BGR 图像（与输入同尺寸，不修改原图）。
Image normalize_ground_white_balance_bgr(const ImageView& bgr_frame,
                                         const Rect& safe_rect,
                                         IlluminationStats* out_stats = nullptr);

// 光照不变的白线局部脊线响应（暗边—亮芯—暗边相对对比度 + 低残余饱和度 + 自适应滞回生长），
// 严格不依赖绝对 RGB/HSV 亮度或游戏时钟，在早晨/白天/黄昏/夜晚输出一致的白线骨架掩膜。
Image extract_adaptive_white_line_ridge(const ImageView& bgr_frame,
                                        const ImageView& water_mask = {},
                                        const CoordMapper* mapper = nullptr);

// 全时段白线感知融合：AI 语义白线/耕土先验 + 光照不变脊线证据 + 神经种子门控 + 擦除开放水域。
Image fuse_all_day_white_line_mask(const ImageView& bgr_frame,
                                   const ImageView& neural_white_line_mask = {},
                                   const ImageView& water_mask = {},
                                   const CoordMapper* mapper = nullptr,
                                   const ImageView& neural_soil_mask = {});

// 光照无关的局部对比度归一化灰度图（供低照度黄昏/夜晚稳定计算视觉里程计 VO）。
Image normalize_luma_for_motion(const ImageView& bgr_frame);

// 标定水平转镜工具（死区补偿 + 分块慢推）：供 WhiteLineNavigator 与白线鱼塘/砍树/采花共用。
void drag_camera_yaw_calibrated(VirtualJoystick& joy,
                                double yaw_deg,
                                double yaw_deadzone_px = 110.0,
                                double yaw_deg_per_px = 0.30,
                                const std::function<bool()>& stop_probe = {},
                                const std::function<void(double)>& wait_fn = {});

// 滑动时间窗真受阻检测器：
// 仅在持续推杆窗口 >= min_window_s 且期间无转镜/作业暂停时，评估窗口首末帧在归一化灰度图上的累计位移，
// 彻底消除短步启停或低对比度夜景下的「连续移动后确认受阻」误报。
struct StallGuardConfig {
    double min_window_s = 1.8;
    double stall_confirm_s = 2.6;
    double min_disp_px_720 = 4.5;
    int max_recovery_attempts = 1;
};

enum class StallCheckResult {
    Ok,
    NeedRecovery,
    ConfirmedStalled,
};

class SlidingWindowStallGuard {
public:
    explicit SlidingWindowStallGuard(StallGuardConfig cfg = {}) noexcept : cfg_(cfg) {}

    void reset() noexcept;
    // 在转镜、停步采摘/砍树/钓鱼、或脱线拉回后调用，重置滑动窗基准。
    void mark_non_cruise_event() noexcept { reset(); }

    // 在持续巡航推进期间每帧调用；返回 Ok / NeedRecovery / ConfirmedStalled。
    StallCheckResult update(const ImageView& bgr_frame,
                            double now_s,
                            double scale,
                            double* out_disp_px = nullptr);

    int recovery_attempts() const noexcept { return recovery_attempts_; }
    // 最近一次 update() 是否完成了至少一个 min_window_s 有效滑窗评估。
    bool last_window_completed() const noexcept { return last_window_completed_; }
    // 最近一次 update() 是否在完成有效滑窗后确认了真实推进（VO 位移或低纹理地面变化达标）。
    bool last_window_progressed() const noexcept { return last_window_progressed_; }

private:
    StallGuardConfig cfg_{};
    Image anchor_bgr_;
    Image anchor_luma_;
    double anchor_time_s_ = 0.0;
    double stalled_since_s_ = 0.0;
    bool has_anchor_ = false;
    bool in_stall_ = false;
    bool last_window_completed_ = false;
    bool last_window_progressed_ = false;
    int recovery_attempts_ = 0;
};

// 单帧白线掩膜几何统计（720p 归一化），供起步偏离回线、近分支/正交试探、大角偏斜回正与身后晚露守卫共用。
struct WhiteLineGeometryMetrics {
    int line_px_720 = 0;
    int leg_rows_720 = 0;
    std::optional<double> rail_x_720;
    double lateral_offset_720 = 0.0;
    double ahead_px_720 = 0.0;
    double behind_px_720 = 0.0;
    bool has_rail_angle = false;
    double rail_heading_err_deg = 0.0; // 与 heading_err_deg 同号：顶部偏左为负（需左转镜 dx<0），偏右为正
    bool has_near_branch = false;
    int near_branch_side = 0;         // -1 西/左，+1 东/右
    double near_branch_dy_720 = 0.0;
};

[[nodiscard]] WhiteLineGeometryMetrics analyze_white_line_geometry(const ImageView& line_mask,
                                                                   Point feet,
                                                                   double scale) noexcept;

// 单帧标准化白线感知快照
struct WhiteLineSnapshot {
    LineObservation route;
    Image fused_mask;       // 全时段融合白线掩膜（Gray8）
    Image water_mask;       // 水域掩膜（供鱼塘保水侧用，可为空）
    Image soil_mask;        // 耕土掩膜（供砍树/采花用，可为空）
    IlluminationStats illum{};
    int up_px = 0;
    int left_px = 0;
    int right_px = 0;
    int down_px = 0;
    double heading_err_deg = 0.0; // 相对正上方 (-PI/2) 的偏角 [-180, 180]
    int line_px = 0;              // 720p 归一化白线像素总数
    int leg_rows = 0;             // 720p 归一化竖直主腿有效行数
    double ahead_px_720 = 0.0;    // 沿主腿向前可见延伸距离（720p px）
    double behind_px_720 = 0.0;   // 沿主腿向后可见延伸距离（720p px）
    std::optional<double> rail_x_720;
    double lateral_offset_720 = 0.0;
    bool has_rail_angle = false;
    double rail_heading_err_deg = 0.0; // 竖直主腿全局线性拟合偏角（度，与人物横向偏移解耦）
    bool has_near_branch = false;
    int near_branch_side = 0;
    double near_branch_dy_720 = 0.0;
};

// 填充白线快照的四向臂长（up/left/right/down）与相对正上方偏角，供默认感知与自定义业务感知共用。
void populate_white_line_snapshot_arms(WhiteLineSnapshot& snap, double scale);

// 通用白线寻路配置
struct WhiteLineNavConfig {
    std::string task_label = "白线寻路";
    std::string line_detector = "ai"; // "ai" | "cv"
    std::string dead_end_mode = "stop"; // "stop" | "uturn" | "loop"
    bool auto_lock_pitch = true;
    bool auto_jump = true;
    bool wood_stations = false;
    bool continuous_cruise = true; // 多指默认持续推杆巡航
    bool complete_on_timeout = true; // 超时是否按正常完成结束
    bool use_stall_guard = true;     // 是否启用内置滑动窗受阻守卫
    bool use_route_step_primitive = false; // 点步模式是否直接委托 route_step
    bool allow_corner_turns = true;  // 是否允许内核自动执行拐角转镜
    int max_unchanged_frames = 4;    // 画面静止冻结保护阈值
    double post_step_wait_s = 0.0;   // 点步推杆后的画面结算等待时长
    int server_minute = -1;          // 服务器分钟（用于日照敏感回线，-1 表示默认）
    int sunrise = 420;
    int sunset = 960;
    double max_total_minutes = 60.0;
    int max_steps = 0; // 0 表示不限
    int corner_arm_min_px = 24;
    int up_straight_guard_px = 40;
    int dead_end_up_max_px = 24;
    double yaw_deadzone_px = 110.0;
    double yaw_deg_per_px = 0.30;
    double corner_cooldown_s = 1.2;
    double opposite_bounce_lock_s = 2.8;
    int post_turn_exit_steps = 2;
    double straight_steer_clamp_deg = 22.0; // <= 0 表示保留原始 route.angle 不裁角
    StallGuardConfig stall_cfg{};
    std::string hot_reload_path = "/data/local/tmp/petit_white_line_tuning.json";
    // TaskProfile 定位键：默认读取 task_profiles/fishing.json:white_line；鱼塘/采花分别指向 pond_white_line 与 flower.json。
    std::string profile_rel_path = "task_profiles/fishing.json";
    std::string profile_section = "white_line";
    bool explicit_dead_end_mode = false;
    bool explicit_max_steps = false;
    // 严格垂直回正模式（砍树开启）：消除 8°..52° 视角倾斜死区，使起步/转角后/巡线中白线锁定在正上方 ±align_tol_deg 内。
    bool strict_vertical_align = false;
    double align_trigger_deg = 7.0;
    double align_tol_deg = 3.5;
    double align_cooldown_s = 2.5;
};

enum class HookDecision {
    Continue,
    PauseAndAct,
    SkipStep,
    Complete,
    Abort,
};

struct WhiteLineHookResult {
    HookDecision decision = HookDecision::Continue;
    std::string reason;
};

struct WhiteLineRunStats {
    bool completed = false;
    std::string reason;
    int forward_steps = 0;
    int corner_turns = 0;
    int uturns = 0;
    int pause_actions = 0;
};

// 业务钩子接口：鱼塘 / 砍树 / 采花只实现自己关心的回调，零寻路逻辑重复
class IWhiteLineTaskHooks {
public:
    virtual ~IWhiteLineTaskHooks() = default;

    // 实机开局压完俯视角后、进入主巡线循环前调用（如砍树检查并自动切换镐斧）
    virtual WhiteLineHookResult on_pitch_locked(VirtualJoystick& /*joy*/) {
        return {};
    }

    // 每轮巡线循环抓帧前调用（如砍树检查单站寻找超时）
    virtual WhiteLineHookResult on_tick_begin() {
        return {};
    }

    // 帧变化/运动检验回调：在存在上一帧基准时调用（供砍树执行低纹理 VO 进展与停滞检查）
    virtual WhiteLineHookResult on_frame_motion(const ImageView& /*prev*/,
                                                const ImageView& /*cur*/,
                                                bool /*frame_changed*/,
                                                VirtualJoystick& /*joy*/) {
        return {};
    }

    // 可选自定义单帧感知（返回 std::nullopt 时使用内核默认全时段融合感知）
    virtual std::optional<WhiteLineSnapshot> custom_observe(const ImageView& /*frame*/,
                                                            double /*heading*/) {
        return std::nullopt;
    }

    // 可选控制帧纯白线感知（跳过砍树点等业务模型推理以降低 CPU 耗时）；默认委托 custom_observe 保持兼容。
    virtual std::optional<WhiteLineSnapshot> custom_observe_line_only(const ImageView& frame,
                                                                      double heading) {
        return custom_observe(frame, heading);
    }

    // 声明本钩子是否提供了轻量化 custom_observe_line_only（与 custom_observe 语义不同），
    // 为 false 时内核绝不对同一帧先后调用 line_only 与完整 observe，避免有状态钩子被同帧双调。
    virtual bool has_distinct_line_only_observe() const noexcept { return false; }

    // 可选自定义起步对齐：返回 std::nullopt 走默认 12 扇区罗盘；返回 true 表示已转镜需重抓下一帧；返回 false 表示已探测且无需转镜。
    virtual std::optional<bool> on_startup_align(const ImageView& /*frame*/,
                                                 const WhiteLineSnapshot& /*snap*/,
                                                 VirtualJoystick& /*joy*/,
                                                 double& /*heading*/) {
        return std::nullopt;
    }

    // 可选自定义起步 180° 掉头：返回 std::nullopt 走默认掉头；返回 true 表示已掉头需重抓下一帧；返回 false 表示无需掉头。
    virtual std::optional<bool> on_startup_flip_180(const ImageView& /*frame*/,
                                                    const WhiteLineSnapshot& /*snap*/,
                                                    VirtualJoystick& /*joy*/,
                                                    double& /*heading*/) {
        return std::nullopt;
    }

    // 脱线重获或回线引导推杆后回调（供砍树累计总步数与弯向记忆）
    virtual WhiteLineHookResult on_recovery_step(int /*side_sign*/) {
        return {};
    }

    // 断网重连或画面冻结恢复后通知业务钩子复位瞬态计数
    virtual void on_network_recovered() {}

    // 任务开始、俯视角压完且首次跟线成功时调用（如采花起点先采一次）
    virtual WhiteLineHookResult on_start_ready(Image& /*frame*/,
                                               const WhiteLineSnapshot& /*snap*/,
                                               VirtualJoystick& /*joy*/) {
        return {};
    }

    // 每帧感知到白线快照后、推进巡航前调用（供砍树识别沙土站点 / 鱼塘鱼影判定等）
    // 返回 PauseAndAct 时内核会先松杆再调用 on_pause_act。
    virtual WhiteLineHookResult on_frame_observed(Image& /*frame*/,
                                                  int /*forward_steps*/,
                                                  const WhiteLineSnapshot& /*snap*/,
                                                  VirtualJoystick& /*joy*/) {
        return {};
    }

    // 正常直道推进后的每帧回调：返回 PauseAndAct 时内核会先松杆再调用 on_pause_act
    virtual WhiteLineHookResult on_step_progress(int /*forward_steps*/,
                                                 const WhiteLineSnapshot& /*snap*/) {
        return {};
    }

    // 请求本步切换为慢速点步（如前方接近砍树沙土站点时防止冲过站）
    virtual bool request_gentle_step() const { return false; }

    // 内核已松杆停稳，执行具体业务动作（如原地转角色采花 / 砍树 / 钓鱼）
    virtual WhiteLineHookResult on_pause_act(Image& /*frame*/,
                                             double /*heading*/,
                                             VirtualJoystick& /*joy*/) {
        return {};
    }

    // 拐角转镜前回调（例如采花可在外角顺手采一次）
    virtual WhiteLineHookResult on_corner_before_turn(Image& /*frame*/,
                                                      double /*heading*/,
                                                      VirtualJoystick& /*joy*/) {
        return {};
    }

    // 拐角/掉头转镜完成后回调（quarter_turns: +1 右转 90°、-1 左转 90°、±2 掉头 180°），供业务旋转记忆与复位里程。
    virtual void on_corner_turned(int /*quarter_turns*/) {}

    // 可选方向偏好：-1 偏左，+1 偏右，0 自动（供鱼塘 locked_water_side 消歧）
    virtual int preferred_turn_sign() const { return 0; }

    // 到达确认真尽头时回调（在执行 stop / uturn 之前）
    virtual WhiteLineHookResult on_dead_end(int /*uturn_count*/,
                                            Image& /*frame*/,
                                            double /*heading*/,
                                            VirtualJoystick& /*joy*/) {
        return {};
    }

    // 砍树回正后仍偏线或未确认白线时，在主循环丢线阶段提供有界横向找回方向（-1 向左，+1 向右，0 无提示，对齐 #1803）。
    virtual int consume_missing_line_recovery_side() { return 0; }

    // 确认稳定回到白线上时清除未消费的横向找回提示。
    virtual void clear_missing_line_recovery_hint() {}
};

// 独立通用白线寻路控制器
class WhiteLineNavigator {
public:
    WhiteLineNavigator(TaskContext& ctx,
                       WhiteLineNavConfig cfg,
                       IWhiteLineTaskHooks* hooks = nullptr);

    WhiteLineRunStats run();

    // 暴露给业务侧或单测的标定水平转镜工具
    void drag_yaw_calibrated(double yaw_deg);
    int forward_steps() const noexcept { return forward_steps_; }
    int corner_turns() const noexcept { return corner_turns_; }
    WhiteLineNavState state() const noexcept { return state_; }

private:
    double now() const;
    bool stopped() const;
    void wait(double s);
    Image capture();
    WhiteLineSnapshot observe_snapshot(const ImageView& frame, bool line_only = false);
    bool try_startup_recenter_off_line(Image& frame,
                                       WhiteLineSnapshot& snap,
                                       std::string_view log_tag,
                                       bool log_offset);
    bool run_startup_align(Image& frame, WhiteLineSnapshot& snap);
    bool try_diagonal_yaw_recovery(Image& frame, WhiteLineSnapshot& snap);
    [[nodiscard]] std::optional<double> measure_line_skew_deg(const WhiteLineSnapshot& snap,
                                                              const ImageView& frame) const;
    bool try_fine_vertical_align(Image& frame,
                                 WhiteLineSnapshot& snap,
                                 int max_iters,
                                 std::string_view phase_label);
    void rotate_camera_to_vertical(double initial_turn_deg);
    void rotate_camera_180();
    bool advance_step_or_cruise(const LineObservation& step_route, bool force_step = false);
    [[nodiscard]] bool is_turn_blocked(int turn_sign, bool check_repeat_spot) const noexcept;
    std::optional<WhiteLineRunStats> execute_corner_turn(Image& frame,
                                                         int turn_sign,
                                                         double turn_deg,
                                                         std::string_view log_msg,
                                                         bool invoke_before_turn_hook,
                                                         bool moved);
    std::optional<WhiteLineRunStats> dispatch_step_progress_hook(const WhiteLineSnapshot& snap,
                                                                 Image& prev_frame);
    std::optional<WhiteLineRunStats> step_forward_resume(const Image& frame,
                                                         const WhiteLineSnapshot& snap,
                                                         Image& prev_frame,
                                                         int& lost,
                                                         bool& moved,
                                                         std::string_view fail_msg);
    WhiteLineRunStats finish_timeout_or_err(std::string_view fail_msg);
    void load_hot_reload_tuning();
    WhiteLineRunStats finish_ok(std::string_view reason);
    WhiteLineRunStats finish_err(std::string_view reason);

    TaskContext& ctx_;
    WhiteLineNavConfig cfg_;
    IWhiteLineTaskHooks* hooks_ = nullptr;
    VirtualJoystick joy_;
    Rect safe_{};
    int width_ = 0;
    int height_ = 0;
    double scale_ = 1.0;
    double deadline_ = 0.0;
    double heading_ = -common::kPi * 0.5;
    int forward_steps_ = 0;
    int corner_turns_ = 0;
    int uturns_ = 0;
    int pause_actions_ = 0;
    // 在线自适应镜头水平灵敏度参数（720P 逻辑坐标：dx = deadzone + |deg| * px_per_deg）
    double adaptive_yaw_deadzone_px_ = 182.0;
    double adaptive_yaw_px_per_deg_ = 1.05;
    int adaptive_yaw_samples_ = 0;
    int diag_yaw_recoveries_ = 0;
    double last_fine_align_s_ = -1e9;
    int fine_align_tilt_frames_ = 0;
    int fine_align_tilt_sign_ = 0;
    int fine_align_fail_streak_ = 0;
    int failed_side_turn_mask_ = 0; // bit0=左(-1)失败，bit1=右(+1)失败（对齐 #1801 防空拐循环）
    int failed_side_turn_step_ = -1;
    WhiteLineNavState state_ = WhiteLineNavState::AlignStart;
    CornerTurnGate corner_gate_{};
    SlidingWindowStallGuard stall_guard_;
    YawSensitivity yaw_cal_{};
    const InlandSegmenterAI* inland_ai_ = nullptr;
    NetworkReconnectGuard net_guard_{};
};

} // namespace petit::nav
