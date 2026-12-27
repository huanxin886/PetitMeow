#include "petit/common/runtime/runtime_env.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <utility>

namespace petit::perception::onnx {
namespace {

constexpr std::array<ModelDescriptor, kActiveModelCount> kModelDescriptors = {{
    {ModelId::ReticleCls, "reticle_cls", "coastal", "", "reticle_cls", false, 4, "input", "logits", false},
    {ModelId::CoastalSeg, "coastal_seg", "coastal", "", "coastal_seg", false, 3, "images", "logits", false},
    {ModelId::FishDet, "fish_det", "detect/fishing", "fishing", "fish_det", false, 0, "images", "output0", false},
    {ModelId::InlandSeg, "inland_seg_v7", "inland", "", "inland_seg_v7", true, 4, "input", "logits", false},
    {ModelId::BeachSeg, "beach_seg", "coastal", "beachcombing", "beach_seg", false, 4, "images", "logits", false},
    {ModelId::BeachcombingDet, "beachcombing_det", "detect/beachcombing", "beachcombing", "beachcombing_det", false, 0, "images", "output0", false},
    {ModelId::BeachcombingDetCrop, "beachcombing_det_crop", "detect/beachcombing", "beachcombing", "beachcombing_det_crop", false, 0, "images", "output0", false},
    {ModelId::ChopTileSeg, "chop_tile_seg", "tree", "", "chop_tile_seg", true, 3, "input", "logits", false},
    {ModelId::ChopViewgenSeg, "chop_viewgen_seg", "tree", "", "chop_viewgen_seg", true, 5, "input", "logits", false},
    {ModelId::BackpackItem, "backpack_item", "mobile_exp", "", "backpack_item", false, 0, "input", "emb", false},
    {ModelId::HudIconTiny, "hud_icon_tiny", "hud", "", "hud_icon_tiny", false, 25, "input", "logits", true},
}};

thread_local FramePerception* tls_active_frame_perception = nullptr;
thread_local FrameContextSnapshot tls_inherited_frame_context{};

class ScopedInheritedFrameContext {
public:
    explicit ScopedInheritedFrameContext(const FrameContextSnapshot& snap) noexcept
        : prev_(tls_inherited_frame_context) {
        tls_inherited_frame_context = snap;
    }
    ~ScopedInheritedFrameContext() noexcept {
        tls_inherited_frame_context = prev_;
    }

    ScopedInheritedFrameContext(const ScopedInheritedFrameContext&) = delete;
    ScopedInheritedFrameContext& operator=(const ScopedInheritedFrameContext&) = delete;

private:
    FrameContextSnapshot prev_{};
};

std::string read_env_str_or_default(const char* key, const char* fallback) noexcept {
    if (key == nullptr || key[0] == '\0') {
        return std::string(fallback ? fallback : "");
    }
    if (const auto v = common::get_runtime_env(key); v.has_value() && !v->empty()) {
        return *v;
    }
    return std::string(fallback ? fallback : "");
}

} // namespace

// ============================================================================
// SingleWorkerExecutor（异常安全 + RAII 必等守卫，零栈引用 UAF）
// ============================================================================

SingleWorkerExecutor::~SingleWorkerExecutor() {
    shutdown();
}

void SingleWorkerExecutor::ensure_started_locked() {
    if (!worker_.joinable() && !stop_) {
        worker_ = std::thread([this]() { worker_loop(); });
    }
}

void SingleWorkerExecutor::worker_loop() {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        cv_task_.wait(lock, [this]() { return stop_ || has_task_; });
        if (stop_ && !has_task_) {
            break;
        }
        auto fn = std::move(task_);
        const FrameContextSnapshot inherited_ctx = task_frame_ctx_;
        task_frame_ctx_ = FrameContextSnapshot{};
        has_task_ = false;
        lock.unlock();

        std::exception_ptr exc;
        if (fn) {
            // RAII 绑定只读帧上下文快照并在 fn 退出（含异常展开）后立即清零，
            // 配合调用端 DoneWaiter 保证工作线程绝不持有悬空图像视图，也不与主线程竞态修改 FramePerception。
            ScopedInheritedFrameContext inherited_guard(inherited_ctx);
            try {
                fn();
            } catch (...) {
                exc = std::current_exception();
            }
        }

        lock.lock();
        task_exc_ = std::move(exc);
        task_done_ = true;
        cv_done_.notify_one();
    }
}

