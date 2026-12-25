#include "petit/touch_guard.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "petit/common/text/ascii_str.hpp"

namespace petit {

BackendMode parse_backend_mode(std::string_view value) {
    const std::string lower = common::to_lower_ascii(common::compact_ascii_ws(value));
    if (lower == "root") {
        return BackendMode::Root;
    }
    if (lower == "accessibility") {
        return BackendMode::Accessibility;
    }
    return BackendMode::Shizuku;
}

const char* backend_mode_to_string(BackendMode mode) {
    switch (mode) {
    case BackendMode::Shizuku: return "shizuku";
    case BackendMode::Root: return "root";
    case BackendMode::Accessibility: return "accessibility";
    }
    return "shizuku";
}

BackendCapability capability_for_backend(BackendMode mode) {
    BackendCapability cap{};
    cap.mode = mode;
    if (mode == BackendMode::Accessibility) {
        // Android AccessibilityService.dispatchGesture 单次调度存在异步排队开销，
        // 限制单指，并给松键留一点余量防手势堆积。原来 85/195 的占空比只有 30%，
        // 大鱼拖久了张力累积到断线上限，现在按 71% 占空比。
        cap.max_contacts = 1;
        cap.high_freq_touch = false;
        cap.red_tap_pulse_s = 0.150;
        cap.red_release_s = 0.060;
        cap.red_initial_delay_s = 0.090;
        cap.min_gesture_gap_ms = 25;
        cap.min_stream_reset_gap_ms = 50;
        cap.min_same_contact_repress_gap_ms = 35;
        cap.fast_tap_hold_ms = 55;
        // 无障碍普通进程无法读取 SurfaceFlinger 游戏实时 FPS，采用 110ms 稳跨低帧并远低于 400ms 长按线。
        cap.ui_tap_hold_ms = 110;
        cap.firm_tap_hold_ms = 110;
        return cap;
    }
    // Shizuku / Root 原生 5 指高频注入，满占空比控线。
    cap.max_contacts = 5;
    cap.high_freq_touch = true;
    cap.red_tap_pulse_s = 0.155;
    cap.red_release_s = 0.045;
    cap.red_initial_delay_s = 0.060;
    cap.min_gesture_gap_ms = 0;
    cap.min_stream_reset_gap_ms = 50;
    cap.min_same_contact_repress_gap_ms = 35;
    cap.fast_tap_hold_ms = 55;
    cap.ui_tap_hold_ms = 75;
    cap.firm_tap_hold_ms = 110;
    return cap;
}

TouchGuard::TouchGuard(ITouchBackend& backend, BackendCapability capability, IClock* clock)
    : backend_(backend), capability_(capability), clock_(clock) {
    capability_.max_contacts = std::clamp(capability_.max_contacts, 1, kMaxContacts);
}

TouchGuard::~TouchGuard() noexcept {
    release_all();
}

void TouchGuard::set_observed_fps(float fps) noexcept {
    if (std::isfinite(fps) && fps > 0.0f) {
        observed_fps_ = fps;
    } else {
        observed_fps_ = 0.0f;
    }
}

double TouchGuard::effective_stream_reset_gap_s() const noexcept {
    const int base_ms = std::max({0, capability_.min_stream_reset_gap_ms, capability_.min_gesture_gap_ms});
    int target_ms = base_ms;
    if (observed_fps_ > 0.0f && observed_fps_ < kLowFpsPadThreshold) {
        const double raw_ms = std::ceil(1.5 * 1000.0 / static_cast<double>(observed_fps_));
        const int low_fps_ms = (raw_ms >= static_cast<double>(kStreamResetGapCapMs))
                                   ? kStreamResetGapCapMs
                                   : static_cast<int>(raw_ms);
        target_ms = std::min(kStreamResetGapCapMs, std::max(base_ms, low_fps_ms));
    }
    return static_cast<double>(target_ms) / 1000.0;
}

double TouchGuard::effective_same_contact_repress_gap_s() const noexcept {
    const int base_ms = std::max(0, capability_.min_same_contact_repress_gap_ms);
    int target_ms = base_ms;
    if (observed_fps_ > 0.0f && observed_fps_ < kLowFpsPadThreshold) {
        const double raw_ms = std::ceil(1000.0 / static_cast<double>(observed_fps_));
        const int low_fps_ms = (raw_ms >= static_cast<double>(kStreamResetGapCapMs))
                                   ? kStreamResetGapCapMs
                                   : static_cast<int>(raw_ms);
        target_ms = std::min(kStreamResetGapCapMs, std::max(base_ms, low_fps_ms));
    }
    return static_cast<double>(target_ms) / 1000.0;
}

int TouchGuard::effective_tap_hold_ms(TapProfile profile) const noexcept {
    int base_ms = capability_.ui_tap_hold_ms;
    switch (profile) {
    case TapProfile::Fast:
        base_ms = capability_.fast_tap_hold_ms;
        break;
    case TapProfile::Ui:
        base_ms = capability_.ui_tap_hold_ms;
        break;
    case TapProfile::Firm:
        base_ms = capability_.firm_tap_hold_ms;
        break;
    }
    int target_ms = std::clamp(base_ms, 20, kLowFpsTapHoldCapMs);
    if (observed_fps_ > 0.0f && observed_fps_ < kLowFpsPadThreshold) {
        // 与 Android TapHoldPolicy 同源：低帧 (<18 FPS) 至少跨越 2 帧并封顶 190ms（远低于长按阈值）。
        const double raw_ms = std::ceil(2.0 * 1000.0 / static_cast<double>(observed_fps_));
        const int low_fps_ms = (raw_ms >= static_cast<double>(kLowFpsTapHoldCapMs))
                                   ? kLowFpsTapHoldCapMs
                                   : static_cast<int>(raw_ms);
        target_ms = std::min(kLowFpsTapHoldCapMs, std::max(target_ms, low_fps_ms));
    }
    return target_ms;
}

bool TouchGuard::valid_contact(int contact) const {
    return contact >= 0 && contact < capability_.max_contacts && contact < kMaxContacts;
}

bool TouchGuard::now_s_safe(double& out_now_s) const noexcept {
    if (clock_ == nullptr) {
        return false;
    }
    try {
        const double now = clock_->now_s();
        if (!std::isfinite(now)) {
            return false;
        }
        out_now_s = now;
        return true;
    } catch (...) {
        return false;
    }
}

bool TouchGuard::sleep_pacing_s(double seconds, std::uint64_t* wait_count, double* total_ms) {
    if (clock_ == nullptr || !std::isfinite(seconds) || seconds <= 1e-6) {
        return !emergency_stopped_ && TouchCommandScope::permits(*this);
    }
    double remaining = std::min(seconds, 1.0);
    if (wait_count != nullptr) {
        ++(*wait_count);
    }
    constexpr double kSliceS = 0.015;
    for (int iter = 0; iter < 128 && remaining > 1e-6; ++iter) {
        if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
            return false;
        }
        const double slice = std::min(remaining, kSliceS);
        clock_->sleep_s(slice);
        if (total_ms != nullptr) {
            *total_ms += slice * 1000.0;
        }
        remaining -= slice;
    }
    return !emergency_stopped_ && TouchCommandScope::permits(*this);
}

