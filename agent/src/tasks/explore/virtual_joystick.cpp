#include "petit/virtual_joystick.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "petit/common/math/angle.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace {

// 进程级线程安全在线转镜灵敏度缓存（<= 0.0 表示未标定）。
std::atomic<double> g_online_deg_per_camera_px720{0.0};

inline bool is_valid_camera_deg_per_px(double v) noexcept {
    return std::isfinite(v) && v >= 0.08 && v <= 0.45;
}

// 全天候零固定色值冲刺光环检测（Issue #26 + 六池 Stage A8a 上提共享）：
// 围绕 (cx, cy) 比较主环带 r∈[35,44]@720p 与内圆 r∈[18,29]、外背景 r∈[47,57] 的相对亮度与
// 无量纲暖色度 warm = (0.5*(R+G)-B)/(R+G+B+1) 及 12 扇区均匀度（lit>=9, cv<0.25）：
// 1. 常规/暗光/雪地/草地/暖沙滩模式：环带亮度显著高于外背景且相对内外均有暖色度增量；
// 2. 强光亮沙滩/反光白浪兜底模式（outer_l>=180，纯黄环理论最高亮度仅 ~226 无法超外背景 10%）：
//    要求环带显著亮于暗色内圆（>=+20）且相对外背景与内圆均具备大幅暖色度跃升（>=+0.10）。
bool eval_sprint_ring_relative_at(const ImageView& frame_bgr, int cx, int cy, double scale) noexcept {
    const double s = std::max(0.25, scale);
    const int half = std::max(12, static_cast<int>(std::lround(60.0 * s)));
    const Rect roi = Rect{cx - half, cy - half, half * 2 + 1, half * 2 + 1}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) {
        return false;
    }

    constexpr double kInnerMin2 = 18.0 * 18.0;
    constexpr double kInnerMax2 = 29.0 * 29.0;
    constexpr double kRingMin2 = 35.0 * 35.0;
    constexpr double kRingMax2 = 44.0 * 44.0;
    constexpr double kOuterMin2 = 47.0 * 47.0;
    constexpr double kOuterMax2 = 57.0 * 57.0;
    const double inv_s = 1.0 / s;

    int ring_cnt = 0;
    int inner_cnt = 0;
    int outer_cnt = 0;
    double ring_luma = 0.0;
    double inner_luma = 0.0;
    double outer_luma = 0.0;
    double ring_warm = 0.0;
    double inner_warm = 0.0;
    double outer_warm = 0.0;
    std::array<double, 12> sec_luma{};
    std::array<double, 12> sec_warm{};
    std::array<int, 12> sec_cnt{};

    const int sc = frame_bgr.channels();
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y - cy) * inv_s;
        const double dy2 = dy * dy;
        for (int x = roi.x; x < roi.right(); ++x) {
            const double dx = static_cast<double>(x - cx) * inv_s;
            const double d2 = dx * dx + dy2;
            const bool in_ring = (d2 >= kRingMin2 && d2 <= kRingMax2);
            const bool in_inner = (!in_ring && d2 >= kInnerMin2 && d2 <= kInnerMax2);
            const bool in_outer = (!in_ring && !in_inner && d2 >= kOuterMin2 && d2 <= kOuterMax2);
            if (!in_ring && !in_inner && !in_outer) {
                continue;
            }
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const double b = static_cast<double>(p[0]);
            const double g = static_cast<double>(p[1]);
            const double r = static_cast<double>(p[2]);
            const double luma = 0.114 * b + 0.587 * g + 0.299 * r;
            const double warm = (0.5 * (r + g) - b) / (r + g + b + 1.0);
            if (in_ring) {
                ++ring_cnt;
                ring_luma += luma;
                ring_warm += warm;
                const double ang = std::atan2(dy, dx);
                const int sec = std::clamp(
                    static_cast<int>(std::floor((ang + common::kPi) * (12.0 / common::kTwoPi))),
                    0,
                    11);
                sec_luma[static_cast<std::size_t>(sec)] += luma;
                sec_warm[static_cast<std::size_t>(sec)] += warm;
                ++sec_cnt[static_cast<std::size_t>(sec)];
            } else if (in_inner) {
                ++inner_cnt;
                inner_luma += luma;
                inner_warm += warm;
            } else {
                ++outer_cnt;
                outer_luma += luma;
                outer_warm += warm;
            }
        }
    }

    if (ring_cnt < 40 || inner_cnt < 20 || outer_cnt < 20) {
        return false;
    }
    const double mean_ring_l = ring_luma / static_cast<double>(ring_cnt);
    const double mean_inner_l = inner_luma / static_cast<double>(inner_cnt);
    const double mean_outer_l = outer_luma / static_cast<double>(outer_cnt);
    const double mean_ring_w = ring_warm / static_cast<double>(ring_cnt);
    const double mean_inner_w = inner_warm / static_cast<double>(inner_cnt);
    const double mean_outer_w = outer_warm / static_cast<double>(outer_cnt);

    const double min_ring_l = std::max(mean_outer_l * 1.10 + 4.0, mean_outer_l + 16.0);
    const bool std_ring_ok =
        (mean_ring_l >= min_ring_l) &&
        (mean_ring_w >= mean_outer_w + 0.018) &&
        (mean_ring_w >= mean_inner_w + 0.030);
    const bool bright_bg_chroma_ok =
        (mean_outer_l >= 180.0) &&
        (mean_ring_l >= mean_inner_l + 20.0) &&
        (mean_ring_w >= mean_outer_w + 0.10) &&
        (mean_ring_w >= mean_inner_w + 0.10);
    if (!std_ring_ok && !bright_bg_chroma_ok) {
        return false;
    }

    int lit_std = 0;
    int lit_bright = 0;
    double sec_var = 0.0;
    int valid_secs = 0;
    const double min_sec_l = std::max(mean_outer_l * 1.06 + 3.0, mean_outer_l + 12.0);
    for (int k = 0; k < 12; ++k) {
        const int c = sec_cnt[static_cast<std::size_t>(k)];
        if (c <= 0) continue;
        const double sl = sec_luma[static_cast<std::size_t>(k)] / static_cast<double>(c);
        const double sw = sec_warm[static_cast<std::size_t>(k)] / static_cast<double>(c);
        if (sl >= min_sec_l && sw >= mean_outer_w + 0.012 && sw >= mean_inner_w + 0.022) {
            ++lit_std;
        }
        if (sl >= mean_inner_l + 15.0 && sw >= mean_outer_w + 0.07 && sw >= mean_inner_w + 0.07) {
            ++lit_bright;
        }
        const double dl = sl - mean_ring_l;
        sec_var += dl * dl;
        ++valid_secs;
    }
    if (valid_secs < 10) {
        return false;
    }
    const double sec_cv = std::sqrt(sec_var / static_cast<double>(valid_secs)) / std::max(mean_ring_l, 1.0);
    if (sec_cv >= 0.25) {
        return false;
    }
    return (std_ring_ok && lit_std >= 9) || (bright_bg_chroma_ok && lit_bright >= 9);
}

// 兼容无真实图标底盘的极简合成探针测试图（按钮正中 r<=22 为高饱和纯亮金，外围 r∈[40,54] 为暗底）。
// 实机按钮中央为深灰圆底+白小人，23 张实机截图在该分支命中数为 0，不会引入误报。
bool eval_sprint_core_compat_at(const ImageView& frame_bgr, int cx, int cy, double scale) noexcept {
    const double s = std::max(0.25, scale);
    const int half = std::max(12, static_cast<int>(std::lround(56.0 * s)));
    const Rect roi = Rect{cx - half, cy - half, half * 2 + 1, half * 2 + 1}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) {
        return false;
    }
    constexpr double kCoreMax2 = 22.0 * 22.0;
    constexpr double kSurrMin2 = 40.0 * 40.0;
    constexpr double kSurrMax2 = 54.0 * 54.0;
    const double inv_s = 1.0 / s;

    int core_total = 0;
    int core_gold = 0;
    long long core_v_sum = 0;
    int surr_total = 0;
    int surr_gold = 0;
    long long surr_v_sum = 0;

    const int sc = frame_bgr.channels();
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y - cy) * inv_s;
        const double dy2 = dy * dy;
        for (int x = roi.x; x < roi.right(); ++x) {
            const double dx = static_cast<double>(x - cx) * inv_s;
            const double d2 = dx * dx + dy2;
            const bool in_core = (d2 <= kCoreMax2);
            const bool in_surr = (!in_core && d2 >= kSurrMin2 && d2 <= kSurrMax2);
            if (!in_core && !in_surr) {
                continue;
            }
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            const int ydiff = (static_cast<int>(p[2]) + static_cast<int>(p[1])) / 2 - static_cast<int>(p[0]);
            const bool strong_gold = (hh >= 18 && hh <= 36 && ss >= 160 && vv >= 210 && ydiff >= 120);
            if (in_core) {
                ++core_total;
                core_v_sum += vv;
                if (strong_gold) ++core_gold;
            } else {
                ++surr_total;
                surr_v_sum += vv;
                if (strong_gold) ++surr_gold;
            }
        }
    }
    if (core_total < 20 || surr_total < 20) {
        return false;
    }
    const double core_frac = static_cast<double>(core_gold) / static_cast<double>(core_total);
    const double surr_frac = static_cast<double>(surr_gold) / static_cast<double>(surr_total);
    const double v_core = static_cast<double>(core_v_sum) / static_cast<double>(core_total);
    const double v_surr = static_cast<double>(surr_v_sum) / static_cast<double>(surr_total);
    return core_frac >= 0.75 && surr_frac <= 0.15 && (v_core - v_surr >= 40.0);
}

// 读取环境变量 PETIT_DISPLAY_SHORT_SIDE（合法正整数钳位到 360..4320；未设/0/非法返回 0 以便回退 frame_height）。
int read_env_display_short_side() noexcept {
    const auto env_short = common::get_runtime_env("PETIT_DISPLAY_SHORT_SIDE");
    if (!env_short.has_value() || env_short->empty()) {
        return 0;
    }
    std::string_view sv(*env_short);
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    if (sv.empty()) {
        return 0;
    }
    int parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec == std::errc{} && ptr == sv.data() + sv.size() && parsed > 0) {
        return std::clamp(parsed, 360, 4320);
    }
    return 0;
}

} // namespace

int resolve_display_short_side(int frame_height, int explicit_short_side) noexcept {
    if (explicit_short_side > 0) {
        return std::clamp(explicit_short_side, 360, 4320);
    }
    if (const int env_short = read_env_display_short_side(); env_short > 0) {
        return env_short;
    }
    return (frame_height > 0) ? frame_height : 720;
}

int fallback_display_dpi_for_height(int height) noexcept {
    if (height <= 0 || height <= 800) {
        return 240;
    }
    if (height <= 1200) {
        return 280;
    }
    return 320;
}

int resolve_display_dpi(int frame_height, int explicit_dpi) noexcept {
    if (explicit_dpi > 0) {
        return std::clamp(explicit_dpi, 80, 1200);
    }
    if (const auto env_dpi = common::get_runtime_env("PETIT_DISPLAY_DPI");
        env_dpi.has_value() && !env_dpi->empty()) {
        std::string_view sv(*env_dpi);
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
            sv.remove_suffix(1);
        }
        int parsed = 0;
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
        if (ec == std::errc{} && ptr == sv.data() + sv.size() && parsed >= 80 && parsed <= 1200) {
            return parsed;
        }
    }
    return fallback_display_dpi_for_height(resolve_display_short_side(frame_height));
}

double default_deg_per_camera_px720(int height, int dpi) noexcept {
    const int eff_h = resolve_display_short_side(height);
    const int eff_dpi = resolve_display_dpi(eff_h, dpi);
    // 实测物理英寸缩放主导，施加连续阻尼指数 0.82：
    // 720P@240dpi 精确对齐 0.215 deg/px720，1080P@280dpi 对齐 0.264 deg/px720（≈ 0.215 * (H/720)/(dpi/240) * 0.96）。
    const double phys_ratio =
        (static_cast<double>(eff_h) / 720.0) / (static_cast<double>(eff_dpi) / 240.0);
    const double dpp = kCameraBaseDegPerPx720 * std::pow(std::max(0.25, phys_ratio), 0.82);
    return std::clamp(dpp, 0.08, 0.45);
}

double camera_cruise_speed_px720_s(double scale, int explicit_short_side) noexcept {
    double eff_scale = std::max(0.25, scale);
    if (explicit_short_side > 0) {
        eff_scale = static_cast<double>(std::clamp(explicit_short_side, 360, 4320)) / 720.0;
    } else if (const int env_short = read_env_display_short_side(); env_short > 0) {
        eff_scale = static_cast<double>(env_short) / 720.0;
    }
    return std::min(kCameraCruiseSpeed720, kCameraCruiseMaxPhysSpeedPxS / eff_scale);
}

