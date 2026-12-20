#pragma once

#include <array>
#include <optional>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/types.hpp"

namespace petit {

using nav::Vec2d;

// 上游 #737 (07af18d9) 与 #646 (fdb62a72) 鱼塘摇摆死锁/停步残留转向修复常量：
inline constexpr int kPondPivotEscapeFlipStreak = 3;
inline constexpr double kPondPivotEscapeFlipMaxBearingDeg = 22.0;
inline constexpr int kPondPivotEscapeMaxTicks = 10;
inline constexpr double kPondPivotEscapeMaxBearingDeg = 35.0;

inline constexpr int kPondMissingLineResetStreak = 2;
inline constexpr double kPondMissingLineStableBearingDeg = 45.0;

inline constexpr double kPondCamCalibMinDxPx = 40.0;
inline constexpr double kPondCamCalibMaxSynthBearingDeg = 91.5;
inline constexpr double kPondCamCalibMaxDistJumpPx = 60.0;

inline constexpr int kPondMaxNonProgressSearchTicks = 16;

// 上游 #737 渐进扇区扫描步进序列（避免单边原地来回摆头死锁）。
inline constexpr std::array<int, 10> kPondProgressiveSearchSweep = {1, 1, -3, -1, -1, 4, 1, 1, -5, -1};

// 返回第 tick_index 步的渐进扇区扫描符号与幅度（超限返回 0）。
int pond_progressive_search_sector_step(int tick_index) noexcept;

// 校验转向标定/回线距离跳变是否可信（拦截 >60px 突变或 >91.5° 合成偏角翻转）。
bool pond_calibration_jump_valid(double prev_dist_px,
                                 double cur_dist_px,
                                 double synth_bearing_deg) noexcept;

// #737 原地摇摆死锁破除器：检测小角度左右翻转震荡（>=3 次且 |bearing|<=22°）或持续原地卡转（>=10 帧且 <=35°）。
class PondPivotEscapeGuard {
public:
    void reset() noexcept;

    // 返回 true 表示判定为摇摆死锁，应立即退出 pivot 并清转向锁恢复前向跟线。
    bool observe(bool pivot_active, double bearing_deg) noexcept;

    int flip_streak() const noexcept { return flip_streak_; }
    int pivot_ticks() const noexcept { return pivot_ticks_; }

private:
    int last_sign_ = 0;
    int flip_streak_ = 0;
    int pivot_ticks_ = 0;
};

// #737 丢线连续确认守卫：单帧树冠/瞬时丢线且前帧偏角 <= 45° 时容忍不重置方向锁，连续 >= 2 帧才允许重置。
class PondMissingLineResetGuard {
public:
    void reset() noexcept;
    void observe_follow(double bearing_deg) noexcept;

    // 返回 true 表示连续丢线已达阈值（>=2 帧），可以重置方向/转向锁。
    bool observe_missing() noexcept;

