#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/timing.hpp"

namespace petit::common {

// Android 系统返回键键码（KEYCODE_BACK = 4），统一取代各任务文件硬编码魔数。
inline constexpr int kAndroidKeyBack = 4;

struct SwipePoint {
    int x = 0;
    int y = 0;
};

// 生成默认 10 段线性插值滑动轨迹（不含起点，终点严格对齐 (x2, y2)）。
inline std::vector<SwipePoint> interpolate_swipe_points(int x1, int y1, int x2, int y2, int steps = 10) {
    const int n = std::clamp(steps, 1, 64);
    std::vector<SwipePoint> pts;
    pts.reserve(static_cast<std::size_t>(n));
    for (int i = 1; i <= n; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(n);
        pts.push_back(SwipePoint{
            static_cast<int>(std::lround(static_cast<double>(x1) + static_cast<double>(x2 - x1) * t)),
            static_cast<int>(std::lround(static_cast<double>(y1) + static_cast<double>(y2 - y1) * t)),
        });
    }
    return pts;
}

// 统一 10 段式受控滑动：优先按步下发 down -> move... -> up，异常或提前退出时自动抬起触点。
template <typename TouchLike, typename ClockLike>
inline bool segmented_swipe(TouchLike& touch,
                            ClockLike* clock,
                            int x1,
                            int y1,
                            int x2,
                            int y2,
                            int duration_ms,
                            int steps = 10,
                            int contact = 0) {
    const auto pts = interpolate_swipe_points(x1, y1, x2, y2, steps);
    if (!touch.down(contact, x1, y1)) {
        return false;
    }
    TouchReleaseGuard<TouchLike> guard(&touch);
    const double step_s = (duration_ms > 0)
                              ? (static_cast<double>(duration_ms) / 1000.0 / static_cast<double>(pts.size()))
                              : 0.0;
    for (const auto& pt : pts) {
        if (clock != nullptr && step_s > 0.0) {
            clock->sleep_s(step_s);
        }
        if (!touch.move(contact, pt.x, pt.y)) {
            return false;
        }
    }
    const bool up_ok = touch.up(contact);
    guard.dismiss();
    return up_ok;
}

// 命中视觉/OCR 候选点则点击候选，否则回退静态安全锚点。
template <typename TouchLike, typename PointLike>
inline bool click_hit_or(TouchLike* touch,
                         const std::optional<PointLike>& hit,
                         const PointLike& fallback,
                         int contact = 0) {
    if (touch == nullptr) {
        return false;
    }
    const PointLike target = hit.value_or(fallback);
    return touch->click(target.x, target.y, contact);
}

// 可中断按住点击：按下后补一次同点 move（防止虚拟屏被判定为瞬点抖动），
// 随后按分段睡眠等待 hold_s，无论是否被取消均保证释放触点。
template <typename TouchLike, typename ClockLike, typename StopPred>
inline bool hold_click_action(TouchLike* touch,
                              ClockLike* clock,
                              int x,
                              int y,
                              double hold_s,
                              StopPred&& should_stop,
                              int contact = 0) {
    if (touch == nullptr || clock == nullptr || should_stop()) {
        return false;
    }
    if (!touch->down(contact, x, y)) {
        return false;
    }
    TouchReleaseGuard<TouchLike> guard(touch);
    (void)touch->move(contact, x, y);
    const double dur = std::clamp(hold_s, 0.05, 1.5);
    const bool completed = sleep_interruptible(clock, dur, std::forward<StopPred>(should_stop), 0.05);
    const bool up_ok = touch->up(contact);
    guard.dismiss();
    return up_ok && completed;
}

} // namespace petit::common
