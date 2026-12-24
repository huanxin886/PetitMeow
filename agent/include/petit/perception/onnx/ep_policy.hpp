#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/telemetry.hpp"

namespace petit {

// 统一推理执行后端策略（覆盖 ORT 侧 auto/nnapi/xnnpack/cpu 及 MaaFramework OCR 侧 ncnn 兼容值）。
enum class InferenceEp : std::uint8_t {
    Auto = 0,
    Cpu = 1,
    Ncnn = 2,
    Nnapi = 3,
    Xnnpack = 4,
};

// 解析 "auto" / "nnapi" / "xnnpack" / "cpu" / "ncnn"（大小写不敏感，去首尾空白；未知值回退 Auto）。
[[nodiscard]] InferenceEp parse_inference_ep(std::string_view text) noexcept;
[[nodiscard]] const char* inference_ep_to_string(InferenceEp ep) noexcept;
// 映射到 MaaFramework v6.0.0 MaaInferenceExecutionProviderEnum（Auto=0, CPU=1, NCNN=6）。
[[nodiscard]] std::int32_t inference_ep_to_maa_value(InferenceEp ep) noexcept;
// 从 PETIT_INFERENCE_EP 环境变量读取配置（默认 Auto）。
[[nodiscard]] InferenceEp read_inference_ep_from_env() noexcept;

// ORT 会话当前实际激活的执行后端。
enum class ActiveExecutionProvider : std::uint8_t {
    Cpu = 0,
    Xnnpack = 1,
    Nnapi = 2,
};

[[nodiscard]] const char* active_ep_to_string(ActiveExecutionProvider ep) noexcept;
[[nodiscard]] const char* active_ep_to_upper_string(ActiveExecutionProvider ep) noexcept;
[[nodiscard]] ActiveExecutionProvider parse_active_ep(
    std::string_view text,
    ActiveExecutionProvider fallback = ActiveExecutionProvider::Xnnpack) noexcept;

namespace perception::onnx {

// Auto 与显式 Nnapi 允许尝试 NNAPI（Auto 通过隔离子进程自检 + 缓存按 NNAPI -> XNNPACK -> CPU 裁决）；
// Cpu / Xnnpack / Ncnn 明确跳过 NNAPI，杜绝无谓硬件探测。
[[nodiscard]] constexpr bool should_attempt_nnapi_for_policy(InferenceEp ep) noexcept {
    return ep == InferenceEp::Auto || ep == InferenceEp::Nnapi;
}

inline constexpr int kNnapiFirstRunVerifyFrames = 3;
inline constexpr int kDefaultIsolatedNnapiProbeTimeoutMs = 10000;

// 独立短命探针子进程执行结果状态。
enum class IsolatedProbeStatus : std::uint8_t {
    NotAvailable = 0, // 当前平台/环境无可用外部可执行体（例如宿主机未配置 PETIT_NATIVE_LIB_DIR）
    ExitedOk = 1,     // 子进程正常退出（exit 0）
    Crashed = 2,      // 子进程被信号击杀（SIGSEGV/SIGABRT/SIGBUS 等）或非零异常退出
    TimedOut = 3,     // 子进程超过硬超时上限被 SIGKILL 强杀
    SpawnFailed = 4,  // posix_spawn 无法拉起子进程
};

struct IsolatedProbeOutcome {
    IsolatedProbeStatus status = IsolatedProbeStatus::NotAvailable;
    int exit_code = 0;
    int term_signal = 0;
    std::string detail;
};

struct IsolatedNnapiProbeRequest {
    std::string model_id;
    std::filesystem::path model_path;
    int threads = 1;
    std::filesystem::path cache_path;
    std::string fingerprint;
    int timeout_ms = kDefaultIsolatedNnapiProbeTimeoutMs;
};

// 可注入隔离子进程探针钩子（支持进程级与 ModelRegistry 实例级覆盖，供宿主机单测 100% 覆测崩溃/超时/通过/降级分支）。
using IsolatedNnapiProbeHook = std::function<IsolatedProbeOutcome(const IsolatedNnapiProbeRequest&)>;

void set_process_isolated_nnapi_probe_hook(IsolatedNnapiProbeHook hook);
void clear_process_isolated_nnapi_probe_hook();
[[nodiscard]] IsolatedNnapiProbeHook get_process_isolated_nnapi_probe_hook();

// RAII 进程级隔离探针钩子守卫：构造时接管、析构时自动恢复旧钩子，防止单测异常退栈污染后续用例。
class ScopedProcessIsolatedNnapiProbeHook {
public:
    explicit ScopedProcessIsolatedNnapiProbeHook(IsolatedNnapiProbeHook hook);
    ~ScopedProcessIsolatedNnapiProbeHook();

