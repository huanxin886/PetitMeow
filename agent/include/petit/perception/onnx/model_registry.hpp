#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {
class ReticleClassifierAI;
class CoastalSegmenterAI;
class FishDetectorOnnx;
class InlandSegmenterAI;
class BeachSegmenterAI;
class BeachDetectorAI;
class ChopTileSegmenterAI;
class ChopViewGenSegmenterAI;
class BackpackItemRecognizer;
struct CoastalAiModelLoadStatus;
} // namespace petit

namespace petit::perception::onnx {

class VisionTelemetryObserver;

// 全部 11 个现役非 OCR 逻辑模型唯一枚举标识（含 mobile_exp 专属 backpack_item 与纯 C++ 常驻 hud_icon_tiny）。
enum class ModelId : std::uint8_t {
    ReticleCls = 0,
    CoastalSeg = 1,
    FishDet = 2,
    InlandSeg = 3,
    BeachSeg = 4,
    BeachcombingDet = 5,
    BeachcombingDetCrop = 6,
    ChopTileSeg = 7,
    ChopViewgenSeg = 8,
    BackpackItem = 9,
    HudIconTiny = 10,
};

inline constexpr std::size_t kActiveModelCount = 11u;

[[nodiscard]] constexpr std::size_t model_id_index(ModelId id) noexcept {
    return static_cast<std::size_t>(id);
}

[[nodiscard]] const char* model_id_to_string(ModelId id) noexcept;

struct ModelDescriptor {
    ModelId id = ModelId::ReticleCls;
    const char* name = "";
    const char* primary_dir = "";
    const char* fallback_dir = "";
    const char* stem = "";
    // 低核预算 auto 优先 int8、高核预算 auto 优先 fp32（用于 480x288 语义分割模型）。
    bool auto_budget_aware = false;
    int mask_num_classes = 0;
    const char* default_input_name = "images";
    const char* output_tensor_name = "logits";
    // true 表示纯 C++ 静态常驻内置模型（零磁盘 ONNX、零 ORT 会话、启动/配置即就绪、永不空闲或切任务卸载）。
    bool resident_builtin = false;
};

[[nodiscard]] const ModelDescriptor& model_descriptor(ModelId id) noexcept;
// 按模型名称（如 "coastal_seg"、"inland_seg_v7"）反查枚举，复用单一描述符真源。
[[nodiscard]] std::optional<ModelId> parse_model_id(std::string_view name) noexcept;
// 按模型计算规模返回默认 intra-op 线程数：极小分类网（reticle_cls）与轻分割网（coastal_seg/beach_seg）
// 实测 2T 相对 4T 降低 ~20% 能耗与 32% P95 延迟，默认封顶 min(2, budget)；重模型沿用完整 budget。
[[nodiscard]] int default_intra_threads_for_model(ModelId id, int budget) noexcept;

// 跨线程只读帧上下文快照：供 SingleWorkerExecutor::run_parallel 工作线程与遥测观测器安全读取，
// 严禁在工作线程直接读写主线程 FramePerception 的可变缓存槽位，杜绝竞态与悬空指针。
struct FrameContextSnapshot {
    ImageView frame{};
    std::uint64_t frame_id = 0;
    bool bound = false;

    [[nodiscard]] bool matches_frame(const ImageView& src) const noexcept {
        return bound && !frame.empty() && !src.empty() &&
               frame.data() == src.data() &&
               frame.width() == src.width() &&
               frame.height() == src.height() &&
               frame.stride() == src.stride() &&
               frame.channels() == src.channels();
    }
};

// 轻量常驻单工作线程执行器：替代每帧 std::async 反复建/毁 OS 线程，仅在首次并行派发时懒启动，
// 具备完整异常传播、只读帧上下文安全透传与 RAII 等待守卫（保证退出前工作线程必然完成，杜绝栈引用 UAF）。
class SingleWorkerExecutor {
public:
    SingleWorkerExecutor() = default;
    ~SingleWorkerExecutor();

    SingleWorkerExecutor(const SingleWorkerExecutor&) = delete;
    SingleWorkerExecutor& operator=(const SingleWorkerExecutor&) = delete;

    // 并行执行 worker_fn（常驻工作线程）与 main_fn（当前调用线程），等待两者均完成后返回并安全重抛异常。
    // 自动将调用线程当前绑定的只读 FrameContextSnapshot 透传至工作线程并在 worker_fn 退出时 RAII 清零。
    void run_parallel(std::function<void()> worker_fn, const std::function<void()>& main_fn);

