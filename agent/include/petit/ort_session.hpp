#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    // 读取 PETIT_ORT_THREADS 并结合真实核数计算硬封顶配置；real_cores_override > 0 仅用于单测注入。
    static InferenceConfig from_env(int real_cores_override = 0) noexcept;

    int effective_budget() const noexcept {
        const int cap = std::max(1, hard_cap_threads);
        if (configured_threads <= 0) {
            return cap;
        }
        return std::clamp(configured_threads, 1, cap);
    }

    // 预算为 1 时强制串行，严禁双模型 std::async 并发突破 <=50% 核数硬上限。
    bool allow_parallel_dual_model() const noexcept {
        return effective_budget() >= 2;
    }

    // 双模型并行场景下 coastal_seg 分配核数：B=1 -> 1（串行）；B>=2 -> floor(B/2)。
    int parallel_seg_threads() const noexcept {
        const int b = effective_budget();
        return (b >= 2) ? (b / 2) : 1;
    }

    // 双模型并行场景下 fish_det 分配核数：B=1 -> 1（串行）；B>=2 -> ceil(B/2)。
    int parallel_fish_threads() const noexcept {
        const int b = effective_budget();
        return (b >= 2) ? (b - b / 2) : 1;
    }

    // 不与其它模型并发执行的单模型（如 reticle_cls）可独享完整预算。
    int single_model_threads() const noexcept {
        return effective_budget();
    }
};

// 跨平台 ONNX Runtime C API (v17) 进程级动态加载单例。
// 不在编译/链接期依赖 onnxruntime，库缺失时 available() 返回 false 优雅降级。
class OrtRuntime {
public:
    static OrtRuntime& instance();

    OrtRuntime(const OrtRuntime&) = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    bool available() const noexcept;
    std::uint32_t api_version() const noexcept;
    const std::string& version_string() const noexcept;
    const std::string& last_error() const noexcept;

private:
    friend class OrtSession;

    struct Impl;
    OrtRuntime();
    ~OrtRuntime();

    std::unique_ptr<Impl> impl_;
};

// 线程安全 ONNX Runtime 推理会话封装（零 OpenCV 依赖，RAII 管理全部 ORT 句柄）。
class OrtSession {
public:
    OrtSession();
    ~OrtSession();

    OrtSession(const OrtSession&) = delete;
    OrtSession& operator=(const OrtSession&) = delete;
    OrtSession(OrtSession&& other) noexcept;
    OrtSession& operator=(OrtSession&& other) noexcept;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr);

    void reset() noexcept;
    bool loaded() const noexcept;
    bool using_xnnpack() const noexcept;
    bool allow_spinning_disabled() const noexcept;
    int intra_threads() const noexcept;
    // 动态查询第 index 个输入张量的静态维度（如 [1,3,544,960] 或 [1,3,384,384]）；未加载或失败返回空。
    std::vector<int64_t> input_shape(std::size_t index = 0) const;
    // 动态查询第 index 个输入张量名称（如 "input" 或 "images"）；未加载或失败返回空串。
    std::string input_name(std::size_t index = 0) const;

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
    mutable std::mutex mutex_;
};

// 记录/查询最近一次 ORT 会话创建时禁用线程自旋（session.*_op.allow_spinning=0）的真实生效状态。
bool ort_allow_spinning_disabled() noexcept;
void set_ort_allow_spinning_disabled_for_test(bool disabled) noexcept;

// MaaResource InferenceExecutionProvider 状态机转换结果（02-25：仅在设置成功时才锁定 ep_applied）。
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
