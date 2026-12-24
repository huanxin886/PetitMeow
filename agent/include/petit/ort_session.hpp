#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace petit {

// 模型精度变体档位（与 App 侧 ModelPrecision 枚举及环境变量值 100% 对齐）。
enum class ModelPrecision {
    Auto = 0,
    Fp32 = 1,
    Fp16 = 2,
    Int8 = 3,
};

// 解析 "auto" / "fp32" / "fp16" / "int8"（大小写不敏感，去首尾空白；未知值回退 Auto）。
ModelPrecision parse_model_precision(std::string_view text) noexcept;
const char* model_precision_to_string(ModelPrecision precision) noexcept;

// 解析 Linux sysfs CPU 编号范围列表（如 "0-7"、"0-3,4-7"、"0"），返回去重后的核数；格式非法或越界返回 nullopt。
std::optional<int> parse_cpu_range_list(std::string_view text) noexcept;

// 按 possible -> present -> cpu[0-9]+ 目录 -> fallback_hw_concurrency -> 1 逐级探测真实 CPU 总核数。
int probe_real_cpu_cores_from_dir(const std::filesystem::path& sys_cpu_dir,
                                  unsigned int fallback_hw_concurrency = 0) noexcept;

// 探测当前设备真实物理/逻辑总 CPU 核数（不受 big.LITTLE 动态 offline 影响）。
int probe_real_cpu_cores() noexcept;

// 计算全进程 ORT 推理总线程硬上限：max(1, floor(real_cores * 0.50))。
int compute_ort_hard_cap(int real_cores) noexcept;

// 全进程 ORT 推理线程预算与防超配调度配置。
// 严格不变量：任意时刻活跃推理总线程数 <= effective_budget() <= hard_cap_threads。
struct InferenceConfig {
    int real_cpu_cores = 1;     // 设备实测真实总核数
    int configured_threads = 0; // <=0 表示自动取硬上限；>0 表示用户期望总并发线程预算
    int hard_cap_threads = 1;   // max(1, (real_cpu_cores * 50) / 100)

    static InferenceConfig from_cores(int real_cores, int configured = 0) noexcept;
    static InferenceConfig from_env(int real_cores_override = 0) noexcept;

    int effective_budget() const noexcept {
        const int cap = std::max(1, hard_cap_threads);
        if (configured_threads <= 0) {
            return cap;
        }
        return std::clamp(configured_threads, 1, cap);
    }

    bool allow_parallel_dual_model() const noexcept {
        return effective_budget() >= 2;
    }

    int parallel_seg_threads() const noexcept {
        const int b = effective_budget();
        return (b >= 2) ? (b / 2) : 1;
    }

    int parallel_fish_threads() const noexcept {
        const int b = effective_budget();
        return (b >= 2) ? (b - b / 2) : 1;
    }

    int single_model_threads() const noexcept {
        return effective_budget();
    }
};

// 判断 PETIT_ORT_DISABLE_NNAPI 环境变量值是否显式禁用 NNAPI（支持 "1"/"true"/"yes"，忽略首尾空白与 ASCII 大小写）。
[[nodiscard]] bool is_nnapi_disabled_env_value(std::string_view value) noexcept;

// 判断在给定符号存在性、ABI 类型与环境开关下是否允许探测 Android NNAPI 系统库。
[[nodiscard]] bool should_probe_android_nnapi(bool append_symbol_found,
                                              bool is_x86_abi,
                                              bool env_disabled) noexcept;

// Android NNAPI 设备类型常量（对应 NDK ANeuralNetworksDeviceType / DeviceTypeCode）。
inline constexpr std::int32_t kNnapiDeviceTypeUnknown = 0;
inline constexpr std::int32_t kNnapiDeviceTypeOther = 1;
inline constexpr std::int32_t kNnapiDeviceTypeCpu = 2;
inline constexpr std::int32_t kNnapiDeviceTypeGpu = 3;
inline constexpr std::int32_t kNnapiDeviceTypeAccelerator = 4;

// 判断单个 NNAPI 设备是否为可用硬件加速器：
// 过滤名称包含 "nnapi-reference"（大小写不敏感）的软件参考实现，且当设备类型可用时排除纯 CPU 设备。
[[nodiscard]] bool is_nnapi_hardware_device(std::string_view device_name,
                                            std::optional<std::int32_t> device_type) noexcept;

// 线程安全的一次性惰性布尔探针：构造期零副作用，首次 evaluate() 通过 std::call_once 执行探针并缓存结果。
class LazyOnceBool {
public:
    LazyOnceBool() noexcept = default;
    LazyOnceBool(const LazyOnceBool&) = delete;
    LazyOnceBool& operator=(const LazyOnceBool&) = delete;