    void shutdown() noexcept;

private:
    void ensure_started_locked();
    void worker_loop();

    std::mutex run_mu_;
    std::mutex mu_;
    std::condition_variable cv_task_;
    std::condition_variable cv_done_;
    std::thread worker_;
    std::function<void()> task_;
    FrameContextSnapshot task_frame_ctx_{};
    std::exception_ptr task_exc_;
    bool has_task_ = false;
    bool task_done_ = false;
    bool stop_ = false;
};

// 线程局部单帧感知缓存作用域：使同帧调用的多模型（如 chop_tile+inland、coastal_seg+beach_seg）
// 自动共享 FramePerception::get_resized_area，严格按源图指针与尺寸校验零串帧风险。
class ScopedFramePerception {
public:
    explicit ScopedFramePerception(FramePerception& fp, bool detach_on_exit = false) noexcept;
    ~ScopedFramePerception() noexcept;

    ScopedFramePerception(const ScopedFramePerception&) = delete;
    ScopedFramePerception& operator=(const ScopedFramePerception&) = delete;

    [[nodiscard]] static FramePerception* current() noexcept;
    // 获取当前线程可见的只读帧上下文快照（优先当前线程绑定的 FramePerception，其次 SingleWorkerExecutor 透传的只读快照）。
    [[nodiscard]] static FrameContextSnapshot current_frame_context() noexcept;
    [[nodiscard]] static ImageView current_frame_view() noexcept;
    [[nodiscard]] static std::uint64_t current_frame_id() noexcept;
    [[nodiscard]] static bool has_frame_context() noexcept;
    // 判断当前线程（含并行工作线程只读透传）是否已绑定与 src 完全匹配（指针/尺寸/通道/步长一致）的帧上下文。
    [[nodiscard]] static bool matches_frame(const ImageView& src) noexcept;
    // 若当前线程绑定了与 src 完全匹配的可写 FramePerception，返回其缓存降采样视图；否则返回 nullopt。
    [[nodiscard]] static std::optional<ImageView> try_get_resized_area(const ImageView& src,
                                                                       int dst_w,
                                                                       int dst_h);

private:
    FramePerception* fp_ = nullptr;
    FramePerception* prev_ = nullptr;
    bool detach_on_exit_ = false;
};

// 统一模型注册表配置：集中管理 11 个现役模型的精度偏好、线程预算、EP 策略与空闲卸载 TTL。
struct ModelRegistryConfig {
    InferenceConfig inference = InferenceConfig::from_cores(1, 0);
    InferenceEp inference_ep = InferenceEp::Auto;
    double idle_ttl_s = 120.0;
    // true 时每次模型推理完成（CPU/XNNPACK 全后端）自动用当前时钟刷新 last_used_s，防止长任务结束被 release_idle 误卸载。
    bool auto_touch_on_inference = false;
    // 全模型统一视觉遥测采图开关：默认严格关闭，仅当主遥测与二级优化开关均开启时通过环境变量启用。
    bool vision_telemetry_capture = false;
    // 保守并存灰度开关（严格默认 false）：开启后对 coastal_seg / inland_seg / fish_det / backpack_item 优先尝试 mobile_exp/ 轻量模型（NCNN -> ORT -> 安全回退）。
    bool experimental_mobile_models = false;
    std::array<std::string, kActiveModelCount> precision_prefs = {
        "auto", "auto", "auto", "auto", "auto", "auto", "auto", "auto", "auto", "auto", "int8",
    };