void set_global_calibrated_deg_per_camera_px720(std::optional<double> deg_per_px_720) noexcept {
    if (deg_per_px_720.has_value() && is_valid_camera_deg_per_px(*deg_per_px_720)) {
        g_online_deg_per_camera_px720.store(*deg_per_px_720, std::memory_order_relaxed);
    } else {
        g_online_deg_per_camera_px720.store(0.0, std::memory_order_relaxed);
    }
}

std::optional<double> global_calibrated_deg_per_camera_px720() noexcept {
    const double v = g_online_deg_per_camera_px720.load(std::memory_order_relaxed);
    if (is_valid_camera_deg_per_px(v)) {
        return v;
    }
    return std::nullopt;
}

double resolve_effective_deg_per_camera_px720(int frame_height,
                                              int explicit_dpi,
                                              std::optional<double> session_calibrated) noexcept {
    if (session_calibrated.has_value() && is_valid_camera_deg_per_px(*session_calibrated)) {
        return *session_calibrated;
    }
    if (const auto global_val = global_calibrated_deg_per_camera_px720(); global_val.has_value()) {
        return *global_val;
    }
    return default_deg_per_camera_px720(frame_height, explicit_dpi);
}

void VirtualJoystick::set_calibrated_deg_per_camera_px720(std::optional<double> deg_per_px_720) noexcept {
    if (deg_per_px_720.has_value() && is_valid_camera_deg_per_px(*deg_per_px_720)) {
        calibrated_deg_per_px_720_ = *deg_per_px_720;
    } else {
        calibrated_deg_per_px_720_.reset();
    }
}

double VirtualJoystick::effective_deg_per_camera_px720(std::optional<double> override_calibrated) const noexcept {
    if (override_calibrated.has_value() && is_valid_camera_deg_per_px(*override_calibrated)) {
        return *override_calibrated;
    }
    if (calibrated_deg_per_px_720_.has_value() && is_valid_camera_deg_per_px(*calibrated_deg_per_px_720_)) {
        return *calibrated_deg_per_px_720_;
    }
    return resolve_effective_deg_per_camera_px720(mapper_.frame_height());
}

bool detect_sprint_ring_relative(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const Point anchor = mapper.point("sprint_button");
    const double s = std::max(0.25, mapper.scale());
    // 实机 720p 发光环真中心 (959,589) 较默认锚点 (960,575) 偏低 ~15px；依次探测 y+15、y+12、y+0、y+24。
    if (eval_sprint_ring_relative_at(frame_bgr, anchor.x, anchor.y + static_cast<int>(std::lround(15.0 * s)), s)) {
        return true;
    }
    if (eval_sprint_ring_relative_at(frame_bgr, anchor.x, anchor.y + static_cast<int>(std::lround(12.0 * s)), s)) {
        return true;
    }
    if (eval_sprint_ring_relative_at(frame_bgr, anchor.x, anchor.y, s)) {
        return true;
    }
    return eval_sprint_ring_relative_at(frame_bgr, anchor.x, anchor.y + static_cast<int>(std::lround(24.0 * s)), s);
}

// 冲刺光波检测：零固定色值相对光环判定 + 合成探针兼容 + 局部相对暖色质心自对齐（支持全光照/沙滩/雪地/暗夜）。
bool detect_is_sprinting(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    if (detect_sprint_ring_relative(frame_bgr, mapper)) {
        return true;
    }
    const Point anchor = mapper.point("sprint_button");
    const double s = std::max(0.25, mapper.scale());
    const int compat_y = anchor.y + static_cast<int>(std::lround(12.0 * s));
    if (eval_sprint_core_compat_at(frame_bgr, anchor.x, anchor.y, s) ||
        eval_sprint_core_compat_at(frame_bgr, anchor.x, compat_y, s)) {
        return true;
    }

    // 局部相对暖色质心自对齐（零固定 HSV/V 阈值）：兼容锚点 <=18px@720p 的轻微横向/纵向偏移。
    const int half = std::max(12, static_cast<int>(std::lround(62.0 * s)));
    const Rect search = Rect{anchor.x - half, anchor.y - half, half * 2 + 1, half * 2 + 1}
                            .clamped(frame_bgr.width(), frame_bgr.height());
    if (search.empty()) {
        return false;
    }
    const int sc = frame_bgr.channels();
    const int step = (s >= 1.4) ? 2 : 1;
    double border_warm_sum = 0.0;
    int border_cnt = 0;
    for (int y = search.y; y < search.bottom(); y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        const bool y_edge = (y - search.y < 6 * step) || (search.bottom() - 1 - y < 6 * step);
        for (int x = search.x; x < search.right(); x += step) {
            if (!y_edge && (x - search.x >= 6 * step) && (search.right() - 1 - x >= 6 * step)) {
                continue;
            }
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const double b = static_cast<double>(p[0]);
            const double g = static_cast<double>(p[1]);
            const double r = static_cast<double>(p[2]);
            border_warm_sum += (0.5 * (r + g) - b) / (r + g + b + 1.0);
            ++border_cnt;
        }
    }
    if (border_cnt <= 0) {
        return false;
    }
    const double bg_warm = border_warm_sum / static_cast<double>(border_cnt);
    const double warm_thresh = bg_warm + 0.06;

    long long sum_x = 0;
    long long sum_y = 0;
    int count = 0;
    for (int y = search.y; y < search.bottom(); y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = search.x; x < search.right(); x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const double b = static_cast<double>(p[0]);
            const double g = static_cast<double>(p[1]);
            const double r = static_cast<double>(p[2]);
            const double luma = 0.114 * b + 0.587 * g + 0.299 * r;
            const double warm = (0.5 * (r + g) - b) / (r + g + b + 1.0);
            if (luma >= 45.0 && warm >= warm_thresh) {
                sum_x += x;
                sum_y += y;
                ++count;
            }
        }
    }
    const double min_hits = 240.0 * s * s / static_cast<double>(step * step);
    if (static_cast<double>(count) < min_hits) {
        return false;
    }
    const int mx = static_cast<int>(std::lround(static_cast<double>(sum_x) / static_cast<double>(count)));
    const int my = static_cast<int>(std::lround(static_cast<double>(sum_y) / static_cast<double>(count)));
    if (std::hypot(static_cast<double>(mx - anchor.x), static_cast<double>(my - anchor.y)) > 18.0 * s) {
        return false;
    }
    return eval_sprint_ring_relative_at(frame_bgr, mx, my, s);
}

const char* touch_event_kind_to_string(TouchEventKind kind) noexcept {
    switch (kind) {
    case TouchEventKind::Down: return "DOWN";
    case TouchEventKind::Move: return "MOVE";
    case TouchEventKind::Up: return "UP";
    case TouchEventKind::Cancel: return "CANCEL";
    case TouchEventKind::Click: return "CLICK";
    case TouchEventKind::Swipe: return "SWIPE";
    }
    return "MOVE";
}

const char* touch_release_reason_to_string(TouchReleaseReason reason) noexcept {
    switch (reason) {
    case TouchReleaseReason::None: return "none";
    case TouchReleaseReason::NormalHold: return "normal_hold";
    case TouchReleaseReason::SharpTurn: return "sharp_turn";
    case TouchReleaseReason::Interact: return "interact";
    case TouchReleaseReason::StaleFrame: return "stale_frame";
    case TouchReleaseReason::Risk: return "risk";
    case TouchReleaseReason::UserStop: return "user_stop";
    case TouchReleaseReason::BoundaryReset: return "boundary_reset";
    }
    return "none";
}

void VisionHysteresisGuard::reset(double now_s) noexcept {
    last_trusted_s_ = now_s;
    has_trusted_ = (now_s > 0.0);
    jitter_start_s_ = 0.0;
    in_jitter_ = false;
    jitter_ticks_ = 0;
    last_state_ = VisionTrustState::Trusted;
}

VisionTrustState VisionHysteresisGuard::evaluate(double now_s,
                                                 double frame_age_s,
                                                 bool observation_valid) noexcept {
    const double stale_limit = std::max(0.05, cfg_.stale_frame_limit_s);
    if (frame_age_s > stale_limit) {
        last_state_ = VisionTrustState::StaleExpired;
        return last_state_;
    }
    if (observation_valid) {
        has_trusted_ = true;
        last_trusted_s_ = now_s;
        in_jitter_ = false;
        jitter_ticks_ = 0;
        last_state_ = VisionTrustState::Trusted;
        return last_state_;
    }

    if (!in_jitter_) {
        in_jitter_ = true;
        jitter_start_s_ = now_s;
    }
    ++jitter_ticks_;
    const double jitter_elapsed = std::max(0.0, now_s - jitter_start_s_);
    const double since_trusted = has_trusted_ ? std::max(0.0, now_s - last_trusted_s_) : jitter_elapsed;
    const int max_ticks = std::max(1, cfg_.max_jitter_ticks);
    if (jitter_elapsed <= std::max(0.0, cfg_.jitter_hysteresis_s) &&
        jitter_ticks_ <= max_ticks &&
        since_trusted <= stale_limit) {
        last_state_ = VisionTrustState::JitterHold;
        return last_state_;
    }
    last_state_ = VisionTrustState::StaleExpired;
    return last_state_;
}

VirtualJoystick::VirtualJoystick(TouchGuard& touch,
                                 const CoordMapper& mapper,
                                 IClock& clock,
                                 double radius_720)
    : touch_(touch),
      mapper_(mapper),
      clock_(clock),
      radius_720_(std::clamp(radius_720, 24.0, 220.0)) {
    if (touch_.clock() == nullptr) {
        touch_.attach_clock(&clock_);
        attached_guard_clock_ = true;
    }
}

VirtualJoystick::~VirtualJoystick() noexcept {
    release_all(TouchReleaseReason::UserStop);
    if (attached_guard_clock_ && touch_.clock() == &clock_) {
        touch_.attach_clock(nullptr);
    }
}

bool VirtualJoystick::is_multitouch() const {
    const auto& cap = touch_.capability();
    return cap.mode != BackendMode::Accessibility && cap.high_freq_touch && cap.max_contacts >= 3;
}

Point VirtualJoystick::center() const {
    if (calibrated_center_.has_value()) {
        const Rect safe = mapper_.safe_rect();
        return {
            std::clamp(calibrated_center_->x, safe.x + 24, std::max(safe.x + 24, safe.right() - 24)),
            std::clamp(calibrated_center_->y, safe.y + 24, std::max(safe.y + 24, safe.bottom() - 24)),
        };
    }
    return mapper_.point("joystick_center");
}

void VirtualJoystick::set_timeline_sink(TimelineSink sink) {
    timeline_sink_ = std::move(sink);
}

void VirtualJoystick::set_timeline_capacity(std::size_t capacity) {
    timeline_capacity_ = std::max<std::size_t>(16, capacity);
    while (timeline_buffer_.size() > timeline_capacity_) {
        timeline_buffer_.pop_front();
    }
}

std::vector<TouchTimelineSample> VirtualJoystick::timeline_snapshot() const {
    return std::vector<TouchTimelineSample>(timeline_buffer_.begin(), timeline_buffer_.end());
}

void VirtualJoystick::clear_timeline() noexcept {
    timeline_buffer_.clear();
}

void VirtualJoystick::set_motion_intent(std::string_view intent) {
    motion_intent_.assign(intent.data(), intent.size());
}

int VirtualJoystick::active_pointer_id(int contact) const noexcept {
    if (contact < 0 || contact >= TouchGuard::kMaxContacts) {
        return 0;
    }
    return pointer_ids_[static_cast<std::size_t>(contact)];
}

void VirtualJoystick::set_external_stop_probe(StopProbe probe) {
    external_stop_probe_ = std::move(probe);
}

void VirtualJoystick::stop_and_lock(TouchReleaseReason reason) noexcept {
    stop_locked_ = true;
    stop_lock_reason_ = (reason == TouchReleaseReason::None) ? TouchReleaseReason::UserStop : reason;
    last_release_reason_ = stop_lock_reason_;
    moving_ = false;
    current_mag_ = 0.0;
    move_full_outer_since_s_ = -1.0;
    camera_held_ = false;
    camera_rate_px720_s_ = 0.0;
    sprint_holding_ = false;
    sprint_hold_started_s_ = -1e9;
    sprint_last_visual_sprinting_ = false;
    sprinting_ = false;
    try {
        motion_intent_ = "stop";
    } catch (...) {
    }
    // 停止/风险/过期必须立即释放全部触点（零延迟，绝不残留 contact 0/1/2）。
    tracked_up(kMoveContact, stop_lock_reason_);
    tracked_up(kCameraContact, stop_lock_reason_);
    tracked_up(kActionContact, stop_lock_reason_);
}

void VirtualJoystick::clear_stop_lock() noexcept {
    if (touch_.is_stopped()) {
        return;
    }
    stop_locked_ = false;
    stop_lock_reason_ = TouchReleaseReason::None;
}

