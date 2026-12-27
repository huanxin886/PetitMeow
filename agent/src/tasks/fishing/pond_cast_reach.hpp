#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <numbers>
#include <utility>

#include "petit/fishing_tuning_profile.hpp"
#include "petit/image.hpp"

namespace petit {

// P1-1 + Run 25: 白线模式大偏角（>105°）将沿岸后撤角向水侧法线钳制（相对水侧法线不超过 ±35°），杜绝沿岸反向倒跑；
// 但若目标鱼影本身位于水侧法线反半球（|rel_deg| > 95°，如 90° 拐角转镜后旧 heading 尚未同步或转角环水），
// 强制钳制反而会把角色掰成背对真鱼，此时保留原始 fish_turn_ang 直接面向真鱼。
inline double clamp_pond_large_turn_to_water_normal(double fish_turn_ang,
                                                    double heading,
                                                    int locked_water_side,
                                                    double abs_diff_deg) noexcept {
    if (locked_water_side == 0 || abs_diff_deg <= 105.0) {
        return fish_turn_ang;
    }
    const double water_normal = heading + static_cast<double>(locked_water_side) * (std::numbers::pi * 0.5);
    const double rel_deg =
        std::remainder(fish_turn_ang - water_normal, 2.0 * std::numbers::pi) * (180.0 / std::numbers::pi);
    if (std::abs(rel_deg) > 95.0) {
        return fish_turn_ang;
    }
    const double clamped_deg = std::clamp(rel_deg, -35.0, 35.0);
    return water_normal + clamped_deg * (std::numbers::pi / 180.0);
}

// 公共辅助：计算鱼影到同 Y 邻带内最近白线像素的 720p 横向距离（无白线时回退到 feet.x）。
inline double measure_dx_to_white_line_720(Point fpt,
                                           Point feet,
                                           double scale,
                                           const ImageView& white_line_mask,
                                           Size frame_size) noexcept {
    const double s = std::max(0.25, scale);
    double wl_x_full = static_cast<double>(feet.x);
    if (!white_line_mask.empty() && white_line_mask.channels() == 1 && frame_size.width > 0 && frame_size.height > 0) {
        const double sx = static_cast<double>(white_line_mask.width()) / static_cast<double>(frame_size.width);
        const double sy = static_cast<double>(white_line_mask.height()) / static_cast<double>(frame_size.height);
        const int cy_m = std::clamp(static_cast<int>(std::lround(static_cast<double>(fpt.y) * sy)),
                                    0, white_line_mask.height() - 1);
        const int band = std::max(2, static_cast<int>(std::lround(10.0 * s * sy)));
        const int y0 = std::max(0, cy_m - band);
        const int y1 = std::min(white_line_mask.height() - 1, cy_m + band);
        double best_dx = 1e9;
        bool found_wl = false;
        for (int y = y0; y <= y1; ++y) {
            const std::uint8_t* row = white_line_mask.row(y);
            for (int x = 0; x < white_line_mask.width(); ++x) {
                if (row[x] > 0) {
                    const double x_full = (static_cast<double>(x) + 0.5) / std::max(1e-6, sx);
                    const double dx = std::abs(static_cast<double>(fpt.x) - x_full);
                    if (dx < best_dx) {
                        best_dx = dx;
                        wl_x_full = x_full;
                        found_wl = true;
                    }
                }
            }
        }
        if (!found_wl) {
            wl_x_full = static_cast<double>(feet.x);
        }
    }
    return std::abs(static_cast<double>(fpt.x) - wl_x_full) / s;
}

// Run 23 修复 1 + Run 27：本侧单岸齐平黄金带（cy∈[285,485]，低透视压缩区）允许将脚距从 265px 放宽至 300px，
// 精准找回池塘中段肉眼清晰可钓鱼影，同时严守顶部 cy<250 远鱼与横向超限对岸鱼门禁，防止 clamped 回弹。
inline bool is_wl_side_level_band_reachable_720(Point fpt,
                                                Point feet,
                                                double scale,
                                                double wl_max_fish_dist_720,
                                                int locked_water_side,
                                                bool single_shore_ok,
                                                const ImageView& white_line_mask,
                                                Size frame_size) noexcept {
    if (locked_water_side == 0 || !single_shore_ok) return false;
    const double s = std::max(0.25, scale);
    const double fcy_720 = static_cast<double>(fpt.y) / s;
    if (fcy_720 < 285.0 || fcy_720 > 485.0) return false;
    if (static_cast<double>(fpt.x - feet.x) * static_cast<double>(locked_water_side) < 0.0) {
        return false;
    }
    const double dist_720 =
        std::hypot(static_cast<double>(fpt.x - feet.x), static_cast<double>(fpt.y - feet.y)) / s;
    if (dist_720 > wl_max_fish_dist_720 + 35.0) return false;
    const double dx_to_wl_720 = measure_dx_to_white_line_720(fpt, feet, s, white_line_mask, frame_size);
    return dx_to_wl_720 <= active_pond_hot_tuning().side_level_max_dx_wl_720;
}

// Run 24 Walk-4 + Run 27：本侧（或正前走廊）近距上沿单岸可达补偿带。
// cy_720 ∈ [195, wl_min_cy) 且单岸直通、贴白线 <= 210px 时放行；
// 其中同侧紧贴 min_cy 擦边带（cy_720 >= 220）允许脚距 <= 255px，消除 cy=249/dist=242 擦边漏鱼，
// 其余高位带维持 <= 240px，严守 cy < 195 与跨岸远鱼红线防 clamped。
[[nodiscard]] inline bool is_wl_near_upper_bank_reachable_720(Point fpt,
                                                              Point feet,
                                                              double scale,
                                                              double wl_min_cy,
                                                              int locked_water_side,
                                                              bool single_shore_ok,
                                                              const ImageView& white_line_mask,
                                                              Size frame_size) noexcept {
    if (locked_water_side == 0 || !single_shore_ok) return false;
    const double s = std::max(0.25, scale);
    const double cy_720 = static_cast<double>(fpt.y) / s;
    const auto& hot = active_pond_hot_tuning();
    if (cy_720 < hot.upper_bank_min_cy_720 || cy_720 >= wl_min_cy) return false;
    const double signed_dx_720 = static_cast<double>(fpt.x - feet.x) / s;
    const bool same_side = (signed_dx_720 * static_cast<double>(locked_water_side) >= 0.0);
    const bool front_corridor = (std::abs(signed_dx_720) <= 95.0);
    if (!same_side && !front_corridor) return false;
    const double dist_720 =
        std::hypot(static_cast<double>(fpt.x - feet.x), static_cast<double>(fpt.y - feet.y)) / s;
    const double max_upper_dist_720 = (same_side && cy_720 >= 220.0)
                                          ? hot.upper_bank_same_side_max_dist_720
                                          : hot.upper_bank_default_max_dist_720;
    if (dist_720 > max_upper_dist_720) return false;
    const double dx_to_wl_720 = measure_dx_to_white_line_720(fpt, feet, s, white_line_mask, frame_size);
    const double max_upper_dx_wl = std::min(hot.side_level_max_dx_wl_720, 360.0);
    return dx_to_wl_720 <= max_upper_dx_wl;
}

// Run 24 Walk-4 + Run 55 + 全屏拖拽解锁：本侧近距下沿单岸可达补偿带（cy_720 ∈ (wl_max_cy, 630]）。
// 仅放行同侧、单岸直通、脚距 <= 380px 且贴白线 <= 320px 的下沿好鱼（依赖外部精确圆形 hud_valid 过滤摇杆圆内点）。
[[nodiscard]] inline bool is_wl_near_lower_bank_reachable_720(Point fpt,
                                                              Point feet,
                                                              double scale,
                                                              double wl_max_cy,
                                                              int locked_water_side,
                                                              bool single_shore_ok,
                                                              const ImageView& white_line_mask,
                                                              Size frame_size) noexcept {
    if (locked_water_side == 0 || !single_shore_ok) return false;
    const double s = std::max(0.25, scale);
    const double cy_720 = static_cast<double>(fpt.y) / s;
    const double lower_max_cy = active_pond_hot_tuning().lower_bank_max_cy_720;
    if (cy_720 <= wl_max_cy || cy_720 > lower_max_cy) return false;
    if (static_cast<double>(fpt.x - feet.x) * static_cast<double>(locked_water_side) < 0.0) {
        return false;
    }
    const double dist_720 =
        std::hypot(static_cast<double>(fpt.x - feet.x), static_cast<double>(fpt.y - feet.y)) / s;
    if (dist_720 > 380.0) return false;
    const double dx_to_wl_720 = measure_dx_to_white_line_720(fpt, feet, s, white_line_mask, frame_size);
    return dx_to_wl_720 <= 320.0;
}

// P1-3 + Run 23/24 增强：判定被白线可达门控挡下的鱼影是否属于「本侧前上方/斜前方近岸预警鱼」（需预制动禁疾跑、缓步接鱼）。
// 当传入 wl_max_fish_dist_720 > 0 时，同步覆盖 cy∈[wl_min_fish_cy_720, 340] 但斜前方刚超出 max_dist 的近岸鱼。
inline bool is_ahead_near_bank_fish_720(Point fpt,
                                        Point feet,
                                        double scale,
                                        double wl_min_fish_cy_720,
                                        int locked_water_side,
                                        bool single_shore_ok,
                                        const ImageView& white_line_mask,
                                        Size frame_size,
                                        double wl_max_fish_dist_720 = 0.0) noexcept {
    const double s = std::max(0.25, scale);
    const double fcy_720 = static_cast<double>(fpt.y) / s;
    const double dist_720 =
        std::hypot(static_cast<double>(fpt.x - feet.x), static_cast<double>(fpt.y - feet.y)) / s;
    const bool in_upper_band = (fcy_720 >= 140.0 && fcy_720 < wl_min_fish_cy_720);
    const bool in_oblique_ahead_band =
        (wl_max_fish_dist_720 > 0.0 && fcy_720 >= wl_min_fish_cy_720 && fcy_720 <= 340.0 &&
         dist_720 > wl_max_fish_dist_720);
    if (!in_upper_band && !in_oblique_ahead_band) return false;
    if (dist_720 > 380.0) return false;
    if (locked_water_side != 0 &&
        static_cast<double>(fpt.x - feet.x) * static_cast<double>(locked_water_side) < -20.0 * s) {
        return false;
    }
    if (!single_shore_ok) return false;

    const double dx_to_wl_720 = measure_dx_to_white_line_720(fpt, feet, s, white_line_mask, frame_size);
    return dx_to_wl_720 <= 220.0;
}

// Run 23 修复 3：拐角停步转镜与 180° 翻转统一防震荡守卫，消除 23s 连转 6 次的 40s 零抛竿空窗。
enum class PondCornerTurnBlockReason {
    Allowed = 0,
    PostFlipCooldown,
    BounceReversed,
    BurstWindowLimit,
};

class PondCornerTurnGuard {
public:
    static constexpr double kReverseLockS = 7.5;
    static constexpr double kBurstWindowS = 12.0;
    static constexpr std::size_t kBurstMaxTurns = 3;
    static constexpr double kPostFlipCooldownS = 1.5;
    static constexpr double kStraightResetMinAgeS = 1.8;
    static constexpr int kStraightResetStreak = 2;
    static constexpr double kConcaveConfirmWindowS = 1.8;
    static constexpr int kConcaveConfirmStreak = 2;

