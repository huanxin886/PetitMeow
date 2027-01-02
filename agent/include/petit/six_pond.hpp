#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/types.hpp"

namespace petit {

namespace six_pond {

// ============================================================================
// 1. 静态站点路由与核心常量（双排六池顺时针拓扑）
// ============================================================================

inline constexpr int kRefWidth = 1280;
inline constexpr int kRefHeight = 720;
inline constexpr int kStationCount = 4;
inline constexpr int kMaxCatchesPerPond = 2;
inline constexpr int kMaxCatchesPerSide = 4;
inline constexpr int kMaxStalledRetriesDefault = 5;
inline constexpr double kEfficiencyPeriodS = 1800.0;

// 移动端 720p 默认水平转镜比例（px720 / deg，对应 VirtualJoystick::kCameraBaseDegPerPx720 = 0.215 deg/px720）。
inline constexpr double kDefaultMobilePpd = 1.0 / 0.215;
inline constexpr double kMinValidPpd = 1.5;
inline constexpr double kMaxValidPpd = 60.0;

struct SixPondStation {
    std::string_view name;
    std::string_view heading_zh;
    std::array<std::string_view, 2> ponds{};
    int pond_count = 1;

    constexpr bool is_double() const noexcept { return pond_count == 2; }
    constexpr bool has_pond(std::string_view pond) const noexcept {
        for (int i = 0; i < pond_count; ++i) {
            if (ponds[static_cast<std::size_t>(i)] == pond) {
                return true;
            }
        }
        return false;
    }
};

// 顺时针矩形路线：a1(A3,A2 西) -> a2(A1 北) -> b1(B3,B2 东) -> b2(B1 南)。
inline constexpr std::array<SixPondStation, kStationCount> kSixPondRoute = {{
    {"a1", "西", {"A3", "A2"}, 2},
    {"a2", "北", {"A1", ""}, 1},
    {"b1", "东", {"B3", "B2"}, 2},
    {"b2", "南", {"B1", ""}, 1},
}};

inline constexpr const SixPondStation& station_at(int index) noexcept {
    const int mod = ((index % kStationCount) + kStationCount) % kStationCount;
    return kSixPondRoute[static_cast<std::size_t>(mod)];
}

// 池号侧向标识：3 号池在左(-1)，2 号池在右(+1)，1 号池居中(0)。非法池名返回 std::nullopt。
inline std::optional<int> target_side_for_pond(std::string_view pond_id) noexcept {
    if (pond_id.size() < 2) {
        return std::nullopt;
    }
    switch (pond_id[1]) {
    case '3': return -1;
    case '2': return 1;
    case '1': return 0;
    default: return std::nullopt;
    }
}

inline int pool_number_from_pond(std::string_view pond_id) noexcept {
    if (pond_id.size() < 2) {
        return 0;
    }
    const char c = pond_id[1];
    return (c >= '1' && c <= '3') ? (c - '0') : 0;
}

// ============================================================================
// 1.5 显式两级物理状态机（宏观行次/过道类型 + 站内左/右池微位状态）
// ============================================================================

enum class SixPondRowSide : std::uint8_t {
    RowA = 0, // a1 / a2（西/北排）
    RowB = 1, // b1 / b2（东/南排）
};

enum class SixPondLegKind : std::uint8_t {
    AtStation = 0,
    CorridorLong = 1, // a2->b1 或 b2->a1（中间粉红地毯长过道：左池石坎、右粉红地毯）
    EdgeShort = 2,    // a1->a2 或 b1->b2（贴单池短边）
};

enum class SixPondPondSideState : std::uint8_t {
    Center = 0,      // 刚到站居中位（yaw=0°）
    LeftPool = 1,    // 已面向双池左侧 3 号池（A3/B3, bias=0°）
    RightPool = 2,   // 已面向双池右侧 2 号池（A2/B2, bias=0°）
    RightPool37 = 3, // 已偏镜 +37° 面向双池右侧 2 号池（A2/B2）
    SinglePool = 4,  // 已面向单池（A1/B1）
    LeftPool37 = 5,  // 已偏镜 -37° 面向双池左侧 3 号池（A3/B3）
};

struct SixPondPhysicalState {
    SixPondRowSide row_side = SixPondRowSide::RowA;
    SixPondLegKind leg_kind = SixPondLegKind::AtStation;
    SixPondPondSideState pond_side = SixPondPondSideState::Center;
    double last_target_x_720 = 640.0;
};

// ============================================================================
// 2.5 六池专属甩狙 2.0（3 通道镜头平移抵消在线增益 + 2 次判定直达鱼影）
// ============================================================================

// 六池五个独立透视/高差平面场景（全内存会话态，零磁盘标定文件）。
enum class SixPondFlickScene : std::uint8_t {
    Left = 0,     // 抬高左池 A3/B3 (0°)
    Right0 = 1,   // 右池 A2/B2 (0°)
    Right37 = 2,  // 右池 A2/B2 (+37° 偏镜)
    Single = 3,   // 单池 A1/B1 (0°)
    Left37 = 4,   // 抬高左池 A3/B3 (-37° 偏镜)
};

// 将 (pond_side, yaw_bias_deg) 映射至五类独立透视场景。
[[nodiscard]] inline constexpr SixPondFlickScene resolve_six_pond_flick_scene(
    std::optional<int> pond_side,
    double yaw_bias_deg) noexcept {
    if (pond_side.has_value() && *pond_side < 0) {
        return (yaw_bias_deg < -5.0) ? SixPondFlickScene::Left37 : SixPondFlickScene::Left;
    }
    if (pond_side.has_value() && *pond_side > 0) {
        return (yaw_bias_deg > 5.0) ? SixPondFlickScene::Right37 : SixPondFlickScene::Right0;
    }
    return SixPondFlickScene::Single;
}

// 3 通道相对闭合增益（水平 kx / 向上抛 ky_up / 向下抛 ky_dn）：
// 采用相对误差闭合量 Δ((fish - reticle)) / Δstick 自动抵消游戏镜头上移与 3/4 俯视纵向压缩。
struct SixPondFlickGain {
    double kx = 0.88;
    double ky_up = 0.54;
    double ky_dn = 0.80;
    int samples_x = 0;
    int samples_y_up = 0;
    int samples_y_dn = 0;

    [[nodiscard]] bool calibrated_x() const noexcept { return samples_x >= 2; }
    [[nodiscard]] bool calibrated_y(double ey_720) const noexcept {
        return (ey_720 < 0.0) ? (samples_y_up >= 2) : (samples_y_dn >= 2);
    }
    [[nodiscard]] double ky_for_error(double ey_720) const noexcept {
        return (ey_720 < 0.0) ? ky_up : ky_dn;
    }
};

// 纯内存分场景 3 通道滑动中位数增益库（零落盘、按设备 DPI 归一化先验冷启动、离群值 >2.2x 自动过滤、硬底护栏防 0.46 毒化）。
class SixPondFlickGainStore {
public:
    static constexpr std::size_t kWindow = 7;
    static constexpr double kMinKxBase = 0.95;
    static constexpr double kMinKyUpBase = 0.65;
    static constexpr double kMinKyDnBase = 0.45;
    static constexpr double kMaxGain = 3.00;

