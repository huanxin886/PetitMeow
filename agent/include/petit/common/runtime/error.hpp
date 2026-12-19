#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace petit {

// 分层标准错误码（跨 C++ Agent 与 Kotlin 端严格对齐，禁止随意改名或复用语义）。
enum class ErrorCode : std::uint16_t {
    None = 0,

    // 环境与运行期资源
    EnvResourceMissing,
    EnvRuntimeUnavailable,

    // ONNX 模型与推理执行后端
    ModelFileMissing,
    ModelLoadFailed,
    ModelShapeMismatch,
    ModelInferFailed,
    ModelInferSlow,
    ModelEpFallback,
    ModelEpCircuitOpen,

    // 视觉感知与 OCR
    PerceptionEmptyFrame,
    PerceptionStaleFrame,
    PerceptionOcrFailed,

    // 安全守卫与业务风控熔断
    GuardNetworkCircuitOpen,
    GuardPaymentRiskBlocked,
    GuardOverlayTimeout,
    GuardEatBlocked,
    GuardToolBroken,
    GuardBaitExhausted,

    // 本地存储与持久化
    StorageIoFailed,
    StorageDualCorruption,

    // 任务生命周期与通用错误
    TaskInvalidConfig,
    TaskTimeout,
    TaskCancelled,
    TaskPreconditionFailed,
    TaskInternalError,
};

constexpr std::string_view error_code_to_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::None: return "";
    case ErrorCode::EnvResourceMissing: return "ENV_RESOURCE_MISSING";
    case ErrorCode::EnvRuntimeUnavailable: return "ENV_RUNTIME_UNAVAILABLE";
    case ErrorCode::ModelFileMissing: return "MODEL_FILE_MISSING";
    case ErrorCode::ModelLoadFailed: return "MODEL_LOAD_FAILED";
    case ErrorCode::ModelShapeMismatch: return "MODEL_SHAPE_MISMATCH";
    case ErrorCode::ModelInferFailed: return "MODEL_INFER_FAILED";
    case ErrorCode::ModelInferSlow: return "MODEL_INFER_SLOW";
    case ErrorCode::ModelEpFallback: return "MODEL_EP_FALLBACK";
    case ErrorCode::ModelEpCircuitOpen: return "MODEL_EP_CIRCUIT_OPEN";
    case ErrorCode::PerceptionEmptyFrame: return "PERCEPTION_EMPTY_FRAME";
    case ErrorCode::PerceptionStaleFrame: return "PERCEPTION_STALE_FRAME";
    case ErrorCode::PerceptionOcrFailed: return "PERCEPTION_OCR_FAILED";
    case ErrorCode::GuardNetworkCircuitOpen: return "GUARD_NETWORK_CIRCUIT_OPEN";
    case ErrorCode::GuardPaymentRiskBlocked: return "GUARD_PAYMENT_RISK_BLOCKED";
    case ErrorCode::GuardOverlayTimeout: return "GUARD_OVERLAY_TIMEOUT";
    case ErrorCode::GuardEatBlocked: return "GUARD_EAT_BLOCKED";
    case ErrorCode::GuardToolBroken: return "GUARD_TOOL_BROKEN";
    case ErrorCode::GuardBaitExhausted: return "GUARD_BAIT_EXHAUSTED";
    case ErrorCode::StorageIoFailed: return "STORAGE_IO_FAILED";
    case ErrorCode::StorageDualCorruption: return "STORAGE_DUAL_CORRUPTION";
    case ErrorCode::TaskInvalidConfig: return "TASK_INVALID_CONFIG";
    case ErrorCode::TaskTimeout: return "TASK_TIMEOUT";
    case ErrorCode::TaskCancelled: return "TASK_CANCELLED";
    case ErrorCode::TaskPreconditionFailed: return "TASK_PRECONDITION_FAILED";
    case ErrorCode::TaskInternalError: return "TASK_INTERNAL_ERROR";
    }
    return "TASK_INTERNAL_ERROR";
}