    void prune(double now_s) noexcept {
        while (!recent_turns_.empty() && (now_s - recent_turns_.front().first) > kBurstWindowS) {
            recent_turns_.pop_front();
        }
    }

    PondCornerTurnBlockReason evaluate(double now_s, int cand_sign) noexcept {
        prune(now_s);
        if (last_flip_s_ > -1e8 && (now_s - last_flip_s_) < kPostFlipCooldownS) {
            return PondCornerTurnBlockReason::PostFlipCooldown;
        }
        if (cand_sign != 0 && last_sign_ != 0 && cand_sign == -last_sign_ &&
            (now_s - last_turn_s_) < kReverseLockS) {
            return PondCornerTurnBlockReason::BounceReversed;
        }
        if (recent_turns_.size() >= kBurstMaxTurns) {
            return PondCornerTurnBlockReason::BurstWindowLimit;
        }
        return PondCornerTurnBlockReason::Allowed;
    }

    // 闭环普适防死锁：
    // 1) 当唯一阻断原因为 BounceReversed 且处于拐角顶点/严重过转 (>=115°) 并试图回正至主凸方向 (-locked_water_side) 时，
    //    放行单次脱困回转（仍受 kBurstMaxTurns 硬上限约束）；
    // 2) 当处于拐角顶点死路且 12s 内已转 0 次、仅因拐角切向噪声触发 180° 翻转冷却 (PostFlipCooldown) 导致主凸方向 90° 转镜被反复重置阻塞时，
    //    同样放行单次主凸转镜，彻底根治 18s 拐角顶点发呆死锁（不改变 evaluate() 基础冷却契约）。
    PondCornerTurnBlockReason evaluate_with_recovery(double now_s,
                                                     int cand_sign,
                                                     int locked_water_side,
                                                     bool dead_end_or_severe_overshoot,
                                                     bool right_angle_corner = false) noexcept {
        const auto base = evaluate(now_s, cand_sign);
        if (locked_water_side != 0 && cand_sign == -locked_water_side) {
            if (dead_end_or_severe_overshoot &&
                base == PondCornerTurnBlockReason::BounceReversed &&
                recent_turns_.size() < kBurstMaxTurns) {
                return PondCornerTurnBlockReason::Allowed;
            }
            if ((dead_end_or_severe_overshoot || right_angle_corner) &&
                base == PondCornerTurnBlockReason::PostFlipCooldown &&
                recent_turns_.empty()) {
                return PondCornerTurnBlockReason::Allowed;
            }
        }
        return base;
    }