void SingleWorkerExecutor::run_parallel(std::function<void()> worker_fn,
                                        const std::function<void()>& main_fn) {
    std::lock_guard<std::mutex> run_guard(run_mu_);
    const FrameContextSnapshot caller_frame_ctx = ScopedFramePerception::current_frame_context();
    bool dispatched = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!stop_) {
            ensure_started_locked();
            task_ = std::move(worker_fn);
            task_frame_ctx_ = caller_frame_ctx;
            task_exc_ = nullptr;
            has_task_ = true;
            task_done_ = false;
            dispatched = true;
            cv_task_.notify_one();
        }
    }

    if (!dispatched) {
        std::exception_ptr first_exc;
        if (worker_fn) {
            try {
                worker_fn();
            } catch (...) {
                first_exc = std::current_exception();
            }
        }
        if (main_fn) {
            try {
                main_fn();
            } catch (...) {
                if (!first_exc) first_exc = std::current_exception();
            }
        }
        if (first_exc) {
            std::rethrow_exception(first_exc);
        }
        return;
    }

    std::exception_ptr worker_exc;
    std::exception_ptr main_exc;
    {
        // RAII 守卫：无论 main_fn 是否抛出异常，退栈前必须等满 task_done_ == true，
        // 严禁在并发 shutdown() 或异常展开时提前返回导致按引用捕获的调用栈帧悬空。
        struct DoneWaiter {
            SingleWorkerExecutor* self = nullptr;
            std::exception_ptr* exc_out = nullptr;
            ~DoneWaiter() noexcept {
                std::unique_lock<std::mutex> lock(self->mu_);
                self->cv_done_.wait(lock, [this]() { return self->task_done_; });
                *exc_out = std::move(self->task_exc_);
                self->task_exc_ = nullptr;
            }
        } waiter{this, &worker_exc};

        if (main_fn) {
            try {
                main_fn();
            } catch (...) {
                main_exc = std::current_exception();
            }
        }
    }

    if (main_exc) {
        std::rethrow_exception(main_exc);
    }
    if (worker_exc) {
        std::rethrow_exception(worker_exc);
    }
}

void SingleWorkerExecutor::shutdown() noexcept {
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (stop_) {
            return;
        }
        stop_ = true;
        cv_task_.notify_all();
        to_join = std::move(worker_);
    }
    if (to_join.joinable()) {
        to_join.join();
    }
}

// ============================================================================
// ScopedFramePerception
// ============================================================================

ScopedFramePerception::ScopedFramePerception(FramePerception& fp, bool detach_on_exit) noexcept
    : fp_(&fp), prev_(tls_active_frame_perception), detach_on_exit_(detach_on_exit) {
    tls_active_frame_perception = &fp;
}

ScopedFramePerception::~ScopedFramePerception() noexcept {
    tls_active_frame_perception = prev_;
    if (detach_on_exit_ && fp_ != nullptr) {
        fp_->detach_frame();
    }
}

FramePerception* ScopedFramePerception::current() noexcept {
    return tls_active_frame_perception;
}

FrameContextSnapshot ScopedFramePerception::current_frame_context() noexcept {
    if (const FramePerception* fp = tls_active_frame_perception; fp != nullptr && fp->has_frame()) {
        return FrameContextSnapshot{fp->frame(), fp->frame_id(), true};
    }
    if (tls_inherited_frame_context.bound && !tls_inherited_frame_context.frame.empty()) {
        return tls_inherited_frame_context;
    }
    return FrameContextSnapshot{};
}