    int missing_streak() const noexcept { return missing_streak_; }

private:
    int missing_streak_ = 0;
    double last_follow_bearing_deg_ = 0.0;
    bool has_follow_bearing_ = false;
};

// 上游 #758 鱼塘直角弯接近几何与抗误读守卫常量：
// 防止浅色地面将白线拐弯远端单帧读歪，导致冲过拐点或提前转弯。
inline constexpr double kPondCornerMinRunPx = 60.0;
inline constexpr double kPondCornerMaxSlope = 0.45;
inline constexpr double kPondCornerMaxAheadPx = 200.0;
inline constexpr double kPondCornerMinProgressPx = 8.0;
inline constexpr int kPondCornerStallTaps = 2;
inline constexpr int kPondCornerMaxSteps = 6;

struct PondCornerPoint {
    double x = 0.0;
    double y = 0.0;
};

// 计算当前帧拐弯前出腿斜率 (far.y - near.y) / (far.x - near.x)；
// 丢线、死胡同、横跨 < 60px、方向与玩家相背或斜率超限时返回 std::nullopt。
std::optional<double> pond_corner_leg_slope(PondCornerPoint near_xy,
                                            PondCornerPoint far_xy,
                                            PondCornerPoint player_xy,
                                            bool found,
                                            bool at_dead_end,
                                            double max_slope = kPondCornerMaxSlope) noexcept;

// 计算玩家距离前方拐弯白线延长线的垂直提前量（像素）；
// 可传入多帧中位数斜率覆盖单帧读数，抑制单帧浅色地面扰动。
std::optional<double> pond_corner_ahead_px(PondCornerPoint near_xy,
                                           PondCornerPoint far_xy,
                                           PondCornerPoint player_xy,
                                           bool found,
                                           bool at_dead_end,
                                           std::optional<double> leg_slope_override = std::nullopt,
                                           double max_slope = kPondCornerMaxSlope) noexcept;

// #758 直角弯多帧斜率中位数 + 连续停滞保护守卫：
// 1. 斜率集合自带一个水平 0.0 先验（median([*slopes, 0.0])），单帧误读自动衰减、真实斜坡 2 帧收敛；
// 2. 需连续 >= 2 次点按未推进 (< 8px) 或总步数达到上限 (6) 才放弃接近并回退常规巡逻；
// 3. 暂停/丢线/死胡同时调用 reset() 清空历史斜率与停滞计数。
class PondCornerApproachGuard {
public:
    void reset() noexcept;
    void observe_slope(std::optional<double> slope);
    double effective_slope() const;

    // 记录一次接近点按前后的 ahead_px，返回 true 表示可继续接近，false 表示应放弃回退。
    bool record_tap_progress(double prev_ahead_px, double cur_ahead_px) noexcept;

    bool skipped() const noexcept { return skipped_; }
    int stall_taps() const noexcept { return stall_taps_; }
    int steps() const noexcept { return steps_; }
    std::size_t slope_count() const noexcept { return slopes_.size(); }

private:
    std::vector<double> slopes_;
    int stall_taps_ = 0;
    int steps_ = 0;
    bool skipped_ = false;
};

// 停滞重按 (reseat) 后的真实位移进展守卫：
// 防止角色顶在突起石头/树干上时，因单帧低纹理 VO(Unknown) 或 <5px 画面微抖反复清零 reliable_still，
// 导致长期停留在 Reseated 阶段无法升级至无水侧正交绕障。
inline constexpr double kPondReseatMinStepProgressPx720 = 5.0;
inline constexpr double kPondReseatEscapeProgressPx720 = 18.0;
inline constexpr double kPondReseatEscalationTimeoutS = 2.8;

class PondReseatProgressGuard {
public:
    void reset() noexcept;
    void begin(double now_s) noexcept;

    // 仅累计 >= 5px (720p) 的有效 VO 位移，忽略原位微抖；返回本次是否为有效推进步。
    bool observe_moved(double vo_norm_px_720) noexcept;

    // 累计有效位移达到脱困阈值 (>= 18px) 返回 true。
    bool confirmed_escaped() const noexcept;

    // 重按后超过 2.8s 仍未累计足够真实位移，立即升级无水侧正交绕障。
    bool should_escalate_to_bypass(double now_s) const noexcept;

