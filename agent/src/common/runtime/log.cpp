#include "petit/common/runtime/log.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"

namespace petit::common {

namespace {

thread_local std::size_t tls_in_logger_callback_depth = 0;

double steady_now_seconds() noexcept {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

namespace detail {

std::atomic<std::uint8_t> g_runtime_log_level{
    static_cast<std::uint8_t>(default_runtime_log_level())};

} // namespace detail

LogLevel parse_log_level(std::string_view raw, LogLevel fallback) noexcept {
    const std::string_view sv = trim_ascii_view(raw);
    if (sv.empty()) {
        return fallback;
    }
    if (ieq_ascii(sv, "debug")) {
        return LogLevel::Debug;
    }
    if (ieq_ascii(sv, "info")) {
        return LogLevel::Info;
    }
    if (ieq_ascii(sv, "warn") || ieq_ascii(sv, "warning")) {
        return LogLevel::Warn;
    }
    if (ieq_ascii(sv, "error") || ieq_ascii(sv, "err")) {
        return LogLevel::Error;
    }
    return fallback;
}

LogLevel sync_runtime_log_level_from_env() noexcept {
    const LogLevel fallback = default_runtime_log_level();
    const auto raw = get_runtime_env("PETIT_LOG_LEVEL");
    const LogLevel resolved = raw.has_value() ? parse_log_level(*raw, fallback) : fallback;
    set_runtime_log_level(resolved);
    return resolved;
}

Logger& Logger::instance() {
    static Logger inst;
    return inst;
}

void Logger::set_sink(SinkFn sink) {
    SinkFn old_sink;
    {
        std::lock_guard<std::mutex> lock(sink_mu_);
        old_sink = std::move(sink_);
        sink_ = std::move(sink);
    }
    // 在锁外析构旧回调捕获对象，避免析构器内重入锁。
}

void Logger::clear_sink() {
    SinkFn old_sink;
    {
        std::unique_lock<std::mutex> lock(sink_mu_);
        old_sink = std::move(sink_);
        sink_ = SinkFn{};
        // 若由回调自身重入调用 clear_sink()，不等待自身在途计数归零以杜绝死锁；
        // 其余线程（如 unregister）等待全部在途回调结束再返回，消除并发释放 user_data 的 UAF。
        if (tls_in_logger_callback_depth == 0) {
            sink_cv_.wait(lock, [this]() { return in_flight_callbacks_ == 0; });
        }
    }
}

bool Logger::has_sink() const {
    std::lock_guard<std::mutex> lock(sink_mu_);
    return static_cast<bool>(sink_);
}

void Logger::log(LogLevel level, std::string_view tag, std::string_view msg, bool to_stderr) const {
    const std::string clean = sanitize_single_line(msg);
    if (clean.empty()) {
        return;
    }

    // 声明顺序保证先析构 sink_copy 再递减 in_flight_callbacks_ 并唤醒 clear_sink()，
    // 防止旧回调捕获对象的析构在 clear_sink() 返回后才执行。
    struct InFlightGuard {
        const Logger* self = nullptr;
        bool armed = false;

        void arm() noexcept {
            armed = true;
            ++tls_in_logger_callback_depth;
        }

        ~InFlightGuard() noexcept {
            if (!armed || self == nullptr) {
                return;
            }
            if (tls_in_logger_callback_depth > 0) {
                --tls_in_logger_callback_depth;
            }
            std::lock_guard<std::mutex> lock(self->sink_mu_);
            if (self->in_flight_callbacks_ > 0) {
                --self->in_flight_callbacks_;
            }
            if (self->in_flight_callbacks_ == 0) {
                self->sink_cv_.notify_all();
            }
        }
    };

    InFlightGuard guard{this, false};
    SinkFn sink_copy;
    {
        std::lock_guard<std::mutex> lock(sink_mu_);
        sink_copy = sink_;
        if (sink_copy) {
            ++in_flight_callbacks_;
            guard.arm();
        }
    }
    if (sink_copy) {
        sink_copy(level, tag, clean, to_stderr);
        return;
    }

    // 独立离线 CLI（如 --probe）未绑定运行时回调时，写 stderr 以严格避免污染 stdout JSON 协议流。
    std::string line;
    if (!tag.empty()) {
        line.reserve(tag.size() + clean.size() + 4u);
        line.push_back('[');
        line.append(tag);
        line.append("] ");
    } else {
        line.reserve(clean.size() + 1u);
    }
    line.append(clean);
    line.push_back('\n');

    std::lock_guard<std::mutex> io_lock(stdio_mu_);
    FILE* stream = to_stderr ? stderr : stdout;
    (void)std::fwrite(line.data(), 1, line.size(), stream);
    (void)std::fflush(stream);
}

void Logger::diag(std::string_view tag, std::string_view msg, bool to_stderr) const {
    log(LogLevel::Info, tag, msg, to_stderr);
}

bool Logger::log_rate_limited(LogLevel level,
                              std::string_view tag,
                              std::string_view module,
                              std::string_view error_code,
                              std::string_view msg,
                              double now_s,
                              bool to_stderr) {
    const double ts = (now_s >= 0.0 && std::isfinite(now_s)) ? now_s : steady_now_seconds();
    const auto decision = rate_limiter_.check(module, error_code, ts);
    if (!decision.emit) {
        return false;
    }
    std::string body = sanitize_single_line(msg);
    if (body.empty()) {
        return false;
    }
    body.append(LogRateLimiter::format_repeat_suffix(decision.repeat_count));
    log(level, tag, body, to_stderr);
    return true;
}

bool Logger::log_rate_limited(LogLevel level,
                              std::string_view tag,
                              std::string_view module,
                              ErrorCode code,
                              std::string_view msg,
                              double now_s,
                              bool to_stderr) {
    return log_rate_limited(level, tag, module, error_code_to_string(code), msg, now_s, to_stderr);
}

void Logger::reset_rate_limiter_for_tests() {
    rate_limiter_.clear();
}

} // namespace petit::common