    template <typename ProbeFn>
    [[nodiscard]] bool evaluate(ProbeFn&& probe_fn) const noexcept {
        static_assert(std::is_nothrow_invocable_r_v<bool, ProbeFn&>,
                      "LazyOnceBool::evaluate requires a noexcept callable returning bool-convertible");
        std::call_once(once_, [&]() noexcept {
            value_.store(static_cast<bool>(probe_fn()), std::memory_order_release);
            evaluated_.store(true, std::memory_order_release);
        });
        return value_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool evaluated() const noexcept {
        return evaluated_.load(std::memory_order_acquire);
    }

private:
    mutable std::once_flag once_;
    mutable std::atomic<bool> value_{false};
    mutable std::atomic<bool> evaluated_{false};
};

// 组合动态环境开关与一次性底层硬件探针：
// 1) 符号缺失或 env_disabled 为 true 时短路返回 false，绝不触发也不冻结底层硬件探针；
// 2) 仅在符号存在且未禁用时通过 LazyOnceBool 一次性执行硬件探针并缓存底层能力；
// 3) 运行期动态切换 env_disabled 时立即生效，无需重复加载系统库。
template <typename HwProbeFn>
[[nodiscard]] inline bool evaluate_nnapi_availability(bool append_symbol_found,
                                                      bool env_disabled,
                                                      const LazyOnceBool& hw_probe_cache,
                                                      HwProbeFn&& hw_probe_fn) noexcept {
    if (!append_symbol_found || env_disabled) {
        return false;
    }
    return hw_probe_cache.evaluate(std::forward<HwProbeFn>(hw_probe_fn));
}

// 跨平台 ONNX Runtime C API (v17) 进程级动态加载单例。
// 构造期仅通过 dlsym 检查 OrtSessionOptionsAppendExecutionProvider_Nnapi 符号存在性，
// 系统 libneuralnetworks.so 探针延迟到首次 nnapi_available() 调用时一次性执行。
class OrtRuntime {
public:
    static OrtRuntime& instance();

    OrtRuntime(const OrtRuntime&) = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    [[nodiscard]] bool available() const noexcept;
    // 纯 dlsym 符号存在性检查（零副作用，绝不加载 libneuralnetworks.so 或拉起 HwBinder 线程）。
    [[nodiscard]] bool nnapi_symbol_present() const noexcept;
    // 惰性一次性探测 NNAPI 运行期可用性（经 std::call_once 缓存结果），仅在显式请求 InferenceEp::Nnapi 时触发。
    [[nodiscard]] bool nnapi_available() const noexcept;
    // Shift Left：校验 NNAPI 运行期是否具备同 ABI 系统库、核心 C API 符号与可用设备（并排除无硬件 NPU 的 Android x86/x86_64），
    // 防止 libonnxruntime.so 仅导出符号却在缺失 libneuralnetworks.so 时解引用空函数指针触发 SIGSEGV。
    [[nodiscard]] static bool is_nnapi_runtime_safe_for_abi(bool append_symbol_found,
                                                            bool system_lib_loaded,
                                                            bool core_symbols_present,
                                                            std::uint32_t device_count,
                                                            bool is_x86_abi) noexcept;
    [[nodiscard]] std::uint32_t api_version() const noexcept;
    [[nodiscard]] const std::string& version_string() const noexcept;
    [[nodiscard]] const std::string& last_error() const noexcept;

private:
    friend class OrtSession;

    struct Impl;
    OrtRuntime();
    ~OrtRuntime();

    std::unique_ptr<Impl> impl_;
};

// 线程安全 ONNX Runtime 推理会话封装（零 OpenCV 依赖，RAII 管理全部 ORT 句柄，支持输出缓冲复用与 NNAPI/XNNPACK 切换）。
class OrtSession {
public:
    OrtSession();
    ~OrtSession();

    OrtSession(const OrtSession&) = delete;
    OrtSession& operator=(const OrtSession&) = delete;
    OrtSession(OrtSession&& other) noexcept;
    OrtSession& operator=(OrtSession&& other) noexcept;

    using OutcomeHook = void (*)(void* ctx, bool ok, double elapsed_ms);

    [[nodiscard]] Result<void> load_result(const std::filesystem::path& model_path,
                                           int intra_threads = 2,
                                           InferenceEp ep = InferenceEp::Auto,
                                           std::uint32_t nnapi_flags = 0u,
                                           bool allow_ep_fallback = true);

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);