    [[nodiscard]] static SixPondFlickGain default_gain(SixPondFlickScene scene,
                                                       double dpi_ratio = 1.0) noexcept {
        const double r = std::isfinite(dpi_ratio) ? std::clamp(dpi_ratio, 0.55, 2.20) : 1.0;
        SixPondFlickGain g{};
        switch (scene) {
        case SixPondFlickScene::Left:
            g.kx = 1.65 * r;
            g.ky_up = 1.02 * r;
            g.ky_dn = 1.05 * r;
            break;
        case SixPondFlickScene::Left37:
            g.kx = 1.45 * r;
            g.ky_up = 0.92 * r;
            g.ky_dn = 1.02 * r;
            break;
        case SixPondFlickScene::Right0:
            g.kx = 1.25 * r;
            g.ky_up = 0.85 * r;
            g.ky_dn = 0.98 * r;
            break;
        case SixPondFlickScene::Right37:
            g.kx = 1.35 * r;
            g.ky_up = 0.82 * r;
            g.ky_dn = 1.05 * r;
            break;
        case SixPondFlickScene::Single:
        default:
            g.kx = 1.35 * r;
            g.ky_up = 0.88 * r;
            g.ky_dn = 0.98 * r;
            break;
        }
        g.kx = std::clamp(g.kx, kMinKxBase * r, kMaxGain);
        g.ky_up = std::clamp(g.ky_up, kMinKyUpBase * r, kMaxGain);
        g.ky_dn = std::clamp(g.ky_dn, kMinKyDnBase * r, kMaxGain);
        return g;
    }

    [[nodiscard]] SixPondFlickGain get(SixPondFlickScene scene, double dpi_ratio = 1.0) const noexcept {
        const double r = std::isfinite(dpi_ratio) ? std::clamp(dpi_ratio, 0.55, 2.20) : 1.0;
        SixPondFlickGain out = default_gain(scene, r);
        const Entry& e = entries_[static_cast<std::size_t>(scene)];
        out.samples_x = static_cast<int>(e.xs.size());
        out.samples_y_up = static_cast<int>(e.ys_up.size());
        out.samples_y_dn = static_cast<int>(e.ys_dn.size());
        auto blend_or_median = [](const std::deque<double>& dq, double prior, double lo) noexcept {
            if (dq.empty()) return prior;
            const double val = (dq.size() == 1) ? (0.5 * dq.front() + 0.5 * prior) : median_of(dq, prior);
            return std::clamp(val, lo, kMaxGain);
        };
        out.kx = blend_or_median(e.xs, out.kx, kMinKxBase * r);
        out.ky_up = blend_or_median(e.ys_up, out.ky_up, kMinKyUpBase * r);
        out.ky_dn = blend_or_median(e.ys_dn, out.ky_dn, kMinKyDnBase * r);
        return out;
    }

    bool observe_x(SixPondFlickScene scene, double raw_kx, double dpi_ratio = 1.0) {
        const double r = std::isfinite(dpi_ratio) ? std::clamp(dpi_ratio, 0.55, 2.20) : 1.0;
        Entry& e = entries_[static_cast<std::size_t>(scene)];
        return push_filtered(e.xs, e.rejects_x, raw_kx, kMinKxBase * r);
    }

    bool observe_y(SixPondFlickScene scene, double dsy_720, double raw_ky, double dpi_ratio = 1.0) {
        const double r = std::isfinite(dpi_ratio) ? std::clamp(dpi_ratio, 0.55, 2.20) : 1.0;
        Entry& e = entries_[static_cast<std::size_t>(scene)];
        if (dsy_720 < 0.0) {
            return push_filtered(e.ys_up, e.rejects_y_up, raw_ky, kMinKyUpBase * r);
        }
        return push_filtered(e.ys_dn, e.rejects_y_dn, raw_ky, kMinKyDnBase * r);
    }

    void reset() {
        for (auto& e : entries_) {
            e = Entry{};
        }
    }

private:
    struct Entry {
        std::deque<double> xs;
        std::deque<double> ys_up;
        std::deque<double> ys_dn;
        int rejects_x = 0;
        int rejects_y_up = 0;
        int rejects_y_dn = 0;
    };

    static double median_of(const std::deque<double>& dq, double fallback) noexcept {
        if (dq.empty()) return fallback;
        std::array<double, kWindow> tmp{};
        const std::size_t n = std::min(dq.size(), kWindow);
        for (std::size_t i = 0; i < n; ++i) tmp[i] = dq[i];
        for (std::size_t i = 1; i < n; ++i) {
            const double key = tmp[i];
            std::size_t j = i;
            while (j > 0 && tmp[j - 1] > key) {
                tmp[j] = tmp[j - 1];
                --j;
            }
            tmp[j] = key;
        }
        return (n % 2 == 1) ? tmp[n / 2] : 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
    }

    static bool push_filtered(std::deque<double>& dq, int& rejects, double val, double min_gain) {
        if (!std::isfinite(val) || val < min_gain || val > kMaxGain) {
            return false;
        }
        if (dq.size() >= 2) {
            const double med = median_of(dq, val);
            const double ratio = (val > med) ? (val / std::max(1e-6, med)) : (med / std::max(1e-6, val));
            if (ratio > 2.2) {
                if (++rejects < 3) {
                    return false;
                }
                dq.clear();
            }
        }
        rejects = 0;
        if (dq.size() >= kWindow) dq.pop_front();
        dq.push_back(val);
        return true;
    }