    ScopedProcessIsolatedNnapiProbeHook(const ScopedProcessIsolatedNnapiProbeHook&) = delete;
    ScopedProcessIsolatedNnapiProbeHook& operator=(const ScopedProcessIsolatedNnapiProbeHook&) = delete;

private:
    IsolatedNnapiProbeHook prev_;
};

// POSIX/Android 独立短命探针子进程启动器：
// 读取 PETIT_NATIVE_LIB_DIR，优先经 libagentexec.so 挂载 PDEATHSIG 启动 libpetit_agent.so --probe-nnapi；
// 使用 posix_spawn（避免多线程 JVM 内裸 fork() 死锁），配合 10s 单调时钟硬超时 SIGKILL + waitpid 回收防僵尸。
// Windows 或未配置 PETIT_NATIVE_LIB_DIR / 缺失 libpetit_agent.so 时返回 NotAvailable。
[[nodiscard]] IsolatedProbeOutcome run_isolated_nnapi_probe_subprocess(const IsolatedNnapiProbeRequest& req);

// NNAPI 首次自检与精度/耗时门禁配置。
struct NnapiProbeConfig {
    float max_abs_diff_limit = 0.15f;     // 与 XNNPACK 参考张量最大绝对误差上限
    double min_mask_agreement = 0.98;     // 多类分割 argmax 掩膜一致率下限
    double max_latency_ratio = 1.00;      // NNAPI 耗时相对 XNNPACK 上限（必须确实不慢于 XNNPACK）
    int probe_warmup = 1;
    int probe_iters = 3;
    int circuit_failure_threshold = 3;    // 运行期连续推理失败熔断阈值
    int circuit_slow_threshold = 5;       // 运行期连续慢帧熔断阈值
    double circuit_slow_multiplier = 2.5; // 相对参考耗时超过该倍率记为慢帧
    double circuit_slow_floor_ms = 60.0;  // 慢帧判定最低绝对门槛（防极小模型抖动误熔断）
};

struct NnapiProbeVerdict {
    bool probed = false;
    bool enable_nnapi = false;
    bool from_cache = false;
    bool pending_probe = false;
    bool first_run_pending = false;
    bool first_run_verified = false;
    ActiveExecutionProvider baseline_ep = ActiveExecutionProvider::Xnnpack;
    std::string reason; // "approved" | "probe_failed" | "shape_or_nan" | "accuracy_exceeded" | "slower_than_xnnpack" | "circuit_open" | "nnapi_unavailable" | "pending_probe" | "probe_crashed" | "probe_timeout" | "probe_spawn_failed" | "runtime_crashed"
    float max_abs_diff = 0.0f;
    double mask_agreement = 1.0;
    double nnapi_p50_ms = 0.0;
    double xnnpack_p50_ms = 0.0;  // 与 baseline_p50_ms 保持同步，兼容既有字段读取方
    double baseline_p50_ms = 0.0; // 基线后端（CPU/XNNPACK）实测中位耗时
    std::string fingerprint;
};

struct ProbeRunOutput {
    std::vector<float> tensor;
    std::vector<int64_t> shape;
    double elapsed_ms = 0.0;
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Xnnpack;
};

// 可注入后端推理回调，使宿主机单测可 100% 覆测 NNAPI 通过/误差超标/慢于 XNNPACK/崩溃回退全分支。
using ProbeBackendRunner = std::function<Result<ProbeRunOutput>()>;

// 将单次会话构建/复用推理/显式释放包装为 ProbeBackendRunner：
// 每个候选 EP 严格仅创建 1 个会话并复用跑完全部 warmup + iters 计时轮次，
// 跑满 expected_runs 或遇错立即释放会话，避免重复建毁开销与双会话峰值内存并存。
template <typename SessionHandle, typename CreateFn, typename RunFn, typename ResetFn>
[[nodiscard]] ProbeBackendRunner make_reused_probe_runner(int expected_runs,
                                                          CreateFn&& create_fn,
                                                          RunFn&& run_fn,
                                                          ResetFn&& reset_fn) {
    struct SharedState {
        int remaining_runs = 1;
        bool initialized = false;
        bool init_ok = false;
        bool released = false;
        ErrorCode init_err_code = ErrorCode::ModelLoadFailed;
        std::string init_err;
        SessionHandle handle{};
        std::decay_t<CreateFn> create;
        std::decay_t<RunFn> run;
        std::decay_t<ResetFn> reset;

        SharedState(int runs, CreateFn&& c, RunFn&& r, ResetFn&& rs)
            : remaining_runs(std::max(1, runs)),
              create(std::forward<CreateFn>(c)),
              run(std::forward<RunFn>(r)),
              reset(std::forward<ResetFn>(rs)) {}

        void release_once() noexcept {
            if (!released) {
                released = true;
                reset(handle);
            }
        }

        ~SharedState() { release_once(); }
    };

    auto state = std::make_shared<SharedState>(
        expected_runs,
        std::forward<CreateFn>(create_fn),
        std::forward<RunFn>(run_fn),
        std::forward<ResetFn>(reset_fn));

    return [state = std::move(state)]() mutable -> Result<ProbeRunOutput> {
        if (!state->initialized) {
            state->initialized = true;
            auto init_res = state->create(state->handle);
            if (!init_res.ok()) {
                state->init_ok = false;
                state->init_err_code = init_res.code;
                state->init_err = std::move(init_res.error);
                state->release_once();
                return Result<ProbeRunOutput>::failure(state->init_err_code, state->init_err);
            }
            state->init_ok = true;
        }
        if (!state->init_ok) {
            return Result<ProbeRunOutput>::failure(state->init_err_code, state->init_err);
        }
        if (state->released) {
            return Result<ProbeRunOutput>::failure(ErrorCode::ModelInferFailed,
                                                   "probe session already released");
        }
        auto run_res = state->run(state->handle);
        if (state->remaining_runs > 0) {
            --state->remaining_runs;
        }
        if (!run_res.ok() || run_res.value.tensor.empty() || state->remaining_runs <= 0) {
            state->release_once();
        }
        return run_res;
    };
}

// 轻量持久化 NNAPI 自检缓存（原子 tmp -> rename 落盘，严禁静默破坏或丢失）。
class NnapiProbeCache {
public:
    explicit NnapiProbeCache(std::filesystem::path cache_path = {});

