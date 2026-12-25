#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/clock.hpp"
#include "petit/types.hpp"

namespace petit {

enum class BackendMode {
    Shizuku,
    Root,
    Accessibility,
};

// 统一点击按住档位：替代各业务/适配层分散硬编码的点击时长，配合底层 TapHoldPolicy 在低帧自动补齐且不叠加。
enum class TapProfile {
    Fast, // 快捷食槽/红线点按：保底跨 1~2 帧且远低于长按菜单阈值（默认 55ms）
    Ui,   // 常规 UI 按钮：Shizuku/Root 75ms（低帧由 TapHoldPolicy 补齐）；无障碍 110ms（无特权 FPS 采集）
    Firm, // 高阻尼确认按钮：稳跨 3 帧（默认 110ms）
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
    // 全指手势流结束（活跃触点 1->0 触发 ACTION_UP）到下一次新流首指落屏（0->1 ACTION_DOWN）
    // 的最小跨帧防吞间隔：30 FPS 下 1.5 帧 = 50ms，根治松左摇杆 0-1ms 立刻划镜头被游戏同帧吞掉的问题；
    // 同流多指并发（ACTION_POINTER_DOWN）不受此限制，保持 0ms 瞬发。
    int min_stream_reset_gap_ms = 50;
    // 同一触点刚抬起（UP/POINTER_UP）到再次按下的最小跨帧防吞间隔（30 FPS 下 ~1 帧）。
    int min_same_contact_repress_gap_ms = 35;
    int fast_tap_hold_ms = 55;
    int ui_tap_hold_ms = 75;
    int firm_tap_hold_ms = 110;
};

struct TouchPacingStats {
    std::uint64_t stream_gap_waits = 0;
    double stream_gap_total_ms = 0.0;
    std::uint64_t contact_gap_waits = 0;
    double contact_gap_total_ms = 0.0;
    std::uint64_t dwell_waits = 0;
    double dwell_total_ms = 0.0;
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

// RAII 触控安全守卫与统一低延迟防吞调度层：
// 1. 严格追踪活跃触点 0..4，析构/异常/急停时强制全部释放，防止卡键断线；
// 2. 注入 IClock 后统一维护全局流重置与每触点时间戳，基于单调差值扣减（elapsed 已够即 0ms 瞬发），
//    消除各任务重复手写防吞 sleep，根治 ACTION_UP -> 0ms -> ACTION_DOWN 同帧吞触。
class TouchGuard {
public:
    static constexpr int kMaxContacts = 5;
    static constexpr float kLowFpsPadThreshold = 18.0f;
    static constexpr int kStreamResetGapCapMs = 120;
    static constexpr int kLowFpsTapHoldCapMs = 190;
    // Android 16 InputDispatcher 偶发丢弃/取消长按后的 TOUCH_UP；单次手势内部可能连续重试 2~6 次
    // （必须诚实返回 false 阻断当次多段手势继续发下段 down），连续失败达到该有界阈值即判定底层
    // 已清槽并自愈复位 active_=false（当次仍诚实返回 false，下一轮 down() 自动恢复），彻底消除 131/292 次死锁。
    static constexpr int kUpDesyncResetThreshold = 8;

    TouchGuard(ITouchBackend& backend, BackendCapability capability, IClock* clock = nullptr);
    ~TouchGuard() noexcept;

    TouchGuard(const TouchGuard&) = delete;
    TouchGuard& operator=(const TouchGuard&) = delete;

    const BackendCapability& capability() const { return capability_; }
    void attach_clock(IClock* clock) noexcept { clock_ = clock; }
    IClock* clock() const noexcept { return clock_; }

    // 可选注入实时游戏帧率（<=0 或 >=18 FPS 时不额外拉长，低帧自动按跨帧公式抬升防吞阈值）。
    void set_observed_fps(float fps) noexcept;
    float observed_fps() const noexcept { return observed_fps_; }

    double effective_stream_reset_gap_s() const noexcept;
    double effective_same_contact_repress_gap_s() const noexcept;
    int effective_tap_hold_ms(TapProfile profile) const noexcept;

    // 统一时间戳差值调度原语（仅补齐缺失余量，期间响应急停与 TouchCommandScope 立即中断）：
    // - wait_stream_reset_gap: 仅在 active_count()==0 时保证距上次全指流结束 >= min_gap_s；
    // - wait_contact_gap: 保证距指定 contact 上次抬起 >= min_gap_s；
    // - wait_contact_dwell_since_down / move: 保证距该 contact 落指或末移 >= min_dwell_s。
    bool wait_stream_reset_gap(double min_gap_s = -1.0);
    bool wait_contact_gap(int contact, double min_gap_s);
    bool wait_contact_dwell_since_down(int contact, double min_dwell_s);
    bool wait_contact_dwell_since_move(int contact, double min_dwell_s);

    bool down(int contact, int x, int y, int pressure = 1);
    bool move(int contact, int x, int y, int pressure = 1);
    bool up(int contact);
    bool click(int x, int y, int contact = 0, int pressure = 1);
    bool click_short(int x, int y, int hold_ms = 55, int contact = 0, int pressure = 1);
    bool tap(int x, int y, TapProfile profile = TapProfile::Ui, int contact = 0, int pressure = 1);
    bool hold_tap(int x,
                  int y,
                  double hold_s,
                  const std::function<bool()>& should_stop = {},
                  int contact = 0,
                  bool emit_stationary_move = true);
    bool swipe(int x1, int y1, int x2, int y2, int duration_ms,
               int contact = 0, int pressure = 1);
    bool click_key(int keycode);

    // 急停或任务退出时释放所有仍处于按下状态的触点，不抛异常。
    void release_all() noexcept;
    void emergency_stop() noexcept;
    // 复位全部触控追踪、失同步计数与急停状态（先尽最大努力释放已按触点），供新会话或单测复用。
    void reset() noexcept;

    bool is_pressed(int contact) const;
    int active_count() const;
    int up_fail_streak(int contact) const noexcept;
    std::uint64_t desync_reset_count() const noexcept { return desync_reset_count_; }
    double last_contact_up_s(int contact) const noexcept;
    double last_stream_end_s() const noexcept;
    bool is_stopped() const { return emergency_stopped_; }
    void clear_emergency_stop() {
        emergency_stopped_ = false;
        up_fail_streak_.fill(0);
    }

    TouchPacingStats pacing_stats() const noexcept { return pacing_stats_; }
    void reset_pacing_stats() noexcept { pacing_stats_ = {}; }

private:
    struct ContactTiming {
        bool has_down = false;
        bool has_move = false;
        bool has_up = false;
        double last_down_s = 0.0;
        double last_move_s = 0.0;
        double last_up_s = 0.0;
    };

    bool valid_contact(int contact) const;
    bool now_s_safe(double& out_now_s) const noexcept;
    bool sleep_pacing_s(double seconds, std::uint64_t* wait_count, double* total_ms);
    bool prepare_before_new_contact(int contact);
    void record_contact_up_now(int contact, bool stream_ended) noexcept;
    void record_complete_gesture_now(int contact, bool was_idle_before) noexcept;

    ITouchBackend& backend_;
    BackendCapability capability_;
    IClock* clock_ = nullptr;
    float observed_fps_ = 0.0f;
    std::array<bool, kMaxContacts> active_{};
    std::array<int, kMaxContacts> up_fail_streak_{};
    std::array<ContactTiming, kMaxContacts> timings_{};
    bool has_stream_end_ = false;
    double last_stream_end_s_ = 0.0;
    TouchPacingStats pacing_stats_{};
    std::uint64_t desync_reset_count_ = 0;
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
