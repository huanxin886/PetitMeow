#pragma once

#include <array>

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

}  // namespace petit