    void set_cache_path(std::filesystem::path cache_path);
    [[nodiscard]] const std::filesystem::path& cache_path() const noexcept { return cache_path_; }

    // 从磁盘加载已有自检记录；文件不存在返回 success，损坏文件隔离并返回 StorageIoFailed。
    // normalize_crash_sentinels=true（默认，用于进程重启恢复）将未完成的 pending_probe / first_run_pending 归一为永久降级；
    // normalize_crash_sentinels=false 用于短命子进程读写共享缓存时保留父进程中其他活跃模型的首帧哨兵状态。
    [[nodiscard]] Result<void> load_from_disk(bool normalize_crash_sentinels = true);
    // 从磁盘仅读取并合并指定 model_id 的最新条目到内存缓存（避免覆写或误归一同进程内其他模型的活跃哨兵状态）。
    [[nodiscard]] Result<void> merge_entry_from_disk(std::string_view model_id);
    // 原子持久化至磁盘（cache_path 为空时为纯内存缓存，直接返回 success）。
    [[nodiscard]] Result<void> save_to_disk() const;

    [[nodiscard]] std::optional<NnapiProbeVerdict> lookup(std::string_view model_id,
                                                          std::string_view fingerprint) const;
    void store(std::string_view model_id, const NnapiProbeVerdict& verdict);
    void clear();

    // 在即将执行 NNAPI 探针前落盘防死循环崩溃哨兵：
    // 若探针中途被厂商 NNAPI 驱动 SIGSEGV/SIGABRT 杀进程，下次启动读到该记录将直接视为 probe_crashed 并永久跳过探针。
    [[nodiscard]] Result<void> mark_pending_probe(
        std::string_view model_id,
        std::string_view fingerprint,
        ActiveExecutionProvider baseline_ep = ActiveExecutionProvider::Cpu,
        double baseline_p50_ms = 0.0);

