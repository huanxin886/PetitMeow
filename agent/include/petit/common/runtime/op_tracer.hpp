#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"

namespace petit::common {

// Phase U2/U7 L0 操作类别枚举（18 类 + Count，与 Kotlin OpTimingModels 逐字小写对齐）。
enum class OpCategory : std::uint8_t {
    Round = 0,
    Capture,
    Inference,
    ModelLoad,
    Ocr,
    Navigation,
    CameraTurn,
    JoystickMove,
    Touch,
    GuardOverlay,
    GuardNetwork,
    Dialogue,
    AutoEat,
    ToolSwitch,
    PhoneMenu,
    SleepWait,
    Action,
    Other,
    Count,
};

inline constexpr std::size_t kOpCategoryCount = static_cast<std::size_t>(OpCategory::Count);
inline constexpr std::size_t kOpTracerMaxBuckets = 64;
inline constexpr std::size_t kOpTracerMaxStackDepth = 32;
inline constexpr std::size_t kOpTracerReservoirSize = 128;
inline constexpr std::size_t kOpTracerMaxTagLen = 47;
inline constexpr std::size_t kOpTracerMaxEpLen = 15;
inline constexpr std::size_t kOpTracerRoundHistorySize = 64;
inline constexpr double kOpTracerSlowRoundMs = 2500.0;
inline constexpr double kOpTracerSlowRoundMedianRatio = 2.0;

[[nodiscard]] constexpr std::string_view op_category_name(OpCategory cat) noexcept {
    switch (cat) {
    case OpCategory::Round: return "round";
    case OpCategory::Capture: return "capture";
    case OpCategory::Inference: return "inference";
    case OpCategory::ModelLoad: return "model_load";
    case OpCategory::Ocr: return "ocr";
    case OpCategory::Navigation: return "navigation";
    case OpCategory::CameraTurn: return "camera_turn";
    case OpCategory::JoystickMove: return "joystick_move";
    case OpCategory::Touch: return "touch";
    case OpCategory::GuardOverlay: return "guard_overlay";
    case OpCategory::GuardNetwork: return "guard_network";
    case OpCategory::Dialogue: return "dialogue";
    case OpCategory::AutoEat: return "auto_eat";
    case OpCategory::ToolSwitch: return "tool_switch";
    case OpCategory::PhoneMenu: return "phone_menu";
    case OpCategory::SleepWait: return "sleep_wait";
    case OpCategory::Action: return "action";
    case OpCategory::Other:
    case OpCategory::Count:
    default: return "other";
    }
}

[[nodiscard]] constexpr std::uint64_t fnv1a64(std::string_view sv) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char ch : sv) {
        h ^= static_cast<std::uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

// 归一化子目录模型名或复合操作名（如 "detect/fishing/fish-det.v2" -> "detect_fishing_fish_det_v2"）：
// 仅将路径/版本分隔符 '/' '\' '-' '.' 折叠为 '_'，其余字符仍严守 [A-Za-z0-9_] 且禁 >=6 位连续数字（零 PII）。
[[nodiscard]] std::string normalize_op_tag(std::string_view raw,
                                           std::string_view fallback = "unnamed");

// 单个任务级操作分桶只读快照（用于 task_timing 与离线单测校验）。
struct OpBucketSnapshot {
    OpCategory category = OpCategory::Other;
    std::string tag;
    std::string ep;
    std::uint64_t count = 0;
    std::uint64_t errors = 0;
    std::uint64_t cold_calls = 0;
    double total_ms = 0.0;
    double excl_ms = 0.0;
    double avg_ms = 0.0;
    double min_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double max_ms = 0.0;
};

// 单轮内有调用的操作项快照（用于 round_metrics）。
struct RoundOpSnapshot {
    OpCategory category = OpCategory::Other;
    std::string tag;
    std::uint64_t count = 0;
    std::uint64_t errors = 0;
    double total_ms = 0.0;
    double excl_ms = 0.0;
    double max_ms = 0.0;
};

struct RoundMetricsSnapshot {
    std::string task;
    std::string domain;
    int round_index = 0;
    double round_ms = 0.0;
    bool slow_round = false;
    std::vector<RoundOpSnapshot> ops;
};

struct TaskTimingSnapshot {
    std::string task;
    std::string action;
    std::string domain;
    int rounds = 0;
    double elapsed_ms = 0.0;
    std::vector<OpBucketSnapshot> ops;
};

// L0 零堆分配每轮每项操作耗时追踪引擎：
// - 热路径固定 64 槽开放寻址哈希表 + 18 类安全溢流槽，零动态内存分配；
// - 32 层固定 RAII 栈，精准计算 inclusive / exclusive 耗时，父子嵌套零重复计入；
// - 支持 PauseScope 冻结活跃时钟（扣除断网重连等待）与 RoundScope 轮次节流上报。
class OperationTracer {
public:
    using ClockNsFn = std::int64_t (*)(void*) noexcept;

    struct SpanHandle {
        std::size_t index = kOpTracerMaxStackDepth;
        std::uint64_t token = 0;
        bool active = false;
    };

    OperationTracer(std::string task,
                    std::string action,
                    std::string domain = {},
                    ProtocolEmitter emitter = {},
                    ClockNsFn clock_ns_fn = nullptr,
                    void* clock_ctx = nullptr);
    ~OperationTracer() noexcept;

    OperationTracer(const OperationTracer&) = delete;
    OperationTracer& operator=(const OperationTracer&) = delete;
    OperationTracer(OperationTracer&&) = delete;
    OperationTracer& operator=(OperationTracer&&) = delete;

    // 默认开启；环境变量 PETIT_OP_TRACE=0 时关闭（缓存到 std::atomic<int>，热路径零 getenv）。
    [[nodiscard]] static bool is_enabled() noexcept;
    static void refresh_enabled_from_env() noexcept;

    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] int round_index() const noexcept { return round_index_; }
    [[nodiscard]] std::size_t stack_depth() const noexcept { return stack_depth_; }
    [[nodiscard]] std::size_t max_stack_depth_reached() const noexcept { return max_stack_depth_reached_; }
    [[nodiscard]] std::uint64_t stack_overflow_count() const noexcept { return stack_overflow_count_; }
    [[nodiscard]] std::size_t distinct_bucket_count() const noexcept { return primary_bucket_count_; }
    [[nodiscard]] std::uint64_t bucket_overflow_count() const noexcept { return bucket_overflow_count_; }
    [[nodiscard]] bool is_paused() const noexcept { return pause_depth_ > 0; }
    [[nodiscard]] bool flushed() const noexcept { return flushed_; }
    [[nodiscard]] const std::string& task() const noexcept { return task_; }
    [[nodiscard]] const std::string& action() const noexcept { return action_; }
    [[nodiscard]] const std::string& domain() const noexcept { return domain_; }

    [[nodiscard]] std::int64_t active_now_ns() const noexcept;
    [[nodiscard]] double elapsed_ms() const noexcept;
    [[nodiscard]] double paused_ms() const noexcept;

    void set_emitter(ProtocolEmitter emitter);

    // 供 ScopedOpSpan / PauseScope / RoundScope 调用的零堆分配热路径原语。
    [[nodiscard]] SpanHandle begin_span(OpCategory cat, std::string_view tag) noexcept;
    [[nodiscard]] std::string_view span_tag_view(const SpanHandle& handle) const noexcept {
        if (!enabled_ || !handle.active || handle.index >= stack_depth_) {
            return {};
        }
        const ActiveSpanFrame& frame = stack_[handle.index];
        if (frame.token != handle.token || frame.bucket == nullptr) {
            return {};
        }
        return frame.bucket->tag_view();
    }
    void mark_span_error(const SpanHandle& handle) noexcept;
    void set_span_inference_meta(const SpanHandle& handle, std::string_view ep, bool is_cold) noexcept;
    void end_span(const SpanHandle& handle) noexcept;

    // 直接记录外部测时样本（如异步/单次推理），若当前存在父 Span 则自动扣减父帧 excl_ns。
    void record_sample(OpCategory cat,
                       std::string_view tag,
                       std::int64_t duration_ns,
                       bool is_error = false,
                       std::string_view ep = {},
                       bool is_cold = false) noexcept;

    void begin_pause() noexcept;
    void end_pause() noexcept;

    [[nodiscard]] bool begin_round(std::string_view round_tag = "round") noexcept;
    void end_round() noexcept;

    [[nodiscard]] TaskTimingSnapshot snapshot_task_timing() const;
    [[nodiscard]] JsonValue build_task_timing_json() const;
    [[nodiscard]] static JsonValue build_round_metrics_json(const RoundMetricsSnapshot& snap);

    // 幂等输出 task_timing 事件（经 ProtocolEmitter 发 @@PETIT:METRIC@@），重复调用仅首次生效。
    bool flush_task_timing();

private:
    struct OpBucket {
        bool occupied = false;
        OpCategory category = OpCategory::Other;
        std::uint8_t tag_len = 0;
        std::uint8_t ep_len = 0;
        char tag_buf[kOpTracerMaxTagLen + 1]{};
        char ep_buf[kOpTracerMaxEpLen + 1]{};
        std::uint64_t tag_hash = 0;

        // 全任务累计统计
        std::uint64_t count = 0;
        std::uint64_t errors = 0;
        std::uint64_t cold_calls = 0;
        std::int64_t total_incl_ns = 0;
        std::int64_t total_excl_ns = 0;
        std::int64_t min_ns = 0;
        std::int64_t max_ns = 0;

        // 当轮累计统计（每轮结束旋转清零）
        std::uint32_t round_count = 0;
        std::uint32_t round_errors = 0;
        std::int64_t round_incl_ns = 0;
        std::int64_t round_excl_ns = 0;
        std::int64_t round_max_ns = 0;

        // 128-float Reservoir 样本窗（用于计算 p50_ms / p95_ms）
        std::uint16_t sample_count = 0;
        std::uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
        std::array<float, kOpTracerReservoirSize> samples{};

        [[nodiscard]] std::string_view tag_view() const noexcept {
            return std::string_view(tag_buf, tag_len);
        }
        [[nodiscard]] std::string_view ep_view() const noexcept {
            return std::string_view(ep_buf, ep_len);
        }
    };

    struct ActiveSpanFrame {
        OpBucket* bucket = nullptr;
        std::int64_t start_active_ns = 0;
        std::int64_t child_active_ns = 0;
        std::uint64_t token = 0;
        bool has_error = false;
        bool is_cold = false;
        std::uint8_t ep_len = 0;
        char ep_buf[kOpTracerMaxEpLen + 1]{};
    };

    [[nodiscard]] std::int64_t raw_now_ns() const noexcept;
    [[nodiscard]] OpBucket* find_or_insert_bucket(OpCategory cat, std::string_view raw_tag) noexcept;
    void commit_bucket(OpBucket& bucket,
                       std::int64_t incl_ns,
                       std::int64_t excl_ns,
                       bool is_error,
                       std::string_view ep,
                       bool is_cold) noexcept;
    void pop_top_frame(std::int64_t now_active_ns) noexcept;
    void reset_round_buckets() noexcept;
    [[nodiscard]] double compute_round_history_median_ms() const noexcept;
    void push_round_history_ms(double round_ms) noexcept;

    std::string task_;
    std::string action_;
    std::string domain_;
    ProtocolEmitter emitter_;
    ClockNsFn clock_ns_fn_ = nullptr;
    void* clock_ctx_ = nullptr;
    bool enabled_ = true;
    bool flushed_ = false;

    std::int64_t start_active_ns_ = 0;
    mutable std::int64_t last_active_ns_ = 0;
    std::int64_t paused_total_ns_ = 0;
    std::int64_t pause_start_raw_ns_ = 0;
    int pause_depth_ = 0;

    int round_index_ = 0;
    int round_depth_ = 0;
    SpanHandle active_round_span_{};
    std::int64_t round_start_active_ns_ = 0;
    std::array<float, kOpTracerRoundHistorySize> round_history_ms_{};
    std::size_t round_history_count_ = 0;
    std::size_t round_history_pos_ = 0;

    std::array<OpBucket, kOpTracerMaxBuckets> buckets_{};
    std::array<OpBucket, kOpCategoryCount> overflow_buckets_{};
    std::size_t primary_bucket_count_ = 0;
    std::uint64_t bucket_overflow_count_ = 0;

    std::array<ActiveSpanFrame, kOpTracerMaxStackDepth> stack_{};
    std::size_t stack_depth_ = 0;
    std::size_t max_stack_depth_reached_ = 0;
    std::uint64_t stack_overflow_count_ = 0;
    std::uint64_t next_span_token_ = 1;
};