    std::array<Entry, 5> entries_{};
};

// 六池甩狙 2.0 单步矢量输出（射线保向圆盘裁剪，避免原点缩放偏航）。
struct SixPondFlickStep {
    double next_sx = 0.0;
    double next_sy = 0.0;
    double delta_sx = 0.0;
    double delta_sy = 0.0;
    bool boundary_clipped = false;
};

[[nodiscard]] inline SixPondFlickStep compute_six_pond_flick_step(double cur_sx,
                                                                  double cur_sy,
                                                                  double ex_720,
                                                                  double ey_720,
                                                                  const SixPondFlickGain& gain,
                                                                  int step_idx,
                                                                  double max_r_720 = 420.0) noexcept {
    SixPondFlickStep out{};
    const double sx = std::isfinite(cur_sx) ? cur_sx : 0.0;
    const double sy = std::isfinite(cur_sy) ? cur_sy : 0.0;
    const double ex = std::isfinite(ex_720) ? ex_720 : 0.0;
    const double ey = std::isfinite(ey_720) ? ey_720 : 0.0;
    const double kx = std::clamp(std::isfinite(gain.kx) ? gain.kx : 0.88, 0.30, SixPondFlickGainStore::kMaxGain);
    const double ky = std::clamp(
        std::isfinite(gain.ky_for_error(ey)) ? gain.ky_for_error(ey) : 0.60, 0.30, SixPondFlickGainStore::kMaxGain);

    double scale_x = 0.86;
    double scale_y = 0.86;
    if (step_idx <= 0) {
        scale_x = gain.calibrated_x() ? 0.92 : 0.86;
        scale_y = gain.calibrated_y(ey) ? 0.92 : 0.86;
    } else if (step_idx == 1) {
        scale_x = 0.88;
        scale_y = 0.88;
    } else {
        scale_x = 0.74;
        scale_y = 0.74;
    }

    double vx = (ex * scale_x) / kx;
    double vy = (ey * scale_y) / ky;
    // 单次甩指物理安全上限（首甩 240px / 精修 180px）：杜绝 400px+ 瞬跳触发 Unity 丢帧或转镜。
    const double step_cap = (step_idx <= 0) ? 240.0 : 180.0;
    const double step_len = std::hypot(vx, vy);
    if (step_len > step_cap && step_len > 1e-9) {
        const double ratio = step_cap / step_len;
        vx *= ratio;
        vy *= ratio;
    }

    const double safe_max_r = (std::isfinite(max_r_720) && max_r_720 > 20.0) ? max_r_720 : 420.0;
    const double qx = sx + vx;
    const double qy = sy + vy;
    const double q_len = std::hypot(qx, qy);
    if (q_len <= safe_max_r) {
        out.next_sx = qx;
        out.next_sy = qy;
        out.delta_sx = vx;
        out.delta_sy = vy;
        out.boundary_clipped = false;
        return out;
    }

    out.boundary_clipped = true;
    const double a = vx * vx + vy * vy;
    const double b = sx * vx + sy * vy;
    const double c = sx * sx + sy * sy - safe_max_r * safe_max_r;
    const double p_len = std::hypot(sx, sy);
    if (p_len < safe_max_r && a > 1e-9) {
        const double disc = std::max(0.0, b * b - a * c);
        const double t = std::clamp((-b + std::sqrt(disc)) / a, 0.0, 1.0);
        out.next_sx = sx + t * vx;
        out.next_sy = sy + t * vy;
    } else {
        const double k = safe_max_r / std::max(1e-9, q_len);
        out.next_sx = qx * k;
        out.next_sy = qy * k;
    }
    out.delta_sx = out.next_sx - sx;
    out.delta_sy = out.next_sy - sy;
    return out;
}

inline SixPondRowSide row_side_for_station(const SixPondStation& st) noexcept {
    return (!st.name.empty() && st.name[0] == 'b') ? SixPondRowSide::RowB : SixPondRowSide::RowA;
}

inline SixPondLegKind classify_leg_kind(const SixPondStation& /*from*/, const SixPondStation& dest) noexcept {
    return dest.is_double() ? SixPondLegKind::CorridorLong : SixPondLegKind::EdgeShort;
}

// 顺时针过道脱困推杆角：中间长过道（CorridorLong）左侧恒为蓝池石坎、右侧恒为开阔粉红地毯，
// 一律向右前方 (-0.10π) 撤上粉毯主道（严禁旧版 +0.22π 右后倒退顶坎）。
inline double corridor_escape_stick_rad(SixPondLegKind leg_kind, bool jammed_on_left_curb) noexcept {
    constexpr double kPiLocal = 3.14159265358979323846;
    if (leg_kind == SixPondLegKind::CorridorLong) {
        return -0.10 * kPiLocal;
    }
    return jammed_on_left_curb ? (-0.08 * kPiLocal) : (0.90 * kPiLocal);
}

// 基于站内池侧微位状态的免冗余微转判据：
// - LeftPool (A3/B3) 同池续钓零微转（角色已正对左池，消除冗余踏步与推近石坎）；
// - RightPool (0°) 容差 0.35 rad (~20°)；RightPool37 (+37°) 容差 0.28 rad (~16°，防 206px 跨池拖红)；
// - SinglePool (A1/B1) 同半区零微转，仅西/东大跨距换向时补转；强重试永不跳过。
inline bool should_skip_same_pond_pivot(SixPondPondSideState cur_state,
                                        std::string_view pond_id,
                                        double yaw_bias_deg,
                                        bool force_strong,
                                        double desired_ang,
                                        double last_pivot_ang,
                                        double target_x_720,
                                        double last_target_x_720) noexcept {
    if (force_strong || cur_state == SixPondPondSideState::Center) {
        return false;
    }
    const auto side = target_side_for_pond(pond_id);
    if (!side.has_value()) {
        return false;
    }
    if (*side < 0) {
        if (yaw_bias_deg < -5.0) {
            return cur_state == SixPondPondSideState::LeftPool37 &&
                   std::abs(desired_ang - last_pivot_ang) <= 0.40;
        }
        return cur_state == SixPondPondSideState::LeftPool;
    }
    if (*side > 0) {
        if (yaw_bias_deg > 5.0) {
            return cur_state == SixPondPondSideState::RightPool37 &&
                   std::abs(desired_ang - last_pivot_ang) <= 0.28;
        }
        return cur_state == SixPondPondSideState::RightPool &&
               std::abs(desired_ang - last_pivot_ang) <= 0.35;
    }
    if (cur_state != SixPondPondSideState::SinglePool) {
        return false;
    }
    const bool prev_east = (last_target_x_720 >= 460.0);
    const bool cur_east = (target_x_720 >= 460.0);
    if (prev_east != cur_east) {
        return false;
    }
    return std::abs(desired_ang - last_pivot_ang) <= 0.36;
}

// 镜头回正震荡检测：识别过道石坎边正负大跳变（如 -8° <-> +27°），连续 2 次即触发熔断。
inline bool detect_turn_oscillation_flip(double remaining,
                                         double delta,
                                         double& io_prev_rem_sign,
                                         int& io_flip_count) noexcept {
    const double next_rem = remaining - delta;
    const double cur_sign = (remaining > 1.0) ? 1.0 : ((remaining < -1.0) ? -1.0 : 0.0);
    const double nxt_sign = (next_rem > 1.0) ? 1.0 : ((next_rem < -1.0) ? -1.0 : 0.0);
    if (std::abs(delta) >= 18.0 && nxt_sign != 0.0) {
        if ((cur_sign != 0.0 && cur_sign != nxt_sign) ||
            (io_prev_rem_sign != 0.0 && io_prev_rem_sign != nxt_sign)) {
            ++io_flip_count;
        }
    }
    if (cur_sign != 0.0) {
        io_prev_rem_sign = cur_sign;
    }
    return io_flip_count >= 2;
}

// ============================================================================
// 2. 配置结构与 JSON 解析（免校准开箱即用，默认启用六池 4.0 特调极速路径）
// ============================================================================

struct SixPondFishingConfig {
    int laps = 0;                             // [0, 9999]，0 = 持续巡回（route_only=true 时强制 1 圈，除非显式传入 laps>0）
    int max_catches = 0;                      // [0, 500]，0 = 不限
    bool custom_stop = false;                 // 兼容本仓通用停止策略字段
    int custom_target_catches = 0;            // [0, 500]
    double custom_max_duration_minutes = 0.0; // [0, 1440]
    bool route_only = false;                  // 仅测试顺时针寻路（不抛竿、不进食）
    bool auto_eat = true;                     // 自动补食
    bool auto_refill_food_bag = false;        // 空槽自动打开背包进入便携餐食包补食
    bool travel_food = true;                  // 换边长跨途中提前检查低体力并安全补食
    bool six_pond_turbo_v4 = true;            // 六池专属 4.0 特调极速抛竿开关（默认开启，零影响其他任务）
    int six_pond_aim_judgements = 2;          // 六池 4.0 特调抛竿有限次干净大步判定次数（2/3/4，0=回退原 4.0 自适应）
    CastStrategy cast_strategy = CastStrategy::V040Adaptive;
    std::string raw_cast_strategy = "v040_adaptive";
    std::string target_quality = "all";       // "all" | "gold_priority" | "gold_only"
    bool fast_aim = true;                     // 允许相邻静止帧水域复用与快速双帧确认
    bool fast_bite = true;                    // 浮漂局部优先咬钩检测
    bool use_onnx = true;
    bool use_knock_audio = true;
    bool gentle_redline = true;
    bool ocr_catch_name = true;
    bool enable_sprint = true;                // 移动触控自动维持奔跑
    double bite_timeout_s = 20.0;             // [8.0, 40.0]
    double reel_timeout_s = 60.0;             // [15.0, 120.0]
    bool no_catch_notify = true;              // 5 分钟无渔获提醒通知开关（默认开启，直通 NoCatchAlertTracker）
    bool auto_accept_visit = false;           // #1853 巡回安全时机自动同意白名单好友的拜访星球申请（默认关闭）
    std::string visit_whitelist;              // #1853 拜访白名单好友昵称（以全角「；」或半角「;」分隔）
    bool auto_claim_footprints = false;
    FootprintsScheduleConfig footprints_schedule{};
    RadiantScreenshotConfig radiant_screenshot{};
    bool six_debug = false;
    int max_stalled_retries = kMaxStalledRetriesDefault; // [1, 20]
    std::int64_t now_epoch_sec_override = 0;             // 仅单测注入，0 使用系统当前时间
    std::string error;