    // 实机首帧防崩哨兵：模型首次以 enable_nnapi=true 在特权主进程跑真实推理前原子落盘 first_run_pending=true；
    // 若在前 3 帧真实推理期间崩溃重启，下次 load_from_disk() 自动归一为 enable_nnapi=false, reason="runtime_crashed"。
    [[nodiscard]] Result<void> mark_first_run_pending(std::string_view model_id,
                                                      std::string_view fingerprint);
    // 连续成功跑满 3 帧真实推理后调用，原子清除 first_run_pending 并固化 first_run_verified=true，避免热路径反复写盘。
    [[nodiscard]] Result<void> clear_first_run_pending(std::string_view model_id,
                                                       std::string_view fingerprint);
    // 模型正常卸载或优雅回退（进程未崩溃）时撤回未完成的首帧哨兵（保持 first_run_verified=false），避免误判为崩溃。
    [[nodiscard]] Result<void> revert_first_run_pending(std::string_view model_id,
                                                        std::string_view fingerprint);

    // 供父进程在隔离子进程探针崩溃（"probe_crashed"）、超时（"probe_timeout"）或不可用时立即固化降级并原子落盘，
    // 彻底杜绝重复拉起。
    [[nodiscard]] Result<void> record_probe_failure(
        std::string_view model_id,
        std::string_view fingerprint,
        std::string_view reason,
        ActiveExecutionProvider baseline_ep = ActiveExecutionProvider::Xnnpack,
        double baseline_p50_ms = 0.0);

    // 对单模型执行 NNAPI vs 基线后端（XNNPACK/CPU）离线自检（先查缓存，未命中则落盘哨兵后双跑校验并覆盖落盘；
    // 回退时通过 emitter 上报 MODEL_EP_FALLBACK，requested_ep 保持真实调用策略如 Auto 或 Nnapi）。
    [[nodiscard]] NnapiProbeVerdict probe_or_get(std::string_view model_id,
                                                 std::string_view fingerprint,
                                                 const ProbeBackendRunner& xnnpack_runner,
                                                 const ProbeBackendRunner& nnapi_runner,
                                                 const NnapiProbeConfig& cfg = {},
                                                 const common::ProtocolEmitter* emitter = nullptr,
                                                 int mask_num_classes = 0,
                                                 InferenceEp requested_ep = InferenceEp::Nnapi);

    // 供运行期熔断器调用：将指定模型永久降级为 XNNPACK 并落盘。
    void mark_circuit_demoted(std::string_view model_id,
                              std::string_view fingerprint,
                              std::string_view reason);