// 线程局部当前活跃 Tracer 查询（供无 TaskContext 的底层函数如 sleep_interruptible / OrtSession 自动归属）。
[[nodiscard]] OperationTracer* current_op_tracer() noexcept;

// RAII 线程局部绑定守卫：退出作用域自动恢复前一个 Tracer，支持嵌套/异常安全。
class ScopedOpTracerBinding {
public:
    explicit ScopedOpTracerBinding(OperationTracer* tracer) noexcept;
    ~ScopedOpTracerBinding() noexcept;

    ScopedOpTracerBinding(const ScopedOpTracerBinding&) = delete;
    ScopedOpTracerBinding& operator=(const ScopedOpTracerBinding&) = delete;
    ScopedOpTracerBinding(ScopedOpTracerBinding&&) = delete;
    ScopedOpTracerBinding& operator=(ScopedOpTracerBinding&&) = delete;

private:
    OperationTracer* prev_ = nullptr;
};

// 解析 OperationTracer* / OperationTracer& / 含 .tracer 成员的上下文对象（如 TaskContext）。
[[nodiscard]] inline OperationTracer* resolve_op_tracer(OperationTracer* tracer) noexcept {
    return tracer != nullptr ? tracer : current_op_tracer();
}

[[nodiscard]] inline OperationTracer* resolve_op_tracer(OperationTracer& tracer) noexcept {
    return &tracer;
}