    int effective_laps() const noexcept;
    int effective_max_catches() const noexcept;
    double effective_max_duration_s() const noexcept;

    static SixPondFishingConfig from_json(std::string_view json_text);
};

// ============================================================================
// 3. 全天候零固定色值视觉与几何算子（纯 C++20 零 OpenCV 依赖）
// ============================================================================

struct WaterFractions {
    double left = 0.0;
    double right = 0.0;
};

enum class HeadingSource : std::uint8_t {
    None = 0,
    WaterMask = 1,
    WhiteLine = 2,
    AdaptiveLumaGradient = 3,
};

// 360° 有向水岸法向 + 正交岸线细偏航（零硬编码色值，全天气/全时段通用）。
struct DirectedWaterHeading {
    // 正交细偏航 (-45°, +45°]：正值表示需顺时针右转回正（与旧 yaw 符号约定完全一致）。
    std::optional<double> fine_yaw_deg;
    // 360° 有向水体主方向 (-180°, +180°]：0°=正前方，+90°=正右侧，-90°=正左侧，±180°=身后。
    std::optional<double> water_normal_deg;
    double water_coverage = 0.0; // 水域占全图有效区比例 [0, 1]
    double confidence = 0.0;     // 航向峰值集中度 [0, 1]
    HeadingSource source = HeadingSource::None;
};

// 当前活动池水体在 1280x720 下的稳健包围盒（2%-98% 分位）与水体质心，
// 用于池内归一化坐标 (u, v) SkipZone 与朝真实水心微转（零写死屏幕像素框）。
struct SixPondPoolBox {
    bool valid = false;
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    double cx = 0.0;
    double cy = 0.0;