    bool active() const noexcept { return active_; }
    double progress_px_720() const noexcept { return progress_px_720_; }

private:
    bool active_ = false;
    double started_s_ = 0.0;
    double progress_px_720_ = 0.0;
};

// 鱼塘水体固定侧边（左/右）视角追踪常量：
// 白线朝正上方（-90°）时，近岸水体自然位于左侧 -72° 或右侧 +72°（宽死区 ±22°，避免与航向跟弯互相拉锯）。
inline constexpr double kPondWaterSideTargetBearingDeg = 72.0;
inline constexpr double kPondWaterSideDeadbandDeg = 22.0;

// 计算将鱼塘镜头水平转向目标水面方位角 (target_bearing_deg，默认 0° 居中；固定侧边时为 ±42°) 所需的 720p 右手滑动增量 (dx_720)：
// 水面位于目标方位右侧返回正值向右转镜，左侧返回负值向左转镜；
// 水面已在目标方位 deadband_deg 扇区内返回 0.0。
double compute_pond_water_camera_yaw_dx720(double water_x_720,
                                           double water_y_720,
                                           double feet_x_720,
                                           double feet_y_720,
                                           double deg_per_px_720 = 0.215,
                                           double deadband_deg = 22.0,
                                           double max_step_dx_720 = 220.0,
                                           double target_bearing_deg = 0.0) noexcept;

// 从初始水面掩膜判定水体位于视角左侧（-1）、右侧（+1）或不可判定（0）：
// 用于白线钓鱼开局锁定固定保水侧，并以此确定环塘巡逻方向。
int detect_initial_pond_water_side_720(const ImageView& water_mask,
                                       const Rect& geometry,
                                       double scale,
                                       double feet_x_720,
                                       double feet_y_720) noexcept;

inline int detect_initial_pond_water_side_720(const ImageView& water_mask,
                                              Size frame,
                                              double scale,
                                              double feet_x_720,
                                              double feet_y_720) noexcept {
    return detect_initial_pond_water_side_720(
        water_mask, Rect{0, 0, frame.width, frame.height}, scale, feet_x_720, feet_y_720);
}

// 巡逻中连续微调鱼塘镜头朝向水面质心所需的单拍 720p 水平滑镜增量 (dx_720)：
// 供 VirtualJoystick::slew_camera(..., keep_contact_held=true) 在不松开左摇杆的前提下平滑追水；
// 水面位于角色右侧返回正值向右转镜，左侧返回负值向左转镜；死区内或幅值不足返回 0.0。
double compute_pond_continuous_water_slew_dx720(double water_x_720,
                                                double water_y_720,
                                                double feet_x_720,
                                                double feet_y_720,
                                                double deg_per_px_720 = 0.215,
                                                double deadband_deg = 10.0,
                                                double gain = 0.45,
                                                double max_step_dx_720 = 55.0) noexcept;

enum class PondWaterZone { None, Ahead, Side, Behind };

struct PondWaterSlewDecision {
    double dx_720 = 0.0;
    bool should_slew = false;
    bool should_release_camera = false;
    bool prefer_stop_realign = false;
    PondWaterZone zone = PondWaterZone::None;
};

// 持续面向水域视角追踪器：
// - 当 locked_water_side == -1/+1 时，优先跟随白线前进航向（route_heading_rad 对齐屏幕上方向 -90°）
//   并将水体固定在视角左前方（-42°）或右前方（+42°）±14° 扇区，拐弯时主动转镜不卡角；
// - 当 locked_water_side == 0 时保持向正前方 0°（±10°）对齐的兼容行为；
// - 画面无水且 locked_water_side != 0 时调用 observe_missing_water()，主动向锁定水体侧回转找水；
// - 防 VO 饿死：连续追水 6 拍后第 7 拍主动让出 1 拍观测 VO，第 8 拍自动恢复。
class PondWaterCameraTracker {
public:
    void reset() noexcept;

    PondWaterSlewDecision evaluate(double water_x_720,
                                   double water_y_720,
                                   double feet_x_720,
                                   double feet_y_720,
                                   double deg_per_px_720 = 0.215,
                                   int locked_water_side = 0) noexcept;

    PondWaterSlewDecision evaluate_with_heading(double water_x_720,
                                                double water_y_720,
                                                double feet_x_720,
                                                double feet_y_720,
                                                std::optional<double> route_heading_rad,
                                                double deg_per_px_720 = 0.215,
                                                int locked_water_side = 0) noexcept;

    // 画面暂未检测到水体但已锁定水体侧（-1 左 / +1 右）时，主动朝锁定侧平滑回转找水，
    // 连续 >= 2 拍无水时置 prefer_stop_realign=true 触发停步大角度寻水，避免视角一直盯着陆地。
    PondWaterSlewDecision observe_missing_water(int locked_water_side,
                                                double deg_per_px_720 = 0.215) noexcept;

    // 绕障、无锁定侧或停滞跳过追水时调用，复位计数并要求释放 contact 1。
    PondWaterSlewDecision observe_skipped() noexcept;

