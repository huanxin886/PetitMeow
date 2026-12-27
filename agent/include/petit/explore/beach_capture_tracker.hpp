#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "petit/beach_vision.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit::explore {

// 赶海移动生物多帧跟踪与预判捕捉配置（单位默认 720p 基准像素与秒）。
struct BeachCaptureTrackerConfig {
    double match_base_radius_px_720 = 72.0;    // 帧间同目标关联基础门限（收紧防多目标 count>=3 跨生物跳锁）
    double match_speed_pad_px_s = 160.0;       // 随帧间隔 dt 扩展的关联半径裕量
    double max_match_gate_px_720 = 165.0;      // 低帧率下关联门限硬上限（防 dt=0.75s 扩到 290px 误关联别的目标）
    double cam_yaw_pixel_gain = 1.15;          // 相机横向转镜 dx_720 到目标屏幕反向平移的补偿增益
    double self_walk_speed_px_s = 135.0;       // 满推摇杆时静止地面目标在 720p 屏幕上的自运动反向光流速度
    double velocity_ema_alpha = 0.45;          // 速度 EMA 滤波系数
    double max_valid_speed_px_s = 420.0;       // 速度异常上限（剔除跳框噪声）
    double max_stationary_speed_px_s = 85.0;   // 近静止类（海胆/贝壳）速度上限（防低帧抖动捏造虚假高速提前量）
    int max_miss_frames = 2;                   // 容忍水花/反光导致的短暂丢检帧数
    double lead_fleeing_small_s = 0.36;        // 0..2 易惊逃小海鲜（虾/蟹/寄居蟹）追击提前量
    double lead_lobster_s = 0.24;              // 5,7,8 海螯虾/螯龙虾非警戒追击提前量
    double lead_stationary_s = 0.06;           // 3 海胆 / 4 贝壳近静止提前量
    double max_lead_px_720 = 110.0;            // 预判提前点最大偏移钳位（防噪声指偏出屏）
    double tongs_windup_s = 0.16;              // 赶海钳起手挥夹提前预判窗
    double strike_center_x_720 = 640.0;        // 720p 赶海钳最佳打击区中心 X
    double strike_center_y_720 = 388.0;        // 720p 赶海钳最佳打击区中心 Y（对齐实机钳标分布）
    double strike_radius_x_720 = 80.0;         // 720p 打击区水平半轴（收紧防侧偏 77px 空挥）
    double strike_radius_y_720 = 80.0;         // 720p 打击区纵向半轴
    double close_instant_strike_px_720 = 96.0; // 高置信逃逸小海鲜（0..2）贴身 96px 内允许第 1 帧即时抢钳
    float close_instant_strike_min_conf = 0.50f;
    double player_x_720 = 640.0;               // 720p 角色脚底中心 X
    double player_y_720 = 418.0;               // 720p 角色脚底中心 Y
    double max_chase_dist_px_720 = 440.0;      // 超过此像素距离的远景目标暂不打断主巡航
    double max_chase_duration_s = 4.5;         // 单目标最长追击时限（防跨深海/卡障死追）
    double chase_stall_abort_s = 2.8;          // 追击卡障无进展早退时限（兼顾 1-2Hz 真机帧率防误弃）
    int chase_stall_min_ticks = 4;             // 触发追击卡障早退所需的最少无进展帧数
    double chase_stall_min_progress_px_720 = 22.0; // 重置追击卡障计时所需的最小距离缩短量
    double skip_cooldown_s = 4.0;              // 追击超时后的跳过冷却时长
    double skip_zone_radius_px_720 = 110.0;    // 跳过区半径
    double min_strike_cooldown_s = 0.85;       // 两次预判出钳最小冷却
    int min_strike_track_age = 2;              // 预判出钳至少连续跟踪帧数（防单帧误检乱挥钳）
};

struct BeachChaseCommand {
    bool active = false;                       // 当前存在合法追击目标
    bool should_predictive_strike = false;     // 预测目标即将落入赶海钳打击椭圆，立即出钳
    bool is_shell_ground_pickup = false;       // 当前锁定为干沙滩/浅水贝壳（走拾取而非出钳）
    bool timed_out_skipped = false;            // 本拍刚触发单目标追击超时跳过
    int class_id = -1;
    float confidence = 0.0f;
    int track_age = 0;
    double raw_x_720 = 0.0;
    double raw_y_720 = 0.0;
    double lead_x_720 = 0.0;
    double lead_y_720 = 0.0;
    double strike_x_720 = 0.0;
    double strike_y_720 = 0.0;
    double vx_720_s = 0.0;
    double vy_720_s = 0.0;
    double dist_px_720 = 0.0;
    double walk_angle_rad = -1.5707963267948966; // 360° 直奔预判截击点的左摇杆方向
    double walk_mag = 1.0;
    double yaw_dx_px_720 = 0.0;                // 同步轻转镜头使目标保持在正前方打击扇区
};