    [[nodiscard]] std::pair<double, double> to_uv(double x_720, double y_720) const noexcept {
        if (!valid) {
            return {std::clamp(x_720 / static_cast<double>(kRefWidth), 0.0, 1.0),
                    std::clamp(y_720 / static_cast<double>(kRefHeight), 0.0, 1.0)};
        }
        const double w = std::max(40.0, x1 - x0);
        const double h = std::max(40.0, y1 - y0);
        return {std::clamp((x_720 - x0) / w, 0.0, 1.0), std::clamp((y_720 - y0) / h, 0.0, 1.0)};
    }
};

// 方案 A Stage A2：基于实时水体 SDF 包围盒（pool_box）与双池中隔堤谷底（divider_x_720）的视觉闭环岸位规划。
// 取代开环硬编码盲角表，零固定 RGB/HSV 色值，全天气/全时段通用：
// 1) 左池（A3/B3）发现脚位偏于隔堤右侧（feet_x - div_x > 18px）时主动跨过隔堤再起圈，根治跨隔堤红球；
// 2) 右池（A2/B2, 0°）按脚位相对隔堤偏移分流：已在右池前则正北微对正防撞外墙，在左则安全右跨隔堤；
// 3) 任何池强重试优先朝 SDF 深度加权开阔水心 (pool_box.cx, pool_box.cy) 脱困；
// 4) 同池已到位且目标在安全角窗内直接免微转（0ms）。
struct SixPondPivotPlan {
    bool should_pivot = false;
    double angle_rad = -1.5707963267948966;
    double mag = 0.60;
    double dur_s = 0.175;
    double settle_s = 0.036;
    bool has_face_tap = false;
    double face_angle_rad = -1.5707963267948966;
    double face_mag = 0.55;
    double face_dur_s = 0.0;
};

// 左抬高池（A3/B3）远北隔堤凹角物理死区（跨 8 轮 10 败 1 中，抛竿圈无法跨越斜向石隔堤，零色值硬编码）；
// 注：南半区 cy>=290 经 Stage A8a 红十字实景核查确认为真实鱼影，改由 visit_single_pond L 型绕块步进主动钓起（不再屏蔽占槽）。
[[nodiscard]] inline bool is_unreachable_six_pond_left_dead_zone(int pond_side,
                                                                 double yaw_bias_deg,
                                                                 double cx_720,
                                                                 double cy_720) noexcept {
    if (pond_side >= 0 || std::abs(yaw_bias_deg) > 5.0) {
        return false;
    }
    return (cx_720 >= 460.0 && cy_720 <= 135.0);
}

// R31 视觉闭环岸位/隔堤实时余量（基于 water_mask_small 纯几何测量，<0.1ms，零硬编码色值）。
struct SixPondShoreMargins {
    bool valid = false;
    double d_curb_720 = -1.0;    // 脚位 (640,450) 沿入水法线（0°=-90°, +37°=-118°）距首遇水沿像素
    double div_clear_720 = -1.0; // 距左隔堤东缘横向/沿壁安全余量（>=40px 表示已彻底脱角）
};

[[nodiscard]] SixPondShoreMargins measure_six_pond_shore_margins(
    const ImageView& water_mask_small,
    int pond_side,
    double yaw_bias_deg,
    std::optional<double> divider_x_720 = std::nullopt) noexcept;

[[nodiscard]] inline SixPondPivotPlan plan_six_pond_body_pivot(
    SixPondPondSideState cur_state,
    std::string_view pond_id,
    double yaw_bias_deg,
    bool force_strong,
    bool station_pivoted,
    bool pool_changed,
    double last_pivot_ang,
    double last_target_x_720,
    double target_x_720,
    double target_y_720,
    double feet_x_720,
    double feet_y_720,
    const SixPondPoolBox& pool_box,
    std::optional<double> divider_x_720,
    SixPondShoreMargins shore = {}) noexcept {
    constexpr double kPiLocal = 3.14159265358979323846;
    SixPondPivotPlan out{};

    const auto side = target_side_for_pond(pond_id);
    const bool single_pool = (!side.has_value() || *side == 0);
    const bool left_pool = (side == std::optional<int>(-1));
    const bool right_pool = (side == std::optional<int>(1));

    // 强重试时一律瞄准 SDF 深度加权开阔水心（天然远离池壁与隔堤凹角），常规抛竿对准目标鱼影。
    const bool use_open_center = force_strong && pool_box.valid;
    const double aim_x = use_open_center ? pool_box.cx : target_x_720;
    const double aim_y = use_open_center ? pool_box.cy : target_y_720;
    const double dx = aim_x - feet_x_720;
    const double dy = aim_y - feet_y_720;
    if (std::hypot(dx, dy) < 8.0) {
        return out;
    }
    const double raw_ang = std::atan2(dy, dx);
    const double feet_right_of_div =
        (divider_x_720.has_value() && std::abs(yaw_bias_deg) <= 5.0) ? (feet_x_720 - *divider_x_720) : 0.0;

    if (left_pool && yaw_bias_deg < -5.0) {
        // R37：左抬高池（A3/B3）-37° 对称偏镜面水微转——镜头逆时针转 -37° 后左池整体平移至屏幕正中开阔区，
        // 世界甜区角 -139° 映射为屏幕摇杆 -102°（[-0.60π, -0.52π]），仅做原地转正面水轻点，绝不向西踏撞南侧混凝土台。
        if (cur_state != SixPondPondSideState::LeftPool37 || pool_changed || force_strong) {
            out.should_pivot = true;
            out.angle_rad = force_strong
                                ? (-0.56 * kPiLocal)
                                : std::clamp(raw_ang, -0.60 * kPiLocal, -0.52 * kPiLocal);
            out.mag = 0.58;
            out.dur_s = (cur_state == SixPondPondSideState::LeftPool && !force_strong) ? 0.105 : 0.145;
            out.settle_s = 0.034;
            return out;
        }
        if (!station_pivoted) {
            out.should_pivot = true;
            out.angle_rad = std::clamp(raw_ang, -0.60 * kPiLocal, -0.52 * kPiLocal);
            out.mag = 0.56;
            out.dur_s = 0.090;
            out.settle_s = 0.030;
            return out;
        }
        const double desired_ang = std::clamp(raw_ang, -0.62 * kPiLocal, -0.50 * kPiLocal);
        if (std::abs(desired_ang - last_pivot_ang) <= 0.40) {
            return out;
        }
        out.should_pivot = true;
        out.angle_rad = desired_ang;
        out.mag = 0.55;
        out.dur_s = 0.105;
        out.settle_s = 0.030;
        return out;
    }

    if (left_pool) {
        // 方案 A Stage A8f（171 竿全历史 A3/B3 控制变量统计铁证）：
        // - ang ∈ [-140.5°, -138.0°] (dur=175ms) 首竿命中 72.7%（剔除死角 80.0%），仅 10-15% 拒抛；
        // - 偏西至 -143°..-145° + 长按 310..375ms 会斜顶左池南沿混凝土块（div 原地不动），命中率暴跌至 16.7-30%（50-66.7% 拒抛）；
        // - 仅在偏于隔堤右侧 >18px 时以甜区北西角 [-141.3°, -139.0°] 与 195..250ms 跨步到位，其余保持 175ms@0.60，同池续钓 0ms 免转。
        const bool stranded_right_of_div = divider_x_720.has_value() && (feet_right_of_div > 18.0);
        if (!force_strong && !stranded_right_of_div && cur_state == SixPondPondSideState::LeftPool && !pool_changed) {
            return out;
        }
        out.should_pivot = true;
        if (stranded_right_of_div) {
            const double cross_ang = pool_box.valid
                                         ? std::atan2(pool_box.cy - feet_y_720, pool_box.cx - feet_x_720)
                                         : raw_ang;
            out.angle_rad = std::clamp(cross_ang, -0.785 * kPiLocal, -0.772 * kPiLocal);
            out.mag = 0.65;
            out.dur_s = std::clamp(0.185 + 0.0008 * feet_right_of_div, 0.195, 0.250);
            out.settle_s = 0.040;
        } else {
            out.angle_rad = std::clamp(raw_ang, -0.785 * kPiLocal, -0.772 * kPiLocal);
            out.mag = force_strong ? 0.64 : 0.60;
            out.dur_s = force_strong ? 0.210 : 0.175;
            out.settle_s = force_strong ? 0.040 : 0.032;
        }
        return out;
    }

    if (right_pool && yaw_bias_deg > 5.0) {
        // R26/R39：右池 +37° 三态分流 + 顺步道 L 型微转；
        // R38 视频 02:42–02:47 实锤：+37° 左隔堤位于 -127°、南岸位于 -37°，原 -0.63π (-113.4°) 95ms 离左隔堤仅 13.6° 且时长不足，
        // 导致未转完面朝东岸撞红或转过头面朝左隔堤撞红！二段/钓获后统一改对角平分线 -0.55π (-99°, [-0.58π, -0.50π]) 且加长至 135..145ms。
        if (cur_state != SixPondPondSideState::RightPool37 || pool_changed || force_strong) {
            // R31/R39/R42 视觉闭环与防顶东墙：
            // 1) 脚位已彻底脱隔堤尖角 (>=50px) 且贴水沿 (<=26px) 跳过右滑；
            // 2) R41 视频 01:33 & 02:21.5 实锤：已在 RightPool37 强重试时再按 -45° 右滑 185ms 会把角色死顶进 A2/B2 东角硬墙，
            //    既触发东墙 start_red 又触发游戏防穿墙镜头自动右甩 +53°！已在 RightPool37 强重试禁止继续右滑，直接朝 -0.58π 正对池心！
            if ((!force_strong && shore.valid &&
                 shore.div_clear_720 >= 50.0 &&
                 shore.d_curb_720 >= 0.0 && shore.d_curb_720 <= 26.0) ||
                (force_strong && cur_state == SixPondPondSideState::RightPool37)) {
                out.should_pivot = true;
                out.angle_rad = force_strong ? (-0.58 * kPiLocal) : (-0.55 * kPiLocal);
                out.mag = force_strong ? 0.64 : 0.60;
                out.dur_s = force_strong ? 0.165 : 0.120;
                out.settle_s = 0.036;
                out.has_face_tap = false;
                return out;
            }
            // 态 1：需右跨脱隔堤（首次入池 / 换池），执行顺步道 L 型两段微转（R42: LeftPool->RightPool37 收至 245ms 落南岸中段防顶东角）。
            out.should_pivot = true;
            out.angle_rad = -0.25 * kPiLocal;
            out.mag = 0.72;
            if (cur_state == SixPondPondSideState::LeftPool ||
                cur_state == SixPondPondSideState::LeftPool37) {
                out.dur_s = 0.245;
            } else {
                out.dur_s = 0.215;
            }
            out.has_face_tap = true;
            out.face_angle_rad = force_strong
                                     ? (-0.55 * kPiLocal)
                                     : std::clamp(raw_ang, -0.58 * kPiLocal, -0.50 * kPiLocal);
            out.face_mag = 0.60;
            out.face_dur_s = 0.145;
            out.settle_s = 0.040;
            return out;
        }
        if (!station_pivoted) {
            // 态 2：同池 +37° 刚钓获后防庆祝 180° 背身未转完，原地 135ms@0.60 朝角平分线 [-0.58π, -0.50π] 彻底转正面水并轻贴水沿。
            out.should_pivot = true;
            out.angle_rad = std::clamp(raw_ang, -0.58 * kPiLocal, -0.50 * kPiLocal);
            out.mag = 0.60;
            out.dur_s = 0.135;
            out.settle_s = 0.036;
            out.has_face_tap = false;
            return out;
        }
        // 态 3：同池已对正续钓，角度差 <=0.42 rad 直接 0ms 跳过，否则轻微转正。
        const double desired_ang = std::clamp(raw_ang, -0.58 * kPiLocal, -0.50 * kPiLocal);
        if (std::abs(desired_ang - last_pivot_ang) <= 0.42) {
            return out;
        }
        out.should_pivot = true;
        out.angle_rad = desired_ang;
        out.mag = 0.58;
        out.dur_s = 0.115;
        out.settle_s = 0.032;
        out.has_face_tap = false;
        return out;
    }

    if (right_pool) {
        // R37 闭环隔堤分流（恢复 R8/GX-1 A2 18/18=100% 稳态包络，彻底移除把角色顶入 curb=12px 连触 start_red 的 step_up_to_curb）：
        // - 脚位已在隔堤右侧 (>=20px)：常规保持 [-0.46π, -0.34π]@0.56/135ms（已到位 <=0.48 rad 直接 0ms 免转）；
        //   若强重试时视觉实测已贴近南岸/隔堤角 (d_curb <= 24px)，改沿步道偏东北 [-0.36π, -0.28π] 脱角，严禁继续正北撞坎；
        // - 脚位仍在隔堤左侧或骑线 (<20px)：按偏移量跨过隔堤进入右池开阔正前。
        const bool already_right_of_div = divider_x_720.has_value() && (feet_right_of_div >= 20.0);
        const bool jammed_near_curb =
            already_right_of_div && force_strong && shore.valid &&
            (shore.d_curb_720 >= 0.0 && shore.d_curb_720 <= 24.0);
        const bool cross_right_unbiased = (!station_pivoted || pool_changed || force_strong);
        double lo_ang = cross_right_unbiased ? (-0.34 * kPiLocal) : (-0.42 * kPiLocal);
        double hi_ang = cross_right_unbiased ? (-0.25 * kPiLocal) : (-0.22 * kPiLocal);
        if (already_right_of_div) {
            if (jammed_near_curb) {
                lo_ang = -0.36 * kPiLocal;
                hi_ang = -0.28 * kPiLocal;
            } else if (force_strong) {
                lo_ang = -0.46 * kPiLocal;
                hi_ang = -0.36 * kPiLocal;
            } else {
                lo_ang = -0.46 * kPiLocal;
                hi_ang = -0.34 * kPiLocal;
            }
        }
        const double ref_ang = (already_right_of_div && pool_box.valid)
                                   ? std::atan2(pool_box.cy - feet_y_720, pool_box.cx - feet_x_720)
                                   : raw_ang;
        const double desired_ang = std::clamp(ref_ang, lo_ang, hi_ang);
        const bool safe_div_side = !divider_x_720.has_value() || (feet_right_of_div >= -5.0);
        if (!force_strong && cur_state == SixPondPondSideState::RightPool && safe_div_side &&
            std::abs(desired_ang - last_pivot_ang) <= 0.48) {
            return out;
        }
        out.should_pivot = true;
        out.angle_rad = desired_ang;
        if (already_right_of_div) {
            if (jammed_near_curb) {
                out.mag = 0.60;
                out.dur_s = 0.155;
            } else if (force_strong) {
                out.mag = 0.60;
                out.dur_s = 0.165;
            } else {
                out.mag = 0.56;
                out.dur_s = 0.135;
            }
            out.settle_s = 0.030;
        } else if (cross_right_unbiased) {
            const double deficit = divider_x_720.has_value() ? std::max(0.0, 20.0 - feet_right_of_div) : 0.0;
            out.mag = 0.62;
            out.dur_s = std::clamp(0.175 + 0.0010 * deficit, 0.175, 0.230);
            out.settle_s = 0.038;
        } else {
            out.mag = 0.58;
            out.dur_s = 0.155;
            out.settle_s = 0.032;
        }
        return out;
    }

    // 单池（A1/B1）：R39/R42（R41 视频 00:50 & 03:14 B1 实锤）：-136.8° (-0.76π) 仍沿东岸贴墙触发 start_red，
    // 而 -148°..-151° (-0.83π) 100% 池心出白圈！常规与强重试统一收口上限至 <= -0.83π (-149.4°)，首抛即直面池心。
    const bool single_east_fish = single_pool && target_x_720 >= 460.0;
    const double lo_ang = force_strong ? (-0.90 * kPiLocal) : (-0.88 * kPiLocal);
    const double hi_ang = -0.83 * kPiLocal;
    const double desired_ang = std::clamp(raw_ang, lo_ang, hi_ang);
    const bool prev_east = (last_target_x_720 >= 460.0);
    if (!force_strong && cur_state == SixPondPondSideState::SinglePool &&
        (prev_east == single_east_fish) && std::abs(desired_ang - last_pivot_ang) <= 0.48) {
        return out;
    }
    const bool single_far_left = single_pool && target_x_720 < 285.0;
    out.should_pivot = true;
    out.angle_rad = desired_ang;
    out.mag = 0.62;
    out.dur_s = force_strong ? 0.165 : (single_far_left ? 0.135 : 0.185);
    out.settle_s = 0.042;
    return out;
}

// 320x180 水体掩膜欧氏近似距离场（EDT/SDF，单帧 CPU <0.4ms，取代 720p 像素边界硬编码）。
struct SixPondWaterSdf {
    static constexpr int kW = 320;
    static constexpr int kH = 180;
    // 水面内 > 0（到最近非水边界的 320x180 像素距离），非水或越界 = 0。
    std::vector<float> dist_small;