    int deadband_streak() const noexcept { return deadband_streak_; }
    int behind_streak() const noexcept { return behind_streak_; }
    int missing_water_streak() const noexcept { return missing_water_streak_; }
    int slew_since_vo() const noexcept { return slew_since_vo_; }
    int last_yaw_sign() const noexcept { return last_yaw_sign_; }

private:
    int deadband_streak_ = 0;
    int behind_streak_ = 0;
    int missing_water_streak_ = 0;
    int slew_since_vo_ = 0;
    int last_yaw_sign_ = 0;
};

// 按水平转镜角 (yaw_deg，向右为正) 旋转图像平面方向角（弧度），归一化至 (-pi, pi]。
double rotate_pond_angle_by_camera_yaw(double angle_rad, double yaw_deg) noexcept;

std::optional<double> rotate_pond_optional_angle_by_camera_yaw(std::optional<double> angle_rad,
                                                               double yaw_deg) noexcept;

// 近岸加权水面质心计算（720p 坐标系）：
// 过滤掩膜覆盖率不足 (< max(24, mw*mh/400)) 的单角噪点，并对近岸像素赋予更高权重
// (<=280px: 3.0, <=460px: 1.5, >460px: 0.4)。
std::optional<Vec2d> compute_weighted_water_centroid_720(const ImageView& water_mask,
                                                         const Rect& geometry,
                                                         double scale,
                                                         double feet_x_720,
                                                         double feet_y_720) noexcept;

inline std::optional<Vec2d> compute_weighted_water_centroid_720(const ImageView& water_mask,
                                                                Size frame,
                                                                double scale,
                                                                double feet_x_720,
                                                                double feet_y_720) noexcept {
    return compute_weighted_water_centroid_720(
        water_mask, Rect{0, 0, frame.width, frame.height}, scale, feet_x_720, feet_y_720);
}

// 水体侧几何不变量校验（720p 坐标系）：
// 检验白线航向 angle_rad 是否保持锁定水体侧（locked_water_side: -1 左侧 / +1 右侧）。
// 在屏幕坐标系（+X 向右，+Y 向下）下，航向 θ 的右侧法向量为 (-sin θ, cos θ)。
// 若近岸加权水体明显落在错误一侧（wrong_w >= expected_w * 1.35 且有效总权重达标），
// 说明路径规划在拐角/转镜后误选了 180° 反向臂，直接翻转 ±π 对齐真正的前进臂。
double enforce_pond_water_side_angle_720(const ImageView& water_mask,
                                         const Rect& geometry,
                                         double scale,
                                         double feet_x_720,
                                         double feet_y_720,
                                         double angle_rad,
                                         int locked_water_side,
                                         bool* out_flipped = nullptr) noexcept;

inline double enforce_pond_water_side_angle_720(const ImageView& water_mask,
                                                Size frame,
                                                double scale,
                                                double feet_x_720,
                                                double feet_y_720,
                                                double angle_rad,
                                                int locked_water_side,
                                                bool* out_flipped = nullptr) noexcept {
    return enforce_pond_water_side_angle_720(
        water_mask, Rect{0, 0, frame.width, frame.height}, scale,
        feet_x_720, feet_y_720, angle_rad, locked_water_side, out_flipped);
}

// 白线前向拐角预瞄（720p 坐标系）：
// 沿当前航向 angle_rad 探测远前方（140~196px）是否已无白线延伸，同时左/右正交臂（56~144px 前方、52~140px 侧向）
// 存在明显白线延伸；用于直道疾跑接近 90° 拐点前提前降速断疾跑，消除冲出白线草坪。
bool detect_pond_upcoming_corner_720(const ImageView& line_mask,
                                     const Rect& geometry,
                                     double scale,
                                     double feet_x_720,
                                     double feet_y_720,
                                     double angle_rad) noexcept;

inline bool detect_pond_upcoming_corner_720(const ImageView& line_mask,
                                            Size frame,
                                            double scale,
                                            double feet_x_720,
                                            double feet_y_720,
                                            double angle_rad) noexcept {
    return detect_pond_upcoming_corner_720(
        line_mask, Rect{0, 0, frame.width, frame.height}, scale,
        feet_x_720, feet_y_720, angle_rad);
}

}  // namespace petit