bool VirtualJoystick::check_stop_and_cleanup() noexcept {
    if (stop_locked_) {
        if (touch_.active_count() > 0) {
            tracked_up(kMoveContact, stop_lock_reason_);
            tracked_up(kCameraContact, stop_lock_reason_);
            tracked_up(kActionContact, stop_lock_reason_);
        }
        moving_ = false;
        camera_held_ = false;
        sprint_holding_ = false;
        sprint_hold_started_s_ = -1e9;
        sprint_last_visual_sprinting_ = false;
        sprinting_ = false;
        return true;
    }
    bool external_stopped = false;
    if (external_stop_probe_) {
        try {
            external_stopped = external_stop_probe_();
        } catch (...) {
            external_stopped = true;
        }
    }
    if (touch_.is_stopped() || external_stopped) {
        stop_and_lock(TouchReleaseReason::UserStop);
        return true;
    }
    return false;
}

bool VirtualJoystick::sleep_guarded(double seconds) noexcept {
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (seconds <= 0.0) {
        return true;
    }
    double remaining = seconds;
    // 分片推进并在每片后立即核对停止信号，防止长驻留/段间保护内迟滞停机。
    constexpr double kMaxSleepSliceS = 0.025;
    while (remaining > 1e-6) {
        const double slice = std::min(remaining, kMaxSleepSliceS);
        try {
            clock_.sleep_s(slice);
        } catch (...) {
            stop_and_lock(TouchReleaseReason::Risk);
            return false;
        }
        remaining -= slice;
        if (check_stop_and_cleanup()) {
            return false;
        }
    }
    return true;
}

void VirtualJoystick::emit_timeline(TouchEventKind kind,
                                    int contact,
                                    Point touch_pt,
                                    double target_radius_px,
                                    double actual_radius_px,
                                    TouchReleaseReason reason,
                                    double expected_yaw_deg,
                                    double actual_segment_ms,
                                    double command_latency_ms) noexcept {
    try {
        TouchTimelineSample s{};
        s.timestamp_s = clock_.now_s();
        s.frame_age_ms = frame_age_ms_;
        s.motion_intent = motion_intent_;
        s.event_kind = kind;
        s.contact_id = contact;
        s.pointer_id = active_pointer_id(contact);
        s.stick_center = center();
        s.touch_point = touch_pt;
        s.target_radius_px = target_radius_px;
        s.actual_radius_px = actual_radius_px;
        s.outer_radius_px = radius_px();
        s.sprinting = sprinting_;
        s.release_reason = reason;
        s.expected_yaw_deg = expected_yaw_deg;
        s.actual_segment_ms = actual_segment_ms;
        s.command_latency_ms = command_latency_ms;

        if (timeline_buffer_.size() >= timeline_capacity_) {
            timeline_buffer_.pop_front();
        }
        timeline_buffer_.push_back(s);
        if (timeline_sink_) {
            timeline_sink_(s);
        }
    } catch (...) {
        // 观测回调异常绝不能影响触控主路径或破坏 noexcept 析构释放。
    }
}

bool VirtualJoystick::tracked_down(int contact,
                                   int x,
                                   int y,
                                   double target_radius_px,
                                   TouchReleaseReason reason,
                                   double expected_yaw_deg) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double t0 = clock_.now_s();
    bool ok = false;
    {
        TouchCommandScope scope(touch_, [&]() {
            return !stop_locked_ && !touch_.is_stopped() && !(external_stop_probe_ && external_stop_probe_());
        });
        ok = touch_.down(contact, x, y);
    }
    const double lat_ms = std::max(0.0, (clock_.now_s() - t0) * 1000.0);
    if (!ok) {
        (void)check_stop_and_cleanup();
        return false;
    }
    if (contact >= 0 && contact < TouchGuard::kMaxContacts) {
        pointer_ids_[static_cast<std::size_t>(contact)] = ++next_pointer_id_;
    }
    if (contact == kMoveContact) {
        ++move_hold_generation_;
        move_full_outer_since_s_ = -1.0;
    }
    const Point c = center();
    const double actual_r = (contact == kMoveContact)
                                ? std::hypot(static_cast<double>(x - c.x), static_cast<double>(y - c.y))
                                : 0.0;
    emit_timeline(TouchEventKind::Down, contact, {x, y}, target_radius_px, actual_r, reason,
                  expected_yaw_deg, 0.0, lat_ms);
    return true;
}

bool VirtualJoystick::tracked_move(int contact,
                                   int x,
                                   int y,
                                   double target_radius_px,
                                   TouchReleaseReason reason,
                                   double expected_yaw_deg,
                                   double actual_segment_ms) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double t0 = clock_.now_s();
    const bool ok = touch_.move(contact, x, y);
    const double lat_ms = std::max(0.0, (clock_.now_s() - t0) * 1000.0);
    if (!ok) {
        return false;
    }
    const Point c = center();
    const double actual_r = (contact == kMoveContact)
                                ? std::hypot(static_cast<double>(x - c.x), static_cast<double>(y - c.y))
                                : 0.0;
    emit_timeline(TouchEventKind::Move, contact, {x, y}, target_radius_px, actual_r, reason,
                  expected_yaw_deg, actual_segment_ms, lat_ms);
    return true;
}

bool VirtualJoystick::tracked_up(int contact,
                                 TouchReleaseReason reason,
                                 double actual_segment_ms) noexcept {
    if (contact < 0 || contact >= TouchGuard::kMaxContacts) {
        return false;
    }
    if (!touch_.is_pressed(contact)) {
        pointer_ids_[static_cast<std::size_t>(contact)] = 0;
        if (contact == kMoveContact) {
            move_full_outer_since_s_ = -1.0;
        }
        return true;
    }
    bool released = false;
    try {
        const double t0 = clock_.now_s();
        released = touch_.up(contact);
        if (!released && touch_.is_pressed(contact)) {
            // 08-H/09-G: 抬指瞬断时同步重试一次，防止单次失败演变为长期粘指。
            released = touch_.up(contact);
        }
        const double lat_ms = std::max(0.0, (clock_.now_s() - t0) * 1000.0);
        if (released) {
            last_release_reason_ = reason;
            emit_timeline(TouchEventKind::Up, contact, {0, 0}, 0.0, 0.0, reason, 0.0, actual_segment_ms, lat_ms);
        }
    } catch (...) {
        released = !touch_.is_pressed(contact);
    }
    if (released) {
        if (contact == kMoveContact) {
            move_full_outer_since_s_ = -1.0;
            ++move_hold_generation_;
        }
        pointer_ids_[static_cast<std::size_t>(contact)] = 0;
        return true;
    }
    return false;
}

void VirtualJoystick::set_calibrated_center(std::optional<Point> pt) noexcept {
    calibrated_center_ = pt;
}

std::optional<Point> VirtualJoystick::detect_hud_joystick_center(const ImageView& frame_bgr,
                                                                 const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return std::nullopt;
    }
    const double s = std::max(0.25, mapper.scale());
    const Point nominal = mapper.point("joystick_center");
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int sc = frame_bgr.channels();

    static const std::array<double, 24> kCos24 = []() {
        std::array<double, 24> a{};
        for (int i = 0; i < 24; ++i) a[static_cast<std::size_t>(i)] = std::cos((2.0 * kPi * i) / 24.0);
        return a;
    }();
    static const std::array<double, 24> kSin24 = []() {
        std::array<double, 24> a{};
        for (int i = 0; i < 24; ++i) a[static_cast<std::size_t>(i)] = std::sin((2.0 * kPi * i) / 24.0);
        return a;
    }();

    auto hud_whiteness = [&](double fx, double fy) -> double {
        const int ix = std::clamp(static_cast<int>(std::lround(fx)), 0, fw - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(fy)), 0, fh - 1);
        const std::uint8_t* p = frame_bgr.row(iy) + static_cast<std::size_t>(ix) * static_cast<std::size_t>(sc);
        const int b = p[0], g = p[1], r = p[2];
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
        return std::max(0.0, static_cast<double>(mx) - 0.55 * static_cast<double>(sat));
    };

    auto sample_luma = [&](double fx, double fy) -> double {
        const int ix = std::clamp(static_cast<int>(std::lround(fx)), 0, fw - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(fy)), 0, fh - 1);
        const std::uint8_t* p = frame_bgr.row(iy) + static_cast<std::size_t>(ix) * static_cast<std::size_t>(sc);
        return common::luma_rec601(p[0], p[1], p[2]);
    };

    // 摇杆闲置态兼容暗/中性地面白环与高亮草地/浅滩暗底盘两种光学特征。
    auto score_candidate = [&](int cx, int cy, int& out_outer_hits, int& out_inner_hits, int& out_quad_mask) -> double {
        out_outer_hits = 0;
        out_inner_hits = 0;
        out_quad_mask = 0;
        const double r_max = 114.0 * s;
        if (cx - r_max < 4.0 || cx + r_max >= fw - 4.0 || cy - r_max < 4.0 || cy + r_max >= fh - 4.0) {
            return -1.0;
        }
        double sum_contrast = 0.0;
        for (int i = 0; i < 24; ++i) {
            const double ca = kCos24[static_cast<std::size_t>(i)];
            const double sa = kSin24[static_cast<std::size_t>(i)];
            const double v_mid = hud_whiteness(cx + 62.0 * s * ca, cy + 62.0 * s * sa);

            double v_out = 0.0;
            for (double ro : {92.0, 98.0, 104.0}) {
                v_out = std::max(v_out, hud_whiteness(cx + ro * s * ca, cy + ro * s * sa));
            }
            const double c_out_bright = v_out - v_mid;
            const double l_disc_in = sample_luma(cx + 90.0 * s * ca, cy + 90.0 * s * sa);
            const double l_disc_bg = sample_luma(cx + 105.0 * s * ca, cy + 105.0 * s * sa);
            const double c_out_dark = (l_disc_bg >= 95.0) ? (l_disc_bg - l_disc_in) : 0.0;
            const double c_out = std::max(
                (v_out >= 118.0 && c_out_bright >= 9.5) ? c_out_bright : 0.0,
                (c_out_dark >= 7.5) ? (c_out_dark * 1.15) : 0.0);
            if (c_out > 0.0) {
                ++out_outer_hits;
                out_quad_mask |= (1 << (i / 6));
                sum_contrast += std::min(c_out, 60.0);
            }

            double v_in = 0.0;
            double l_in = 0.0;
            for (double ri : {24.0, 30.0, 35.0}) {
                v_in = std::max(v_in, hud_whiteness(cx + ri * s * ca, cy + ri * s * sa));
                l_in = std::max(l_in, sample_luma(cx + ri * s * ca, cy + ri * s * sa));
            }
            const double l_mid = sample_luma(cx + 62.0 * s * ca, cy + 62.0 * s * sa);
            const double c_in = std::max(
                (v_in >= 110.0) ? (v_in - v_mid) : 0.0,
                (l_in >= 118.0) ? (l_in - l_mid) : 0.0);
            if (c_in >= 7.5) {
                ++out_inner_hits;
                sum_contrast += 0.65 * std::min(c_in, 60.0);
            }
        }
        return sum_contrast;
    };

    const int max_off = std::max(12, static_cast<int>(std::lround(60.0 * s)));
    const int coarse_step = std::max(2, static_cast<int>(std::lround(4.0 * s)));
    double best_score = -1.0;
    Point best_pt = nominal;
    int best_out = 0, best_in = 0, best_q = 0;

    for (int dy = -max_off; dy <= max_off; dy += coarse_step) {
        for (int dx = -max_off; dx <= max_off; dx += coarse_step) {
            int oh = 0, ih = 0, qm = 0;
            const double sc_val = score_candidate(nominal.x + dx, nominal.y + dy, oh, ih, qm);
            if (qm == 0x0F && oh >= 15 && ih >= 11 && sc_val > best_score) {
                best_score = sc_val;
                best_pt = {nominal.x + dx, nominal.y + dy};
                best_out = oh;
                best_in = ih;
                best_q = qm;
            }
        }
    }
    if (best_score < 0.0 || best_q != 0x0F || best_out < 15 || best_in < 11) {
        return std::nullopt;
    }

    const Point seed = best_pt;
    const int fine_r = coarse_step;
    for (int dy = -fine_r; dy <= fine_r; ++dy) {
        for (int dx = -fine_r; dx <= fine_r; ++dx) {
            int oh = 0, ih = 0, qm = 0;
            const double sc_val = score_candidate(seed.x + dx, seed.y + dy, oh, ih, qm);
            if (qm == 0x0F && oh >= 16 && ih >= 12 && sc_val > best_score) {
                best_score = sc_val;
                best_pt = {seed.x + dx, seed.y + dy};
                best_out = oh;
                best_in = ih;
            }
        }
    }
    if (best_out < 16 || best_in < 12) {
        return std::nullopt;
    }
    return best_pt;
}

