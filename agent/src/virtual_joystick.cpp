#include "petit/virtual_joystick.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "petit/tasks.hpp"

namespace petit {

// 冲刺光晕检测：围绕手机端 sprint_button (962,587, 84x84) 采样金色径向光晕占比 >= 0.08。
bool detect_is_sprinting(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Point center = mapper.point("sprint_button");
    const int half = std::max(8, static_cast<int>(std::lround(42.0 * std::max(0.25, mapper.scale()))));
    const Rect roi = Rect{center.x - half, center.y - half, half * 2, half * 2}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return false;
    int total = 0;
    int glow = 0;
    const int sc = frame_bgr.channels();
    for (int y = roi.y; y < roi.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = roi.x; x < roi.right(); ++x) {
            const std::uint8_t* p = row + x * sc;
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            ++total;
            if (hh >= 15 && hh <= 38 && ss >= 60 && vv >= 140) ++glow;
        }
    }
    return total > 0 && (static_cast<double>(glow) / static_cast<double>(total) >= 0.08);
}

VirtualJoystick::VirtualJoystick(TouchGuard& touch,
                                 const CoordMapper& mapper,
                                 IClock& clock,
                                 double radius_720)
    : touch_(touch),
      mapper_(mapper),
      clock_(clock),
      radius_720_(std::clamp(radius_720, 24.0, 220.0)) {}

VirtualJoystick::~VirtualJoystick() noexcept {
    release_all();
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
        return 0.114 * static_cast<double>(p[0]) + 0.587 * static_cast<double>(p[1]) + 0.299 * static_cast<double>(p[2]);
    };

    // 摇杆闲置态兼容两种光学特征：
    // 1) 暗/中性地面：外层半透明浅白圆环 (r≈92..104*s) + 中心圆钮环 (r≈26..36*s) 高于中环 (r≈62*s)；
    // 2) 高亮绿草/翠绿浅滩（如 1000142997）：外层半透明暗底盘内侧 (r≈84*s) 亮度统一低于盘外背景 (r≈112*s)，且中心闲置圆钮清晰。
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

    // 亚步长 1px 局部精修锁定精确圆心。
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