template <typename Ctx>
    requires requires(const Ctx& c) { c.tracer; }
[[nodiscard]] inline OperationTracer* resolve_op_tracer(const Ctx& ctx) noexcept {
    return ctx.tracer != nullptr ? ctx.tracer : current_op_tracer();
}

template <typename Ctx>
    requires requires(const Ctx* c) { c->tracer; }
[[nodiscard]] inline OperationTracer* resolve_op_tracer(const Ctx* ctx) noexcept {
    return (ctx != nullptr && ctx->tracer != nullptr) ? ctx->tracer : current_op_tracer();
}

// 判断操作类别是否应联动同步当前线程 LogContextSnapshot::op_stage（跳过逐帧高频叶操作，防止覆盖业务阶段名）。
[[nodiscard]] constexpr bool is_stage_sync_op_category(OpCategory cat) noexcept {
    switch (cat) {
    case OpCategory::Action:
    case OpCategory::Navigation:
    case OpCategory::GuardOverlay:
    case OpCategory::GuardNetwork:
    case OpCategory::Dialogue:
    case OpCategory::AutoEat:
    case OpCategory::ToolSwitch:
    case OpCategory::PhoneMenu:
        return true;
    default:
        return false;
    }
}

// 辅助将当前线程已校验的纯 hex trace_id / span_id 附加到 round_metrics / task_timing JSON。
inline void attach_trace_context_fields(JsonValue& obj) {
    const LogContextSnapshot& log_ctx = current_log_context();
    if (!log_ctx.trace_id.empty()) {
        const std::string clean_trace = sanitize_hex_id(log_ctx.trace_id, kMaxTraceIdLen);
        if (!clean_trace.empty()) {
            obj.set("trace_id", clean_trace);
        }
    }
    if (!log_ctx.span_id.empty()) {
        const std::string clean_span = sanitize_hex_id(log_ctx.span_id, kMaxSpanIdLen);
        if (!clean_span.empty()) {
            obj.set("span_id", clean_span);
        }
    }
}