    [[nodiscard]] static ModelRegistryConfig from_env(int real_cores_override = 0) noexcept;
};

struct ModelSlotStatus {
    ModelId id = ModelId::ReticleCls;
    std::string model_id;
    ModelPrecision requested = ModelPrecision::Auto;
    ModelPrecision resolved = ModelPrecision::Auto;
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    std::string filename;
    std::string rel_path;
    int intra_threads = 0;
    bool ready = false;
    bool used_mobile_exp = false;
    bool attempted_mobile_exp = false;
    bool fell_back = false;
    std::string fallback_reason;
    std::string load_error;
    double last_used_s = 0.0;
    bool load_attempted = false;
    double last_load_ms = 0.0;
    std::uint64_t load_count = 0;
    std::uint64_t reuse_count = 0;
    std::uint64_t evict_count = 0;
};

// 统一模型注册表（支持独立持有 9 个现役模型，或通过绑定适配器服务 CoastalAiBundle，实现单一真源）：
// - 全模型按需懒加载（零启动常驻浪费）；
// - 支持 release(ModelId)、release_idle(now_s, idle_ttl_s)、release_except(...) 与任务切换按需准备；
// - 单跑模型独享满 effective_budget()，仅双模型显式并行对（coastal_seg + fish_det）拆分核数；
// - 细粒度按模型加载锁（load_mutexes_）隔离冷加载 I/O，不阻塞并发只读状态查询。
class ModelRegistry {
public:
    struct BoundModels {
        ReticleClassifierAI* reticle = nullptr;
        CoastalSegmenterAI* coastal_seg = nullptr;
        FishDetectorOnnx* fish_det = nullptr;
        InlandSegmenterAI* inland_seg = nullptr;
        BeachSegmenterAI* beach_seg = nullptr;
        BeachDetectorAI* beach_det = nullptr;
        BeachDetectorAI* beach_crop_det = nullptr;
        ChopTileSegmenterAI* chop_tile_seg = nullptr;
        ChopViewGenSegmenterAI* chop_viewgen_seg = nullptr;
        BackpackItemRecognizer* backpack_item = nullptr;
    };

    ModelRegistry();
    explicit ModelRegistry(BoundModels bound);
    ~ModelRegistry();

    ModelRegistry(const ModelRegistry&) = delete;
    ModelRegistry& operator=(const ModelRegistry&) = delete;

    // 仅配置 resolver 与策略，不立即加载任何模型（全懒加载入口）。
    void configure(const ResourceResolver& resolver, const ModelRegistryConfig& cfg);
    // 仅更新单个模型槽位的精度偏好，不覆盖全局 EP/线程预算，也不重置其余槽位的加载与熔断状态。
    void set_precision_pref(ModelId id, std::string_view precision_pref);
    [[nodiscard]] bool configured() const noexcept;
    [[nodiscard]] ModelRegistryConfig config() const;

    // 按需懒加载指定模型；已加载且线程数满足要求时零开销复用并刷新 last_used_s。
    // thread_override > 0 时强制使用指定线程数（仍受 effective_budget 钳位）；
    // thread_override == 0 时独享满 effective_budget()（消除单跑半核浪费）。
    [[nodiscard]] Result<void> ensure_loaded(ModelId id,
                                             double now_s = 0.0,
                                             int thread_override = 0,
                                             std::vector<std::string>* diag_warnings = nullptr,
                                             const ResourceResolver* resolver_override = nullptr);

    // 标记模型最近使用时间戳（用于空闲释放判定；now_s < 0 时自动读取注册表时钟）。
    void touch(ModelId id, double now_s = -1.0) noexcept;

    using ClockFn = double (*)(void*) noexcept;
    [[nodiscard]] static double steady_now_s() noexcept;
    // 注入确定性单调时钟（用于单测验证推理自动保活与空闲回收；传入非空 fn 时自动启用推理保活）。
    void set_clock(ClockFn fn, void* ctx = nullptr) noexcept;

    // 卸载单个模型释放 ORT 会话与线程池。
    bool release(ModelId id) noexcept;
    // 卸载所有空闲时长 >= idle_ttl_s 的已加载模型，返回卸载数量。
    std::size_t release_idle(double now_s, double idle_ttl_s = -1.0) noexcept;
    // 任务切换释放非当前必需模型，返回卸载数量。
    std::size_t release_except(std::span<const ModelId> keep) noexcept;
    void release_all() noexcept;

    // 按 Action 名称查询最小必需模型集并释放非必需模型、按需懒加载当前必需模型。
    [[nodiscard]] static std::vector<ModelId> required_models_for_action(std::string_view action_name,
                                                                         bool* out_dual_parallel = nullptr);
    void prepare_for_action(std::string_view action_name,
                            double now_s,
                            std::vector<std::string>* diag_warnings = nullptr);