    // 绑定运行期推理结果观察回调（在释放 OrtSession::mutex_ 后触发，用于驱动 NNAPI 熔断器）。
    void set_outcome_hook(OutcomeHook hook, void* ctx) noexcept;

    void reset() noexcept;
    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] bool using_xnnpack() const noexcept;
    [[nodiscard]] bool using_nnapi() const noexcept;
    [[nodiscard]] bool allow_spinning_disabled() const noexcept;
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept;
    [[nodiscard]] int intra_threads() const noexcept;
    [[nodiscard]] const std::string& model_name() const noexcept;

    std::vector<int64_t> input_shape(std::size_t index = 0) const;
    std::string input_name(std::size_t index = 0) const;

    // 复用 out_buf 零堆重分配推理；若 out_buf 已有容量且与固定输出形状一致，直接绑定为 ORT 输出张量零拷贝写入。
    [[nodiscard]] Result<void> run_float_into_result(const char* input_name,
                                                     const float* input_data,
                                                     const std::vector<int64_t>& input_shape,
                                                     const char* output_name,
                                                     std::vector<float>& out_buf,
                                                     std::vector<int64_t>& out_shape,
                                                     double* elapsed_ms_out = nullptr) const;

    bool run_float_into(const char* input_name,
                        const float* input_data,
                        const std::vector<int64_t>& input_shape,
                        const char* output_name,
                        std::vector<float>& out_buf,
                        std::vector<int64_t>& out_shape,
                        std::string* err_out = nullptr,
                        double* elapsed_ms_out = nullptr) const;

    bool run_float(const char* input_name,
                   const float* input_data,
                   const std::vector<int64_t>& input_shape,
                   const char* output_name,
                   std::vector<float>& out_data,
                   std::vector<int64_t>& out_shape,
                   std::string* err_out = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_flag_{false};
    OutcomeHook outcome_hook_ = nullptr;
    void* outcome_ctx_ = nullptr;
    mutable std::mutex mutex_;
};

// 按请求 EP 策略、是否允许回退与运行期能力构建 ORT 后端尝试链：
// - Cpu 仅 CPU；
// - Nnapi 按 NNAPI -> XNNPACK -> CPU（allow_ep_fallback=false 时仅 NNAPI）；
// - Auto / Xnnpack / Ncnn 在 OrtSession::load_result 层保持 XNNPACK -> CPU
//   （Auto 的 NNAPI 决策已统一由上层 ModelRegistry + NnapiProbeCache 经隔离子进程裁决后传入 Nnapi 或 Xnnpack）。
[[nodiscard]] std::vector<ActiveExecutionProvider> build_ort_ep_chain(InferenceEp ep,
                                                                      bool allow_ep_fallback,
                                                                      bool nnapi_available,
                                                                      bool xnnpack_disabled);

// 进程级一次性记录 XNNPACK 注册失败降级至 CPU 的日志（避免多模型重复刷屏，也不静默吞错）。
bool emit_xnnpack_fallback_log_once(std::string_view raw_error);
void reset_xnnpack_fallback_log_once_for_test() noexcept;

// 查询进程级 ORT 线程自旋合规状态：
// - 默认 true（尚未创建任何 ORT 会话，或全部已创建会话均成功关闭 session.*_op.allow_spinning=0）；
// - 一旦任一会话真实禁用自旋失败，违约标记锁存为 true，本接口返回 false 供上层硬拦截。
bool ort_allow_spinning_disabled() noexcept;
std::uint64_t ort_sessions_created_count() noexcept;
void set_ort_allow_spinning_disabled_for_test(bool disabled) noexcept;

// MaaResource InferenceExecutionProvider 状态机转换结果（仅在设置成功时锁定 ep_applied）。
enum class EpApplyOutcome {
    AlreadyApplied,
    AutoSkipped,
    Applied,
    Failed,
};

template <typename SetOptionFn>
inline EpApplyOutcome apply_inference_ep_option_state(bool& ep_applied,
                                                      std::int32_t& last_applied_ep_val,
                                                      std::int32_t ep_val,
                                                      bool is_auto,
                                                      SetOptionFn&& set_option_fn) {
    if (ep_applied && last_applied_ep_val == ep_val) {
        return EpApplyOutcome::AlreadyApplied;
    }
    if (!ep_applied && is_auto) {
        ep_applied = true;
        last_applied_ep_val = ep_val;
        return EpApplyOutcome::AutoSkipped;
    }
    if (!set_option_fn(ep_val)) {
        return EpApplyOutcome::Failed;
    }
    ep_applied = true;
    last_applied_ep_val = ep_val;
    return EpApplyOutcome::Applied;
}

} // namespace petit
