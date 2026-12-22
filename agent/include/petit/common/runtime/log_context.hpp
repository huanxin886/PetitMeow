#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace petit::common {

// L0 零堆分配线程局部日志关联栈的最大嵌套深度（供 U1 日志与 U2 OperationTracer 共用）。
inline constexpr std::size_t kMaxLogContextDepth = 16;
inline constexpr std::size_t kMaxTraceIdLen = 32;
inline constexpr std::size_t kMaxSpanIdLen = 16;

// 严格校验并归一化十六进制 Trace/Span ID：仅放行纯 ASCII [0-9a-fA-F] 并转小写，
// 任一非法字符出现即整体置空（防日志/JSON 注入与零 PII 子串残留），超长纯 hex 截断至 max_len。
[[nodiscard]] inline std::string sanitize_hex_id(std::string_view raw, std::size_t max_len = 64) {
    auto is_ws = [](unsigned char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };
    std::size_t start = 0;
    std::size_t end = raw.size();
    while (start < end && is_ws(static_cast<unsigned char>(raw[start]))) {
        ++start;
    }
    while (end > start && is_ws(static_cast<unsigned char>(raw[end - 1]))) {
        --end;
    }
    if (start >= end || max_len == 0u) {
        return {};
    }
    const std::string_view trimmed = raw.substr(start, end - start);
    for (char ch : trimmed) {
        const auto u = static_cast<unsigned char>(ch);
        const bool is_hex = (u >= '0' && u <= '9') ||
                            (u >= 'a' && u <= 'f') ||
                            (u >= 'A' && u <= 'F');
        if (!is_hex) {
            return {};
        }
    }
    const std::size_t out_len = std::min(trimmed.size(), max_len);
    std::string out;
    out.reserve(out_len);
    for (std::size_t i = 0; i < out_len; ++i) {
        const auto u = static_cast<unsigned char>(trimmed[i]);
        if (u >= 'A' && u <= 'F') {
            out.push_back(static_cast<char>(u - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(u));
        }
    }
    return out;
}

// 非拥有只读字符串视图参数包装：显式禁用右值 std::string&& 隐式转换，
// 在编译期阻断临时字符串传入 ScopedLogContext / ScopedLogStage 造成的悬空 string_view。
struct BorrowedStringView {
    std::string_view value{};

    constexpr BorrowedStringView() noexcept = default;
    constexpr BorrowedStringView(std::string_view sv) noexcept : value(sv) {}
    constexpr BorrowedStringView(const char* s) noexcept
        : value(s != nullptr ? std::string_view(s) : std::string_view{}) {}
    BorrowedStringView(const std::string& s) noexcept : value(s) {}
    BorrowedStringView(std::string&&) = delete;
    BorrowedStringView(const std::string&&) = delete;
};

// 只读关联上下文快照：仅持非拥有视图与整数，严禁在热路径产生堆分配；
// 压栈方须保证底层字符串在对应 RAII 守卫生命周期内有效。
struct LogContextSnapshot {
    std::string_view execution_id{};
    std::string_view task_name{};
    std::string_view task_instance_id{};
    int task_attempt = 0;
    int round_index = -1;
    std::string_view op_stage{};
    std::string_view trace_id{};
    std::string_view span_id{};

    [[nodiscard]] bool empty() const noexcept {
        return execution_id.empty() && task_name.empty() && task_instance_id.empty() &&
               task_attempt == 0 && round_index < 0 && op_stage.empty() &&
               trace_id.empty() && span_id.empty();
    }
};

namespace detail {

struct LogContextStack {
    std::array<LogContextSnapshot, kMaxLogContextDepth> frames{};
    std::size_t depth = 0;
};

inline LogContextStack& thread_log_context_stack() noexcept {
    thread_local LogContextStack stack{};
    return stack;
}

inline bool push_log_context(const LogContextSnapshot& snapshot) noexcept {
    auto& stack = thread_log_context_stack();
    if (stack.depth >= kMaxLogContextDepth) {
        return false;
    }
    stack.frames[stack.depth] = snapshot;
    ++stack.depth;
    return true;
}

inline void pop_log_context() noexcept {
    auto& stack = thread_log_context_stack();
    if (stack.depth > 0) {
        --stack.depth;
    }
}

} // namespace detail

// 返回当前线程栈顶只读关联快照；栈空时返回全默认空快照（round_index = -1, op_stage = ""）。
[[nodiscard]] inline const LogContextSnapshot& current_log_context() noexcept {
    static const LogContextSnapshot kEmpty{};
    const auto& stack = detail::thread_log_context_stack();
    if (stack.depth == 0) {
        return kEmpty;
    }
    return stack.frames[stack.depth - 1];
}

[[nodiscard]] inline std::size_t current_log_context_depth() noexcept {
    return detail::thread_log_context_stack().depth;
}

// 任务/动作级 RAII 关联上下文守卫：超出固定深度 16 时静默降级不越界，离开作用域自动恢复上层快照。
class ScopedLogContext {
public:
    explicit ScopedLogContext(const LogContextSnapshot& snapshot) noexcept
        : pushed_(detail::push_log_context(snapshot)) {}

    ScopedLogContext(BorrowedStringView execution_id,
                     BorrowedStringView task_name,
                     BorrowedStringView task_instance_id = {},
                     int task_attempt = 0,
                     int round_index = -1,
                     BorrowedStringView op_stage = {},
                     BorrowedStringView trace_id = {},
                     BorrowedStringView span_id = {}) noexcept
        : ScopedLogContext(LogContextSnapshot{
              execution_id.value,
              task_name.value,
              task_instance_id.value,
              task_attempt,
              round_index,
              op_stage.value,
              trace_id.value,
              span_id.value,
          }) {}

    ~ScopedLogContext() noexcept {
        if (pushed_) {
            detail::pop_log_context();
        }
    }

    ScopedLogContext(const ScopedLogContext&) = delete;
    ScopedLogContext& operator=(const ScopedLogContext&) = delete;
    ScopedLogContext(ScopedLogContext&&) = delete;
    ScopedLogContext& operator=(ScopedLogContext&&) = delete;

    [[nodiscard]] bool active() const noexcept { return pushed_; }

private:
    bool pushed_ = false;
};

// 阶段级 RAII 守卫：继承当前线程快照其余字段，仅覆写 op_stage（编译期拒绝右值 std::string&&）。
class ScopedLogStage {
public:
    explicit ScopedLogStage(BorrowedStringView op_stage) noexcept {
        LogContextSnapshot next = current_log_context();
        next.op_stage = op_stage.value;
        pushed_ = detail::push_log_context(next);
    }

    ~ScopedLogStage() noexcept {
        if (pushed_) {
            detail::pop_log_context();
        }
    }

    ScopedLogStage(const ScopedLogStage&) = delete;
    ScopedLogStage& operator=(const ScopedLogStage&) = delete;
    ScopedLogStage(ScopedLogStage&&) = delete;
    ScopedLogStage& operator=(ScopedLogStage&&) = delete;

    [[nodiscard]] bool active() const noexcept { return pushed_; }

private:
    bool pushed_ = false;
};

// 轮次级 RAII 守卫：继承当前线程快照其余字段，仅覆写 round_index。
class ScopedLogRound {
public:
    explicit ScopedLogRound(int round_index) noexcept {
        LogContextSnapshot next = current_log_context();
        next.round_index = round_index;
        pushed_ = detail::push_log_context(next);
    }

    ~ScopedLogRound() noexcept {
        if (pushed_) {
            detail::pop_log_context();
        }
    }

    ScopedLogRound(const ScopedLogRound&) = delete;
    ScopedLogRound& operator=(const ScopedLogRound&) = delete;
    ScopedLogRound(ScopedLogRound&&) = delete;
    ScopedLogRound& operator=(ScopedLogRound&&) = delete;

    [[nodiscard]] bool active() const noexcept { return pushed_; }

private:
    bool pushed_ = false;
};

} // namespace petit::common
