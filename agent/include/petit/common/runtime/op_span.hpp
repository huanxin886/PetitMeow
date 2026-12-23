#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace petit::common {

class OperationTracer;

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
inline constexpr std::size_t kOpTracerMaxStackDepth = 32;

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

// 热路径 Span 栈帧句柄（由 OperationTracer::SpanHandle 复用，零重头依赖）。
struct OpSpanHandle {
    std::size_t index = kOpTracerMaxStackDepth;
    std::uint64_t token = 0;
    bool active = false;
};

// 线程局部当前活跃 Tracer 查询（供无 TaskContext 的底层函数如 sleep_interruptible / OrtSession 自动归属）。
[[nodiscard]] OperationTracer* current_op_tracer() noexcept;

// 操作耗时 RAII Span：离开作用域自动结算 inclusive / exclusive 耗时并回扣父帧；
// 关键业务阶段 Span 自动联动同步线程日志上下文 op_stage（引用稳定 bucket 缓冲，零悬空视图与零堆分配）。
class ScopedOpSpan {
public:
    ScopedOpSpan(OpCategory cat, std::string_view tag) noexcept;
    ScopedOpSpan(OperationTracer* tracer, OpCategory cat, std::string_view tag) noexcept;
    ~ScopedOpSpan() noexcept;

    ScopedOpSpan(const ScopedOpSpan&) = delete;
    ScopedOpSpan& operator=(const ScopedOpSpan&) = delete;
    ScopedOpSpan(ScopedOpSpan&&) = delete;
    ScopedOpSpan& operator=(ScopedOpSpan&&) = delete;

    void mark_error() noexcept;
    void set_inference_meta(std::string_view ep, bool is_cold) noexcept;

    [[nodiscard]] bool active() const noexcept { return handle_.active; }
    [[nodiscard]] std::string_view stage() const noexcept;

private:
    OperationTracer* tracer_ = nullptr;
    OpSpanHandle handle_{};
    bool log_stage_pushed_ = false;
};

} // namespace petit::common

#define PETIT_OP_DETAIL_CONCAT_IMPL(a, b) a##b
#define PETIT_OP_DETAIL_CONCAT(a, b) PETIT_OP_DETAIL_CONCAT_IMPL(a, b)

#define PETIT_OP_SPAN(cat, tag) \
    ::petit::common::ScopedOpSpan PETIT_OP_DETAIL_CONCAT(_petit_op_span_, __LINE__)(cat, tag)