    [[nodiscard]] bool valid() const noexcept {
        return dist_small.size() == static_cast<std::size_t>(kW * kH);
    }

    // 查询 1280x720 坐标 (x_720, y_720) 到最近池壁/隔堤/非水边界的距离（单位：720p 像素，水面外返回 0）。
    [[nodiscard]] double dist_720(double x_720, double y_720) const noexcept;

    // 检索双池正视状态下左右两大水域之间的干隔堤谷底横坐标 x_720（未找到清晰低谷返回 nullopt）。
    [[nodiscard]] std::optional<double> find_double_divider_x_720() const noexcept;

    // 测量巡航期左侧池岸边缘 x_720（y_720 ∈ [180, 320] 中位数，用于横向水沿连续比例伺服）。
    [[nodiscard]] std::optional<double> measure_left_bank_edge_x_720() const noexcept;

    // 提取指定池（pond_side ∈ {-1, 0, +1}）实时水体稳健包围盒与几何水心（720p 坐标）。
    [[nodiscard]] SixPondPoolBox compute_pool_water_box_720(
        int pond_side,
        double yaw_bias_deg,
        std::optional<double> divider_x_720 = std::nullopt) const noexcept;

    // 依据实时水掩膜定位最近干燥撤竿目标点（优先朝角色脚下干步道，避开底部与右侧摇杆限幅）。
    [[nodiscard]] std::optional<Point> find_nearest_dry_cancel_target_720(
        Point origin_720,
        Point feet_720,
        int min_dry_margin_720 = 16) const noexcept;