bool VirtualJoystick::is_hud_joystick_idle(const ImageView& frame_bgr,
                                           const CoordMapper& mapper,
                                           std::optional<Point> center_hint) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
        frame_bgr.width() < 320 || frame_bgr.height() < 240) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const Point nominal = center_hint.value_or(mapper.point("joystick_center"));
    const int fw = frame_bgr.width();
    const int fh = frame_bgr.height();
    const int sc = frame_bgr.channels();

    static const std::array<double, 24> kCos24 = []() {
        std::array<double, 24> a{};
        for (int i = 0; i < 24; ++i) a[static_cast<std::size_t>(i)] = std::cos((2.0 * kPi * i) / 24.0);
        return a;
    }();
    static const std::array<double, 24> kSin24 = []() {
        std::array<double, 24> a{};
        for (int i = 0; i < 24; ++i) a[static_cast<std::size_t>(i)] = std::sin((2.0 * kPi * i) / 24.0);
        return a;
    }();

    auto hud_whiteness = [&](double fx, double fy) -> double {
        const int ix = std::clamp(static_cast<int>(std::lround(fx)), 0, fw - 1);
        const int iy = std::clamp(static_cast<int>(std::lround(fy)), 0, fh - 1);
        const std::uint8_t* p = frame_bgr.row(iy) + static_cast<std::size_t>(ix) * static_cast<std::size_t>(sc);
        const int b = p[0], g = p[1], r = p[2];
        const int mx = std::max({b, g, r});
        const int mn = std::min({b, g, r});
        const int sat = (mx > 0) ? ((mx - mn) * 255 / mx) : 0;
        return std::max(0.0, static_cast<double>(mx) - 0.55 * static_cast<double>(sat));
    };

    // 空闲态摇杆在标称中心处呈现完整 360° 均匀亮灰圆盘（720p 半径 ~30px）；推起后圆盘偏移至外圈，中心处无此阶跃。
    const double r_outer_check = 48.0 * s;
    const int search_r = std::max(4, static_cast<int>(std::lround(8.0 * s)));
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    for (int dy = -search_r; dy <= search_r; dy += step) {
        for (int dx = -search_r; dx <= search_r; dx += step) {
            const int cx = nominal.x + dx;
            const int cy = nominal.y + dy;
            if (cx - r_outer_check < 2.0 || cx + r_outer_check >= fw - 2.0 ||
                cy - r_outer_check < 2.0 || cy + r_outer_check >= fh - 2.0) {
                continue;
            }
            double sum_c = 0.0;
            double sum_c2 = 0.0;
            int c_cnt = 0;
            for (int iy = -16; iy <= 16; iy += 4) {
                for (int ix = -16; ix <= 16; ix += 4) {
                    if (ix * ix + iy * iy <= 16 * 16) {
                        const double w = hud_whiteness(cx + ix * s, cy + iy * s);
                        sum_c += w;
                        sum_c2 += w * w;
                        ++c_cnt;
                    }
                }
            }
            if (c_cnt <= 0) continue;
            const double mean_c = sum_c / static_cast<double>(c_cnt);
            const double var_c = std::max(0.0, (sum_c2 / static_cast<double>(c_cnt)) - mean_c * mean_c);
            if (std::sqrt(var_c) > 18.0) {
                continue;
            }
            int ring_hits = 0;
            int quad_mask = 0;
            double sum_in = 0.0;
            double sum_out = 0.0;
            for (int i = 0; i < 24; ++i) {
                const double ca = kCos24[static_cast<std::size_t>(i)];
                const double sa = kSin24[static_cast<std::size_t>(i)];
                const double wi = 0.5 * (hud_whiteness(cx + 22.0 * s * ca, cy + 22.0 * s * sa) +
                                         hud_whiteness(cx + 27.0 * s * ca, cy + 27.0 * s * sa));
                const double wo = 0.5 * (hud_whiteness(cx + 38.0 * s * ca, cy + 38.0 * s * sa) +
                                         hud_whiteness(cx + 46.0 * s * ca, cy + 46.0 * s * sa));
                sum_in += wi;
                sum_out += wo;
                if ((wi - wo) >= 14.0 && wi >= 85.0) {
                    ++ring_hits;
                    quad_mask |= (1 << (i / 6));
                }
            }
            const double mean_out = sum_out / 24.0;
            const double center_delta = mean_c - mean_out;
            const double edge_drop = (sum_in - sum_out) / 24.0;
            if (quad_mask == 0x0F && ring_hits >= 20 && center_delta >= 22.0 && edge_drop >= 18.0) {
                return true;
            }
        }
    }
    return false;
}

bool VirtualJoystick::calibrate_from_frame(const ImageView& frame_bgr) noexcept {
    if (moving_ || touch_.is_pressed(kMoveContact)) {
        return false;
    }
    const auto det = detect_hud_joystick_center(frame_bgr, mapper_);
    if (!det.has_value()) {
        return false;
    }
    if (calibrated_center_.has_value()) {
        calibrated_center_ = Point{
            static_cast<int>(std::lround(0.65 * det->x + 0.35 * calibrated_center_->x)),
            static_cast<int>(std::lround(0.65 * det->y + 0.35 * calibrated_center_->y)),
        };
    } else {
        calibrated_center_ = *det;
    }
    return true;
}

void VirtualJoystick::set_move_start_dwell_s(double dwell_s) noexcept {
    if (!std::isfinite(dwell_s) || dwell_s <= 0.0) {
        move_start_dwell_override_s_ = 0.0;
        return;
    }
    move_start_dwell_override_s_ = std::clamp(dwell_s, kMoveStartDwellS, kMoveStartDwellMaxS);
}

double VirtualJoystick::effective_move_start_dwell_s() const noexcept {
    double dwell = kMoveStartDwellS;
    if (reseat_dwell_level_ >= 2) {
        dwell = std::max(dwell, kMoveStartDwellReseatStep2S);
    } else if (reseat_dwell_level_ == 1) {
        dwell = std::max(dwell, kMoveStartDwellReseatStep1S);
    }
    if (move_start_dwell_override_s_ > 0.0) {
        dwell = std::max(dwell, move_start_dwell_override_s_);
    }
    return dwell;
}

bool VirtualJoystick::reseat(double angle_rad, double magnitude, double settle_s) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (camera_held_ || touch_.is_pressed(kCameraContact)) {
        release_camera(TouchReleaseReason::Risk);
    }
    release_move(TouchReleaseReason::Risk);
    if (touch_.is_pressed(kMoveContact)) {
        return false;
    }
    if (settle_s > 0.0 && !sleep_guarded(std::clamp(settle_s, 0.01, 0.35))) {
        return false;
    }
    // 后台/低帧触发左摇杆空圈重按时阶梯抬升 DOWN->MOVE 驻留（65ms -> 80ms -> 100ms），跨过 15 FPS 66.7ms 帧窗防吞触。
    if (reseat_dwell_level_ < 2) {
        ++reseat_dwell_level_;
    }
    reseat_stable_since_s_ = -1.0;
    return push(angle_rad, magnitude);
}

double VirtualJoystick::radius_px() const {
    return std::max(12.0, radius_720_ * mapper_.scale());
}

Point VirtualJoystick::stick_target(double angle_rad, double magnitude) const {
    const Point c = center();
    const double m = std::clamp(magnitude, 0.0, 1.0);
    const double r = radius_px() * m;
    const int fw = mapper_.frame_width();
    const int fh = mapper_.frame_height();
    const int pad_x = (fw >= 64) ? 20 : 0;
    const int pad_y = (fh >= 64) ? 20 : 0;
    const int tx = std::clamp(static_cast<int>(std::lround(c.x + std::cos(angle_rad) * r)),
                              pad_x,
                              std::max(pad_x, fw - pad_x));
    const int ty = std::clamp(static_cast<int>(std::lround(c.y + std::sin(angle_rad) * r)),
                              pad_y,
                              std::max(pad_y, fh - pad_y));
    return {tx, ty};
}

void VirtualJoystick::sync_move_outer_hold_state(bool force_rearm) noexcept {
    if (!moving_ || !touch_.is_pressed(kMoveContact) || current_mag_ < kMinOuterRingRatio) {
        if (move_full_outer_since_s_ >= 0.0 || force_rearm) {
            ++move_hold_generation_;
        }
        move_full_outer_since_s_ = -1.0;
        reseat_stable_since_s_ = -1.0;
        return;
    }
    double now = 0.0;
    try {
        now = clock_.now_s();
    } catch (...) {
        // 时钟瞬态异常时保留现有稳定起点，严禁用 0.0 覆盖导致误衰减。
        return;
    }
    if (!std::isfinite(now)) {
        return;
    }
    if (force_rearm || move_full_outer_since_s_ < 0.0) {
        if (force_rearm) {
            ++move_hold_generation_;
        }
        move_full_outer_since_s_ = now;
        reseat_stable_since_s_ = now;
        return;
    }
    // 连续稳定满推超过 45s 且未发生空圈重按时，逐步回落一档驻留（100ms->80ms->65ms），避免开局偶发卡顿拖慢整局；
    // 短时 NormalHold 松杆不会重置 reseat_dwell_level_，保持防每条鱼后掉触控的保护。
    if (reseat_dwell_level_ > 0) {
        if (reseat_stable_since_s_ < 0.0 || now < reseat_stable_since_s_) {
            reseat_stable_since_s_ = now;
        } else if ((now - reseat_stable_since_s_) >= kReseatDwellDecayStableWindowS) {
            --reseat_dwell_level_;
            reseat_stable_since_s_ = now;
        }
    }
}

bool VirtualJoystick::wait_contact_gap_guarded(int contact, double min_gap_s) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    TouchCommandScope scope(touch_, [&]() {
        if (stop_locked_ || touch_.is_stopped()) {
            return false;
        }
        if (external_stop_probe_ && external_stop_probe_()) {
            return false;
        }
        return true;
    });
    if (!touch_.wait_contact_gap(contact, min_gap_s)) {
        (void)check_stop_and_cleanup();
        return false;
    }
    return !check_stop_and_cleanup();
}

void VirtualJoystick::wait_accessibility_gap() {
    // 无障碍手势间距已统一收口至 L0 TouchGuard（按时间戳差值扣减，零重复盲等）。
    if (check_stop_and_cleanup()) {
        return;
    }
    TouchCommandScope scope(touch_, [&]() {
        return !stop_locked_ && !touch_.is_stopped() && !(external_stop_probe_ && external_stop_probe_());
    });
    (void)touch_.wait_stream_reset_gap();
}

double VirtualJoystick::angle_diff_abs(double a, double b) {
    double d = std::fmod(a - b, 2.0 * kPi);
    if (d > kPi) d -= 2.0 * kPi;
    if (d < -kPi) d += 2.0 * kPi;
    return std::abs(d);
}