    // 拓扑普适双帧确认：外凸拐角 (cand_sign == -locked_water_side) 立即单帧放行；
    // 水体侧反弯/凹角 (cand_sign == locked_water_side) 须在 1.8s 窗口内连续 2 帧同向确认，
    // 既保留 L 形/半岛凹池普适拐弯能力，又杜绝单帧白线噪声误转入水引发震荡顶墙。
    [[nodiscard]] bool confirm_concave_turn(double now_s,
                                            int cand_sign,
                                            int locked_water_side) noexcept {
        if (locked_water_side == 0 || cand_sign == 0 || cand_sign != locked_water_side) {
            reset_concave_confirm();
            return true;
        }
        if (last_concave_sign_ != cand_sign || (now_s - last_concave_seen_s_) > kConcaveConfirmWindowS) {
            concave_confirm_streak_ = 1;
            last_concave_sign_ = cand_sign;
            last_concave_seen_s_ = now_s;
            return false;
        }
        ++concave_confirm_streak_;
        last_concave_seen_s_ = now_s;
        if (concave_confirm_streak_ >= kConcaveConfirmStreak) {
            reset_concave_confirm();
            return true;
        }
        return false;
    }

    void reset_concave_confirm() noexcept {
        concave_confirm_streak_ = 0;
        last_concave_sign_ = 0;
        last_concave_seen_s_ = -1e9;
    }

