#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/perception/onnx/ep_policy.hpp"

namespace petit {

// 在独立常驻后台线程（petit_omp_pin）上一次性初始化静态链入的 OpenMP 运行时，
// 防止首次触碰 libomp 的临时工作线程退出后关闭 OpenMP 运行时引发后续 SIGABRT。
// 严格建立 happens-before：仅当常驻线程执行完 omp_init_fn() 后才返回 true；
// 传入 nullptr 返回 false 且不消耗一次性初始化机会；后续重复调用幂等返回 true。
[[nodiscard]] bool pin_openmp_runtime_once(int (*omp_init_fn)()) noexcept;

// 跨平台 NCNN C-API 进程级纯动态加载单例：
// - Android / POSIX 通过 dlopen("libncnn.so", RTLD_NOW | RTLD_LOCAL) 解析全部标准 C-API 符号，零编译期头文件/静态库依赖；
// - Windows 宿主机测试环境默认安全报告不可用，供上层无感走 ORT / 经典模型回退。
class NcnnRuntime {
public:
    static NcnnRuntime& instance();

    NcnnRuntime(const NcnnRuntime&) = delete;
    NcnnRuntime& operator=(const NcnnRuntime&) = delete;

    [[nodiscard]] bool available() const noexcept;
    [[nodiscard]] bool omp_pinned() const noexcept;
    [[nodiscard]] const std::string& version_string() const noexcept;
    [[nodiscard]] const std::string& last_error() const noexcept;

private:
    friend class NcnnSession;

    struct Impl;
    NcnnRuntime();
    ~NcnnRuntime();

    std::unique_ptr<Impl> impl_;
};

// 线程安全 NCNN 推理会话封装（纯动态 C-API、RAII 管理全部 NCNN 句柄、支持加载期轻量自检探针与 PNNX blob 名自动解析）。
class NcnnSession {
public:
    using OutcomeHook = void (*)(void* ctx, bool ok, double elapsed_ms);

    NcnnSession();
    ~NcnnSession();

    NcnnSession(const NcnnSession&) = delete;
    NcnnSession& operator=(const NcnnSession&) = delete;
    NcnnSession(NcnnSession&& other) noexcept;
    NcnnSession& operator=(NcnnSession&& other) noexcept;

    // 加载 .param + .bin 并执行单次轻量自检探针（校验输入/输出名非空、输出尺寸合理、无 NaN/Inf）。
    // probe_w / probe_h <= 0 时优先解析 .param Input 层尺寸，仍未知时回退 32x32x3 探针输入。
    [[nodiscard]] Result<void> load_result(const std::filesystem::path& param_path,
                                           const std::filesystem::path& bin_path,
                                           int intra_threads = 2,
                                           int probe_w = 0,
                                           int probe_h = 0,
                                           int probe_c = 3);

    bool load(const std::filesystem::path& param_path,
              const std::filesystem::path& bin_path,
              int intra_threads = 2,
              std::string* err_out = nullptr,
              int probe_w = 0,
              int probe_h = 0,
              int probe_c = 3);

    // 绑定运行期推理结果观察回调（在释放 NcnnSession::mutex_ 后触发，驱动 ModelRegistry 空闲保活时钟）。
    void set_outcome_hook(OutcomeHook hook, void* ctx) noexcept;

    void reset() noexcept;
    [[nodiscard]] bool loaded() const noexcept;
    [[nodiscard]] bool fp16_enabled() const noexcept;
    [[nodiscard]] ActiveExecutionProvider active_ep() const noexcept { return ActiveExecutionProvider::Ncnn; }
    [[nodiscard]] int intra_threads() const noexcept;
    [[nodiscard]] std::string model_name() const;

    [[nodiscard]] std::vector<int64_t> input_shape(std::size_t index = 0) const;
    [[nodiscard]] std::vector<int64_t> output_shape(std::size_t index = 0) const;
    [[nodiscard]] std::string input_name(std::size_t index = 0) const;
    [[nodiscard]] std::string output_name(std::size_t index = 0) const;
    [[nodiscard]] std::size_t output_count() const noexcept;

    struct MultiOutputTarget {
        const char* output_name = nullptr;
        std::size_t fallback_index = 0u;
        std::vector<float>* out_buf = nullptr;
        std::vector<int64_t>* out_shape = nullptr;
    };

    // 接收紧凑 NCHW [1, C, H, W] float 输入，按 NCNN cstep 逐通道安全填充并推理，
    // 再通过 ncnn_mat_get_channel_data 逐通道紧密拷贝回 out_buf（兼容 PNNX in0/out0 动态解析）。
    [[nodiscard]] Result<void> run_float_into_result(const char* input_name,
                                                     const float* input_data,
                                                     const std::vector<int64_t>& input_shape,
                                                     const char* output_name,
                                                     std::vector<float>& out_buf,
                                                     std::vector<int64_t>& out_shape,
                                                     double* elapsed_ms_out = nullptr) const;

    // 单次前向同步提取多个输出张量（避免多头模型重复创建 Extractor 多次跑主干网络）。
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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> loaded_flag_{false};
    OutcomeHook outcome_hook_ = nullptr;
    void* outcome_ctx_ = nullptr;
    mutable std::mutex mutex_;
};

} // namespace petit