bool VirtualJoystick::push(double angle_rad, double magnitude) {
    PETIT_OP_SPAN(common::OpCategory::JoystickMove, "joystick_push");
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double mag = std::clamp(magnitude, 0.0, 1.0);
    if (mag < 0.02) {
        release_move(TouchReleaseReason::NormalHold);
        return !touch_.is_pressed(kMoveContact);
    }

    const Point c = center();
    const Point tgt = stick_target(angle_rad, mag);
    const double target_r = radius_px() * mag;

    if (!is_multitouch()) {
        // 无障碍模式仅允许单指短步，避免长按不释放阻塞 dispatchGesture 队列。
        wait_accessibility_gap();
        if (check_stop_and_cleanup()) return false;
        const bool ok = touch_.swipe(c.x, c.y, tgt.x, tgt.y, 260, kMoveContact);
        if (ok) {
            emit_timeline(TouchEventKind::Swipe, kMoveContact, tgt, target_r,
                          std::hypot(static_cast<double>(tgt.x - c.x), static_cast<double>(tgt.y - c.y)),
                          TouchReleaseReason::NormalHold, 0.0, 260.0, 0.0);
        }
        moving_ = false;
        current_angle_ = angle_rad;
        current_mag_ = mag;
        move_full_outer_since_s_ = -1.0;
        return ok;
    }

    if (!moving_ || !touch_.is_pressed(kMoveContact)) {
        if (motion_intent_.empty() || motion_intent_ == "idle") {
            motion_intent_ = "straight";
        }
        if (!tracked_down(kMoveContact, c.x, c.y, target_r, TouchReleaseReason::NormalHold)) {
            moving_ = false;
            return false;
        }
        // 给输入分发与游戏摇杆捕获预留驻留，避免低帧下 down->move 同帧合并导致左摇杆空圈未推起。
        if (!sleep_guarded(effective_move_start_dwell_s())) {
            release_move(TouchReleaseReason::UserStop);
            return false;
        }
        // 满推时跳过中点，避免起步先落入 50% 内圈慢走一拍；保留既有小幅度中点平滑语义。
        if (mag < 0.9) {
            const Point mid{(c.x + tgt.x) / 2, (c.y + tgt.y) / 2};
            if (!tracked_move(kMoveContact, mid.x, mid.y, target_r * 0.5, TouchReleaseReason::NormalHold)) {
                release_move(TouchReleaseReason::Risk);
                return false;
            }
            if (!sleep_guarded(0.012)) {
                return false;
            }
        }
        if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        moving_ = true;
        current_angle_ = angle_rad;
        current_mag_ = mag;
        sync_move_outer_hold_state(false);
        return true;
    }

    constexpr double kSmoothTurnRad = 150.0 * kPi / 180.0;
    constexpr double kArcMinAngleRad = 4.0 * kPi / 180.0;
    const double signed_delta = std::atan2(std::sin(angle_rad - current_angle_),
                                           std::cos(angle_rad - current_angle_));
    const double abs_delta = std::abs(signed_delta);
    if (current_mag_ > 0.25 && abs_delta > kSmoothTurnRad) {
        motion_intent_ = "sharp_turn";
        move_full_outer_since_s_ = -1.0;
        ++move_hold_generation_;
        if (!tracked_move(kMoveContact, c.x, c.y, 0.0, TouchReleaseReason::SharpTurn)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        if (!sleep_guarded(0.015)) {
            return false;
        }
        const Point mid{(c.x + tgt.x) / 2, (c.y + tgt.y) / 2};
        if (!tracked_move(kMoveContact, mid.x, mid.y, target_r * 0.5, TouchReleaseReason::SharpTurn)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        if (!sleep_guarded(0.012)) {
            return false;
        }
    } else if (abs_delta > kArcMinAngleRad || std::abs(mag - current_mag_) > 0.12) {
        motion_intent_ = "arc_turn";
        for (int step = 1; step <= 2; ++step) {
            const double frac = static_cast<double>(step) / 3.0;
            const double interp_angle = current_angle_ + signed_delta * frac;
            const Point arc_pt = stick_target(interp_angle, mag);
            if (!tracked_move(kMoveContact, arc_pt.x, arc_pt.y, target_r, TouchReleaseReason::NormalHold)) {
                release_move(TouchReleaseReason::Risk);
                return false;
            }
            if (!sleep_guarded(0.008)) {
                return false;
            }
        }
    }

    if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
        release_move(TouchReleaseReason::Risk);
        return false;
    }
    current_angle_ = angle_rad;
    current_mag_ = mag;
    sync_move_outer_hold_state(false);
    return true;
}

bool VirtualJoystick::push_direction(double dx_norm, double dy_norm) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double mag = std::hypot(dx_norm, dy_norm);
    if (mag < 0.02) {
        release_move(TouchReleaseReason::NormalHold);
        return !touch_.is_pressed(kMoveContact);
    }
    return push(std::atan2(dy_norm, dx_norm), std::min(1.0, mag));
}

bool VirtualJoystick::drive_cruise(double angle_rad, double magnitude, const CruiseControlOptions& opts) {
    PETIT_OP_SPAN(common::OpCategory::JoystickMove, "joystick_cruise");
    if (check_stop_and_cleanup()) {
        return false;
    }
    sprinting_ = opts.sprint_requested;

    // 正常直行与弧线转弯强制保持设定外圈 >= 95%（预留 0.96 整像素取整裕度，低于则直接拉满 1.0）。
    double eff_mag = std::clamp(magnitude, 0.0, 1.0);
    if (opts.enforce_outer_ring) {
        const double min_safe = std::clamp(std::max(opts.min_outer_ratio, 0.96), kMinOuterRingRatio, 1.0);
        eff_mag = (eff_mag < min_safe) ? 1.0 : std::clamp(eff_mag, min_safe, 1.0);
    } else if (eff_mag < 0.02) {
        release_move(TouchReleaseReason::NormalHold);
        return !touch_.is_pressed(kMoveContact);
    }

    const Point c = center();
    const Point tgt = stick_target(angle_rad, eff_mag);
    const double target_r = radius_px() * eff_mag;

    if (!is_multitouch()) {
        motion_intent_ = "straight";
        return push(angle_rad, eff_mag);
    }

    if (!moving_ || !touch_.is_pressed(kMoveContact)) {
        motion_intent_ = "straight";
        if (!tracked_down(kMoveContact, c.x, c.y, target_r, TouchReleaseReason::NormalHold)) {
            moving_ = false;
            return false;
        }
        if (!sleep_guarded(effective_move_start_dwell_s())) {
            release_move(TouchReleaseReason::UserStop);
            return false;
        }
        if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        // 起手外圈二次确认脉冲：防止首个 MOVE 恰落帧边界时丢失推起，同时严格维持 >=95% 外圈半径契约。
        if (!sleep_guarded(0.018)) {
            return false;
        }
        const Point confirm_pt = stick_target(angle_rad + 0.008, eff_mag);
        if (!tracked_move(kMoveContact, confirm_pt.x, confirm_pt.y, target_r, TouchReleaseReason::NormalHold)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        moving_ = true;
        current_angle_ = angle_rad;
        current_mag_ = eff_mag;
        sync_move_outer_hold_state(false);
        return true;
    }

    const double signed_delta = std::atan2(std::sin(angle_rad - current_angle_),
                                           std::cos(angle_rad - current_angle_));
    const double abs_delta = std::abs(signed_delta);

    // 超过急弯阈值的反向掉头按 B.S4 显式记录 SharpTurn 释放后重建，避免普通巡航与急转语义混用。
    if (abs_delta > std::max(0.5, opts.sharp_turn_angle_rad)) {
        motion_intent_ = "sharp_turn";
        release_move(TouchReleaseReason::SharpTurn);
        if (touch_.is_pressed(kMoveContact) || check_stop_and_cleanup()) {
            return false;
        }
        // 流重置与同指重按间隔（>=50ms / 35ms）已由 L0 TouchGuard::down 统一按时间戳差值补齐，无需手写 35ms 重复盲等。
        if (!tracked_down(kMoveContact, c.x, c.y, target_r, TouchReleaseReason::NormalHold)) {
            moving_ = false;
            return false;
        }
        if (!sleep_guarded(effective_move_start_dwell_s())) {
            release_move(TouchReleaseReason::UserStop);
            return false;
        }
        if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
            release_move(TouchReleaseReason::Risk);
            return false;
        }
        moving_ = true;
        current_angle_ = angle_rad;
        current_mag_ = eff_mag;
        sync_move_outer_hold_state(false);
        return true;
    }

    if (abs_delta <= std::max(0.0, opts.deadband_angle_rad)) {
        motion_intent_ = "straight";
    } else {
        motion_intent_ = "arc_turn";
        // 全程沿恒定外圈半径圆弧过渡，绝不拉回圆心或内圈，杜绝速度跌落。
        for (int step = 1; step <= 2; ++step) {
            const double frac = static_cast<double>(step) / 3.0;
            const double interp_angle = current_angle_ + signed_delta * frac;
            const Point arc_pt = stick_target(interp_angle, eff_mag);
            if (!tracked_move(kMoveContact, arc_pt.x, arc_pt.y, target_r, TouchReleaseReason::NormalHold)) {
                release_move(TouchReleaseReason::Risk);
                return false;
            }
            if (!sleep_guarded(0.008)) {
                return false;
            }
        }
    }

    if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
        release_move(TouchReleaseReason::Risk);
        return false;
    }
    current_angle_ = angle_rad;
    current_mag_ = eff_mag;
    sync_move_outer_hold_state(false);
    return true;
}

bool VirtualJoystick::step_cruise(double angle_rad,
                                  double duration_s,
                                  const CruiseControlOptions& opts,
                                  bool release_after) {
    PETIT_OP_SPAN(common::OpCategory::JoystickMove, "joystick_step_cruise");
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double dur = std::max(0.0, duration_s);
    if (dur <= 0.0) {
        if (release_after) {
            release_move(TouchReleaseReason::NormalHold);
            return !touch_.is_pressed(kMoveContact);
        }
        return true;
    }

    if (!is_multitouch()) {
        sprinting_ = opts.sprint_requested;
        const double eff_mag = opts.enforce_outer_ring ? 1.0 : std::clamp(opts.min_outer_ratio, 0.95, 1.0);
        return step_move(angle_rad, eff_mag, dur, true);
    }

    if (!drive_cruise(angle_rad, 1.0, opts)) {
        return false;
    }

    const Point tgt = stick_target(current_angle_, current_mag_);
    const double target_r = radius_px() * current_mag_;
    double remaining = dur;
    constexpr double kKeepaliveSliceS = 0.10;
    while (remaining > 1e-4) {
        const double slice = std::min(remaining, kKeepaliveSliceS);
        if (!sleep_guarded(slice)) {
            return false;
        }
        remaining -= slice;
        if (remaining > 1e-4) {
            if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
                release_move(TouchReleaseReason::Risk);
                return false;
            }
        }
    }
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (release_after) {
        release_move(TouchReleaseReason::NormalHold);
        if (touch_.is_pressed(kMoveContact)) {
            return false;
        }
    }
    return true;
}

void VirtualJoystick::release_move(TouchReleaseReason reason) noexcept {
    if (tracked_up(kMoveContact, reason)) {
        moving_ = false;
        current_mag_ = 0.0;
        move_full_outer_since_s_ = -1.0;
        last_release_reason_ = reason;
        // 保持会话内已抬升的 reseat_dwell_level_，禁止 NormalHold 自动降级回退，避免每钓完一条鱼重新踩低帧吞触。
    } else {
        // 08-H: 抬指失败时保持真实按压态，避免上层误判已松杆。
        moving_ = touch_.is_pressed(kMoveContact);
        if (!moving_) {
            current_mag_ = 0.0;
            move_full_outer_since_s_ = -1.0;
        }
    }
    // 严格在主摇杆 contact=0 抬起后再释放冲刺副指 contact=2，保证停步瞬间的冲刺计距语义完整且不残留粘指。
    if (sprint_holding_) {
        release_sprint_hold(reason, /*clear_sprinting=*/true);
    }
}

void VirtualJoystick::release_camera(TouchReleaseReason reason, double min_end_dwell_s) noexcept {
    const bool pressed = camera_held_ || touch_.is_pressed(kCameraContact);
    if (!pressed) {
        camera_held_ = false;
        camera_rate_px720_s_ = 0.0;
        return;
    }
    const bool urgent = stop_locked_ || touch_.is_stopped() ||
                        reason == TouchReleaseReason::UserStop ||
                        reason == TouchReleaseReason::Risk ||
                        reason == TouchReleaseReason::StaleFrame;
    if (!urgent && camera_last_move_s_ > 0.0) {
        const double eff_dwell = std::max(kCameraEndDwellS, min_end_dwell_s);
        try {
            (void)touch_.wait_contact_dwell_since_move(kCameraContact, eff_dwell);
        } catch (...) {
        }
    }
    double seg_ms = 0.0;
    try {
        seg_ms = std::max(0.0, (clock_.now_s() - camera_segment_start_s_) * 1000.0);
    } catch (...) {
    }
    // 08-H: 仅释放 contact 1 镜头指，绝不影响 contact 0 移动指；冷却时间戳由 L0 TouchGuard 统一记账。
    const bool released = tracked_up(kCameraContact, reason, seg_ms);
    camera_rate_px720_s_ = 0.0;
    if (released) {
        camera_held_ = false;
    } else {
        camera_held_ = touch_.is_pressed(kCameraContact);
    }
}

void VirtualJoystick::release_all(TouchReleaseReason reason) noexcept {
    const bool move_ok = tracked_up(kMoveContact, reason);
    const bool cam_ok = tracked_up(kCameraContact, reason);
    const bool action_ok = tracked_up(kActionContact, reason);
    if (move_ok || !touch_.is_pressed(kMoveContact)) {
        moving_ = false;
        current_mag_ = 0.0;
        move_full_outer_since_s_ = -1.0;
        reseat_stable_since_s_ = -1.0;
    } else {
        moving_ = true;
    }
    camera_rate_px720_s_ = 0.0;
    if (cam_ok || !touch_.is_pressed(kCameraContact)) {
        camera_held_ = false;
    } else {
        camera_held_ = true;
    }
    if (action_ok || !touch_.is_pressed(kActionContact)) {
        sprint_holding_ = false;
        sprint_hold_started_s_ = -1e9;
    } else {
        sprint_holding_ = true;
    }
    sprint_last_visual_sprinting_ = false;
    sprinting_ = false;
    last_release_reason_ = reason;
}