ImageView ScopedFramePerception::current_frame_view() noexcept {
    return current_frame_context().frame;
}

std::uint64_t ScopedFramePerception::current_frame_id() noexcept {
    return current_frame_context().frame_id;
}

bool ScopedFramePerception::has_frame_context() noexcept {
    const FrameContextSnapshot ctx = current_frame_context();
    return ctx.bound && !ctx.frame.empty();
}

bool ScopedFramePerception::matches_frame(const ImageView& src) noexcept {
    return current_frame_context().matches_frame(src);
}

std::optional<ImageView> ScopedFramePerception::try_get_resized_area(const ImageView& src,
                                                                     int dst_w,
                                                                     int dst_h) {
    // 仅在当前线程拥有可写 FramePerception 时读写其降采样缓存，工作线程只读快照路径安全返回 nullopt 避免并发竞态。
    FramePerception* fp = tls_active_frame_perception;
    if (fp == nullptr || !fp->has_frame() || src.empty()) {
        return std::nullopt;
    }
    const FrameContextSnapshot active_ctx{fp->frame(), fp->frame_id(), true};
    if (!active_ctx.matches_frame(src)) {
        return std::nullopt;
    }
    auto res = fp->get_resized_area(dst_w, dst_h);
    if (!res.ok() || res.value.empty()) {
        return std::nullopt;
    }
    return res.value;
}

// ============================================================================
// ModelRegistryConfig
// ============================================================================