bool TouchGuard::wait_stream_reset_gap(double min_gap_s) {
    if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
        return false;
    }
    // 仅当当前无活跃触点（即将从 0->1 开启新一条手势流）时才需要跨帧流重置间隔；
    // 同流多指并发（active_count() > 0）走 ACTION_POINTER_DOWN，保持 0ms 瞬发。
    if (clock_ == nullptr || !has_stream_end_ || active_count() > 0) {
        return true;
    }
    const double target_s = (min_gap_s >= 0.0) ? min_gap_s : effective_stream_reset_gap_s();
    if (target_s <= 1e-6) {
        return true;
    }
    double now = 0.0;
    if (!now_s_safe(now)) {
        return true;
    }
    const double elapsed = now - last_stream_end_s_;
    if (elapsed < 0.0) {
        // 时钟跳变回退时重置基准，防止异常长等。
        last_stream_end_s_ = now;
        return true;
    }
    if (elapsed >= target_s - 1e-6) {
        return true;
    }
    return sleep_pacing_s(target_s - elapsed,
                          &pacing_stats_.stream_gap_waits,
                          &pacing_stats_.stream_gap_total_ms);
}

bool TouchGuard::wait_contact_gap(int contact, double min_gap_s) {
    if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
        return false;
    }
    if (clock_ == nullptr || contact < 0 || contact >= kMaxContacts || min_gap_s <= 1e-6) {
        return true;
    }
    auto& timing = timings_[static_cast<std::size_t>(contact)];
    if (!timing.has_up) {
        return true;
    }
    double now = 0.0;
    if (!now_s_safe(now)) {
        return true;
    }
    const double elapsed = now - timing.last_up_s;
    if (elapsed < 0.0) {
        timing.last_up_s = now;
        return true;
    }
    if (elapsed >= min_gap_s - 1e-6) {
        return true;
    }
    return sleep_pacing_s(min_gap_s - elapsed,
                          &pacing_stats_.contact_gap_waits,
                          &pacing_stats_.contact_gap_total_ms);
}

