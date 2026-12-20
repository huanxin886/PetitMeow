#include "petit/touch_guard.hpp"

#include <algorithm>
#include <cctype>
#include <string>

namespace petit {

BackendMode parse_backend_mode(std::string_view value) {
    std::string lower;
    lower.reserve(value.size());
    for (unsigned char ch : value) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
            lower.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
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
        return cap;
    }
    // Shizuku / Root 原生 5 指高频注入，满占空比控线。
    cap.max_contacts = 5;
    cap.high_freq_touch = true;
    cap.red_tap_pulse_s = 0.155;
    cap.red_release_s = 0.045;
    cap.red_initial_delay_s = 0.060;
    cap.min_gesture_gap_ms = 0;
    return cap;
}

TouchGuard::TouchGuard(ITouchBackend& backend, BackendCapability capability)
    : backend_(backend), capability_(capability) {
    capability_.max_contacts = std::clamp(capability_.max_contacts, 1, kMaxContacts);
}

TouchGuard::~TouchGuard() noexcept {
    release_all();
}

bool TouchGuard::valid_contact(int contact) const {
    return contact >= 0 && contact < capability_.max_contacts && contact < kMaxContacts;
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
    if (!TouchCommandScope::permits(*this)) return false;
    // 先置位再调用：即便底层 touch_down 内部抛异常，析构/急停也会尝试补发 touch_up。
    active_[static_cast<std::size_t>(contact)] = true;
    if (!backend_.touch_down(contact, x, y, pressure)) {
        active_[static_cast<std::size_t>(contact)] = false;
        return false;
    }
    return true;
}

bool TouchGuard::move(int contact, int x, int y, int pressure) {
    if (emergency_stopped_ || !valid_contact(contact) || !active_[static_cast<std::size_t>(contact)]) {
        return false;
    }
    if (!TouchCommandScope::permits(*this)) return false;
    return backend_.touch_move(contact, x, y, pressure);
}

bool TouchGuard::up(int contact) {
    if (contact < 0 || contact >= kMaxContacts) {
        return false;
    }
    if (!active_[static_cast<std::size_t>(contact)]) {
        return true;
    }
    const bool ok = backend_.touch_up(contact);
    if (ok) {
        active_[static_cast<std::size_t>(contact)] = false;
    }
    return ok;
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
    if (!TouchCommandScope::permits(*this)) return false;
    // 先置位再点击：若底层点击抬起失败或中途异常，保留 active_ 供 emergency_stop()/release_all() 补发 touch_up。
    active_[static_cast<std::size_t>(contact)] = true;
    const bool ok = backend_.click(x, y, contact, pressure);
    if (ok) {
        active_[static_cast<std::size_t>(contact)] = false;
    } else if (backend_.touch_up(contact)) {
        active_[static_cast<std::size_t>(contact)] = false;
    }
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
    if (!TouchCommandScope::permits(*this)) return false;
    active_[static_cast<std::size_t>(contact)] = true;
    const bool ok = backend_.click_short(x, y, hold_ms, contact, pressure);
    if (ok) {
        active_[static_cast<std::size_t>(contact)] = false;
    } else if (backend_.touch_up(contact)) {
        active_[static_cast<std::size_t>(contact)] = false;
    }
    return ok;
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
    const int safe_dur = std::max(1, duration_ms);
    if (!TouchCommandScope::permits(*this)) return false;
    return backend_.swipe(x1, y1, x2, y2, safe_dur, contact, pressure);
}

bool TouchGuard::click_key(int keycode) {
    if (emergency_stopped_) {
        return false;
    }
    if (!TouchCommandScope::permits(*this)) return false;
    return backend_.click_key(keycode);
}

void TouchGuard::release_all() noexcept {
    for (int i = 0; i < kMaxContacts; ++i) {
        if (!active_[static_cast<std::size_t>(i)]) {
            continue;
        }
        try {
            if (backend_.touch_up(i)) {
                active_[static_cast<std::size_t>(i)] = false;
            }
        } catch (...) {
            // 析构与急停路径严禁抛异常，保留 active_ 以便后续析构/重试继续清理。
        }
    }
}

void TouchGuard::emergency_stop() noexcept {
    emergency_stopped_ = true;
    release_all();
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

} // namespace petit