ModelRegistryConfig ModelRegistryConfig::from_env(int real_cores_override) noexcept {
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_env(real_cores_override);
    cfg.inference_ep = read_inference_ep_from_env();
    cfg.auto_touch_on_inference = true;
    cfg.vision_telemetry_capture = read_vision_telemetry_capture_from_env();
    cfg.experimental_mobile_models = read_experimental_mobile_models_from_env();
    cfg.precision_prefs[model_id_index(ModelId::ReticleCls)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_RETICLE_CLS", "auto");
    cfg.precision_prefs[model_id_index(ModelId::CoastalSeg)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_COASTAL_SEG", "auto");
    cfg.precision_prefs[model_id_index(ModelId::FishDet)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_FISH_DET", "auto");
    cfg.precision_prefs[model_id_index(ModelId::InlandSeg)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_INLAND_SEG", "auto");
    cfg.precision_prefs[model_id_index(ModelId::BeachSeg)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_BEACH_SEG", "auto");
    cfg.precision_prefs[model_id_index(ModelId::BeachcombingDet)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_BEACHCOMBING_DET", "auto");
    cfg.precision_prefs[model_id_index(ModelId::BeachcombingDetCrop)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_BEACHCOMBING_DET_CROP", "auto");
    cfg.precision_prefs[model_id_index(ModelId::ChopTileSeg)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_CHOP_TILE_SEG", "auto");
    cfg.precision_prefs[model_id_index(ModelId::ChopViewgenSeg)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_CHOP_VIEWGEN_SEG", "auto");
    cfg.precision_prefs[model_id_index(ModelId::BackpackItem)] =
        read_env_str_or_default("PETIT_MODEL_PRECISION_BACKPACK_ITEM", "auto");
    // 纯 C++ 常驻内嵌 INT8 分类器不读取磁盘精度环境变量，固定为 int8。
    cfg.precision_prefs[model_id_index(ModelId::HudIconTiny)] = "int8";
    return cfg;
}

const char* model_id_to_string(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    return (idx < kActiveModelCount) ? kModelDescriptors[idx].name : "unknown";
}

const ModelDescriptor& model_descriptor(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    return kModelDescriptors[(idx < kActiveModelCount) ? idx : 0u];
}

std::optional<ModelId> parse_model_id(std::string_view name) noexcept {
    for (const auto& desc : kModelDescriptors) {
        if (name == desc.name) {
            return desc.id;
        }
    }
    return std::nullopt;
}

int default_intra_threads_for_model(ModelId id, int budget) noexcept {
    const int safe_budget = std::max(1, budget);
    switch (id) {
    case ModelId::ReticleCls:
    case ModelId::CoastalSeg:
    case ModelId::BeachSeg:
        // 实测 reticle_cls 与 320x192 轻分割模型（coastal_seg / beach_seg）2T 相对 4T 能耗降 ~20%、P95 降 32%，
        // 避免超过 2T 时的线程池唤醒与同步开销反超算子计算收益。
        return std::min(2, safe_budget);
    case ModelId::BackpackItem:
        // 实测 MobileNetV4-Conv-Small 96x96 在 4T 下延迟最优（NCNN FP16/ORT INT8 均 <1.4ms），封顶 4T 防高核过订阅。
        return std::min(4, safe_budget);
    case ModelId::HudIconTiny:
        // 32x32 纯 C++ SIMD 静态常驻分类器单线程 ~0.31ms，零线程池需求。
        return 1;
    default:
        return safe_budget;
    }
}

std::vector<ModelId> ModelRegistry::required_models_for_action(std::string_view action_name,
                                                               bool* out_dual_parallel) {
    if (out_dual_parallel != nullptr) *out_dual_parallel = false;
    if (action_name == "PetitAutoWoodcutting") {
        // chop_viewgen_seg 仅在 low_angle_backward 模式下按需懒加载，常规白线砍树仅预热主双模。
        return {ModelId::InlandSeg, ModelId::ChopTileSeg};
    }
    if (action_name == "PetitCoastalFishing") {
        if (out_dual_parallel != nullptr) *out_dual_parallel = true;
        return {ModelId::CoastalSeg, ModelId::FishDet, ModelId::ReticleCls, ModelId::BeachSeg};
    }
    if (action_name == "PetitCoastalPickup") {
        return {ModelId::CoastalSeg, ModelId::BeachSeg, ModelId::BeachcombingDet, ModelId::BeachcombingDetCrop};
    }
    if (action_name == "PetitFixedFishing") {
        // 定点钓鱼开局仅预热通用鱼影与浮标模型，海岸/沙滩/内陆分割按实际钓点水域真按需懒加载。
        return {ModelId::FishDet, ModelId::ReticleCls};
    }
    if (action_name == "PetitInlandLakeFishing" ||
        action_name == "PetitSixPondFishing" ||
        action_name == "PetitSixPondCalibrate") {
        return {ModelId::InlandSeg, ModelId::FishDet, ModelId::ReticleCls};
    }
    if (action_name == "PetitRiverFishing" || action_name == "PetitBazaarBridgeFishing") {
        // 河钓与街市桥钓仅在 white_line 转鱼塘时懒加载 InlandSeg，开局不无条件预载。
        return {ModelId::FishDet, ModelId::ReticleCls};
    }
    // PetitAutoReel / PetitExplorationAssist 不依赖任何 ONNX 模型；
    // PetitAutoRecovery / PetitAutoNavigate / PetitInspectUI 仅在实际命中海岸分支时按需懒加载。
    return {};
}

// ============================================================================
// ModelRegistry 时钟、生命周期卸载与按任务准备
// ============================================================================

double ModelRegistry::steady_now_s() noexcept {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void ModelRegistry::set_clock(ClockFn fn, void* ctx) noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clock_fn_ = fn;
        clock_ctx_ = ctx;
        if (fn != nullptr) {
            cfg_.auto_touch_on_inference = true;
        }
    }
    if (telemetry_observer_) {
        telemetry_observer_->set_clock(fn, ctx);
    }
}

double ModelRegistry::current_clock_s() const noexcept {
    ClockFn fn = nullptr;
    void* ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = clock_fn_;
        ctx = clock_ctx_;
    }
    return (fn != nullptr) ? fn(ctx) : steady_now_s();
}

double ModelRegistry::resolve_now_s(double caller_now_s) const noexcept {
    if (std::isfinite(caller_now_s) && caller_now_s >= 0.0) {
        return caller_now_s;
    }
    return current_clock_s();
}

void ModelRegistry::touch(ModelId id, double now_s) noexcept {
    const double eff_now = resolve_now_s(now_s);
    std::lock_guard<std::mutex> lock(mutex_);
    statuses_[model_id_index(id)].last_used_s = eff_now;
}

bool ModelRegistry::release(ModelId id) noexcept {
    // 静态常驻纯 C++ 内置模型（如 hud_icon_tiny）零 ORT 会话、零堆内存占用，禁止卸载。
    if (model_descriptor(id).resident_builtin) {
        return false;
    }
    const std::size_t idx = model_id_index(id);
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);
    const bool was_ready = is_model_ready_slot(id);
    reset_model_slot(id);
    {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        clear_slot_metadata_locked(id);
        if (was_ready) {
            ++statuses_[idx].evict_count;
        }
    }
    return was_ready;
}

std::size_t ModelRegistry::release_idle(double now_s, double idle_ttl_s) noexcept {
    const double eff_now = resolve_now_s(now_s);
    double ttl = idle_ttl_s;
    if (ttl < 0.0) {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        ttl = cfg_.idle_ttl_s;
    }
    if (ttl < 0.0) {
        return 0u;
    }
    std::size_t released = 0u;
    std::string evicted_names;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const ModelId id = static_cast<ModelId>(i);
        if (model_descriptor(id).resident_builtin) {
            continue;
        }
        std::lock_guard<std::mutex> slot_lock(load_mutexes_[i]);
        if (!is_model_ready_slot(id)) {
            continue;
        }
        bool should_evict = false;
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            should_evict = ((eff_now - statuses_[i].last_used_s) >= ttl);
        }
        if (should_evict) {
            reset_model_slot(id);
            {
                std::lock_guard<std::mutex> meta_lock(mutex_);
                clear_slot_metadata_locked(id);
                ++statuses_[i].evict_count;
            }
            if (!evicted_names.empty()) evicted_names += ", ";
            evicted_names += model_descriptor(id).name;
            ++released;
        }
    }
    if (released > 0u && common::is_log_enabled(common::LogLevel::Info)) {
        char ttl_buf[32];
        std::snprintf(ttl_buf, sizeof(ttl_buf), "%.0f", std::isfinite(ttl) ? ttl : 0.0);
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Info,
            "空闲卸载 " + std::to_string(released) + " 个模型 (ttl=" + std::string(ttl_buf) +
                "s): " + evicted_names);
    }
    return released;
}

std::size_t ModelRegistry::release_except(std::span<const ModelId> keep) noexcept {
    std::size_t released = 0u;
    std::string evicted_names;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const ModelId id = static_cast<ModelId>(i);
        if (model_descriptor(id).resident_builtin) {
            continue;
        }
        if (std::find(keep.begin(), keep.end(), id) != keep.end()) {
            continue;
        }
        std::lock_guard<std::mutex> slot_lock(load_mutexes_[i]);
        if (!is_model_ready_slot(id)) {
            continue;
        }
        reset_model_slot(id);
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            clear_slot_metadata_locked(id);
            ++statuses_[i].evict_count;
        }
        if (!evicted_names.empty()) evicted_names += ", ";
        evicted_names += model_descriptor(id).name;
        ++released;
    }
    if (released > 0u && common::is_debug_log_enabled()) {
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Debug,
            "切任务卸载 " + std::to_string(released) + " 个非必需模型: " + evicted_names);
    }
    return released;
}