bool TouchGuard::wait_contact_dwell_since_down(int contact, double min_dwell_s) {
    if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
        return false;
    }
    if (clock_ == nullptr || contact < 0 || contact >= kMaxContacts || min_dwell_s <= 1e-6) {
        return true;
    }
    auto& timing = timings_[static_cast<std::size_t>(contact)];
    if (!timing.has_down) {
        return true;
    }
    double now = 0.0;
    if (!now_s_safe(now)) {
        return true;
    }
    const double elapsed = now - timing.last_down_s;
    if (elapsed < 0.0) {
        timing.last_down_s = now;
        return true;
    }
    if (elapsed >= min_dwell_s - 1e-6) {
        return true;
    }
    return sleep_pacing_s(min_dwell_s - elapsed,
                          &pacing_stats_.dwell_waits,
                          &pacing_stats_.dwell_total_ms);
}

bool TouchGuard::wait_contact_dwell_since_move(int contact, double min_dwell_s) {
    if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
        return false;
    }
    if (clock_ == nullptr || contact < 0 || contact >= kMaxContacts || min_dwell_s <= 1e-6) {
        return true;
    }
    auto& timing = timings_[static_cast<std::size_t>(contact)];
    if (!timing.has_move) {
        return true;
    }
    double now = 0.0;
    if (!now_s_safe(now)) {
        return true;
    }
    const double elapsed = now - timing.last_move_s;
    if (elapsed < 0.0) {
        timing.last_move_s = now;
        return true;
    }
    if (elapsed >= min_dwell_s - 1e-6) {
        return true;
    }
    return sleep_pacing_s(min_dwell_s - elapsed,
                          &pacing_stats_.dwell_waits,
                          &pacing_stats_.dwell_total_ms);
}

bool TouchGuard::prepare_before_new_contact(int contact) {
    if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
        return false;
    }
    if (active_count() == 0) {
        if (!wait_stream_reset_gap()) {
            return false;
        }
    }
    if (!wait_contact_gap(contact, effective_same_contact_repress_gap_s())) {
        return false;
    }
    return !emergency_stopped_ && TouchCommandScope::permits(*this);
}

void TouchGuard::record_contact_up_now(int contact, bool stream_ended) noexcept {
    double now = 0.0;
    if (!now_s_safe(now)) {
        return;
    }
    if (contact >= 0 && contact < kMaxContacts) {
        auto& timing = timings_[static_cast<std::size_t>(contact)];
        timing.has_up = true;
        timing.last_up_s = now;
    }
    if (stream_ended) {
        has_stream_end_ = true;
        last_stream_end_s_ = now;
    }
}

void TouchGuard::record_complete_gesture_now(int contact, bool was_idle_before) noexcept {
    record_contact_up_now(contact, was_idle_before && active_count() == 0);
}

bool TouchGuard::down(int contact, int x, int y, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact)) {
        return false;
    }
    if (active_[static_cast<std::size_t>(contact)]) {
        // 同一触点重复 down 前必须确认旧触点释放成功，否则直接拒发避免多点状态错乱。
        if (!up(contact)) {
            return false;
        }
    }
    if (!prepare_before_new_contact(contact)) {
        return false;
    }
    // 先置位再调用：即便底层 touch_down 内部抛异常，析构/急停也会尝试补发 touch_up。
    const auto idx = static_cast<std::size_t>(contact);
    active_[idx] = true;
    up_fail_streak_[idx] = 0;
    if (!backend_.touch_down(contact, x, y, pressure)) {
        active_[idx] = false;
        return false;
    }
    double now = 0.0;
    if (now_s_safe(now)) {
        auto& timing = timings_[static_cast<std::size_t>(contact)];
        timing.has_down = true;
        timing.has_move = false;
        timing.last_down_s = now;
    }
    return true;
}