bool VirtualJoystick::reseat(double angle_rad, double magnitude, double settle_s) {
    release_move();
    if (settle_s > 0.0 && !touch_.is_stopped()) {
        clock_.sleep_s(std::clamp(settle_s, 0.01, 0.35));
    }
    if (touch_.is_stopped()) {
        return false;
    }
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

void VirtualJoystick::wait_accessibility_gap() {
    const int gap_ms = touch_.capability().min_gesture_gap_ms;
    if (gap_ms > 0) {
        clock_.sleep_s(static_cast<double>(gap_ms) / 1000.0);
    }
}

double VirtualJoystick::angle_diff_abs(double a, double b) {
    double d = std::fmod(a - b, 2.0 * kPi);
    if (d > kPi) d -= 2.0 * kPi;
    if (d < -kPi) d += 2.0 * kPi;
    return std::abs(d);
}

bool VirtualJoystick::push(double angle_rad, double magnitude) {
    const double mag = std::clamp(magnitude, 0.0, 1.0);
    if (mag < 0.02) {
        release_move();
        return true;
    }

    const Point c = center();
    const Point tgt = stick_target(angle_rad, mag);

    if (!is_multitouch()) {
        // 无障碍模式仅允许单指短步，避免长按不释放阻塞 dispatchGesture 队列。
        wait_accessibility_gap();
        const bool ok = touch_.swipe(c.x, c.y, tgt.x, tgt.y, 260, kMoveContact);
        moving_ = false;
        current_angle_ = angle_rad;
        current_mag_ = mag;
        return ok;
    }

    if (!moving_ || !touch_.is_pressed(kMoveContact)) {
        if (!touch_.down(kMoveContact, c.x, c.y)) {
            moving_ = false;
            return false;
        }
        // 满推时跳过中点：经半边推出会让摇杆在前 12ms 只到 50%，
        // 角色表现为「每重新起步都先慢走一拍」。只有小幅度才需要中点
        // 来平滑跨过游戏摇杆死区。
        if (mag < 0.9) {
            const Point mid{(c.x + tgt.x) / 2, (c.y + tgt.y) / 2};
            if (touch_.is_stopped() || !touch_.move(kMoveContact, mid.x, mid.y)) {
                release_move();
                return false;
            }
            clock_.sleep_s(0.012);
        }
        if (touch_.is_stopped() || !touch_.move(kMoveContact, tgt.x, tgt.y)) {
            release_move();
            return false;
        }
        moving_ = true;
        current_angle_ = angle_rad;
        current_mag_ = mag;
        return true;
    }

    // 掉头角度 > 150° 时先回中再推向新方向，避免角色动画锁死或原地抖动；
    // 原来 110° 太低：沿岸微调时方向经常在 110~150° 之间跳，每跳一次就回中一次，
    // 摇杆瞬间归零，角色就慢一拍（用户看到的“一会慢走一会正常跑”）。
    // <= 150° 且方向/力度明显变化时做 2 步极短弧线过渡替代瞬移跳变，保持行走转向丝滑。
    constexpr double kSmoothTurnRad = 150.0 * kPi / 180.0;
    constexpr double kArcMinAngleRad = 4.0 * kPi / 180.0;
    const double signed_delta = std::atan2(std::sin(angle_rad - current_angle_),
                                           std::cos(angle_rad - current_angle_));
    const double abs_delta = std::abs(signed_delta);
    if (current_mag_ > 0.25 && abs_delta > kSmoothTurnRad) {
        if (touch_.is_stopped() || !touch_.move(kMoveContact, c.x, c.y)) {
            release_move();
            return false;
        }
        clock_.sleep_s(0.015);
        const Point mid{(c.x + tgt.x) / 2, (c.y + tgt.y) / 2};
        if (touch_.is_stopped() || !touch_.move(kMoveContact, mid.x, mid.y)) {
            release_move();
            return false;
        }
        clock_.sleep_s(0.012);
    } else if (abs_delta > kArcMinAngleRad || std::abs(mag - current_mag_) > 0.12) {
        // 幅度不随 frac 插值：current_mag_ 可能是 0（刚 release_move 过）或小于目标，
        // 按 frac 插值会依次变成 0.33 / 0.67，即用户看到的「走着走着摇杆被拉下一小节」。
        // 弧线只用来平滑角度，幅度直接取目标值。
        for (int step = 1; step <= 2; ++step) {
            if (touch_.is_stopped()) {
                release_move();
                return false;
            }
            const double frac = static_cast<double>(step) / 3.0;
            const double interp_angle = current_angle_ + signed_delta * frac;
            const Point arc_pt = stick_target(interp_angle, mag);
            if (!touch_.move(kMoveContact, arc_pt.x, arc_pt.y)) {
                release_move();
                return false;
            }
            clock_.sleep_s(0.008);
        }
    }

    if (touch_.is_stopped() || !touch_.move(kMoveContact, tgt.x, tgt.y)) {
        release_move();
        return false;
    }
    current_angle_ = angle_rad;
    current_mag_ = mag;
    return true;
}

bool VirtualJoystick::push_direction(double dx_norm, double dy_norm) {
    const double mag = std::hypot(dx_norm, dy_norm);
    if (mag < 0.02) {
        release_move();
        return true;
    }
    return push(std::atan2(dy_norm, dx_norm), std::min(1.0, mag));
}

void VirtualJoystick::release_move() noexcept {
    moving_ = false;
    current_mag_ = 0.0;
    try {
        (void)touch_.up(kMoveContact);
    } catch (...) {
    }
}

void VirtualJoystick::release_all() noexcept {
    moving_ = false;
    current_mag_ = 0.0;
    try {
        (void)touch_.up(kMoveContact);
        (void)touch_.up(kCameraContact);
        (void)touch_.up(kActionContact);
    } catch (...) {
    }
}

bool VirtualJoystick::step_move(double angle_rad, double magnitude, double duration_s, bool release_after) {
    const double dur = std::max(0.0, duration_s);
    const double mag = std::clamp(magnitude, 0.0, 1.0);
    if (dur <= 0.0 || mag < 0.02) {
        if (release_after) release_move();
        return true;
    }

    if (!is_multitouch()) {
        // 无障碍模式：拆分为 <= 450ms 的分段单指短步走，绝不占用并发触点。
        const Point c = center();
        const Point tgt = stick_target(angle_rad, mag);
        double remaining = dur;
        bool all_ok = true;
        while (remaining > 1e-4 && !touch_.is_stopped()) {
            const double seg = std::min(remaining, 0.45);
            const int seg_ms = std::clamp(static_cast<int>(std::lround(seg * 1000.0)), 60, 450);
            wait_accessibility_gap();
            if (!touch_.swipe(c.x, c.y, tgt.x, tgt.y, seg_ms, kMoveContact)) {
                all_ok = false;
                break;
            }
            clock_.sleep_s(seg);
            remaining -= seg;
        }
        moving_ = false;
        current_angle_ = angle_rad;
        current_mag_ = 0.0;
        return all_ok;
    }

    // 方向与力度都没变时不要重走 push()：它会在方向变化时插入“回中→中点→目标”过渡，
    // 摇杆归零的那几十毫秒里角色会慢一拍。沿岸行走是每 0.12s 调一次本函数，
    // 每步都重推就会变成“一会慢走一会正常跑”。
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
    // 持续按住摇杆期间按 <=0.10s 切片保活 touch_move，确保 Android/Unity 摇杆不失活且可即时响应停止信号。
    const Point tgt = stick_target(angle_rad, mag);
    double remaining = dur;
    constexpr double kKeepaliveSliceS = 0.10;
    while (remaining > 1e-4 && !touch_.is_stopped()) {
        const double slice = std::min(remaining, kKeepaliveSliceS);
        clock_.sleep_s(slice);
        remaining -= slice;
        if (remaining > 1e-4 && !touch_.is_stopped()) {
            if (!touch_.move(kMoveContact, tgt.x, tgt.y)) {
                release_move();
                return false;
            }
        }
    }
    if (touch_.is_stopped()) {
        release_move();
        return false;
    }
    if (release_after) {
        release_move();
    }
    return true;
}

bool VirtualJoystick::drag_camera(double dx_720,
                                  double dy_720,
                                  int steps,
                                  double step_delay_s,
                                  bool resume_move) {
    if (std::abs(dx_720) < 1.0 && std::abs(dy_720) < 1.0) {
        return true;
    }
    const double s = mapper_.scale();
    const Rect safe = mapper_.safe_rect();
    const Point origin = mapper_.point("camera_drag_center");

    // 实机虚拟屏 (1280x720) 测得水平视角拖拽灵敏度约 ~5.0 px/deg；
    // 单段位移严格限幅在 |dx| <= 220*s, |dy| <= 130*s，超出时自动拆分为多段回中滑动，
    // 防止从 (660,290) 拖入左下摇杆 (x<=390) 或右侧动作键/边缘返回手势区。
    constexpr double kMaxSegDx720 = 220.0;
    constexpr double kMaxSegDy720 = 130.0;
    const int seg_count = std::max(
        1,
        static_cast<int>(std::ceil(std::max(std::abs(dx_720) / kMaxSegDx720,
                                            std::abs(dy_720) / kMaxSegDy720))));
    const int max_px_x = std::max(1, static_cast<int>(std::floor(kMaxSegDx720 * s)));
    const int max_px_y = std::max(1, static_cast<int>(std::floor(kMaxSegDy720 * s)));
    const int seg_dx = std::clamp(static_cast<int>(std::lround((dx_720 / seg_count) * s)), -max_px_x, max_px_x);
    const int seg_dy = std::clamp(static_cast<int>(std::lround((dy_720 / seg_count) * s)), -max_px_y, max_px_y);

    // 限制单次滑动起终点在安全区内，防止触边触发系统返回手势。
    const int x0 = std::clamp(origin.x, safe.x + 8, std::max(safe.x + 8, safe.right() - 8));
    const int y0 = std::clamp(origin.y, safe.y + 8, std::max(safe.y + 8, safe.bottom() - 8));
    const int x1 = std::clamp(x0 + seg_dx, safe.x + 8, std::max(safe.x + 8, safe.right() - 8));
    const int y1 = std::clamp(y0 + seg_dy, safe.y + 8, std::max(safe.y + 8, safe.bottom() - 8));
    // 真机 1280x720 扫频与 360° 闭环实测：48~60ms/4步极快滑动且零起手驻留会被游戏吞掉约 2/3 转角；
    // 强制下限：起手驻留 25ms + 6~8 步总时长 >=140~200ms + 抬指前 20ms 稳定，线性对称且灵敏度稳定 ~0.24 deg/px。
    const double seg_len_720 = std::hypot(dx_720 / static_cast<double>(seg_count),
                                          dy_720 / static_cast<double>(seg_count));
    const int min_steps = (seg_len_720 >= 60.0) ? 8 : 6;
    const int n_steps = std::clamp(std::max(steps, min_steps), 1, 20);
    const double min_move_s = (seg_len_720 >= 80.0) ? 0.20 : 0.14;
    const double delay = std::clamp(std::max(step_delay_s, min_move_s / static_cast<double>(n_steps)), 0.015, 0.08);

    if (!is_multitouch()) {
        // 无障碍降级：停步 -> 单指 contact 0 分段回中滑动 -> 必要时继续短步（不发 contact 1）。
        const bool was_moving = moving_;
        const double saved_angle = current_angle_;
        const double saved_mag = current_mag_;
        if (was_moving || touch_.is_pressed(kMoveContact)) {
            release_move();
        }
        const int dur_ms = std::clamp(static_cast<int>(std::lround(n_steps * delay * 1000.0)) + 80, 180, 420);
        bool ok = true;
        for (int seg = 0; seg < seg_count && !touch_.is_stopped(); ++seg) {
            wait_accessibility_gap();
            if (!touch_.swipe(x0, y0, x1, y1, dur_ms, kMoveContact)) {
                ok = false;
                break;
            }
        }
        wait_accessibility_gap();
        if (ok && resume_move && was_moving && saved_mag >= 0.02) {
            (void)push(saved_angle, saved_mag);
        }
        return ok;
    }

    bool ok = true;
    for (int seg = 0; seg < seg_count && !touch_.is_stopped(); ++seg) {
        if (!touch_.down(kCameraContact, x0, y0)) {
            return false;
        }
        clock_.sleep_s(0.025);
        for (int i = 1; i <= n_steps && !touch_.is_stopped(); ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(n_steps);
            const int mx = static_cast<int>(std::lround(x0 + (x1 - x0) * t));
            const int my = static_cast<int>(std::lround(y0 + (y1 - y0) * t));
            if (!touch_.move(kCameraContact, mx, my)) {
                ok = false;
                break;
            }
            clock_.sleep_s(delay);
        }
        if (ok && !touch_.is_stopped()) {
            clock_.sleep_s(0.020);
        }
        (void)touch_.up(kCameraContact);
        if (!ok) break;
        if (seg + 1 < seg_count) {
            // 真机实测：段间 25ms 间隔会导致 Unity 吞掉第二段转向（回程 NCC 仅 0.205）；
            // 拉长至 120ms 后多段连续转向完全对称稳定（回程 NCC 0.745）。
            clock_.sleep_s(0.12);
        }
    }
    return ok;
}

bool VirtualJoystick::tap_action(const Point& pt, double hold_s, bool resume_move) {
    const double hold = std::clamp(hold_s, 0.01, 0.5);
    if (!is_multitouch()) {
        const bool was_moving = moving_;
        const double saved_angle = current_angle_;
        const double saved_mag = current_mag_;
        if (was_moving || touch_.is_pressed(kMoveContact)) {
            release_move();
        }
        wait_accessibility_gap();
        const bool ok = touch_.click(pt.x, pt.y, kMoveContact);
        wait_accessibility_gap();
        if (ok && resume_move && was_moving && saved_mag >= 0.02) {
            (void)push(saved_angle, saved_mag);
        }
        return ok;
    }

    if (!touch_.down(kActionContact, pt.x, pt.y)) {
        return false;
    }
    clock_.sleep_s(hold);
    return touch_.up(kActionContact);
}

bool VirtualJoystick::tap_slot(std::string_view point_slot, double hold_s, bool resume_move) {
    return tap_action(mapper_.point(point_slot), hold_s, resume_move);
}

} // namespace petit