void ModelRegistry::release_all() noexcept {
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        (void)release(static_cast<ModelId>(i));
    }
}

void ModelRegistry::prepare_for_action(std::string_view action_name,
                                       double now_s,
                                       std::vector<std::string>* diag_warnings) {
    if (!configured()) {
        return;
    }
    const auto prep_t0 = std::chrono::steady_clock::now();
    const double eff_now = resolve_now_s(now_s);
    const ModelRegistryConfig cfg_snap = config();
    bool dual_parallel = false;
    const std::vector<ModelId> needed = required_models_for_action(action_name, &dual_parallel);
    const std::size_t evicted = release_except(needed);
    std::size_t newly_loaded = 0u;
    std::size_t reused = 0u;
    std::size_t failed = 0u;
    for (ModelId id : needed) {
        if (id == ModelId::BeachSeg && slots_.coastal_seg != nullptr && slots_.coastal_seg->is_unified_5class()) {
            // 5 类合并海岸模型已同步输出深海/浅滩/沙滩/木码头，跳过冗余 beach_seg 冷加载并释放旧会话。
            (void)release(ModelId::BeachSeg);
            continue;
        }
        int threads = 0;
        if (dual_parallel && cfg_snap.inference.allow_parallel_dual_model() &&
            (id == ModelId::CoastalSeg || id == ModelId::FishDet)) {
            if (id == ModelId::CoastalSeg) {
                threads = std::min(2, cfg_snap.inference.parallel_seg_threads());
            } else {
                threads = cfg_snap.inference.parallel_fish_threads();
            }
        } else {
            // 轻模型（reticle_cls / coastal_seg / beach_seg）统一封顶 min(2, budget)，重模型沿用单模满预算。
            threads = default_intra_threads_for_model(id, cfg_snap.inference.single_model_threads());
        }
        const std::uint64_t before_loads = status(id).load_count;
        const auto res = ensure_loaded(id, eff_now, threads, diag_warnings);
        if (!res.ok()) {
            ++failed;
        } else if (status(id).load_count > before_loads) {
            ++newly_loaded;
        } else {
            ++reused;
        }
    }
    if ((evicted > 0u || newly_loaded > 0u || reused > 0u || failed > 0u) && common::is_debug_log_enabled()) {
        const double prep_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prep_t0).count();
        char ms_buf[32];
        std::snprintf(ms_buf, sizeof(ms_buf), "%.1f", (std::isfinite(prep_ms) && prep_ms > 0.0) ? prep_ms : 0.0);
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Debug,
            "模型按需准备 action=" + std::string(action_name) + " need=" + std::to_string(needed.size()) +
                " loaded=" + std::to_string(newly_loaded) + " reused=" + std::to_string(reused) +
                " evicted=" + std::to_string(evicted) + " failed=" + std::to_string(failed) +
                " elapsed=" + std::string(ms_buf) + "ms");
    }
}