// 操作耗时 RAII Span：离开作用域自动结算 inclusive / exclusive 耗时并回扣父帧；
// 关键业务阶段 Span 自动联动同步线程日志上下文 op_stage（引用稳定 bucket 缓冲，零悬空视图与零堆分配）。
class ScopedOpSpan {
public:
    ScopedOpSpan(OpCategory cat, std::string_view tag) noexcept
        : ScopedOpSpan(current_op_tracer(), cat, tag) {}

    ScopedOpSpan(OperationTracer* tracer, OpCategory cat, std::string_view tag) noexcept
        : tracer_(tracer) {
        if (tracer_ != nullptr && tracer_->enabled()) {
            handle_ = tracer_->begin_span(cat, tag);
            if (handle_.active && is_stage_sync_op_category(cat)) {
                const std::string_view stage = tracer_->span_tag_view(handle_);
                if (!stage.empty()) {
                    LogContextSnapshot next = current_log_context();
                    next.op_stage = stage;
                    log_stage_pushed_ = detail::push_log_context(next);
                }
            }
        }
    }

    ~ScopedOpSpan() noexcept {
        if (log_stage_pushed_) {
            detail::pop_log_context();
        }
        if (handle_.active && tracer_ != nullptr) {
            tracer_->end_span(handle_);
        }
    }

    ScopedOpSpan(const ScopedOpSpan&) = delete;
    ScopedOpSpan& operator=(const ScopedOpSpan&) = delete;
    ScopedOpSpan(ScopedOpSpan&&) = delete;
    ScopedOpSpan& operator=(ScopedOpSpan&&) = delete;

