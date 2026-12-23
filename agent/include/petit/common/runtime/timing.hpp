#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "petit/common/text/number_parse.hpp"

namespace petit::common {

// 可中断分段睡眠：
// 1. 每次最多睡 slice_s，允许及时响应用户停止或熔断信号；
// 2. 用相对与绝对双阈值容差处理 IEEE-754 尾数舍入（修复 FakeClock 下 rem < ULP(now) 导致的死循环）；
// 3. 连续 3 次观测时钟未有效推进时强制收口，防止停滞/非单调时钟永久挂死。
template <typename Clock, typename StopPred>
inline bool sleep_interruptible(Clock* clock,
                                double duration_s,
                                StopPred&& should_stop,
                                double slice_s = 0.05) {
    constexpr double kMinEpsS = 1e-9;
    if (should_stop()) {
        return false;
    }
    if (clock == nullptr || !std::isfinite(duration_s) || duration_s <= kMinEpsS) {
        return !should_stop();
    }
    const double eff_slice = (std::isfinite(slice_s) && slice_s > kMinEpsS) ? slice_s : 0.05;
    const double start_s = clock->now_s();
    if (!std::isfinite(start_s)) {
        return !should_stop();
    }
    const double target_s = start_s + duration_s;
    const double tol_s = std::max(kMinEpsS, std::abs(target_s) * 1e-12);

    // 防止超大 duration_s/极小 slice_s 溢出迭代计数，同时留出充足余量。
    const double raw_steps = std::ceil(duration_s / eff_slice);
    const std::int64_t max_iters =
        (std::isfinite(raw_steps) && raw_steps < 1e9) ? (static_cast<std::int64_t>(raw_steps) + 64) : 1000000000LL;

    int stalled_steps = 0;
    for (std::int64_t iter = 0; iter < max_iters; ++iter) {
        if (should_stop()) {
            return false;
        }
        const double now_s = clock->now_s();
        if (!std::isfinite(now_s)) {
            return false;
        }
        const double rem = target_s - now_s;
        if (rem <= tol_s) {
            return true;
        }
        const double step = std::min(eff_slice, rem);
        clock->sleep_s(step);
        const double after_s = clock->now_s();
        const double min_progress = std::min(step * 0.01, kMinEpsS);
        if (!std::isfinite(after_s) || (after_s - now_s) <= min_progress) {
            if (++stalled_steps >= 3) {
                return !should_stop();
            }
        } else {
            stalled_steps = 0;
        }
    }
    return !should_stop();
}

// 补足到固定截止时间（消除采集/推理处理耗时叠加 sleep 造成的帧频漂移）。
template <typename Clock>
inline void sleep_until_deadline(Clock* clock, double next_deadline_s) {
    if (clock == nullptr || !std::isfinite(next_deadline_s)) {
        return;
    }
    const double rem = next_deadline_s - clock->now_s();
    if (rem > 1e-4) {
        clock->sleep_s(rem);
    }
}

// 节流计时器：统一替换散落各处的 `if (now - last_t >= interval)` 手写状态变量。
class ThrottleTimer {
public:
    explicit ThrottleTimer(double interval_s = 1.0) noexcept
        : interval_s_(std::isfinite(interval_s) && interval_s > 0.0 ? interval_s : 0.0) {}

    bool ready(double now_s) const noexcept {
        if (!std::isfinite(now_s)) {
            return false;
        }
        // 时钟回拨（now_s < last_fire_s_）视作就绪并在 try_acquire 重置基准，避免永久阻塞。
        return !has_fired_ || now_s < last_fire_s_ || (now_s - last_fire_s_) >= interval_s_;
    }

    bool try_acquire(double now_s) noexcept {
        if (!ready(now_s)) {
            return false;
        }
        has_fired_ = true;
        last_fire_s_ = now_s;
        return true;
    }

    void mark_fired(double now_s) noexcept {
        if (std::isfinite(now_s)) {
            has_fired_ = true;
            last_fire_s_ = now_s;
        }
    }

    void reset() noexcept {
        has_fired_ = false;
        last_fire_s_ = 0.0;
    }

    double interval_s() const noexcept { return interval_s_; }

private:
    double interval_s_ = 1.0;
    double last_fire_s_ = 0.0;
    bool has_fired_ = false;
};

// 将 Unix 秒级时间戳换算为 UTC+8 当日分钟数 [0, 1439]（全 int64 范围无溢出、负数时间戳正确向下取整）。
[[nodiscard]] inline int utc8_minute_of_day(std::int64_t epoch_sec) noexcept {
    constexpr std::int64_t kSecondsPerDay = 86400;
    constexpr std::int64_t kUtc8OffsetSec = 8 * 3600;
    const std::int64_t sec_mod = ((epoch_sec % kSecondsPerDay) + kSecondsPerDay) % kSecondsPerDay;
    const std::int64_t utc8_sec = (sec_mod + kUtc8OffsetSec) % kSecondsPerDay;
    return static_cast<int>(utc8_sec / 60);
}

// 严格解析 "HH:MM-HH:MM" 日出日落时间区间（分钟数 [0, 1439] 且日出 != 日落；失败时不修改输出参数）。
[[nodiscard]] inline bool parse_sun_hours_hhmm(std::string_view raw,
                                               int& out_sunrise,
                                               int& out_sunset) noexcept {
    if (raw.size() != 11u || raw[5] != '-') {
        return false;
    }
    auto parse_hm = [](std::string_view part) noexcept -> std::optional<int> {
        if (part.size() != 5u || part[2] != ':') {
            return std::nullopt;
        }
        auto is_digit = [](char c) noexcept { return c >= '0' && c <= '9'; };
        if (!is_digit(part[0]) || !is_digit(part[1]) || !is_digit(part[3]) || !is_digit(part[4])) {
            return std::nullopt;
        }
        const auto h = parse_int(part.substr(0, 2));
        const auto m = parse_int(part.substr(3, 2));
        if (!h.has_value() || !m.has_value() || *h < 0 || *h > 23 || *m < 0 || *m > 59) {
            return std::nullopt;
        }
        return *h * 60 + *m;
    };
    const auto rise = parse_hm(raw.substr(0, 5));
    const auto set = parse_hm(raw.substr(6, 5));
    if (!rise.has_value() || !set.has_value() || *rise == *set) {
        return false;
    }
    out_sunrise = *rise;
    out_sunset = *set;
    return true;
}

} // namespace petit::common