    // 构造稳定指纹：filename + size_bytes + ort_version + device_tag。
    [[nodiscard]] static std::string make_fingerprint(std::string_view filename,
                                                      std::uint64_t size_bytes,
                                                      std::string_view ort_version,
                                                      std::string_view device_tag = {});

private:
    std::filesystem::path cache_path_;
    mutable std::mutex mutex_;
    std::map<std::string, NnapiProbeVerdict> entries_;
};

// NNAPI 缓存前置与隔离子进程决策结果（供 ModelRegistry 与宿主机单测共享同一真源）。
struct NnapiEpResolution {
    InferenceEp effective_ep = InferenceEp::Xnnpack;
    double baseline_p50_ms = 0.0;
    bool probe_hit_cache = false;
    bool ran_probe = false;
    bool used_isolated_probe = false;
    bool needs_first_run_guard = false;
    bool emit_unavailable_fallback = false;
    ActiveExecutionProvider baseline_ep = ActiveExecutionProvider::Xnnpack;
    std::string fallback_reason;
    std::string fingerprint;
};

// 处理隔离子进程探针返回结果（重读磁盘缓存或固化 probe_crashed / probe_timeout / probe_spawn_failed 并上报）。
void finalize_isolated_probe_resolution(InferenceEp requested_ep,
                                        std::string_view model_id,
                                        NnapiProbeCache& cache,
                                        const IsolatedProbeOutcome& outcome,
                                        NnapiEpResolution& res,
                                        const common::ProtocolEmitter* emitter = nullptr);

// 统一 EP 决策入口（支持隔离子进程探针执行器）：
// 1) Auto 与 Nnapi 允许走缓存前置 + 隔离子进程自检；Cpu / Xnnpack / Ncnn 均短路直返，绝不调用 hw_available_fn() 或探针。
// 2) 缓存前置：先查 cache.lookup(model_id, fp)：
//    - 命中且 enable_nnapi == false（含 probe_crashed / probe_timeout / runtime_crashed / slower_than_xnnpack 等）直接回退 Xnnpack，
//      绝不调 hw_available_fn() 或拉起子进程；
//    - 命中且 enable_nnapi == true 时复核 hw_available_fn()，可用则直启 NNAPI，否则回退。
// 3) 缓存未命中：
//    - 优先尝试隔离子进程探针执行器（绝不先在父进程调 hw_available_fn()，防止厂商 dlopen("libneuralnetworks.so") 直接击溃主进程）；
//    - 仅当当前环境无外部隔离可执行体（返回 NotAvailable）时，安全回退至进程内探针路径（先查 hw_available_fn() 再跑 run_probe_fn()）。
template <typename FingerprintFn, typename HwAvailableFn, typename RunProbeFn, typename IsolatedProbeFn>
[[nodiscard]] inline NnapiEpResolution resolve_nnapi_ep_with_cache(
    InferenceEp requested_ep,
    std::string_view model_id,
    NnapiProbeCache& cache,
    FingerprintFn&& fingerprint_fn,
    HwAvailableFn&& hw_available_fn,
    RunProbeFn&& run_probe_fn,
    IsolatedProbeFn&& isolated_probe_fn,
    const common::ProtocolEmitter* emitter = nullptr) {
    NnapiEpResolution res{};
    if (requested_ep == InferenceEp::Cpu) {
        res.effective_ep = InferenceEp::Cpu;
        res.baseline_ep = ActiveExecutionProvider::Cpu;
        return res;
    }
    if (!should_attempt_nnapi_for_policy(requested_ep)) {
        res.effective_ep = InferenceEp::Xnnpack;
        return res;
    }

    res.fingerprint = fingerprint_fn();
    if (const auto cached = cache.lookup(model_id, res.fingerprint); cached.has_value()) {
        res.probe_hit_cache = true;
        res.baseline_p50_ms = (cached->baseline_p50_ms > 0.0) ? cached->baseline_p50_ms : cached->xnnpack_p50_ms;
        res.baseline_ep = cached->baseline_ep;
        res.fallback_reason = cached->reason;
        if (!cached->enable_nnapi) {
            res.effective_ep = InferenceEp::Xnnpack;
            return res;
        }
        if (!hw_available_fn()) {
            res.emit_unavailable_fallback = true;
            res.effective_ep = InferenceEp::Xnnpack;
            return res;
        }
        res.effective_ep = InferenceEp::Nnapi;
        res.needs_first_run_guard = !cached->first_run_verified;
        return res;
    }

    const IsolatedProbeOutcome iso = isolated_probe_fn(res.fingerprint);
    if (iso.status != IsolatedProbeStatus::NotAvailable) {
        res.ran_probe = true;
        res.used_isolated_probe = true;
        finalize_isolated_probe_resolution(requested_ep, model_id, cache, iso, res, emitter);
        return res;
    }

    if (!hw_available_fn()) {
        res.emit_unavailable_fallback = true;
        res.effective_ep = InferenceEp::Xnnpack;
        return res;
    }

    res.ran_probe = true;
    const NnapiProbeVerdict verdict = run_probe_fn(res.fingerprint);
    res.baseline_p50_ms = (verdict.baseline_p50_ms > 0.0) ? verdict.baseline_p50_ms : verdict.xnnpack_p50_ms;
    res.baseline_ep = verdict.baseline_ep;
    res.fallback_reason = verdict.reason;
    res.effective_ep = verdict.enable_nnapi ? InferenceEp::Nnapi : InferenceEp::Xnnpack;
    res.needs_first_run_guard = verdict.enable_nnapi && !verdict.first_run_verified;
    return res;
}

// 无隔离子进程执行器的 6 参数便捷重载（直接走进程内探针路径，兼容既有单测调用）。
template <typename FingerprintFn, typename HwAvailableFn, typename RunProbeFn>
[[nodiscard]] inline NnapiEpResolution resolve_nnapi_ep_with_cache(
    InferenceEp requested_ep,
    std::string_view model_id,
    NnapiProbeCache& cache,
    FingerprintFn&& fingerprint_fn,
    HwAvailableFn&& hw_available_fn,
    RunProbeFn&& run_probe_fn) {
    return resolve_nnapi_ep_with_cache(
        requested_ep,
        model_id,
        cache,
        std::forward<FingerprintFn>(fingerprint_fn),
        std::forward<HwAvailableFn>(hw_available_fn),
        std::forward<RunProbeFn>(run_probe_fn),
        [](std::string_view) { return IsolatedProbeOutcome{}; },
        nullptr);
}

// 供日志输出的错误文本脱敏与 UTF-8 安全单行截断辅助。
[[nodiscard]] std::string sanitize_and_truncate_ep_error(std::string_view raw, std::size_t max_bytes = 240u);

// NNAPI 运行期熔断器：追踪连续推理失败或连续慢帧，触发时返回 true 并要求切换回 XNNPACK。
class EpCircuitBreaker {
public:
    EpCircuitBreaker() noexcept = default;
    explicit EpCircuitBreaker(int failure_threshold,
                              int slow_threshold = 5,
                              double slow_limit_ms = 120.0) noexcept;