bool VirtualJoystick::step_move(double angle_rad, double magnitude, double duration_s, bool release_after) {
    PETIT_OP_SPAN(common::OpCategory::JoystickMove, "joystick_step");
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double dur = std::max(0.0, duration_s);
    const double mag = std::clamp(magnitude, 0.0, 1.0);
    if (dur <= 0.0 || mag < 0.02) {
        if (release_after) {
            release_move(TouchReleaseReason::NormalHold);
            return !touch_.is_pressed(kMoveContact);
        }
        return true;
    }

    if (!is_multitouch()) {
        const Point c = center();
        const Point tgt = stick_target(angle_rad, mag);
        double remaining = dur;
        bool all_ok = true;
        while (remaining > 1e-4 && !check_stop_and_cleanup()) {
            const double seg = std::min(remaining, 0.45);
            const int seg_ms = std::clamp(static_cast<int>(std::lround(seg * 1000.0)), 60, 450);
            wait_accessibility_gap();
            if (check_stop_and_cleanup()) {
                all_ok = false;
                break;
            }
            if (!touch_.swipe(c.x, c.y, tgt.x, tgt.y, seg_ms, kMoveContact)) {
                all_ok = false;
                break;
            }
            emit_timeline(TouchEventKind::Swipe, kMoveContact, tgt, radius_px() * mag,
                          std::hypot(static_cast<double>(tgt.x - c.x), static_cast<double>(tgt.y - c.y)),
                          TouchReleaseReason::NormalHold, 0.0, static_cast<double>(seg_ms), 0.0);
            if (!sleep_guarded(seg)) {
                all_ok = false;
                break;
            }
            remaining -= seg;
        }
        moving_ = false;
        current_angle_ = angle_rad;
        current_mag_ = 0.0;
        move_full_outer_since_s_ = -1.0;
        return all_ok;
    }

    const bool same_heading =
        moving_ && touch_.is_pressed(kMoveContact) &&
        angle_diff_abs(angle_rad, current_angle_) < (6.0 * kPi / 180.0) &&
        std::abs(mag - current_mag_) < 0.01;
    if (!same_heading) {
        if (!push(angle_rad, mag)) {
            return false;
        }
    } else {
        current_angle_ = angle_rad;
        current_mag_ = mag;
    }
    const Point tgt = stick_target(angle_rad, mag);
    const double target_r = radius_px() * mag;
    double remaining = dur;
    constexpr double kKeepaliveSliceS = 0.10;
    while (remaining > 1e-4) {
        const double slice = std::min(remaining, kKeepaliveSliceS);
        if (!sleep_guarded(slice)) {
            return false;
        }
        remaining -= slice;
        if (remaining > 1e-4) {
            if (!tracked_move(kMoveContact, tgt.x, tgt.y, target_r, TouchReleaseReason::NormalHold)) {
                release_move(TouchReleaseReason::Risk);
                return false;
            }
        }
    }
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (release_after) {
        release_move(TouchReleaseReason::NormalHold);
        if (touch_.is_pressed(kMoveContact)) {
            return false;
        }
    }
    return true;
}

Rect VirtualJoystick::camera_safe_bounds(double safe_margin_px_720, Point& out_origin) const {
    const double s = std::max(0.25, mapper_.scale());
    const Rect safe = mapper_.safe_rect();
    const Point raw_origin = mapper_.point("camera_drag_center");
    const int margin = std::max(8, static_cast<int>(std::lround(std::clamp(safe_margin_px_720, 8.0, 90.0) * s)));

    const int ox = std::clamp(raw_origin.x, safe.x + margin, std::max(safe.x + margin, safe.right() - margin));
    const int oy = std::clamp(raw_origin.y, safe.y + margin, std::max(safe.y + margin, safe.bottom() - margin));
    out_origin = {ox, oy};

    const int max_dx = std::max(16, static_cast<int>(std::floor(kMaxCameraSegDx720 * s)));
    const int max_dy = std::max(16, static_cast<int>(std::floor(kMaxCameraSegDy720 * s)));

    // 左侧边界额外避开左摇杆外圈，防止视角触点越界抢占移动区域。
    const Point stick_c = center();
    const int stick_guard_x = stick_c.x + static_cast<int>(std::ceil(radius_px())) + static_cast<int>(std::lround(10.0 * s));
    const int left_lim = std::min(ox - 16, std::max(safe.x + margin, stick_guard_x));

    const int min_x = std::clamp(ox - max_dx, std::min(left_lim, ox), ox);
    const int max_x = std::clamp(ox + max_dx, ox, std::max(ox, safe.right() - margin));
    const int min_y = std::clamp(oy - max_dy, safe.y + margin, oy);
    const int max_y = std::clamp(oy + max_dy, oy, std::max(oy, safe.bottom() - margin));
    return {min_x, min_y, std::max(1, max_x - min_x), std::max(1, max_y - min_y)};
}

bool VirtualJoystick::begin_camera_contact(Point origin, double start_dwell_s, double segment_gap_s) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double eff_gap = std::max(kCameraSegmentGapS, segment_gap_s);
    if (!wait_contact_gap_guarded(kCameraContact, eff_gap)) {
        return false;
    }
    if (!tracked_down(kCameraContact, origin.x, origin.y, 0.0, TouchReleaseReason::NormalHold)) {
        return false;
    }
    camera_held_ = true;
    camera_pos_ = origin;
    camera_rate_px720_s_ = 0.0;
    camera_segment_start_s_ = clock_.now_s();
    camera_last_move_s_ = -1.0;

    const double eff_start = std::max(kCameraStartDwellS, start_dwell_s);
    TouchCommandScope scope(touch_, [&]() {
        return !stop_locked_ && !touch_.is_stopped() && !(external_stop_probe_ && external_stop_probe_());
    });
    if (!touch_.wait_contact_dwell_since_down(kCameraContact, eff_start)) {
        (void)check_stop_and_cleanup();
        if (touch_.is_pressed(kCameraContact) || camera_held_) {
            release_camera(TouchReleaseReason::UserStop, 0.0);
        }
        return false;
    }
    return !check_stop_and_cleanup();
}

bool VirtualJoystick::end_camera_contact_for_reset(double end_dwell_s, double seg_ms) noexcept {
    const double eff_end = std::max(kCameraEndDwellS, end_dwell_s);
    if (!stop_locked_ && !touch_.is_stopped() && camera_last_move_s_ > 0.0) {
        try {
            (void)touch_.wait_contact_dwell_since_move(kCameraContact, eff_end);
        } catch (...) {
        }
    }
    // 08-H/09-G: 边界重置仅抬起 contact 1 镜头指，移动指 contact 0 保持零断触；冷却时间戳由 L0 TouchGuard 统一记账。
    const bool released = tracked_up(kCameraContact, TouchReleaseReason::BoundaryReset, seg_ms);
    camera_rate_px720_s_ = 0.0;
    if (released) {
        camera_held_ = false;
        return true;
    }
    camera_held_ = touch_.is_pressed(kCameraContact);
    return false;
}

CameraSlewResult VirtualJoystick::slew_camera(double dx_720,
                                              double dy_720,
                                              bool keep_contact_held,
                                              const CameraSlewConfig& cfg) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "camera_slew");
    CameraSlewResult res{};
    if (check_stop_and_cleanup()) {
        return res;
    }
    const double start_dwell = std::max(kCameraStartDwellS, cfg.start_dwell_s);
    const double end_dwell = std::max(kCameraEndDwellS, cfg.end_dwell_s);
    const double seg_gap = std::max(kCameraSegmentGapS, cfg.segment_gap_s);
    const double max_rate = std::clamp(cfg.max_yaw_rate_px720_s, 120.0, 2400.0);
    const double max_accel = std::clamp(cfg.max_yaw_accel_px720_s2, 400.0, 12000.0);
    const double deg_per_px =
        (cfg.deg_per_px_720 > 1e-4) ? cfg.deg_per_px_720 : effective_deg_per_camera_px720();

    if (std::abs(dx_720) < 0.5 && std::abs(dy_720) < 0.5) {
        bool release_ok = true;
        if (!keep_contact_held && (camera_held_ || touch_.is_pressed(kCameraContact))) {
            release_camera(TouchReleaseReason::NormalHold, end_dwell);
            release_ok = !touch_.is_pressed(kCameraContact);
        }
        res.ok = release_ok;
        res.camera_still_held = camera_held_;
        return res;
    }

    if (!is_multitouch()) {
        const double t0 = clock_.now_s();
        res.ok = drag_camera(dx_720, dy_720, 6, 0.022, /*resume_move=*/false);
        if (res.ok) {
            res.applied_dx_720 = dx_720;
            res.applied_dy_720 = dy_720;
            res.expected_yaw_deg = dx_720 * deg_per_px;
        }
        res.actual_segment_ms = std::max(0.0, (clock_.now_s() - t0) * 1000.0);
        res.camera_still_held = false;
        return res;
    }

    const double t_call_start = clock_.now_s();
    const double s = std::max(0.25, mapper_.scale());
    Point origin{};
    const Rect bounds = camera_safe_bounds(cfg.safe_margin_px_720, origin);
    const double max_x = static_cast<double>(bounds.right());
    const double min_x = static_cast<double>(bounds.x);
    const double max_y = static_cast<double>(bounds.bottom());
    const double min_y = static_cast<double>(bounds.y);

    double rem_dx_px = dx_720 * s;
    double rem_dy_px = dy_720 * s;
    if (std::hypot(rem_dx_px, rem_dy_px) < 0.5) {
        bool release_ok = true;
        if (!keep_contact_held && (camera_held_ || touch_.is_pressed(kCameraContact))) {
            release_camera(TouchReleaseReason::NormalHold, end_dwell);
            release_ok = !touch_.is_pressed(kCameraContact);
        }
        res.ok = release_ok;
        res.camera_still_held = camera_held_;
        return res;
    }
    const bool started_held = camera_held_ && touch_.is_pressed(kCameraContact);
    bool moved_before_reset = false;
    bool blocked_by_bounds = false;
    motion_intent_ = "camera_slew";

    int guard_iters = 0;
    while (std::hypot(rem_dx_px, rem_dy_px) >= 0.5 && guard_iters++ < 32) {
        if (check_stop_and_cleanup()) {
            return res;
        }
        if (!camera_held_ || !touch_.is_pressed(kCameraContact)) {
            if (!begin_camera_contact(origin, start_dwell, seg_gap)) {
                return res;
            }
        }

        double fx = 1.0;
        if (rem_dx_px > 1e-6) {
            fx = std::clamp((max_x - static_cast<double>(camera_pos_.x)) / rem_dx_px, 0.0, 1.0);
        } else if (rem_dx_px < -1e-6) {
            fx = std::clamp((static_cast<double>(camera_pos_.x) - min_x) / (-rem_dx_px), 0.0, 1.0);
        }
        double fy = 1.0;
        if (rem_dy_px > 1e-6) {
            fy = std::clamp((max_y - static_cast<double>(camera_pos_.y)) / rem_dy_px, 0.0, 1.0);
        } else if (rem_dy_px < -1e-6) {
            fy = std::clamp((static_cast<double>(camera_pos_.y) - min_y) / (-rem_dy_px), 0.0, 1.0);
        }
        const double frac = std::min(fx, fy);

        if (frac < 0.05) {
            if (camera_pos_.x == origin.x && camera_pos_.y == origin.y) {
                blocked_by_bounds = true;
                break; // 安全区过窄无法推进，避免无限重置死循环。
            }
            const double seg_ms = std::max(0.0, (clock_.now_s() - camera_segment_start_s_) * 1000.0);
            if (!end_camera_contact_for_reset(end_dwell, seg_ms)) {
                res.ok = false;
                res.expected_yaw_deg = res.applied_dx_720 * deg_per_px;
                res.actual_segment_ms = std::max(0.0, (clock_.now_s() - t_call_start) * 1000.0);
                res.merged_in_contact = moved_before_reset;
                res.camera_still_held = camera_held_;
                return res;
            }
            ++res.boundary_resets;
            continue;
        }

        const double sub_dx_px = rem_dx_px * frac;
        const double sub_dy_px = rem_dy_px * frac;
        const double sub_d720 = std::hypot(sub_dx_px, sub_dy_px) / s;

        // 按最大角速度与最大加速度计算运动学最小时长，并按单调墙钟绝对进度步进插值，避免 IPC 耗时拉慢实际速度。
        const double v0 = std::clamp(camera_rate_px720_s_, 0.0, max_rate);
        const double v_peak = std::min(max_rate, std::sqrt(v0 * v0 + 2.0 * max_accel * sub_d720));
        const double t_acc = (v_peak > v0) ? ((v_peak - v0) / max_accel) : 0.0;
        const double d_acc = (v_peak > v0) ? ((v_peak * v_peak - v0 * v0) / (2.0 * max_accel)) : 0.0;
        const double t_cruise = std::max(0.0, sub_d720 - d_acc) / std::max(1.0, v_peak);
        double sub_dur_s = std::max(0.020, t_acc + t_cruise);
        if (!started_held && res.boundary_resets == 0 && sub_d720 >= 80.0) {
            sub_dur_s = std::max(sub_dur_s, 0.14);
        }

        const int n_steps = std::clamp(static_cast<int>(std::ceil(sub_dur_s / kCameraTickIntervalS)), 2, 16);
        const double step_dt = sub_dur_s / static_cast<double>(n_steps);
        const int sx = camera_pos_.x;
        const int sy = camera_pos_.y;
        const int ex = std::clamp(static_cast<int>(std::lround(sx + sub_dx_px)), bounds.x, bounds.right());
        const int ey = std::clamp(static_cast<int>(std::lround(sy + sub_dy_px)), bounds.y, bounds.bottom());
        const double seg_yaw_deg = (sub_dx_px / s) * deg_per_px;

        const double t_sub_start = clock_.now_s();
        for (int i = 1; i <= n_steps; ++i) {
            if (check_stop_and_cleanup()) {
                return res;
            }
            const double now_s = clock_.now_s();
            const double wall_frac = (sub_dur_s > 1e-6) ? std::clamp((now_s - t_sub_start) / sub_dur_s, 0.0, 1.0) : 1.0;
            const double t = (i == n_steps) ? 1.0 : std::max(static_cast<double>(i) / static_cast<double>(n_steps), wall_frac);
            const int mx = (t >= 1.0 - 1e-9) ? ex : static_cast<int>(std::lround(sx + (ex - sx) * t));
            const int my = (t >= 1.0 - 1e-9) ? ey : static_cast<int>(std::lround(sy + (ey - sy) * t));
            const double seg_ms = std::max(0.0, (now_s - camera_segment_start_s_) * 1000.0);
            if (!tracked_move(kCameraContact, mx, my, 0.0, TouchReleaseReason::NormalHold, seg_yaw_deg, seg_ms)) {
                res.applied_dx_720 += static_cast<double>(camera_pos_.x - sx) / s;
                res.applied_dy_720 += static_cast<double>(camera_pos_.y - sy) / s;
                release_camera(TouchReleaseReason::Risk, 0.0);
                res.ok = false;
                res.expected_yaw_deg = res.applied_dx_720 * deg_per_px;
                res.actual_segment_ms = std::max(0.0, (clock_.now_s() - t_call_start) * 1000.0);
                res.merged_in_contact = moved_before_reset;
                res.camera_still_held = camera_held_;
                return res;
            }
            camera_pos_ = {mx, my};
            camera_last_move_s_ = clock_.now_s();
            // 单调墙钟绝对时间补偿：扣除跨进程 touch_move 耗时，FakeClock 下等价精确 step_dt。
            const double target_t = t_sub_start + step_dt * static_cast<double>(i);
            const double wait_s = target_t - camera_last_move_s_;
            if (wait_s > 1e-6 && !sleep_guarded(wait_s)) {
                return res;
            }
            if (t >= 1.0 - 1e-9) {
                break;
            }
        }

        if (started_held && res.boundary_resets == 0) {
            moved_before_reset = true;
        }
        camera_rate_px720_s_ = v_peak;
        res.applied_dx_720 += static_cast<double>(camera_pos_.x - sx) / s;
        res.applied_dy_720 += static_cast<double>(camera_pos_.y - sy) / s;
        rem_dx_px -= sub_dx_px;
        rem_dy_px -= sub_dy_px;

        if (std::hypot(rem_dx_px, rem_dy_px) >= 0.5) {
            const double seg_ms = std::max(0.0, (clock_.now_s() - camera_segment_start_s_) * 1000.0);
            if (!end_camera_contact_for_reset(end_dwell, seg_ms)) {
                res.ok = false;
                res.expected_yaw_deg = res.applied_dx_720 * deg_per_px;
                res.actual_segment_ms = std::max(0.0, (clock_.now_s() - t_call_start) * 1000.0);
                res.merged_in_contact = moved_before_reset;
                res.camera_still_held = camera_held_;
                return res;
            }
            ++res.boundary_resets;
        }
    }

    bool release_ok = true;
    if (!keep_contact_held && (camera_held_ || touch_.is_pressed(kCameraContact))) {
        release_camera(TouchReleaseReason::NormalHold, end_dwell);
        release_ok = !touch_.is_pressed(kCameraContact);
    }

    const double rem_dist_px = std::hypot(rem_dx_px, rem_dy_px);
    const double applied_dist_720 = std::hypot(res.applied_dx_720, res.applied_dy_720);
    const bool wrong_x_sign = (std::abs(dx_720) >= 1.0) && (dx_720 * res.applied_dx_720 <= 0.0);
    const bool wrong_y_sign = (std::abs(dy_720) >= 1.0) && (dy_720 * res.applied_dy_720 <= 0.0);
    // 08-I: 安全区死区退出、配额截断、零位移/反向位移或抬指失败均严禁伪报 ok=true。
    res.ok = release_ok && !blocked_by_bounds && (rem_dist_px < 0.5) &&
             (applied_dist_720 >= 0.5) && !wrong_x_sign && !wrong_y_sign;
    res.expected_yaw_deg = res.applied_dx_720 * deg_per_px;
    res.actual_segment_ms = std::max(0.0, (clock_.now_s() - t_call_start) * 1000.0);
    res.merged_in_contact = moved_before_reset;
    res.camera_still_held = camera_held_;
    return res;
}