    [[nodiscard]] bool is_loaded(ModelId id) const noexcept;
    // 统计当前已加载的可按需托管模型数（不含零 ORT 会话的静态常驻纯 C++ 内置模型）。
    [[nodiscard]] std::size_t loaded_count() const noexcept;
    // 统计常驻纯 C++ 内置模型就绪数（如 hud_icon_tiny）。
    [[nodiscard]] std::size_t resident_count() const noexcept;
    [[nodiscard]] ModelSlotStatus status(ModelId id) const;
    [[nodiscard]] double last_used_s(ModelId id) const noexcept;

    // 记录运行期推理完成事件（在开启 auto_touch_on_inference 或注入时钟时自动刷新 last_used_s 保活）。
    bool record_runtime_outcome(ModelId id, bool ok, double elapsed_ms);

    [[nodiscard]] SingleWorkerExecutor& worker() noexcept { return worker_; }
    [[nodiscard]] VisionTelemetryObserver& telemetry_observer() noexcept { return *telemetry_observer_; }
    [[nodiscard]] const VisionTelemetryObserver& telemetry_observer() const noexcept { return *telemetry_observer_; }

    // 独立使用时的强类型按需获取接口（自动按需懒加载）。
    ReticleClassifierAI* get_reticle(double now_s = 0.0);
    CoastalSegmenterAI* get_coastal_seg(double now_s = 0.0, int thread_override = 0);
    FishDetectorOnnx* get_fish_det(double now_s = 0.0, int thread_override = 0);
    InlandSegmenterAI* get_inland_seg(double now_s = 0.0);
    BeachSegmenterAI* get_beach_seg(double now_s = 0.0);
    BeachDetectorAI* get_beach_det(double now_s = 0.0);
    BeachDetectorAI* get_beach_crop_det(double now_s = 0.0);
    ChopTileSegmenterAI* get_chop_tile_seg(double now_s = 0.0);
    ChopViewGenSegmenterAI* get_chop_viewgen_seg(double now_s = 0.0);
    BackpackItemRecognizer* get_backpack_item(double now_s = 0.0);

private:
    struct OwnedModels;

    void bind_outcome_hooks() noexcept;
    void unbind_outcome_hooks() noexcept;
    void init_resident_slots_locked() noexcept;
    void reset_model_slot(ModelId id) noexcept;
    void clear_slot_metadata_locked(ModelId id) noexcept;
    bool is_model_ready_slot(ModelId id) const noexcept;
    int model_threads_slot(ModelId id) const noexcept;
    [[nodiscard]] double current_clock_s() const noexcept;
    [[nodiscard]] double resolve_now_s(double caller_now_s) const noexcept;
    bool load_model_path_unlocked(ModelId id,
                                  const std::filesystem::path& path,
                                  int threads,
                                  InferenceEp ep,
                                  std::string* err_out,
                                  ActiveExecutionProvider* actual_ep_out);

    // 锁顺序不变量：仅允许 load_mutexes_[i] -> mutex_，严禁反向加锁。
    std::unique_ptr<OwnedModels> owned_;
    BoundModels slots_{};
    mutable std::array<std::mutex, kActiveModelCount> load_mutexes_;
    mutable std::mutex mutex_;
    bool configured_ = false;
    ResourceResolver resolver_{};
    ModelRegistryConfig cfg_{};
    ClockFn clock_fn_ = nullptr;
    void* clock_ctx_ = nullptr;
    std::array<ModelSlotStatus, kActiveModelCount> statuses_{};
    SingleWorkerExecutor worker_{};
    std::unique_ptr<VisionTelemetryObserver> telemetry_observer_;
};

// 共享 ORT 会话加载 helper：加载模型并自动探测第 0 输入张量名（缺失时回退 default_input_name）。
[[nodiscard]] Result<void> load_ort_session_with_input_name(OrtSession& session,
                                                            std::string& input_tensor_name,
                                                            std::string_view default_input_name,
                                                            const std::filesystem::path& model_path,
                                                            int intra_threads,
                                                            InferenceEp ep);

// 共享单模型 Resolver 加载 helper：统一委托 ModelRegistry::ensure_loaded 走变体解析、EP 策略与回退链。
[[nodiscard]] bool load_single_model_from_resolver(ModelId id,
                                                   const ModelRegistry::BoundModels& bound,
                                                   const ResourceResolver& resolver,
                                                   std::string_view precision_pref,
                                                   int intra_threads,
                                                   std::vector<std::string>* diag_warnings,
                                                   std::string* resolved_filename_out,
                                                   InferenceEp ep);

} // namespace petit::perception::onnx