    // 贴岸/贴隔堤目标（dist_720 < min_clearance_720）沿水体 SDF 正梯度向池心开阔水域微移，
    // 严格控制在鱼影咬钩半径内（<= max_shift_720）并避免抛竿圈拖上池沿或隔堤变红（全天候纯几何无色值）。
    [[nodiscard]] std::pair<double, double> nudge_point_inward_720(
        double x_720,
        double y_720,
        double min_clearance_720 = 26.0,
        double max_shift_720 = 18.0) const noexcept;
};

struct PolarSignature {
    static constexpr int kRings = 31; // r = 160..460 step 10
    static constexpr int kAngles = 360;
    // 布局：[ring][angle][3]，按环自归一化 (v - mean) / max(std, 4.0) 裁剪至 [-2.2, 2.2]。
    std::vector<float> data;
    double norm = 0.0;

    bool valid() const noexcept {
        return data.size() == static_cast<std::size_t>(kRings * kAngles * 3) && norm > 1e-6;
    }
};

struct PolarShiftResult {
    int delta_deg = 0; // [-180, 179]
    double quality = 0.0;
};

// 画面 16:9 比例校验（允许 1px 舍入如 1366x768）。
[[nodiscard]] bool is_supported_aspect(int width, int height) noexcept;

// 将任意 16:9 画面统一归一至 1280x720（若已是 1280x720 则零缩放直通）。
[[nodiscard]] Image normalize_frame_to_720(const ImageView& frame_bgr);

// 池区直线俯视边界归属判断（严禁跨池分界或越过后岸）。
[[nodiscard]] bool fish_belongs_to_pond(std::string_view pond_id, double cx_720, double cy_720) noexcept;

// 结合站内右侧池顺时针预偏角（yaw_bias_deg > 5°）的精确斜视多边形边界归属判断。
[[nodiscard]] bool fish_belongs_to_pond_with_bias(std::string_view pond_id,
                                                  double cx_720,
                                                  double cy_720,
                                                  double yaw_bias_deg) noexcept;

// 支持 1280x720 或 320x180 水域掩膜计算当前站位左右池水体覆盖率。
[[nodiscard]] WaterFractions compute_station_water_fractions(const ImageView& water_mask,
                                                             const SixPondStation& station) noexcept;
[[nodiscard]] bool is_valid_station_water(const SixPondStation& station, WaterFractions f) noexcept;

// 实时计算 320x180 水域掩膜欧氏近似距离场（EDT/SDF）。
[[nodiscard]] SixPondWaterSdf compute_water_sdf_small(const ImageView& water_mask) noexcept;

// Phase 1：实时计算 320x180 干地欧氏近似距离场（Dry-SDF，单帧 CPU <0.3ms）：
// 水像素、底部 HUD 区（y >= 0.88 * kH）及画面最外 2px 边界距离为 0，其余干地返回到最近水/底边的 720p 像素距离。
[[nodiscard]] SixPondWaterSdf compute_dry_sdf_small(const ImageView& water_mask_small) noexcept;

struct SixPondDryCancelPlan {
    bool valid = false;
    Point primary_pt{};
    bool has_secondary = false;
    Point secondary_pt{};
    double primary_clearance_720 = 0.0;
};

// 基于 Dry-SDF 规划全局最优/次优干撤摇杆点：在可达摇杆圆内采样 16 方向 × 4 幅度及关键锚点，
// 优先以出圈点 p0_720 为绝对锚点评估 ±20% 增益鲁棒区最小干地余量（>=24px），免疫 out_of_range 饱和失真。
[[nodiscard]] SixPondDryCancelPlan plan_dry_sdf_cancel_targets(
    const SixPondWaterSdf& dry_sdf,
    Point bobber_720,
    double cur_sx_720,
    double cur_sy_720,
    const SixPondFlickGain& live_gain,
    Point cast_pt,
    int drag_x0,
    int drag_y0,
    int drag_x1,
    int drag_y1,
    double s,
    double max_r_720,
    std::optional<Point> p0_720 = std::nullopt) noexcept;

// 基于实时水掩膜拓扑构建防隔堤干岸撤竿掩膜（320x180）：桥接双池间窄干隔堤并屏蔽上半区狭缝，
// 仅保留脚下与外侧宽阔安全干步道供 cancel_cast 一步直拉，杜绝跨隔堤落水空收竿（act_fish=1）。
[[nodiscard]] Image build_six_pond_cancel_mask_small(const ImageView& water_mask_small,
                                                     int pond_side,
                                                     double yaw_bias_deg);

// 全天候零固定色值航向与有向水岸法向估计：
// 优先级 1：inland_seg_v7 water_mask 边线；优先级 2：white_line_mask 边线；优先级 3：自适应分位数灰度梯度。
[[nodiscard]] DirectedWaterHeading estimate_directed_water_heading(
    const ImageView& water_mask,
    const ImageView& white_line_mask = {},
    const ImageView& fallback_bgr_720 = {});

// 便捷航向封装：返回 (-45°, +45°] 正交偏航角（底层完全由 estimate_directed_water_heading 驱动）。
[[nodiscard]] std::optional<double> estimate_six_pond_yaw(const ImageView& frame_bgr,
                                                          const ImageView& water_mask = {},
                                                          const ImageView& white_line_mask = {});

// 基于水体分割掩膜识别当前视野正前方的钓位拓扑类型（0 = 双池，1 = 单池，无有效池水返回 nullopt）。
[[nodiscard]] std::optional<int> classify_visible_water_station(const ImageView& water_mask) noexcept;

// 纯水体掩膜拓扑岸位判定（零像素色值读取，全天气/昼夜/雪地/全皮肤一致）：
// 双池返回隔堤干谷 x_720 ∈ [516, 712]；单池返回下岸沿 y_720 ∈ [370, 485]。
[[nodiscard]] std::optional<int> detect_water_topology_pose(const SixPondStation& station,
                                                            const ImageView& water_mask,
                                                            std::optional<double> yaw_deg,
                                                            bool allow_station_relaxed = false,
                                                            double double_near_front_min = 0.60) noexcept;

// 纯水体与航向的池水有效性校验（零白线角点回退、零色值依赖）。
[[nodiscard]] bool is_pond_water_ok(const SixPondStation& station,
                                    std::string_view pond_id,
                                    WaterFractions coverage,
                                    std::optional<double> yaw_deg = std::nullopt,
                                    bool reel = false) noexcept;

// 自归一化极坐标透视采样与圆周互相关角度估计 + 周期解卷（对线性光照缩放严格不变）。
[[nodiscard]] PolarSignature compute_polar_signature(const ImageView& frame_bgr);
[[nodiscard]] PolarShiftResult estimate_polar_rotation_shift(const PolarSignature& prev,
                                                             const PolarSignature& now);
[[nodiscard]] double unwrap_grid_angle(double before_deg,
                                       double after_deg,
                                       double measured_deg,
                                       double period_deg = 90.0) noexcept;

// 无 HUD 右上区域零均值归一化互相关（ZNCC ∈ [-1, 1]），免疫暗夜低对比与雪花噪点。
[[nodiscard]] double compute_roi_zncc(const ImageView& prev_720, const ImageView& cur_720) noexcept;

// 水域自适应分位数对比度拉伸（按水掩膜内 P5/P95 动态构建单调 LUT，零硬编码夕阳/夜晚色温阈值）；
// 水体对比度正常时返回空 Image 避免多余复制。
[[nodiscard]] Image normalize_six_pond_frame_adaptive(const ImageView& raw_frame,
                                                      const ImageView& water_mask_small);

// 零绝对色值的疾跑光环相对对比度判定（仅限六池内部使用，零跨任务影响）。
[[nodiscard]] bool detect_six_pond_sprinting_relative(const ImageView& frame_bgr,
                                                      const CoordMapper& mapper) noexcept;

// 六池专属最小化 HUD 有效区掩膜（320x180）：仅遮挡真实不透明图标（顶栏、左上任务/图钉小方钮、左下圆形摇杆与右下功能键），
// 保留左侧半透明任务文字下方开阔水面（x∈[150..335], y∈[148..245] 与 x∈[205..335], y∈[90..148]），彻底解决 A1/B1/A3/B3 真鱼被误杀。
[[nodiscard]] Image build_six_pond_hud_valid_mask_small(int w, int h, const CoordMapper* mapper);

// 使用六池专属最小化 HUD 掩膜 + 共享水域门禁将 FishDetBox 列表精滤为 FishShadow（全图与局部裁窗共用，零改动共享鱼塘代码）。
[[nodiscard]] std::vector<FishShadow> filter_six_pond_onnx_fish_boxes(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<FishDetBox>& boxes,
    const ImageView& water_mask_small,
    std::string_view target_quality = "all",
    double min_y_720 = 65.0,
    double max_y_720 = 470.0,
    double water_tol_px_720 = 28.0);

// ============================================================================
// 4. 六池巡回状态机与半小时效率计量器（高内聚可单测）
// ============================================================================

struct SixPondEfficiencySnapshot {
    bool is_final = false;
    double elapsed_s = 0.0;
    int total_casts = 0;
    int total_catches = 0;
    double catches_per_hour = 0.0;
    int recent_30m_catches = 0;
    std::array<int, 3> pool_casts{};
    std::array<int, 3> pool_hits{};
    int recasts = 0;
    int recoveries = 0;
    double recovery_s = 0.0;
    int meal_events = 0;
    int meal_resumes = 0;
};

class SixPondEfficiencyMeter {
public:
    explicit SixPondEfficiencyMeter(double start_s = 0.0) noexcept;

