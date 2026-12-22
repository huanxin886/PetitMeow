#pragma once

#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/error.hpp"

namespace petit::common {

enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info,
    Warn,
    Error,
    Ok,
};

constexpr const char* log_level_to_string(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERR";
    case LogLevel::Ok: return "OK";
    }
    return "INFO";
}

// 线程安全日志限流器：按 (module, error_code) 维度在固定窗口（默认 5 秒）内聚合重复错误。
// 首次命中立即放行；窗口内重复命中被折叠计数；窗口到期或 flush 时携带 repeat_count 汇总放行，防止日志洪泛。
class LogRateLimiter {
public:
    struct Decision {
        bool emit = false;
        int repeat_count = 0;
        double window_elapsed_s = 0.0;
    };

    // flush_suppressed 仅汇总窗口内被折叠的纯抑制次数（suppressed_count >= 1，不含上次已放行的首次命中）。
    struct FlushedRecord {
        std::string module;
        std::string error_code;
        int suppressed_count = 0;
        double window_elapsed_s = 0.0;
    };

    explicit LogRateLimiter(double window_s = 5.0) noexcept
        : window_s_(std::isfinite(window_s) && window_s > 0.0 ? window_s : 5.0) {}

    Decision check(std::string_view module, ErrorCode code, double now_s) {
        return check(module, error_code_to_string(code), now_s);
    }

    Decision check(std::string_view module, std::string_view error_code, double now_s) {
        if (!std::isfinite(now_s)) {
            return Decision{true, 1, 0.0};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const Key key{std::string(module), std::string(error_code)};
        auto it = buckets_.find(key);
        if (it == buckets_.end()) {
            buckets_.emplace(key, Bucket{now_s, 0});
            return Decision{true, 1, 0.0};
        }
        Bucket& b = it->second;
        const double elapsed = now_s - b.window_start_s;
        if (elapsed < 0.0) {
            // 时钟回拨时安全重置窗口，避免永久抑制。
            b.window_start_s = now_s;
            const int total = b.suppressed_count + 1;
            b.suppressed_count = 0;
            return Decision{true, total, 0.0};
        }
        if (elapsed < window_s_) {
            ++b.suppressed_count;
            return Decision{false, 0, elapsed};
        }
        const int total = b.suppressed_count + 1;
        b.window_start_s = now_s;
        b.suppressed_count = 0;
        return Decision{true, total, elapsed};
    }

    // 冲刷当前已被抑制的聚合计数（force=true 用于会话退出收口；force=false 仅冲刷已满窗口条目）。
    std::vector<FlushedRecord> flush_suppressed(double now_s, bool force = true) {
        std::vector<FlushedRecord> out;
        if (!std::isfinite(now_s)) {
            return out;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& [key, b] : buckets_) {
            if (b.suppressed_count <= 0) {
                continue;
            }
            const double elapsed = std::max(0.0, now_s - b.window_start_s);
            if (!force && elapsed < window_s_) {
                continue;
            }
            out.push_back(FlushedRecord{
                key.first,
                key.second,
                b.suppressed_count,
                elapsed,
            });
            b.suppressed_count = 0;
            b.window_start_s = now_s;
        }
        return out;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        buckets_.clear();
    }

    double window_s() const noexcept { return window_s_; }

    static std::string format_repeat_suffix(int repeat_count) {
        if (repeat_count <= 1) {
            return {};
        }
        return " (repeat_count=" + std::to_string(repeat_count) + ")";
    }

    // 用于 flush_suppressed 独立汇总行：即使仅抑制 1 次也显式输出，避免被 repeat_count<=1 吞掉。
    static std::string format_suppressed_suffix(int suppressed_count) {
        if (suppressed_count <= 0) {
            return {};
        }
        return " (suppressed_repeat_count=" + std::to_string(suppressed_count) + ")";
    }

private:
    using Key = std::pair<std::string, std::string>;
    struct Bucket {
        double window_start_s = 0.0;
        int suppressed_count = 0;
    };

    double window_s_ = 5.0;
    mutable std::mutex mutex_;
    std::map<Key, Bucket> buckets_;
};

// 全局 L0 统一诊断日志器：收口离线探针与底层模块散落的裸 stderr/stdout 输出，
// 并内置 5s LogRateLimiter 聚合节流能力；运行期可由 AgentRuntime 注入统一日志汇。
class Logger {
public:
    using SinkFn = std::function<void(LogLevel level, std::string_view tag, std::string_view msg, bool to_stderr)>;

    static Logger& instance();

    void set_sink(SinkFn sink);
    void clear_sink();
    [[nodiscard]] bool has_sink() const;

    void log(LogLevel level, std::string_view tag, std::string_view msg, bool to_stderr = false) const;
    void diag(std::string_view tag, std::string_view msg, bool to_stderr = true) const;

    bool log_rate_limited(LogLevel level,
                          std::string_view tag,
                          std::string_view module,
                          std::string_view error_code,
                          std::string_view msg,
                          double now_s = -1.0,
                          bool to_stderr = true);

    bool log_rate_limited(LogLevel level,
                          std::string_view tag,
                          std::string_view module,
                          ErrorCode code,
                          std::string_view msg,
                          double now_s = -1.0,
                          bool to_stderr = true);

    void reset_rate_limiter_for_tests();

private:
    Logger() = default;

    mutable std::mutex sink_mu_;
    mutable std::condition_variable sink_cv_;
    mutable std::size_t in_flight_callbacks_ = 0;
    mutable std::mutex stdio_mu_;
    SinkFn sink_{};
    LogRateLimiter rate_limiter_{5.0};
};

} // namespace petit::common
