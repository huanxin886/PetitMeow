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

// 跨平台 ONNX Runtime C API (v17) 进程级动态加载单例。
class OrtRuntime {
public:
    static OrtRuntime& instance();

    OrtRuntime(const OrtRuntime&) = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    [[nodiscard]] bool available() const noexcept;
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

// 线程安全 ONNX Runtime 推理会话封装（零 OpenCV 依赖，RAII 管理全部 ORT 句柄，支持输出缓冲复用与 XNNPACK/CPU 切换）。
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
                                           bool allow_ep_fallback = true);

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              InferenceEp ep = InferenceEp::Auto);

    // 绑定运行期推理结果观察回调（在释放 OrtSession::mutex_ 后触发，用于驱动空闲保活时钟刷新）。
    void set_outcome_hook(OutcomeHook hook, void* ctx) noexcept;

    void reset() noexcept;
    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] bool using_xnnpack() const noexcept;
    [[nodiscard]] bool allow_spinning_disabled() const noexcept;
    [[nodiscard]] bool loaded_from_opt_cache() const noexcept;
    [[nodiscard]] int graph_optimization_level() const noexcept;
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept;
    [[nodiscard]] int intra_threads() const noexcept;
    [[nodiscard]] const std::string& model_name() const noexcept;

    std::vector<int64_t> input_shape(std::size_t index = 0) const;
    std::vector<int64_t> output_shape(std::size_t index = 0) const;
    std::string input_name(std::size_t index = 0) const;
    std::string output_name(std::size_t index = 0) const;
    [[nodiscard]] std::size_t output_count() const noexcept;

    struct MultiOutputTarget {
        const char* output_name = nullptr;
        std::vector<float>* out_buf = nullptr;
        std::vector<int64_t>* out_shape = nullptr;
    };

    // 复用 out_buf 零堆重分配推理；若 out_buf 已有容量且与固定输出形状一致，直接绑定为 ORT 输出张量零拷贝写入。
    [[nodiscard]] Result<void> run_float_into_result(const char* input_name,
                                                     const float* input_data,
                                                     const std::vector<int64_t>& input_shape,
                                                     const char* output_name,
                                                     std::vector<float>& out_buf,
                                                     std::vector<int64_t>& out_shape,
                                                     double* elapsed_ms_out = nullptr) const;

    // 单次 ORT Run 同步提取多个 float32 输出张量（避免多头模型重复前向主干网络）。
    [[nodiscard]] Result<void> run_float_multi_into_result(const char* input_name,
                                                           const float* input_data,
                                                           const std::vector<int64_t>& input_shape,
                                                           const MultiOutputTarget* outputs,
                                                           std::size_t output_count,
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

// 按请求 EP 策略、是否允许回退与 XNNPACK 禁用状态构建 ORT 后端尝试链：
// - Cpu 仅 CPU；
// - Auto 按 XNNPACK -> CPU（allow_ep_fallback=false 时仅 XNNPACK）。
[[nodiscard]] std::vector<ActiveExecutionProvider> build_ort_ep_chain(InferenceEp ep,
                                                                      bool allow_ep_fallback,
                                                                      bool xnnpack_disabled);

// 查询当前进程环境配置下 InferenceEp::Auto 是否仅走纯 CPU EP（默认 true；仅显式设置
// PETIT_ORT_ENABLE_XNNPACK=1 且未设 PETIT_ORT_DISABLE_XNNPACK=1 时返回 false）。
[[nodiscard]] bool ort_auto_uses_cpu_only() noexcept;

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