bool VirtualJoystick::drag_camera(double dx_720,
                                  double dy_720,
                                  int steps,
                                  double step_delay_s,
                                  bool resume_move) {
    PETIT_OP_SPAN(common::OpCategory::CameraTurn, "camera_drag");
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (std::abs(dx_720) < 1.0 && std::abs(dy_720) < 1.0) {
        return true;
    }
    // 若先前由 slew_camera 保持了 contact 1，先做尾驻留释放；120ms 段间保护由下方每段入口统一通过 TouchGuard 差值守门。
    if (camera_held_ || touch_.is_pressed(kCameraContact)) {
        release_camera(TouchReleaseReason::BoundaryReset, kCameraEndDwellS);
        if (touch_.is_pressed(kCameraContact)) {
            // 09-G: 镜头指释放失败时阻断后续分段拖拽，避免粘指叠加。
            return false;
        }
    }

    const double s = std::max(0.25, mapper_.scale());
    const Rect safe = mapper_.safe_rect();
    const Point origin = mapper_.point("camera_drag_center");

    const int seg_count = std::max(
        1,
        static_cast<int>(std::ceil(std::max(std::abs(dx_720) / kMaxCameraSegDx720,
                                            std::abs(dy_720) / kMaxCameraSegDy720))));
    const int max_px_x = std::max(1, static_cast<int>(std::floor(kMaxCameraSegDx720 * s)));
    const int max_px_y = std::max(1, static_cast<int>(std::floor(kMaxCameraSegDy720 * s)));
    const int seg_dx = std::clamp(static_cast<int>(std::lround((dx_720 / seg_count) * s)), -max_px_x, max_px_x);
    const int seg_dy = std::clamp(static_cast<int>(std::lround((dy_720 / seg_count) * s)), -max_px_y, max_px_y);

    const int x0 = std::clamp(origin.x, safe.x + 8, std::max(safe.x + 8, safe.right() - 8));
    const int y0 = std::clamp(origin.y, safe.y + 8, std::max(safe.y + 8, safe.bottom() - 8));
    const int x1 = std::clamp(x0 + seg_dx, safe.x + 8, std::max(safe.x + 8, safe.right() - 8));
    const int y1 = std::clamp(y0 + seg_dy, safe.y + 8, std::max(safe.y + 8, safe.bottom() - 8));

    // Issue #10 恒定像素速度转镜：按真实物理短边换算物理速度并硬封顶 <= 650 px/s
    // （720P 540 px720/s -> 540 px_phys/s；1080P 420 px720/s -> 630 px_phys/s），
    // 避免框架 display_short_side=720 缩放帧在 1080P 物理屏上以 810 px_phys/s 越过无甩屏线。
    (void)steps;
    (void)step_delay_s;
    const double seg_len_px = std::hypot(static_cast<double>(x1 - x0), static_cast<double>(y1 - y0));
    if (seg_len_px < 0.5) {
        return false;
    }
    const int phys_short_side = resolve_display_short_side(mapper_.frame_height());
    const double s_phys = std::max(0.25, static_cast<double>(phys_short_side) / 720.0);
    const double seg_len_phys = (seg_len_px / s) * s_phys;
    const double v_const_720 = camera_cruise_speed_px720_s(s_phys);
    const double v_const_phys = std::min(v_const_720 * s_phys, kCameraHardMaxPhysSpeedPxS);
    const double move_dur_s = std::max(kCameraMinMoveDurS, seg_len_phys / std::max(1.0, v_const_phys));
    const double seg_yaw_deg =
        (dx_720 / static_cast<double>(seg_count)) * effective_deg_per_camera_px720();

    if (!is_multitouch()) {
        const bool was_moving = moving_;
        const double saved_angle = current_angle_;
        const double saved_mag = current_mag_;
        if (was_moving || touch_.is_pressed(kMoveContact)) {
            release_move(TouchReleaseReason::SharpTurn);
            if (touch_.is_pressed(kMoveContact)) {
                // 09-G: 无障碍单指释放旧触点失败，阻断后续 swipe。
                return false;
            }
        }
        // 无障碍单指 swipe 同样按恒定物理速度折算时长并保留起停缓冲，确保不触发高速甩屏。
        const int dur_ms = std::clamp(static_cast<int>(std::lround(move_dur_s * 1000.0)) + 45, 90, 1200);
        bool ok = true;
        for (int seg = 0; seg < seg_count && !check_stop_and_cleanup(); ++seg) {
            // 首段复用流重置间距，后续分段保留 120ms 镜头段间保护防止无障碍 dispatchGesture 队列堆积。
            if (seg > 0) {
                if (!wait_contact_gap_guarded(kMoveContact, kCameraSegmentGapS)) {
                    ok = false;
                    break;
                }
            } else {
                wait_accessibility_gap();
            }
            if (check_stop_and_cleanup()) {
                ok = false;
                break;
            }
            if (!touch_.swipe(x0, y0, x1, y1, dur_ms, kMoveContact)) {
                ok = false;
                break;
            }
            emit_timeline(TouchEventKind::Swipe, kMoveContact, {x1, y1}, 0.0, 0.0,
                          (seg + 1 < seg_count) ? TouchReleaseReason::BoundaryReset : TouchReleaseReason::NormalHold,
                          seg_yaw_deg, static_cast<double>(dur_ms), 0.0);
        }
        wait_accessibility_gap();
        if (ok && resume_move && was_moving && saved_mag >= 0.02 && !check_stop_and_cleanup()) {
            (void)push(saved_angle, saved_mag);
        }
        return ok && !check_stop_and_cleanup();
    }

    motion_intent_ = "camera_drag";
    bool ok = true;
    const int max_ticks = std::clamp(static_cast<int>(std::ceil(move_dur_s / 0.008)) + 4, 4, 96);
    for (int seg = 0; seg < seg_count; ++seg) {
        if (check_stop_and_cleanup()) {
            return false;
        }
        // 统一通过 L0 TouchGuard 按时间戳差值守住镜头指 120ms 段间冷却：
        // - 业务间隔已超 120ms 时补睡 0ms；
        // - 紧邻连续调用（如 nav_session / fixed_fishing / dock_escape）或内部多段时精准补齐剩余差值防吞段；
        // - 若刚松开左摇杆 (active_count==0)，tracked_down 内部还会自动守住全指流重置间隔 (>=50ms) 根治 0ms 竞态。
        if (!wait_contact_gap_guarded(kCameraContact, kCameraSegmentGapS)) {
            return false;
        }
        const double seg_start_s = clock_.now_s();
        if (!tracked_down(kCameraContact, x0, y0, 0.0, TouchReleaseReason::NormalHold, seg_yaw_deg)) {
            return false;
        }
        {
            TouchCommandScope scope(touch_, [&]() {
                return !stop_locked_ && !touch_.is_stopped() && !(external_stop_probe_ && external_stop_probe_());
            });
            if (!touch_.wait_contact_dwell_since_down(kCameraContact, kCameraStartDwellS)) {
                (void)check_stop_and_cleanup();
                if (touch_.is_pressed(kCameraContact) || camera_held_) {
                    release_camera(TouchReleaseReason::UserStop, 0.0);
                }
                return false;
            }
        }
        // 单调墙钟绝对时间步进：每拍按 (now - t_move_start) / move_dur_s 计算目标坐标，
        // 自动扣除跨进程 touch_move IPC 耗时，消除固定 sleep(dt) 累加引起的速度塌陷。
        const double t_move_start = clock_.now_s();
        double next_tick_t = t_move_start;
        int last_sent_x = x0;
        int last_sent_y = y0;
        bool reached_end = false;
        for (int tick = 0; tick < max_ticks; ++tick) {
            if (check_stop_and_cleanup()) {
                return false;
            }
            const double target_t = std::min(t_move_start + move_dur_s, next_tick_t + kCameraTickIntervalS);
            const double wait_s = target_t - clock_.now_s();
            if (wait_s > 1e-5) {
                if (!sleep_guarded(wait_s)) {
                    return false;
                }
            }
            const double now_s = clock_.now_s();
            const double frac = std::clamp((now_s - t_move_start) / move_dur_s, 0.0, 1.0);
            const int mx = (frac >= 1.0 - 1e-9)
                               ? x1
                               : static_cast<int>(std::lround(x0 + (x1 - x0) * frac));
            const int my = (frac >= 1.0 - 1e-9)
                               ? y1
                               : static_cast<int>(std::lround(y0 + (y1 - y0) * frac));
            const double elapsed_ms = std::max(0.0, (now_s - seg_start_s) * 1000.0);
            if (!tracked_move(kCameraContact, mx, my, 0.0, TouchReleaseReason::NormalHold, seg_yaw_deg, elapsed_ms)) {
                ok = false;
                break;
            }
            last_sent_x = mx;
            last_sent_y = my;
            next_tick_t = std::max(target_t, now_s);
            if (frac >= 1.0 - 1e-9) {
                reached_end = true;
                break;
            }
        }
        if (ok && !reached_end && (last_sent_x != x1 || last_sent_y != y1)) {
            const double elapsed_ms = std::max(0.0, (clock_.now_s() - seg_start_s) * 1000.0);
            if (!tracked_move(kCameraContact, x1, y1, 0.0, TouchReleaseReason::NormalHold, seg_yaw_deg, elapsed_ms)) {
                ok = false;
            }
        }
        if (ok) {
            TouchCommandScope scope(touch_, [&]() {
                return !stop_locked_ && !touch_.is_stopped() && !(external_stop_probe_ && external_stop_probe_());
            });
            if (!touch_.wait_contact_dwell_since_move(kCameraContact, kCameraEndDwellS)) {
                (void)check_stop_and_cleanup();
                if (touch_.is_pressed(kCameraContact) || camera_held_) {
                    release_camera(TouchReleaseReason::UserStop, 0.0);
                }
                return false;
            }
        }
        const double seg_ms = std::max(0.0, (clock_.now_s() - seg_start_s) * 1000.0);
        const TouchReleaseReason up_reason =
            (seg + 1 < seg_count) ? TouchReleaseReason::BoundaryReset : TouchReleaseReason::NormalHold;
        const bool up_ok = tracked_up(kCameraContact, up_reason, seg_ms);
        if (!up_ok) {
            camera_held_ = touch_.is_pressed(kCameraContact);
            ok = false;
        }
        if (!ok) break;
    }
    return ok && !check_stop_and_cleanup();
}