    void record_turn(double now_s, int turn_sign) {
        prune(now_s);
        recent_turns_.emplace_back(now_s, turn_sign);
        if (turn_sign != 0) {
            last_sign_ = turn_sign;
        }
        last_turn_s_ = now_s;
        straight_streak_ = 0;
        reset_concave_confirm();
    }

    void record_180_flip(double now_s) noexcept {
        last_flip_s_ = now_s;
        straight_streak_ = 0;
        reset_concave_confirm();
    }

    // 仅在连续 >=2 帧直道对齐（<=20°）且距上次转镜 >=1.8s 时才清零反向锁，杜绝单帧噪声提前解锁引发正反震荡。
    bool observe_straight_aligned(double now_s, double abs_heading_err_deg) noexcept {
        if (abs_heading_err_deg <= 20.0) {
            reset_concave_confirm();
            ++straight_streak_;
            if (straight_streak_ >= kStraightResetStreak && (now_s - last_turn_s_) >= kStraightResetMinAgeS) {
                last_sign_ = 0;
                return true;
            }
            return false;
        }
        straight_streak_ = 0;
        return false;
    }

    void reset_all() noexcept {
        recent_turns_.clear();
        last_sign_ = 0;
        last_turn_s_ = -1e9;
        last_flip_s_ = -1e9;
        straight_streak_ = 0;
        reset_concave_confirm();
    }