bool TouchGuard::move(int contact, int x, int y, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact) || !active_[static_cast<std::size_t>(contact)]) {
        return false;
    }
    if (!TouchCommandScope::permits(*this)) return false;
    const bool ok = backend_.touch_move(contact, x, y, pressure);
    if (ok) {
        up_fail_streak_[static_cast<std::size_t>(contact)] = 0;
        double now = 0.0;
        if (now_s_safe(now)) {
            auto& timing = timings_[static_cast<std::size_t>(contact)];
            timing.has_move = true;
            timing.last_move_s = now;
        }
    }
    return ok;
}

bool TouchGuard::up(int contact) {
    if (contact < 0 || contact >= kMaxContacts) {
        return false;
    }
    const auto idx = static_cast<std::size_t>(contact);
    if (!active_[idx]) {
        up_fail_streak_[idx] = 0;
        return true;
    }
    const bool ok = backend_.touch_up(contact);
    if (ok) {
        active_[idx] = false;
        up_fail_streak_[idx] = 0;
        record_contact_up_now(contact, active_count() == 0);
        return true;
    }
    // 连续失败未达阈值前保守保留 active_ 阻断当次多段手势；达到有界阈值即判定底层流已取消/清槽，
    // 强制本地自愈复位 active_=false 并刷新抬指时间戳，但当次仍诚实返回 false（绝不伪报本次抬指成功），
    // 使下一轮新 down() 在正常流重置间隔后自动恢复工作、彻底消除上百次无限死刷。
    if (++up_fail_streak_[idx] >= kUpDesyncResetThreshold) {
        active_[idx] = false;
        up_fail_streak_[idx] = 0;
        ++desync_reset_count_;
        record_contact_up_now(contact, active_count() == 0);
        return false;
    }
    return false;
}

bool TouchGuard::click(int x, int y, int contact, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact)) {
        return false;
    }
    if (active_[static_cast<std::size_t>(contact)]) {
        if (!up(contact)) {
            return false;
        }
    }
    const bool was_idle = (active_count() == 0);
    if (!prepare_before_new_contact(contact)) {
        return false;
    }
    // 先置位再点击：若底层点击抬起失败或中途异常，保留 active_ 供 emergency_stop()/release_all() 补发 touch_up。
    const auto idx = static_cast<std::size_t>(contact);
    active_[idx] = true;
    up_fail_streak_[idx] = 0;
    const bool ok = backend_.click(x, y, contact, pressure);
    if (ok) {
        active_[idx] = false;
    } else {
        (void)up(contact);
        return false;
    }
    record_complete_gesture_now(contact, was_idle);
    return ok;
}

bool TouchGuard::click_short(int x, int y, int hold_ms, int contact, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact)) {
        return false;
    }
    if (active_[static_cast<std::size_t>(contact)]) {
        if (!up(contact)) {
            return false;
        }
    }
    const bool was_idle = (active_count() == 0);
    if (!prepare_before_new_contact(contact)) {
        return false;
    }
    // 先置位再短按：保护异常/抬起失败场景下的急停兜底清理，同时保持 0ms 流重置节拍不变。
    const auto idx = static_cast<std::size_t>(contact);
    active_[idx] = true;
    up_fail_streak_[idx] = 0;
    const bool ok = backend_.click_short(x, y, hold_ms, contact, pressure);
    if (ok) {
        active_[idx] = false;
    } else {
        (void)up(contact);
        return false;
    }
    record_complete_gesture_now(contact, was_idle);
    return ok;
}

bool TouchGuard::tap(int x, int y, TapProfile profile, int contact, int pressure) {
    const int hold_ms = effective_tap_hold_ms(profile);
    if (profile == TapProfile::Ui &&
        capability_.mode != BackendMode::Accessibility &&
        hold_ms == capability_.ui_tap_hold_ms) {
        return click(x, y, contact, pressure);
    }
    return click_short(x, y, hold_ms, contact, pressure);
}