    void reset(double start_s) noexcept;
    void record_cast_result(std::string_view pond_id, int casts, int hits, double now_s);
    void record_meal(int eats_added, bool resumed_directly) noexcept;
    void begin_recovery(double now_s) noexcept;
    void end_recovery(double now_s) noexcept;

    [[nodiscard]] bool should_report(double now_s, bool is_final = false) const noexcept;
    [[nodiscard]] SixPondEfficiencySnapshot take_report(double now_s,
                                                        int total_casts,
                                                        int total_catches,
                                                        bool is_final = false);
    [[nodiscard]] static std::string format_report_cn(const SixPondEfficiencySnapshot& snap);

private:
    double started_s_ = 0.0;
    double next_due_s_ = kEfficiencyPeriodS;
    std::deque<std::pair<double, int>> recent_;
    std::array<int, 3> pool_casts_{};
    std::array<int, 3> pool_hits_{};
    int recasts_ = 0;
    int meals_ = 0;
    int meal_resumes_ = 0;
    int recoveries_ = 0;
    std::optional<double> recovering_since_s_;
    double recovery_total_s_ = 0.0;
};

// 巡回状态机：集中管理当前站点、圈数、每池/每侧上限与失位重试预算。
class SixPondRouteStateMachine {
public:
    explicit SixPondRouteStateMachine(int start_index = 0,
                                      int target_laps = 0,
                                      int max_catches = 0,
                                      int max_stalled_retries = kMaxStalledRetriesDefault) noexcept;

    void reset(int start_index = 0) noexcept;
    void set_start_index(int start_index) noexcept;
    void set_catch_caps(int per_pond, int per_side) noexcept;
    [[nodiscard]] int max_catches_per_pond() const noexcept { return max_catches_per_pond_; }
    [[nodiscard]] int max_catches_per_side() const noexcept { return max_catches_per_side_; }
    [[nodiscard]] int start_index() const noexcept { return start_index_; }
    [[nodiscard]] int leg() const noexcept { return leg_; }
    [[nodiscard]] int completed_laps() const noexcept { return leg_ / kStationCount; }
    [[nodiscard]] const SixPondStation& current_station() const noexcept {
        return station_at(start_index_ + leg_);
    }
    [[nodiscard]] const SixPondStation& next_station() const noexcept {
        return station_at(start_index_ + leg_ + 1);
    }

    void begin_visit(std::string_view pond_id, int current_total_catches);
    [[nodiscard]] std::optional<std::string_view> limit_reason(int current_total_catches,
                                                               int pending = 0) const noexcept;
    [[nodiscard]] int remaining_room(int current_total_catches,
                                     std::string_view query_pond = {}) const noexcept;

    bool advance_leg() noexcept;
    [[nodiscard]] bool reached_lap_limit() const noexcept;
    [[nodiscard]] bool reached_catch_limit(int total_catches) const noexcept;

    [[nodiscard]] bool record_recovery_failure(int total_catches) noexcept;
    [[nodiscard]] int stalled_failures() const noexcept { return stalled_failures_; }
    [[nodiscard]] double recovery_backoff_s() const noexcept;

    [[nodiscard]] std::string_view active_pond() const noexcept { return visit_pond_; }
    [[nodiscard]] int active_visit_leg() const noexcept { return visit_leg_; }

private:
    int start_index_ = 0;
    int leg_ = 0;
    int target_laps_ = 0;
    int max_catches_ = 0;
    int max_stalled_retries_ = kMaxStalledRetriesDefault;
    int max_catches_per_pond_ = kMaxCatchesPerPond;
    int max_catches_per_side_ = kMaxCatchesPerSide;

    char side_char_ = '\0';
    int side_leg_anchor_ = -1;
    int side_start_catches_ = 0;
    std::string visit_pond_;
    int visit_leg_ = -1;
    int visit_start_catches_ = 0;

    std::pair<int, int> last_progress_{-1, -1};
    int stalled_failures_ = 0;
};

// ============================================================================
// 5. 顶层任务结果与入口（PetitSixPondFishing）
// ============================================================================

struct SixPondFishingResult {
    bool ok = true;
    bool stopped_by_user = false;
    bool completed_target = false;
    bool network_fatal = false;
    int laps_completed = 0;
    int legs_completed = 0;
    int casts_attempted = 0;
    int total_catches = 0;
    int new_catches = 0;
    int radiant_catches = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int escaped = 0;
    int red_events = 0;
    int eat_attempts = 0;
    int travel_eat_attempts = 0;
    int recoveries = 0;
    int footprints_claimed = 0;
    std::map<std::string, int> harvest_counts;
    std::string error_code;
    std::string message;
    std::string summary;
};

SixPondFishingResult run_six_pond_fishing(TaskContext& ctx, const SixPondFishingConfig& cfg);

std::string format_six_pond_fishing_summary_cn(const SixPondFishingResult& r);

// UTC+8 每日 06:00 跨日键（用于巡回中检测每日刷新弹窗窗口）。
[[nodiscard]] std::int64_t server_day_key_utc8_06(std::int64_t epoch_sec) noexcept;

} // namespace six_pond

// 向 petit 根命名空间导出顶层任务入口与配置，便于 maa_agent_actions.cpp 统一调用。
using six_pond::SixPondFishingConfig;
using six_pond::SixPondFishingResult;
using six_pond::format_six_pond_fishing_summary_cn;
using six_pond::run_six_pond_fishing;

} // namespace petit