    void configure(int failure_threshold, int slow_threshold, double slow_limit_ms) noexcept;
    void reset() noexcept;

    // 记录单次推理结果；返回 true 表示本帧首次触发熔断（调用方应立刻回退 XNNPACK 并上报 MODEL_EP_CIRCUIT_OPEN）。
    [[nodiscard]] bool record_outcome(bool ok, double elapsed_ms, std::string* trip_reason_out = nullptr);

    [[nodiscard]] bool is_open() const noexcept { return open_; }
    [[nodiscard]] int consecutive_failures() const noexcept { return consecutive_failures_; }
    [[nodiscard]] int consecutive_slow() const noexcept { return consecutive_slow_; }

private:
    int failure_threshold_ = 3;
    int slow_threshold_ = 5;
    double slow_limit_ms_ = 120.0;
    int consecutive_failures_ = 0;
    int consecutive_slow_ = 0;
    bool open_ = false;
};

// 模型加载/探针单次耗时与复用遥测（附加到 model_ep_status 结构化指标事件）。
struct ModelLoadTelemetry {
    double load_ms = 0.0;
    double session_ms = 0.0;
    double probe_ms = 0.0;
    bool reused = false;
    bool nnapi_probe_hit_cache = false;
};

// 全局模型诊断与 5s 限流上报中心：消灭 9 模型与 OrtSession 热路径静默吞错。
class ModelDiagnostics {
public:
    static ModelDiagnostics& instance();

    // 绑定协议输出汇（由 maa_agent_runtime 或单测注入）。
    void set_emitter(common::ProtocolEmitter emitter);
    void clear_emitter();
    [[nodiscard]] common::ProtocolEmitter emitter_copy() const;

    // 统一模型层分级日志入口：按运行期 PETIT_LOG_LEVEL 短路过滤，优先走 @@PETIT:<LEVEL>@@ 协议汇并脱敏，
    // 离线单测/CLI 未绑定 emitter 时降级到 L0 Logger。
    void emit_log(common::LogLevel level, std::string_view message) const;
    static void emit_log_with_emitter(const common::ProtocolEmitter& emitter,
                                      common::LogLevel level,
                                      std::string_view message);

    // 按 (model_id, error_code) 5s 窗口聚合节流上报推理/加载错误（首帧必报，窗口内计数防刷屏）。
    void report_model_error(std::string_view model_id,
                            ErrorCode code,
                            std::string_view detail,
                            double now_s = -1.0);

    // 直接发射 MODEL_EP_FALLBACK / MODEL_EP_CIRCUIT_OPEN / MODEL_EP_SUMMARY 结构化指标行。
    static void emit_ep_fallback(const common::ProtocolEmitter& emitter,
                                 std::string_view model_id,
                                 InferenceEp requested_ep,
                                 ActiveExecutionProvider active_ep,
                                 std::string_view reason,
                                 const NnapiProbeVerdict* verdict = nullptr);

    static void emit_ep_circuit_open(const common::ProtocolEmitter& emitter,
                                     std::string_view model_id,
                                     ActiveExecutionProvider fallback_ep,
                                     std::string_view reason,
                                     int consecutive_count = 0,
                                     double last_ms = 0.0);

    static void emit_ep_summary(const common::ProtocolEmitter& emitter,
                                std::string_view model_id,
                                InferenceEp requested_ep,
                                ActiveExecutionProvider active_ep,
                                int intra_threads,
                                std::string_view filename,
                                const ModelLoadTelemetry* load_telemetry = nullptr);

    void reset_rate_limiter_for_tests();

private:
    ModelDiagnostics() = default;

    mutable std::mutex emitter_mu_;
    common::ProtocolEmitter emitter_{};
    common::LogRateLimiter rate_limiter_{5.0};
};

} // namespace perception::onnx

} // namespace petit