inline ErrorCode parse_error_code(std::string_view text) noexcept {
    if (text.empty()) return ErrorCode::None;
    if (text == "ENV_RESOURCE_MISSING") return ErrorCode::EnvResourceMissing;
    if (text == "ENV_RUNTIME_UNAVAILABLE") return ErrorCode::EnvRuntimeUnavailable;
    if (text == "MODEL_FILE_MISSING") return ErrorCode::ModelFileMissing;
    if (text == "MODEL_LOAD_FAILED") return ErrorCode::ModelLoadFailed;
    if (text == "MODEL_SHAPE_MISMATCH") return ErrorCode::ModelShapeMismatch;
    if (text == "MODEL_INFER_FAILED") return ErrorCode::ModelInferFailed;
    if (text == "MODEL_INFER_SLOW") return ErrorCode::ModelInferSlow;
    if (text == "MODEL_EP_FALLBACK") return ErrorCode::ModelEpFallback;
    if (text == "MODEL_EP_CIRCUIT_OPEN") return ErrorCode::ModelEpCircuitOpen;
    if (text == "PERCEPTION_EMPTY_FRAME") return ErrorCode::PerceptionEmptyFrame;
    if (text == "PERCEPTION_STALE_FRAME") return ErrorCode::PerceptionStaleFrame;
    if (text == "PERCEPTION_OCR_FAILED") return ErrorCode::PerceptionOcrFailed;
    if (text == "GUARD_NETWORK_CIRCUIT_OPEN") return ErrorCode::GuardNetworkCircuitOpen;
    if (text == "GUARD_PAYMENT_RISK_BLOCKED") return ErrorCode::GuardPaymentRiskBlocked;
    if (text == "GUARD_OVERLAY_TIMEOUT") return ErrorCode::GuardOverlayTimeout;
    if (text == "GUARD_EAT_BLOCKED") return ErrorCode::GuardEatBlocked;
    if (text == "GUARD_TOOL_BROKEN") return ErrorCode::GuardToolBroken;
    if (text == "GUARD_BAIT_EXHAUSTED") return ErrorCode::GuardBaitExhausted;
    if (text == "STORAGE_IO_FAILED") return ErrorCode::StorageIoFailed;
    if (text == "STORAGE_DUAL_CORRUPTION") return ErrorCode::StorageDualCorruption;
    if (text == "TASK_INVALID_CONFIG") return ErrorCode::TaskInvalidConfig;
    if (text == "TASK_TIMEOUT") return ErrorCode::TaskTimeout;
    if (text == "TASK_CANCELLED") return ErrorCode::TaskCancelled;
    if (text == "TASK_PRECONDITION_FAILED") return ErrorCode::TaskPreconditionFailed;
    if (text == "TASK_INTERNAL_ERROR") return ErrorCode::TaskInternalError;
    return ErrorCode::TaskInternalError;
}

// 轻量结构化错误值对象：同时携带机器可读错误码与人类可读说明。
struct Error {
    ErrorCode code = ErrorCode::None;
    std::string message;

    bool ok() const noexcept { return code == ErrorCode::None && message.empty(); }

    std::string_view code_str() const noexcept { return error_code_to_string(code); }

    std::string format() const {
        const std::string_view cs = error_code_to_string(code);
        if (cs.empty()) return message;
        if (message.empty()) return std::string(cs);
        std::string out;
        out.reserve(cs.size() + 2 + message.size());
        out.append(cs);
        out.append(": ");
        out.append(message);
        return out;
    }

    static Error none() { return {}; }
    static Error make(ErrorCode c, std::string msg = {}) { return Error{c, std::move(msg)}; }
};

// 统一结果包装：兼容既有 Result<T>::value / error / ok() / success() / failure(msg)，
// 并扩展强类型 ErrorCode 携带能力，强制系统边界显式传播错误上下文。
template <typename T>
struct Result {
    T value{};
    std::string error;
    ErrorCode code = ErrorCode::None;

    bool ok() const noexcept { return code == ErrorCode::None && error.empty(); }
    Error to_error() const { return Error{code, error}; }

    static Result success(T v) { return Result{std::move(v), {}, ErrorCode::None}; }

    static Result failure(std::string msg) {
        if (msg.empty()) {
            return Result{{}, std::string(error_code_to_string(ErrorCode::TaskInternalError)),
                          ErrorCode::TaskInternalError};
        }
        return Result{{}, std::move(msg), ErrorCode::TaskInternalError};
    }

    static Result failure(ErrorCode c, std::string msg = {}) {
        const ErrorCode eff = (c == ErrorCode::None) ? ErrorCode::TaskInternalError : c;
        if (msg.empty()) {
            msg = std::string(error_code_to_string(eff));
        }
        return Result{{}, std::move(msg), eff};
    }

    static Result failure(const Error& err) {
        return failure(err.code, err.message);
    }
};

template <>
struct Result<void> {
    std::string error;
    ErrorCode code = ErrorCode::None;

    bool ok() const noexcept { return code == ErrorCode::None && error.empty(); }
    Error to_error() const { return Error{code, error}; }

    static Result success() { return Result{{}, ErrorCode::None}; }

    static Result failure(std::string msg) {
        if (msg.empty()) {
            return Result{std::string(error_code_to_string(ErrorCode::TaskInternalError)),
                          ErrorCode::TaskInternalError};
        }
        return Result{std::move(msg), ErrorCode::TaskInternalError};
    }

    static Result failure(ErrorCode c, std::string msg = {}) {
        const ErrorCode eff = (c == ErrorCode::None) ? ErrorCode::TaskInternalError : c;
        if (msg.empty()) {
            msg = std::string(error_code_to_string(eff));
        }
        return Result{std::move(msg), eff};
    }

    static Result failure(const Error& err) {
        return failure(err.code, err.message);
    }
};

namespace common {
using ::petit::Error;
using ::petit::ErrorCode;
using ::petit::Result;
using ::petit::error_code_to_string;
using ::petit::parse_error_code;
} // namespace common

} // namespace petit
