#include "petit/perception/onnx/model_registry.hpp"

#include <cstdlib>
#include <exception>
#include <utility>

namespace petit::perception::onnx {
namespace {

constexpr std::array<ModelDescriptor, kActiveModelCount> kModelDescriptors = {{
    {ModelId::ReticleCls, "reticle_cls", "coastal", "", "reticle_cls", false, 4},
    {ModelId::CoastalSeg, "coastal_seg", "coastal", "", "coastal_seg", false, 3},
    {ModelId::FishDet, "fish_det", "detect/fishing", "fishing", "fish_det", false, 0},
    {ModelId::InlandSeg, "inland_seg_v7", "inland", "", "inland_seg_v7", true, 4},
    {ModelId::BeachSeg, "beach_seg", "coastal", "beachcombing", "beach_seg", false, 4},
    {ModelId::BeachcombingDet, "beachcombing_det", "detect/beachcombing", "beachcombing", "beachcombing_det", false, 0},
    {ModelId::BeachcombingDetCrop, "beachcombing_det_crop", "detect/beachcombing", "beachcombing", "beachcombing_det_crop", false, 0},
    {ModelId::ChopTileSeg, "chop_tile_seg", "tree", "", "chop_tile_seg", true, 3},
    {ModelId::ChopViewgenSeg, "chop_viewgen_seg", "tree", "", "chop_viewgen_seg", true, 5},
}};

thread_local FramePerception* tls_active_frame_perception = nullptr;

std::string read_env_str_or_default(const char* key, const char* fallback) noexcept {
    const char* v = std::getenv(key);
    return (v != nullptr && v[0] != '\0') ? std::string(v) : std::string(fallback);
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
        has_task_ = false;
        lock.unlock();

        std::exception_ptr exc;
        if (fn) {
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
    bool dispatched = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!stop_) {
            ensure_started_locked();
            task_ = std::move(worker_fn);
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

ScopedFramePerception::ScopedFramePerception(FramePerception& fp) noexcept
    : prev_(tls_active_frame_perception) {
    tls_active_frame_perception = &fp;
}

ScopedFramePerception::~ScopedFramePerception() noexcept {
    tls_active_frame_perception = prev_;
}

FramePerception* ScopedFramePerception::current() noexcept {
    return tls_active_frame_perception;
}

std::optional<ImageView> ScopedFramePerception::try_get_resized_area(const ImageView& src,
                                                                     int dst_w,
                                                                     int dst_h) {
    FramePerception* fp = tls_active_frame_perception;
    if (fp == nullptr || !fp->has_frame() || src.empty()) {
        return std::nullopt;
    }
    const ImageView& bound = fp->frame();
    if (bound.data() != src.data() || bound.width() != src.width() || bound.height() != src.height() ||
        bound.stride() != src.stride() || bound.channels() != src.channels()) {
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
    if (const char* cache_env = std::getenv("PETIT_NNAPI_PROBE_CACHE");
        cache_env != nullptr && cache_env[0] != '\0') {
        cfg.nnapi_cache_path = std::filesystem::path(cache_env);
    }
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
        return {ModelId::CoastalSeg, ModelId::FishDet, ModelId::ReticleCls, ModelId::BeachSeg};
    }
    if (action_name == "PetitInlandLakeFishing" || action_name == "PetitRiverFishing" ||
        action_name == "PetitBazaarBridgeFishing") {
        return {ModelId::InlandSeg, ModelId::FishDet, ModelId::ReticleCls};
    }
    if (action_name == "PetitAutoReel") {
        return {ModelId::ReticleCls};
    }
    if (action_name == "PetitExplorationAssist" || action_name == "PetitAutoRecovery" ||
        action_name == "PetitInspectUI") {
        return {ModelId::CoastalSeg, ModelId::BeachSeg};
    }
    return {};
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
    const auto res = reg.ensure_loaded(id, 0.0, safe_threads, diag_warnings);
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