bool ModelRegistry::is_loaded(ModelId id) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return statuses_[model_id_index(id)].ready || is_model_ready_slot(id);
}

std::size_t ModelRegistry::loaded_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0u;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        if (model_descriptor(id).resident_builtin) {
            continue;
        }
        if (statuses_[i].ready || is_model_ready_slot(id)) {
            ++count;
        }
    }
    return count;
}

std::size_t ModelRegistry::resident_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t count = 0u;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        if (!model_descriptor(id).resident_builtin) {
            continue;
        }
        if (statuses_[i].ready || is_model_ready_slot(id)) {
            ++count;
        }
    }
    return count;
}

ModelSlotStatus ModelRegistry::status(ModelId id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return statuses_[model_id_index(id)];
}

double ModelRegistry::last_used_s(ModelId id) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return statuses_[model_id_index(id)].last_used_s;
}

ReticleClassifierAI* ModelRegistry::get_reticle(double now_s) {
    return ensure_loaded(ModelId::ReticleCls, now_s).ok() ? slots_.reticle : nullptr;
}
CoastalSegmenterAI* ModelRegistry::get_coastal_seg(double now_s, int thread_override) {
    return ensure_loaded(ModelId::CoastalSeg, now_s, thread_override).ok() ? slots_.coastal_seg : nullptr;
}
FishDetectorOnnx* ModelRegistry::get_fish_det(double now_s, int thread_override) {
    return ensure_loaded(ModelId::FishDet, now_s, thread_override).ok() ? slots_.fish_det : nullptr;
}
InlandSegmenterAI* ModelRegistry::get_inland_seg(double now_s) {
    return ensure_loaded(ModelId::InlandSeg, now_s).ok() ? slots_.inland_seg : nullptr;
}
BeachSegmenterAI* ModelRegistry::get_beach_seg(double now_s) {
    return ensure_loaded(ModelId::BeachSeg, now_s).ok() ? slots_.beach_seg : nullptr;
}
BeachDetectorAI* ModelRegistry::get_beach_det(double now_s) {
    return ensure_loaded(ModelId::BeachcombingDet, now_s).ok() ? slots_.beach_det : nullptr;
}
BeachDetectorAI* ModelRegistry::get_beach_crop_det(double now_s) {
    return ensure_loaded(ModelId::BeachcombingDetCrop, now_s).ok() ? slots_.beach_crop_det : nullptr;
}
ChopTileSegmenterAI* ModelRegistry::get_chop_tile_seg(double now_s) {
    return ensure_loaded(ModelId::ChopTileSeg, now_s).ok() ? slots_.chop_tile_seg : nullptr;
}
ChopViewGenSegmenterAI* ModelRegistry::get_chop_viewgen_seg(double now_s) {
    return ensure_loaded(ModelId::ChopViewgenSeg, now_s).ok() ? slots_.chop_viewgen_seg : nullptr;
}
BackpackItemRecognizer* ModelRegistry::get_backpack_item(double now_s) {
    return ensure_loaded(ModelId::BackpackItem, now_s).ok() ? slots_.backpack_item : nullptr;
}