bool TouchGuard::hold_tap(int x,
                          int y,
                          double hold_s,
                          const std::function<bool()>& should_stop,
                          int contact,
                          bool emit_stationary_move) {
    if (clock_ == nullptr || !std::isfinite(hold_s)) {
        return false;
    }
    auto stopped = [&]() noexcept -> bool {
        if (emergency_stopped_ || !TouchCommandScope::permits(*this)) {
            return true;
        }
        if (!should_stop) {
            return false;
        }
        try {
            return should_stop();
        } catch (...) {
            return true;
        }
    };
    if (stopped() || !down(contact, x, y)) {
        return false;
    }
    struct ScopedUp {
        TouchGuard* self = nullptr;
        int c = 0;
        bool dismissed = false;
        ~ScopedUp() noexcept {
            if (!dismissed && self != nullptr) {
                try {
                    (void)self->up(c);
                } catch (...) {
                    // 兜底释放严禁在析构时抛异常。
                }
            }
        }
    } up_guard{this, contact, false};

    if (emit_stationary_move) {
        (void)move(contact, x, y);
    }
    const double dur = std::clamp(hold_s, 0.01, 1.5);
    bool completed = true;
    double remaining = dur;
    constexpr double kSliceS = 0.025;
    for (int iter = 0; iter < 128 && remaining > 1e-6; ++iter) {
        if (stopped()) {
            completed = false;
            break;
        }
        const double slice = std::min(remaining, kSliceS);
        clock_->sleep_s(slice);
        remaining -= slice;
    }
    if (completed && stopped()) {
        completed = false;
    }
    up_guard.dismissed = true;
    const bool up_ok = up(contact);
    return up_ok && completed;
}

bool TouchGuard::swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact)) {
        return false;
    }
    if (active_[static_cast<std::size_t>(contact)]) {
        if (!up(contact)) {
            return false;
        }
    }
    const bool was_idle = (active_count() == 0);
    const int safe_dur = std::max(1, duration_ms);
    if (!prepare_before_new_contact(contact)) {
        return false;
    }
    const bool ok = backend_.swipe(x1, y1, x2, y2, safe_dur, contact, pressure);
    if (ok) {
        record_complete_gesture_now(contact, was_idle);
    }
    return ok;
}

bool TouchGuard::click_key(int keycode) {
    if (emergency_stopped_) {
        return false;
    }
    if (!TouchCommandScope::permits(*this)) return false;
    return backend_.click_key(keycode);
}

void TouchGuard::release_all() noexcept {
    bool released_any = false;
    int last_contact = -1;
    for (int i = 0; i < kMaxContacts; ++i) {
        const auto idx = static_cast<std::size_t>(i);
        if (!active_[idx]) {
            up_fail_streak_[idx] = 0;
            continue;
        }
        try {
            if (backend_.touch_up(i)) {
                active_[idx] = false;
                up_fail_streak_[idx] = 0;
                released_any = true;
                last_contact = i;
                record_contact_up_now(i, false);
            } else if (++up_fail_streak_[idx] >= kUpDesyncResetThreshold) {
                active_[idx] = false;
                up_fail_streak_[idx] = 0;
                ++desync_reset_count_;
                released_any = true;
                last_contact = i;
                record_contact_up_now(i, false);
            }
        } catch (...) {
            // 析构与急停路径严禁抛异常，保留 active_ 以便后续析构/重试继续清理。
        }
    }
    if (released_any && active_count() == 0) {
        record_contact_up_now(last_contact, true);
    }
}

void TouchGuard::emergency_stop() noexcept {
    emergency_stopped_ = true;
    release_all();
    up_fail_streak_.fill(0);
}

void TouchGuard::reset() noexcept {
    release_all();
    active_.fill(false);
    up_fail_streak_.fill(0);
    timings_ = {};
    has_stream_end_ = false;
    last_stream_end_s_ = 0.0;
    pacing_stats_ = {};
    desync_reset_count_ = 0;
    emergency_stopped_ = false;
}

bool TouchGuard::is_pressed(int contact) const {
    if (contact < 0 || contact >= kMaxContacts) {
        return false;
    }
    return active_[static_cast<std::size_t>(contact)];
}

int TouchGuard::active_count() const {
    int n = 0;
    for (bool pressed : active_) {
        n += pressed ? 1 : 0;
    }
    return n;
}

int TouchGuard::up_fail_streak(int contact) const noexcept {
    if (contact < 0 || contact >= kMaxContacts) {
        return 0;
    }
    return up_fail_streak_[static_cast<std::size_t>(contact)];
}

double TouchGuard::last_contact_up_s(int contact) const noexcept {
    if (contact < 0 || contact >= kMaxContacts) {
        return -1e9;
    }
    const auto& timing = timings_[static_cast<std::size_t>(contact)];
    return timing.has_up ? timing.last_up_s : -1e9;
}

double TouchGuard::last_stream_end_s() const noexcept {
    return has_stream_end_ ? last_stream_end_s_ : -1e9;
}

} // namespace petit