    int last_sign() const noexcept { return last_sign_; }
    std::size_t recent_count(double now_s) noexcept {
        prune(now_s);
        return recent_turns_.size();
    }

private:
    std::deque<std::pair<double, int>> recent_turns_;
    int last_sign_ = 0;
    double last_turn_s_ = -1e9;
    double last_flip_s_ = -1e9;
    int straight_streak_ = 0;
    int concave_confirm_streak_ = 0;
    int last_concave_sign_ = 0;
    double last_concave_seen_s_ = -1e9;
};

// Run 24 Walk-5：保水侧 180° 翻转双帧滞回 + 2.5s 冷却守卫，彻底消除拐角水体双侧对称噪声引发的连环原地翻折振荡。
class PondWaterSideFlipGuard {
public:
    static constexpr int kConfirmStreak = 2;
    static constexpr double kFlipCooldownS = 2.5;

    [[nodiscard]] bool observe(double now_s, bool raw_flipped) noexcept {
        if (!raw_flipped) {
            wrong_side_streak_ = 0;
            return false;
        }
        if (last_flip_s_ > -1e8 && (now_s - last_flip_s_) < kFlipCooldownS) {
            wrong_side_streak_ = 0;
            return false;
        }
        ++wrong_side_streak_;
        if (wrong_side_streak_ >= kConfirmStreak) {
            wrong_side_streak_ = 0;
            last_flip_s_ = now_s;
            return true;
        }
        return false;
    }

    void reset_streak() noexcept { wrong_side_streak_ = 0; }
    void reset_all() noexcept {
        wrong_side_streak_ = 0;
        last_flip_s_ = -1e9;
    }

    int streak() const noexcept { return wrong_side_streak_; }
    bool in_cooldown(double now_s) const noexcept {
        return last_flip_s_ > -1e8 && (now_s - last_flip_s_) < kFlipCooldownS;
    }

private:
    int wrong_side_streak_ = 0;
    double last_flip_s_ = -1e9;
};

// 单拐角转镜硬上限判定（Shift Left 纯函数，守住「允许最多 2 拍完成急弯，拦截第 3 拍」不变量）：
// 当本弯已完成 2 拍转镜或已累计实转 >= 135°（含顶点 90° 并入累计）时，立即拦截第 3 拍并正前迈步脱角。
[[nodiscard]] inline bool should_block_pond_corner_turn_burst(
    int burst_steps,
    double burst_deg,
    double /*cand_turn_deg*/) noexcept {
    return burst_steps >= 2 || burst_deg >= 135.0;
}

}  // namespace petit