    void mark_error() noexcept {
        if (handle_.active && tracer_ != nullptr) {
            tracer_->mark_span_error(handle_);
        }
    }

    void set_inference_meta(std::string_view ep, bool is_cold) noexcept {
        if (handle_.active && tracer_ != nullptr) {
            tracer_->set_span_inference_meta(handle_, ep, is_cold);
        }
    }

    [[nodiscard]] bool active() const noexcept { return handle_.active; }
    [[nodiscard]] std::string_view stage() const noexcept {
        return (handle_.active && tracer_ != nullptr) ? tracer_->span_tag_view(handle_) : std::string_view{};
    }

private:
    OperationTracer* tracer_ = nullptr;
    OperationTracer::SpanHandle handle_{};
    bool log_stage_pushed_ = false;
};

// 活跃时钟冻结 RAII 守卫：重连等外源等待期间暂停所有在途 Span、当前轮与任务总耗时累计。
class PauseScope {
public:
    PauseScope() noexcept : PauseScope(current_op_tracer()) {}

    explicit PauseScope(OperationTracer* tracer) noexcept : tracer_(tracer) {
        if (tracer_ != nullptr && tracer_->enabled()) {
            tracer_->begin_pause();
            active_ = true;
        }
    }

    ~PauseScope() noexcept {
        if (active_ && tracer_ != nullptr) {
            tracer_->end_pause();
        }
    }

    PauseScope(const PauseScope&) = delete;
    PauseScope& operator=(const PauseScope&) = delete;
    PauseScope(PauseScope&&) = delete;
    PauseScope& operator=(PauseScope&&) = delete;

    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    OperationTracer* tracer_ = nullptr;
    bool active_ = false;
};

// 轮次级 RAII 守卫：自动递增 round_index、联动日志上下文轮次、轮末旋转 round_buckets 并按节流规则发 round_metrics。
class RoundScope {
public:
    explicit RoundScope(OperationTracer* tracer, std::string_view tag = "round") noexcept
        : tracer_(tracer) {
        if (tracer_ != nullptr && tracer_->enabled() && tracer_->begin_round(tag)) {
            active_ = true;
            LogContextSnapshot next = current_log_context();
            next.round_index = tracer_->round_index();
            log_round_pushed_ = detail::push_log_context(next);
        }
    }

    explicit RoundScope(OperationTracer& tracer, std::string_view tag = "round") noexcept
        : RoundScope(&tracer, tag) {}

    template <typename Ctx>
        requires requires(const Ctx& c) { c.tracer; }
    explicit RoundScope(const Ctx& ctx, std::string_view tag = "round") noexcept
        : RoundScope(resolve_op_tracer(ctx), tag) {}

    template <typename Ctx>
        requires requires(const Ctx* c) { c->tracer; }
    explicit RoundScope(const Ctx* ctx, std::string_view tag = "round") noexcept
        : RoundScope(resolve_op_tracer(ctx), tag) {}

    ~RoundScope() noexcept {
        if (active_ && tracer_ != nullptr) {
            tracer_->end_round();
        }
        if (log_round_pushed_) {
            detail::pop_log_context();
        }
    }

    RoundScope(const RoundScope&) = delete;
    RoundScope& operator=(const RoundScope&) = delete;
    RoundScope(RoundScope&&) = delete;
    RoundScope& operator=(RoundScope&&) = delete;

    [[nodiscard]] bool active() const noexcept { return active_; }

private:
    OperationTracer* tracer_ = nullptr;
    bool active_ = false;
    bool log_round_pushed_ = false;
};

} // namespace petit::common

#define PETIT_OP_DETAIL_CONCAT_IMPL(a, b) a##b
#define PETIT_OP_DETAIL_CONCAT(a, b) PETIT_OP_DETAIL_CONCAT_IMPL(a, b)

#define PETIT_OP_SPAN(cat, tag) \
    ::petit::common::ScopedOpSpan PETIT_OP_DETAIL_CONCAT(_petit_op_span_, __LINE__)(cat, tag)

#define PETIT_OP_ROUND(tracer_or_ctx) \
    ::petit::common::RoundScope PETIT_OP_DETAIL_CONCAT(_petit_op_round_, __LINE__)( \
        ::petit::common::resolve_op_tracer(tracer_or_ctx))

#define PETIT_OP_PAUSE() \
    ::petit::common::PauseScope PETIT_OP_DETAIL_CONCAT(_petit_op_pause_, __LINE__) {}