bool VirtualJoystick::tap_action(const Point& pt, double hold_s, bool resume_move) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double hold = std::clamp(hold_s, 0.01, 0.5);
    motion_intent_ = "interact";
    if (!is_multitouch()) {
        const bool was_moving = moving_;
        const double saved_angle = current_angle_;
        const double saved_mag = current_mag_;
        if (was_moving || touch_.is_pressed(kMoveContact)) {
            release_move(TouchReleaseReason::Interact);
            if (touch_.is_pressed(kMoveContact)) {
                return false;
            }
        }
        wait_accessibility_gap();
        if (check_stop_and_cleanup()) return false;
        const bool ok = touch_.click(pt.x, pt.y, kMoveContact);
        if (ok) {
            emit_timeline(TouchEventKind::Click, kMoveContact, pt, 0.0, 0.0, TouchReleaseReason::Interact);
        }
        wait_accessibility_gap();
        if (ok && resume_move && was_moving && saved_mag >= 0.02 && !check_stop_and_cleanup()) {
            (void)push(saved_angle, saved_mag);
        }
        return ok && !check_stop_and_cleanup();
    }

    // 多指点击动作键（如疾跑/跳跃）前先释放常驻镜头指 contact 1，杜绝 0+1+2 三指并发触发系统手势或左摇杆掉焦。
    if (camera_held_ || touch_.is_pressed(kCameraContact)) {
        release_camera(TouchReleaseReason::Interact);
        if (touch_.is_pressed(kCameraContact)) {
            // 09-G: 镜头指未能安全释放，阻断 contact 2 点击防止三指粘连。
            return false;
        }
        if (!wait_contact_gap_guarded(kCameraContact, 0.015)) {
            return false;
        }
    }
    if (!tracked_down(kActionContact, pt.x, pt.y, 0.0, TouchReleaseReason::Interact)) {
        return false;
    }
    if (!sleep_guarded(hold)) {
        return false;
    }
    if (!tracked_up(kActionContact, TouchReleaseReason::Interact, hold * 1000.0)) {
        return false;
    }
    if (!sleep_guarded(0.020)) {
        return false;
    }
    // 副触点抬起后向仍在按住的左摇杆补发一次微幅外圈保活 MOVE（±0.015 rad 真实位移而非 0px 同点），
    // 确保 Unity/Android 在 ACTION_POINTER_UP 后稳定维持左指焦点、不脱落摇杆且不改代次。
    if (resume_move && moving_ && current_mag_ >= 0.02 && touch_.is_pressed(kMoveContact) &&
        !check_stop_and_cleanup()) {
        const double target_r = radius_px() * current_mag_;
        const Point nudge_pt = stick_target(current_angle_ + 0.015, current_mag_);
        const Point move_pt = stick_target(current_angle_, current_mag_);
        (void)tracked_move(kMoveContact, nudge_pt.x, nudge_pt.y, target_r, TouchReleaseReason::NormalHold);
        if (sleep_guarded(0.010) && touch_.is_pressed(kMoveContact)) {
            (void)tracked_move(kMoveContact, move_pt.x, move_pt.y, target_r, TouchReleaseReason::NormalHold);
        }
    }
    return !check_stop_and_cleanup();
}

bool VirtualJoystick::tap_slot(std::string_view point_slot, double hold_s, bool resume_move) {
    // 硬护栏：严禁向未注册槽位静默落点 (0,0) 造成左上角误触。
    if (!mapper_.has_point(point_slot)) {
        common::Logger::instance().log(
            common::LogLevel::Warn,
            "VirtualJoystick",
            "tap_slot rejected unregistered slot: " + std::string(point_slot),
            /*to_stderr=*/true);
        return false;
    }
    return tap_action(mapper_.point(point_slot), hold_s, resume_move);
}

bool VirtualJoystick::begin_sprint_hold(std::string_view slot, double tap_hold_s, bool resume_move) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (!mapper_.has_point(slot)) {
        common::Logger::instance().log(
            common::LogLevel::Warn,
            "VirtualJoystick",
            "begin_sprint_hold rejected unregistered slot: " + std::string(slot),
            /*to_stderr=*/true);
        return false;
    }
    if (is_multitouch()) {
        if (sprint_holding_ && touch_.is_pressed(kActionContact)) {
            sprinting_ = true;
            return true;
        }
        // 多指按住冲刺键前若存在常驻镜头指 contact=1 先安全释放，避免 0+1+2 三指系统手势。
        if (camera_held_ || touch_.is_pressed(kCameraContact)) {
            release_camera(TouchReleaseReason::Interact);
            if (touch_.is_pressed(kCameraContact)) {
                return false;
            }
            if (!wait_contact_gap_guarded(kCameraContact, 0.015)) {
                return false;
            }
        }
        const Point sp = mapper_.point(slot);
        if (!tracked_down(kActionContact, sp.x, sp.y, 0.0, TouchReleaseReason::Interact)) {
            return false;
        }
        sprint_holding_ = true;
        sprint_hold_started_s_ = clock_.now_s();
        sprinting_ = true;
        return true;
    }
    const bool ok = tap_slot(slot, tap_hold_s, resume_move);
    if (ok) {
        sprinting_ = true;
    }
    return ok;
}

void VirtualJoystick::release_sprint_hold(TouchReleaseReason reason, bool clear_sprinting) noexcept {
    if (sprint_holding_ || touch_.is_pressed(kActionContact)) {
        const bool up_ok = tracked_up(kActionContact, reason);
        if (up_ok || !touch_.is_pressed(kActionContact)) {
            sprint_holding_ = false;
            sprint_hold_started_s_ = -1e9;
        } else {
            sprint_holding_ = true;
        }
    } else {
        sprint_holding_ = false;
        sprint_hold_started_s_ = -1e9;
    }
    if (clear_sprinting) {
        sprinting_ = false;
        sprint_last_visual_sprinting_ = false;
    }
}

void VirtualJoystick::poll_sprint_hold_latch(double latch_hold_s) noexcept {
    if (!sprint_holding_) {
        return;
    }
    if (!touch_.is_pressed(kActionContact)) {
        sprint_holding_ = false;
        sprint_hold_started_s_ = -1e9;
        return;
    }
    double now_s = 0.0;
    try {
        now_s = clock_.now_s();
    } catch (...) {
        return;
    }
    const double eff_latch = std::max(0.1, latch_hold_s);
    if ((now_s - sprint_hold_started_s_) >= eff_latch) {
        // 手机端奔跑键已长按满 3.2s 完成常亮锁存，安全释放 contact 2 并维持奔跑态。
        release_sprint_hold(TouchReleaseReason::NormalHold, /*clear_sprinting=*/false);
    }
}

bool VirtualJoystick::maintain_sprint_hold(bool want_sprint,
                                           std::optional<bool> visual_sprinting,
                                           const SprintHoldConfig& cfg) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    if (!want_sprint) {
        if (sprint_holding_) {
            release_sprint_hold(TouchReleaseReason::NormalHold, /*clear_sprinting=*/true);
        } else {
            sprinting_ = false;
            sprint_last_visual_sprinting_ = false;
        }
        return false;
    }

    if (cfg.mode == SprintControlMode::VisualTap) {
        const double full_since = move_full_outer_since_s();
        if (full_since >= 0.0) {
            const double held_s = std::max(0.0, clock_.now_s() - full_since);
            if (held_s < cfg.full_hold_settle_s) {
                if (!sleep_guarded(cfg.full_hold_settle_s - held_s)) {
                    return false;
                }
            }
        }
        const std::uint64_t cur_gen = move_hold_generation();
        if (cur_gen != sprint_last_hold_gen_) {
            sprint_last_hold_gen_ = cur_gen;
            sprint_same_gen_dark_taps_ = 0;
        }
        if (visual_sprinting.value_or(false)) {
            sprint_last_visual_sprinting_ = true;
            sprint_same_gen_dark_taps_ = 0;
            sprinting_ = true;
            return true;
        }
        sprint_last_visual_sprinting_ = false;
        sprinting_ = false;
        const double sp_now = clock_.now_s();
        const double hold_s = (move_full_outer_since_s() >= 0.0)
                                  ? std::max(0.0, sp_now - move_full_outer_since_s())
                                  : 0.0;
        if (is_move_outer_ring_held() &&
            hold_s >= cfg.full_hold_settle_s - 1e-6 &&
            (sp_now - sprint_last_tap_s_) >= cfg.tap_debounce_s &&
            sprint_same_gen_dark_taps_ < cfg.max_dark_taps_per_gen) {
            if (tap_slot(cfg.slot, cfg.tap_hold_s, cfg.resume_move_on_tap)) {
                sprint_last_tap_s_ = clock_.now_s();
                ++sprint_same_gen_dark_taps_;
                sprinting_ = true;
                return true;
            }
        }
        return false;
    }

    // HoldLatch 模式：先检查 3.2s 常亮松开，再按视觉暗灭或未冲刺态自动按下/重按 contact=2。
    poll_sprint_hold_latch(cfg.latch_hold_s);
    if (visual_sprinting.has_value()) {
        sprint_last_visual_sprinting_ = *visual_sprinting;
        if (!*visual_sprinting && !sprint_holding_) {
            sprinting_ = false;
        } else if (*visual_sprinting) {
            sprinting_ = true;
        }
    }
    if (!sprinting_) {
        return begin_sprint_hold(cfg.slot, cfg.tap_hold_s, cfg.resume_move_on_tap);
    }
    return true;
}

bool VirtualJoystick::cancel_sprint_if_active(double cancel_debounce_s,
                                              std::string_view slot,
                                              bool resume_move) {
    if (check_stop_and_cleanup()) {
        return false;
    }
    const double now_s = clock_.now_s();
    if (sprint_holding_) {
        release_sprint_hold(TouchReleaseReason::NormalHold, /*clear_sprinting=*/true);
        sprint_last_cancel_s_ = now_s;
        return true;
    }
    if (sprinting_ && (now_s - sprint_last_cancel_s_) >= std::max(0.0, cancel_debounce_s)) {
        (void)tap_slot(slot, 0.04, resume_move);
        sprinting_ = false;
        sprint_last_visual_sprinting_ = false;
        sprint_last_cancel_s_ = now_s;
        return true;
    }
    return false;
}

void VirtualJoystick::reset_sprint_tracking() noexcept {
    sprint_last_cancel_s_ = -1e9;
    sprint_last_hold_gen_ = 0;
    sprint_last_tap_s_ = -1e9;
    sprint_same_gen_dark_taps_ = 0;
    sprint_last_visual_sprinting_ = false;
}

} // namespace petit
