#pragma once

#include <array>
#include <optional>
#include <vector>

namespace petit {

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

}  // namespace petit