struct BeachTrackedTarget {
    int class_id = -1;
    float confidence = 0.0f;
    double x_720 = 0.0;
    double y_720 = 0.0;
    double vx_720_s = 0.0;
    double vy_720_s = 0.0;
    int age_frames = 0;
    int miss_frames = 0;
    double first_seen_s = 0.0;
    double last_seen_s = 0.0;
    double best_dist_px_720 = 1e9;
    double last_progress_s = 0.0;
    int stall_ticks_no_progress = 0;
};

// 按生物类别返回追击预判提前量（秒）：逃逸小海鲜 > 龙虾/海螯虾 > 静止海胆/贝壳。
double resolve_beach_lead_time_s(int class_id, const BeachCaptureTrackerConfig& cfg) noexcept;

// 追击远距生物期间的疾跑贴近门控：仅在距目标 >=175px 且无深海/栈桥/警戒/大偏航时放行疾跑快速拉近，
// 靠近至 <175px 自动退出疾跑进入精准对准与出钳。
bool should_sprint_during_beach_chase(const BeachChaseCommand& chase,
                                      bool auto_sprint_enabled,
                                      bool multitouch_available,
                                      double deep_ahead_water_ratio,
                                      double deep_feet_water_ratio,
                                      double pier_ahead_ratio,
                                      bool has_near_warning,
                                      bool out_of_zone) noexcept;

// 浅滩蓝色大礁石（class 14 reef_rock）前向碰撞通道检测与滑绕指令（纯数学零 I/O，支持宿主机单测）。
struct ReefRockAvoidance {
    bool blocked = false;
    double rock_cx_720 = 0.0;
    double rock_cy_720 = 0.0;
    double rock_w_720 = 0.0;
    double walk_angle_rad = -1.5707963267948966; // 绕礁斜前左/右摇杆方向
    double yaw_dx_px_720 = 0.0;                  // 同步轻转视角避开礁石
};

ReefRockAvoidance compute_reef_rock_avoidance(const std::vector<BeachDetection>& reef_rocks,
                                              int frame_w,
                                              int frame_h,
                                              OceanSide ocean_side) noexcept;

// 赶海多帧目标跟踪器与预判捕捉控制器（纯数学零 I/O，支持宿主机确定性单测）。
class BeachTargetTracker {
public:
    explicit BeachTargetTracker(BeachCaptureTrackerConfig cfg = {}) noexcept : cfg_(cfg) {}

    const BeachCaptureTrackerConfig& config() const noexcept { return cfg_; }
    void set_config(BeachCaptureTrackerConfig cfg) noexcept { cfg_ = cfg; }
    void reset() noexcept;

    // 每次实际执行出钳/拾取交互后调用：清空当前锁定的目标并记录出钳冷却起点，防反复重复挥钳。
    void notify_strike_executed(double now_s) noexcept;

    const std::optional<BeachTrackedTarget>& active_track() const noexcept { return active_; }

    // 喂入本帧 15 类过滤排序结果、相机横向转镜量、上拍步行指令与可选 2D 纯深海掩膜，输出 360° 截击追捕与预判出钳指令。
    BeachChaseCommand update(double now_s,
                             double dt_s,
                             int frame_w,
                             int frame_h,
                             const std::vector<BeachDetection>& ranked_targets,
                             const CoastlineAnalysis& deep_coast,
                             OceanSide ocean_side,
                             bool in_shallow_wade,
                             bool shell_coral_pickup_enabled,
                             bool enable_tongs,
                             bool tongs_equipped,
                             double applied_cam_dx_720 = 0.0,
                             double applied_walk_angle_rad = 0.0,
                             double applied_walk_mag = 0.0,
                             const ImageView& pure_deep_mask_small = {});

private:
    struct SkipZone {
        double x_720 = 0.0;
        double y_720 = 0.0;
        double until_s = 0.0;
    };

    bool is_in_skip_zone(double x_720, double y_720, double now_s) const noexcept;
    bool is_target_deep_sea_safe(double x_720,
                                 double y_720,
                                 const CoastlineAnalysis& deep_coast,
                                 OceanSide ocean_side,
                                 bool in_shallow_wade,
                                 const ImageView& pure_deep_mask_small) const noexcept;
    bool is_eligible_target(const BeachDetection& det,
                            int frame_w,
                            int frame_h,
                            const CoastlineAnalysis& deep_coast,
                            OceanSide ocean_side,
                            bool in_shallow_wade,
                            bool shell_coral_pickup_enabled,
                            double now_s,
                            const ImageView& pure_deep_mask_small) const noexcept;
    bool is_in_tongs_strike_zone(double x_720, double y_720) const noexcept;

    BeachCaptureTrackerConfig cfg_{};
    std::optional<BeachTrackedTarget> active_;
    std::vector<SkipZone> skip_zones_;
    double last_strike_s_ = -1e9;
};

} // namespace petit::explore