Result<void> load_ort_session_with_input_name(OrtSession& session,
                                              std::string& input_tensor_name,
                                              std::string_view default_input_name,
                                              const std::filesystem::path& model_path,
                                              int intra_threads,
                                              InferenceEp ep) {
    auto res = session.load_result(model_path, std::max(1, intra_threads), ep);
    if (!res.ok()) {
        return res;
    }
    input_tensor_name.assign(default_input_name.data(), default_input_name.size());
    if (const std::string detected = session.input_name(0); !detected.empty()) {
        input_tensor_name = detected;
    }
    return Result<void>::success();
}

bool load_single_model_from_resolver(ModelId id,
                                     const ModelRegistry::BoundModels& bound,
                                     const ResourceResolver& resolver,
                                     std::string_view precision_pref,
                                     int intra_threads,
                                     std::vector<std::string>* diag_warnings,
                                     std::string* resolved_filename_out,
                                     InferenceEp ep) {
    const int safe_threads = std::max(1, intra_threads);
    ModelRegistry reg(bound);
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(std::max(probe_real_cpu_cores(), safe_threads * 2), safe_threads);
    cfg.inference_ep = ep;
    cfg.precision_prefs[model_id_index(id)] = std::string(precision_pref);
    reg.configure(resolver, cfg);
    const std::size_t before_warn_count = (diag_warnings != nullptr) ? diag_warnings->size() : 0u;
    const auto res = reg.ensure_loaded(id, -1.0, safe_threads, diag_warnings);
    if (!res.ok()) {
        if (resolved_filename_out != nullptr) resolved_filename_out->clear();
        if (diag_warnings != nullptr && diag_warnings->size() == before_warn_count) {
            const auto& desc = model_descriptor(id);
            if (res.code == ErrorCode::ModelFileMissing) {
                diag_warnings->push_back(std::string(desc.name) + " 模型文件缺失，自动回退传统规则");
            } else {
                diag_warnings->push_back(std::string(desc.name) + " 加载失败: " + res.error);
            }
        }
        return false;
    }
    if (resolved_filename_out != nullptr) {
        *resolved_filename_out = reg.status(id).filename;
    }
    return true;
}

} // namespace petit::perception::onnx
