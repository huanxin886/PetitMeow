#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/types.hpp"

namespace petit {

enum class BackendMode {
    Shizuku,
    Root,
    Accessibility,
};

struct BackendCapability {
    BackendMode mode = BackendMode::Shizuku;
    int max_contacts = 5;            // 触点索引 0..max_contacts-1
    bool high_freq_touch = true;     // Shizuku/Root 原生低延迟多指注入
    // 红线控线的占空比决定收线速度：按住越短、松开越久，拉得越慢。
    // 大鱼拖得久，低速拉会让张力长时间累积，拖到第三次红线就断线。
    double red_tap_pulse_s = 0.155;  // 红线控线单次按住时长
    double red_release_s = 0.045;    // 红线控线单次松开时长
    double red_initial_delay_s = 0.060;
    int min_gesture_gap_ms = 0;      // Accessibility 防止 dispatchGesture 队列堆积
};

BackendMode parse_backend_mode(std::string_view value);
const char* backend_mode_to_string(BackendMode mode);
BackendCapability capability_for_backend(BackendMode mode);

// 触控后端纯接口（对接 MaaController 或离线单元测试 Mock）。
class ITouchBackend {
public:
    virtual ~ITouchBackend() = default;

    virtual bool touch_down(int contact, int x, int y, int pressure = 1) = 0;
    virtual bool touch_move(int contact, int x, int y, int pressure = 1) = 0;
    virtual bool touch_up(int contact) = 0;
    virtual bool click(int x, int y, int contact = 0, int pressure = 1) = 0;
    // 短点按（用于快捷食物槽等对长按敏感的按钮，默认 55ms，避免 130ms 默认按住叠加低帧补睡触发长按菜单）。
    virtual bool click_short(int x, int y, int hold_ms = 55, int contact = 0, int pressure = 1) {
        (void)hold_ms;
        return click(x, y, contact, pressure);
    }
    virtual bool swipe(int x1, int y1, int x2, int y2, int duration_ms,
                       int contact = 0, int pressure = 1) = 0;
    // 可选系统按键注入（如 Android KEYCODE_BACK = 4）；默认返回 false，保持既有 Mock 兼容。
    virtual bool click_key(int /*keycode*/) { return false; }
};

// RAII 触控安全守卫：严格追踪活跃触点 0..4，析构/异常/急停时强制全部释放，防止卡键断线。
class TouchGuard {
public:
    static constexpr int kMaxContacts = 5;

    TouchGuard(ITouchBackend& backend, BackendCapability capability);
    ~TouchGuard() noexcept;

    TouchGuard(const TouchGuard&) = delete;
    TouchGuard& operator=(const TouchGuard&) = delete;

    const BackendCapability& capability() const { return capability_; }

    bool down(int contact, int x, int y, int pressure = 1);
    bool move(int contact, int x, int y, int pressure = 1);
    bool up(int contact);
    bool click(int x, int y, int contact = 0, int pressure = 1);
    bool click_short(int x, int y, int hold_ms = 55, int contact = 0, int pressure = 1);
    bool swipe(int x1, int y1, int x2, int y2, int duration_ms,
               int contact = 0, int pressure = 1);
    bool click_key(int keycode);

    // 急停或任务退出时释放所有仍处于按下状态的触点，不抛异常。
    void release_all() noexcept;
    void emergency_stop() noexcept;

    bool is_pressed(int contact) const;
    int active_count() const;
    bool is_stopped() const { return emergency_stopped_; }
    void clear_emergency_stop() { emergency_stopped_ = false; }

private:
    bool valid_contact(int contact) const;

    ITouchBackend& backend_;
    BackendCapability capability_;
    std::array<bool, kMaxContacts> active_{};
    bool emergency_stopped_ = false;
};

// 任务局部可嵌套触控发前准入守卫（UP 永远放行，避免任务截止或外部取消后继续下发新触控）。
class TouchCommandScope {
public:
    TouchCommandScope(const TouchGuard& target, std::function<bool()> permitted)
        : target_(target), permitted_(std::move(permitted)), previous_(active_) {
        active_ = this;
    }
    TouchCommandScope(const TouchCommandScope&) = delete;
    TouchCommandScope& operator=(const TouchCommandScope&) = delete;
    ~TouchCommandScope() noexcept { active_ = previous_; }

    static bool permits(const TouchGuard& target) noexcept {
        for (auto* p = active_; p; p = p->previous_) {
            try {
                if (&p->target_ == &target && !p->permitted_()) return false;
            } catch (...) {
                return false;
            }
        }
        return true;
    }

private:
    const TouchGuard& target_;
    std::function<bool()> permitted_;
    const TouchCommandScope* previous_;
    inline static thread_local const TouchCommandScope* active_ = nullptr;
};

} // namespace petit
