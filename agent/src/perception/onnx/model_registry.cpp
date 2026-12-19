#include "petit/perception/onnx/model_registry.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/model_probe.hpp"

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
}};

std::vector<std::string_view> make_fallback_dirs(const ModelDescriptor& desc) {
    std::vector<std::string_view> out;
    if (desc.fallback_dir != nullptr && desc.fallback_dir[0] != '\0') {
        out.emplace_back(desc.fallback_dir);
    }
    return out;
}

std::vector<float> make_deterministic_probe_input(const std::vector<int64_t>& shape) {
    if (shape.size() != 4u || shape[0] <= 0 || shape[1] <= 0 || shape[2] <= 0 || shape[3] <= 0) {
        return {};
    }
    const std::size_t n = static_cast<std::size_t>(shape[0]) * static_cast<std::size_t>(shape[1]) *
                          static_cast<std::size_t>(shape[2]) * static_cast<std::size_t>(shape[3]);
    if (n == 0u || n > 16u * 1024u * 1024u) {
        return {};
    }
    std::vector<float> buf(n);
    for (std::size_t i = 0; i < n; ++i) {
        buf[i] = static_cast<float>((i * 131u + 17u) % 256u) * (1.0f / 255.0f);
    }
    return buf;
}

const char* output_tensor_name_for_model(ModelId id) noexcept {
    switch (id) {
    case ModelId::FishDet:
    case ModelId::BeachcombingDet:
    case ModelId::BeachcombingDetCrop:
        return "output0";
    case ModelId::ReticleCls:
    case ModelId::CoastalSeg:
    case ModelId::InlandSeg:
    case ModelId::BeachSeg:
    case ModelId::ChopTileSeg:
    default:
        return "logits";
    }
}

const char* default_input_name_for_model(ModelId id) noexcept {
    switch (id) {
    case ModelId::ReticleCls:
    case ModelId::InlandSeg:
    case ModelId::ChopTileSeg:
        return "input";
    case ModelId::CoastalSeg:
    case ModelId::BeachSeg:
    case ModelId::FishDet:
    case ModelId::BeachcombingDet:
    case ModelId::BeachcombingDetCrop:
    default:
        return "images";
    }
}

template <ModelId Id>
void dispatch_session_outcome(void* ctx, bool ok, double elapsed_ms) {
    if (ctx != nullptr) {
        static_cast<ModelRegistry*>(ctx)->record_runtime_outcome(Id, ok, elapsed_ms);
    }
}

} // namespace

const char* model_id_to_string(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    return (idx < kActiveModelCount) ? kModelDescriptors[idx].name : "unknown";
}

const ModelDescriptor& model_descriptor(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    return kModelDescriptors[(idx < kActiveModelCount) ? idx : 0u];
}

struct ModelRegistry::OwnedModels {
    ReticleClassifierAI reticle;
    CoastalSegmenterAI coastal_seg;
    FishDetectorOnnx fish_det;
    InlandSegmenterAI inland_seg;
    BeachSegmenterAI beach_seg;
    BeachDetectorAI beach_det{BeachDetectorAI::kDefaultFullW, BeachDetectorAI::kDefaultFullH};
    BeachDetectorAI beach_crop_det{BeachDetectorAI::kDefaultCropInputW, BeachDetectorAI::kDefaultCropInputH};
    ChopTileSegmenterAI chop_tile_seg;
};

ModelRegistry::ModelRegistry() : owned_(std::make_unique<OwnedModels>()) {
    slots_.reticle = &owned_->reticle;
    slots_.coastal_seg = &owned_->coastal_seg;
    slots_.fish_det = &owned_->fish_det;
    slots_.inland_seg = &owned_->inland_seg;
    slots_.beach_seg = &owned_->beach_seg;
    slots_.beach_det = &owned_->beach_det;
    slots_.beach_crop_det = &owned_->beach_crop_det;
    slots_.chop_tile_seg = &owned_->chop_tile_seg;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        statuses_[i].id = static_cast<ModelId>(i);
        statuses_[i].model_id = kModelDescriptors[i].name;
    }
    bind_outcome_hooks();
}

ModelRegistry::ModelRegistry(BoundModels bound) : slots_(bound) {
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        statuses_[i].id = static_cast<ModelId>(i);
        statuses_[i].model_id = kModelDescriptors[i].name;
    }
    bind_outcome_hooks();
}

ModelRegistry::~ModelRegistry() {
    unbind_outcome_hooks();
    worker_.shutdown();
}

void ModelRegistry::bind_outcome_hooks() noexcept {
    if (slots_.reticle) slots_.reticle->set_outcome_hook(&dispatch_session_outcome<ModelId::ReticleCls>, this);
    if (slots_.coastal_seg) slots_.coastal_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::CoastalSeg>, this);
    if (slots_.fish_det) slots_.fish_det->set_outcome_hook(&dispatch_session_outcome<ModelId::FishDet>, this);
    if (slots_.inland_seg) slots_.inland_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::InlandSeg>, this);
    if (slots_.beach_seg) slots_.beach_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachSeg>, this);
    if (slots_.beach_det) slots_.beach_det->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachcombingDet>, this);
    if (slots_.beach_crop_det) {
        slots_.beach_crop_det->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachcombingDetCrop>, this);
    }
    if (slots_.chop_tile_seg) {
        slots_.chop_tile_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::ChopTileSeg>, this);
    }
}

void ModelRegistry::unbind_outcome_hooks() noexcept {
    if (slots_.reticle) slots_.reticle->set_outcome_hook(nullptr, nullptr);
    if (slots_.coastal_seg) slots_.coastal_seg->set_outcome_hook(nullptr, nullptr);
    if (slots_.fish_det) slots_.fish_det->set_outcome_hook(nullptr, nullptr);
    if (slots_.inland_seg) slots_.inland_seg->set_outcome_hook(nullptr, nullptr);
    if (slots_.beach_seg) slots_.beach_seg->set_outcome_hook(nullptr, nullptr);
    if (slots_.beach_det) slots_.beach_det->set_outcome_hook(nullptr, nullptr);
    if (slots_.beach_crop_det) slots_.beach_crop_det->set_outcome_hook(nullptr, nullptr);
    if (slots_.chop_tile_seg) slots_.chop_tile_seg->set_outcome_hook(nullptr, nullptr);
}

void ModelRegistry::configure(const ResourceResolver& resolver, const ModelRegistryConfig& cfg) {
    std::filesystem::path cache_path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resolver_ = resolver;
        cfg_ = cfg;
        cfg_.inference = InferenceConfig::from_cores(cfg.inference.real_cpu_cores, cfg.inference.configured_threads);
        configured_ = true;
        cache_path = cfg_.nnapi_cache_path;
        for (std::size_t i = 0; i < kActiveModelCount; ++i) {
            statuses_[i].id = static_cast<ModelId>(i);
            statuses_[i].model_id = kModelDescriptors[i].name;
            statuses_[i].requested = parse_model_precision(cfg_.precision_prefs[i]);
            statuses_[i].load_attempted = false;
            breakers_[i].configure(cfg_.nnapi_probe.circuit_failure_threshold,
                                   cfg_.nnapi_probe.circuit_slow_threshold,
                                   cfg_.nnapi_probe.circuit_slow_floor_ms);
            breakers_[i].reset();
        }
    }
    // 磁盘缓存加载严格置于 mutex_ 外，避免阻塞并发只读状态查询。
    if (!cache_path.empty()) {
        nnapi_cache_.set_cache_path(cache_path);
        (void)nnapi_cache_.load_from_disk();
    }
}

bool ModelRegistry::configured() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return configured_;
}

ModelRegistryConfig ModelRegistry::config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cfg_;
}

void ModelRegistry::reset_model_slot(ModelId id) noexcept {
    switch (id) {
    case ModelId::ReticleCls: if (slots_.reticle) slots_.reticle->reset(); break;
    case ModelId::CoastalSeg: if (slots_.coastal_seg) slots_.coastal_seg->reset(); break;
    case ModelId::FishDet: if (slots_.fish_det) slots_.fish_det->reset(); break;
    case ModelId::InlandSeg: if (slots_.inland_seg) slots_.inland_seg->reset(); break;
    case ModelId::BeachSeg: if (slots_.beach_seg) slots_.beach_seg->reset(); break;
    case ModelId::BeachcombingDet: if (slots_.beach_det) slots_.beach_det->reset(); break;
    case ModelId::BeachcombingDetCrop: if (slots_.beach_crop_det) slots_.beach_crop_det->reset(); break;
    case ModelId::ChopTileSeg: if (slots_.chop_tile_seg) slots_.chop_tile_seg->reset(); break;
    }
}

void ModelRegistry::clear_slot_metadata_locked(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    statuses_[idx].ready = false;
    statuses_[idx].intra_threads = 0;
    statuses_[idx].active_ep = ActiveExecutionProvider::Cpu;
    loaded_paths_[idx].clear();
    loaded_fingerprints_[idx].clear();
    breakers_[idx].reset();
}

bool ModelRegistry::is_model_ready_slot(ModelId id) const noexcept {
    switch (id) {
    case ModelId::ReticleCls: return slots_.reticle && slots_.reticle->ready();
    case ModelId::CoastalSeg: return slots_.coastal_seg && slots_.coastal_seg->ready();
    case ModelId::FishDet: return slots_.fish_det && slots_.fish_det->ready();
    case ModelId::InlandSeg: return slots_.inland_seg && slots_.inland_seg->ready();
    case ModelId::BeachSeg: return slots_.beach_seg && slots_.beach_seg->ready();
    case ModelId::BeachcombingDet: return slots_.beach_det && slots_.beach_det->ready();
    case ModelId::BeachcombingDetCrop: return slots_.beach_crop_det && slots_.beach_crop_det->ready();
    case ModelId::ChopTileSeg: return slots_.chop_tile_seg && slots_.chop_tile_seg->ready();
    }
    return false;
}

int ModelRegistry::model_threads_slot(ModelId id) const noexcept {
    switch (id) {
    case ModelId::ReticleCls: return slots_.reticle ? slots_.reticle->intra_threads() : 0;
    case ModelId::CoastalSeg: return slots_.coastal_seg ? slots_.coastal_seg->intra_threads() : 0;
    case ModelId::FishDet: return slots_.fish_det ? slots_.fish_det->intra_threads() : 0;
    case ModelId::InlandSeg: return slots_.inland_seg ? slots_.inland_seg->intra_threads() : 0;
    case ModelId::BeachSeg: return slots_.beach_seg ? slots_.beach_seg->intra_threads() : 0;
    case ModelId::BeachcombingDet: return slots_.beach_det ? slots_.beach_det->intra_threads() : 0;
    case ModelId::BeachcombingDetCrop: return slots_.beach_crop_det ? slots_.beach_crop_det->intra_threads() : 0;
    case ModelId::ChopTileSeg: return slots_.chop_tile_seg ? slots_.chop_tile_seg->intra_threads() : 0;
    }
    return 0;
}

bool ModelRegistry::load_model_path_unlocked(ModelId id,
                                             const std::filesystem::path& path,
                                             int threads,
                                             InferenceEp ep,
                                             std::string* err_out,
                                             ActiveExecutionProvider* actual_ep_out) {
    auto finish = [&](bool ok, ActiveExecutionProvider active) {
        if (actual_ep_out != nullptr) *actual_ep_out = active;
        return ok;
    };
    switch (id) {
    case ModelId::ReticleCls:
        if (!slots_.reticle) return false;
        return finish(slots_.reticle->load(path, threads, err_out, ep), slots_.reticle->active_ep());
    case ModelId::CoastalSeg:
        if (!slots_.coastal_seg) return false;
        return finish(slots_.coastal_seg->load(path, threads, err_out, ep), slots_.coastal_seg->active_ep());
    case ModelId::FishDet:
        if (!slots_.fish_det) return false;
        return finish(slots_.fish_det->load(path, threads, err_out, ep), slots_.fish_det->active_ep());
    case ModelId::InlandSeg:
        if (!slots_.inland_seg) return false;
        return finish(slots_.inland_seg->load(path, threads, err_out, ep), slots_.inland_seg->active_ep());
    case ModelId::BeachSeg:
        if (!slots_.beach_seg) return false;
        return finish(slots_.beach_seg->load(path, threads, err_out, ep), slots_.beach_seg->active_ep());
    case ModelId::BeachcombingDet:
        if (!slots_.beach_det) return false;
        return finish(slots_.beach_det->load(path, threads, err_out, ep), slots_.beach_det->active_ep());
    case ModelId::BeachcombingDetCrop:
        if (!slots_.beach_crop_det) return false;
        return finish(slots_.beach_crop_det->load(path, threads, err_out, ep), slots_.beach_crop_det->active_ep());
    case ModelId::ChopTileSeg:
        if (!slots_.chop_tile_seg) return false;
        return finish(slots_.chop_tile_seg->load(path, threads, err_out, ep), slots_.chop_tile_seg->active_ep());
    }
    return false;
}

Result<void> ModelRegistry::ensure_loaded(ModelId id,
                                          double now_s,
                                          int thread_override,
                                          std::vector<std::string>* diag_warnings,
                                          const ResourceResolver* resolver_override) {
    const std::size_t idx = model_id_index(id);
    const ModelDescriptor& desc = model_descriptor(id);

    // 仅持本模型加载锁，绝不持全局 mutex_ 执行 ORT 会话创建、NNAPI 双会话探针或写盘 I/O。
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);

    ModelRegistryConfig cfg_snap{};
    ResourceResolver resolver_copy{};
    const ResourceResolver* active_resolver = resolver_override;
    int target_threads = 1;
    {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        if (!configured_ && resolver_override == nullptr) {
            return Result<void>::failure(ErrorCode::EnvResourceMissing, "ModelRegistry not configured");
        }
        cfg_snap = cfg_;
        if (active_resolver == nullptr) {
            resolver_copy = resolver_;
            active_resolver = &resolver_copy;
        }
        const int budget = cfg_snap.inference.effective_budget();
        target_threads = (thread_override > 0) ? std::clamp(thread_override, 1, budget) : budget;
        if (is_model_ready_slot(id) && model_threads_slot(id) == target_threads) {
            statuses_[idx].last_used_s = now_s;
            return Result<void>::success();
        }
    }

    ModelSlotStatus st{};
    st.id = id;
    st.model_id = desc.name;
    const std::string& raw_pref = cfg_snap.precision_prefs[idx];
    st.requested = parse_model_precision(raw_pref);
    st.intra_threads = target_threads;
    st.load_attempted = true;
    st.last_used_s = now_s;

    const auto fb_dirs = make_fallback_dirs(desc);
    std::string_view effective_pref = raw_pref;
    if (desc.auto_budget_aware && st.requested == ModelPrecision::Auto) {
        if (target_threads <= 1) {
            const auto probe = resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, "int8");
            if (!probe.path.empty() && probe.resolved == ModelPrecision::Int8 && !probe.fell_back) {
                effective_pref = "int8";
            }
        } else {
            const auto probe = resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, "fp32");
            if (!probe.path.empty() && probe.resolved == ModelPrecision::Fp32 && !probe.fell_back) {
                effective_pref = "fp32";
            }
        }
    }

    const ResolvedModelVariant primary =
        resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, effective_pref);
    if (primary.path.empty()) {
        reset_model_slot(id);
        st.fell_back = primary.fell_back;
        st.fallback_reason = primary.fallback_reason;
        st.load_error = "model file missing";
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            clear_slot_metadata_locked(id);
            statuses_[idx] = st;
        }
        if (diag_warnings != nullptr && primary.fell_back) {
            diag_warnings->push_back(std::string(desc.name) + " 选定精度 " +
                                     model_precision_to_string(st.requested) +
                                     " 不可用(" + primary.fallback_reason + ")，且无可用默认模型");
        }
        ModelDiagnostics::instance().report_model_error(desc.name, ErrorCode::ModelFileMissing, st.load_error);
        return Result<void>::failure(ErrorCode::ModelFileMissing, st.load_error);
    }

    if (primary.fell_back && diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(desc.name) + " 选定精度 " +
                                 model_precision_to_string(st.requested) +
                                 " 不可用(" + primary.fallback_reason + ")，已回退 " + primary.filename);
    }

    // 决定最终执行后端（严格位于 mutex_ 外）：仅在请求 Auto/Nnapi 且运行时支持 NNAPI 时触发 NnapiProbeCache 自检门禁。
    auto choose_effective_ep = [&](const std::filesystem::path& model_path,
                                   std::string_view fname,
                                   std::string& out_fp,
                                   double& out_ref_ms) -> InferenceEp {
        out_fp.clear();
        out_ref_ms = 0.0;
        if (cfg_snap.inference_ep == InferenceEp::Cpu) return InferenceEp::Cpu;
        if (cfg_snap.inference_ep == InferenceEp::Xnnpack || cfg_snap.inference_ep == InferenceEp::Ncnn) {
            return InferenceEp::Xnnpack;
        }
        const auto& rt = OrtRuntime::instance();
        const bool want_nnapi = (cfg_snap.inference_ep == InferenceEp::Nnapi ||
                                 cfg_snap.inference_ep == InferenceEp::Auto);
        if (!want_nnapi || !rt.nnapi_available()) {
            if (cfg_snap.inference_ep == InferenceEp::Nnapi) {
                const auto emitter = ModelDiagnostics::instance().emitter_copy();
                ModelDiagnostics::emit_ep_fallback(emitter, desc.name, InferenceEp::Nnapi,
                                                   ActiveExecutionProvider::Xnnpack, "nnapi_unavailable");
            }
            return InferenceEp::Xnnpack;
        }

        const auto file_desc = inspect_onnx_model_descriptor(model_path);
        out_fp = NnapiProbeCache::make_fingerprint(fname, file_desc.size_bytes, rt.version_string());
        const auto emitter = ModelDiagnostics::instance().emitter_copy();

        // 若缓存未命中，对 XNNPACK 与 NNAPI 分别加载临时会话做确定性自检：
        // NNAPI 探针严禁静默回退（allow_ep_fallback=false + 强制校验 using_nnapi()），杜绝 XNNPACK 自比误存 enable_nnapi=true。
        auto probe_runner = [&](InferenceEp target_ep) -> ProbeBackendRunner {
            return [model_path, target_threads, target_ep, id]() -> Result<ProbeRunOutput> {
                OrtSession s;
                const bool allow_fallback = (target_ep != InferenceEp::Nnapi);
                auto lr = s.load_result(model_path, target_threads, target_ep, 0u, allow_fallback);
                if (!lr.ok()) {
                    return Result<ProbeRunOutput>::failure(lr.code, lr.error);
                }
                if (target_ep == InferenceEp::Nnapi && !s.using_nnapi()) {
                    return Result<ProbeRunOutput>::failure(ErrorCode::ModelEpFallback,
                                                           "nnapi fell back during probe");
                }
                const auto in_shape = s.input_shape(0);
                const std::vector<float> input = make_deterministic_probe_input(in_shape);
                if (input.empty()) {
                    return Result<ProbeRunOutput>::failure(ErrorCode::ModelShapeMismatch,
                                                           "dynamic or empty input shape");
                }
                std::string in_name = s.input_name(0);
                if (in_name.empty()) in_name = default_input_name_for_model(id);
                ProbeRunOutput out{};
                auto rr = s.run_float_into_result(in_name.c_str(), input.data(), in_shape,
                                                  output_tensor_name_for_model(id),
                                                  out.tensor, out.shape, &out.elapsed_ms);
                if (!rr.ok()) {
                    return Result<ProbeRunOutput>::failure(rr.code, rr.error);
                }
                return Result<ProbeRunOutput>::success(std::move(out));
            };
        };

        const NnapiProbeVerdict verdict = nnapi_cache_.probe_or_get(
            desc.name, out_fp,
            probe_runner(InferenceEp::Xnnpack),
            probe_runner(InferenceEp::Nnapi),
            cfg_snap.nnapi_probe, &emitter, desc.mask_num_classes);
        out_ref_ms = verdict.xnnpack_p50_ms;
        return verdict.enable_nnapi ? InferenceEp::Nnapi : InferenceEp::Xnnpack;
    };

    auto try_variant = [&](const ResolvedModelVariant& variant,
                           bool is_fallback_variant,
                           std::string& err_accum) -> bool {
        std::string fp;
        double ref_ms = 0.0;
        const InferenceEp eff_ep = choose_effective_ep(variant.path, variant.filename, fp, ref_ms);
        std::string load_err;
        ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Cpu;
        if (!load_model_path_unlocked(id, variant.path, target_threads, eff_ep, &load_err, &actual_ep)) {
            if (!err_accum.empty()) err_accum += "; ";
            err_accum += (is_fallback_variant ? ("fallback(" + variant.filename + "): ") : std::string{}) + load_err;
            return false;
        }
        st.resolved = variant.resolved;
        st.active_ep = actual_ep;
        st.filename = variant.filename;
        st.rel_path = variant.rel_path;
        st.ready = true;
        st.fell_back = is_fallback_variant || variant.fell_back;
        if (is_fallback_variant) {
            st.fallback_reason = "ort_load_failed";
            st.load_error = err_accum;
            if (diag_warnings != nullptr) {
                diag_warnings->push_back(std::string(desc.name) + " 变体 " + primary.filename +
                                         " 加载失败(" + err_accum + ")，已回退默认 " + variant.filename);
            }
            // 首选精度变体失败回退至备选精度时，同步受 5s 限流上报诊断，避免静默丢失损坏/拒载记录。
            ModelDiagnostics::instance().report_model_error(
                desc.name, ErrorCode::ModelLoadFailed,
                "primary variant " + primary.filename + " failed, fell back to " + variant.filename + ": " + err_accum);
        } else {
            st.fallback_reason = variant.fallback_reason;
        }
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            statuses_[idx] = st;
            loaded_paths_[idx] = variant.path;
            loaded_fingerprints_[idx] = std::move(fp);
            const double slow_limit = std::max(cfg_snap.nnapi_probe.circuit_slow_floor_ms,
                                               ref_ms * cfg_snap.nnapi_probe.circuit_slow_multiplier);
            breakers_[idx].configure(cfg_snap.nnapi_probe.circuit_failure_threshold,
                                     cfg_snap.nnapi_probe.circuit_slow_threshold,
                                     slow_limit);
            breakers_[idx].reset();
        }
        const auto emitter = ModelDiagnostics::instance().emitter_copy();
        ModelDiagnostics::emit_ep_summary(emitter, desc.name, cfg_snap.inference_ep, actual_ep,
                                          target_threads, variant.filename);
        return true;
    };

    std::string load_err;
    if (try_variant(primary, false, load_err)) {
        return Result<void>::success();
    }

    constexpr const char* kFallbackPrefs[] = {"fp32", "fp16", "int8"};
    for (const char* fb_pref : kFallbackPrefs) {
        const ResolvedModelVariant fb =
            resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, fb_pref);
        if (fb.path.empty() || fb.path == primary.path) {
            continue;
        }
        if (try_variant(fb, true, load_err)) {
            return Result<void>::success();
        }
    }

    reset_model_slot(id);
    st.resolved = primary.resolved;
    st.filename = primary.filename;
    st.rel_path = primary.rel_path;
    st.fell_back = primary.fell_back;
    st.fallback_reason = primary.fallback_reason;
    st.load_error = load_err;
    {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        clear_slot_metadata_locked(id);
        statuses_[idx] = st;
    }
    if (diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(desc.name) + " 模型加载失败(" + primary.filename + "): " + load_err);
    }
    ModelDiagnostics::instance().report_model_error(desc.name, ErrorCode::ModelLoadFailed, load_err);
    return Result<void>::failure(ErrorCode::ModelLoadFailed, load_err);
}

void ModelRegistry::touch(ModelId id, double now_s) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    statuses_[model_id_index(id)].last_used_s = now_s;
}

bool ModelRegistry::release(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);
    const bool was_ready = is_model_ready_slot(id);
    reset_model_slot(id);
    std::lock_guard<std::mutex> meta_lock(mutex_);
    clear_slot_metadata_locked(id);
    return was_ready;
}

std::size_t ModelRegistry::release_idle(double now_s, double idle_ttl_s) noexcept {
    double ttl = idle_ttl_s;
    if (ttl < 0.0) {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        ttl = cfg_.idle_ttl_s;
    }
    if (ttl < 0.0) {
        return 0u;
    }
    std::size_t released = 0u;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const ModelId id = static_cast<ModelId>(i);
        std::lock_guard<std::mutex> slot_lock(load_mutexes_[i]);
        if (!is_model_ready_slot(id)) {
            continue;
        }
        bool should_evict = false;
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            should_evict = ((now_s - statuses_[i].last_used_s) >= ttl);
        }
        if (should_evict) {
            reset_model_slot(id);
            std::lock_guard<std::mutex> meta_lock(mutex_);
            clear_slot_metadata_locked(id);
            ++released;
        }
    }
    return released;
}

std::size_t ModelRegistry::release_except(std::span<const ModelId> keep) noexcept {
    std::size_t released = 0u;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const ModelId id = static_cast<ModelId>(i);
        if (std::find(keep.begin(), keep.end(), id) != keep.end()) {
            continue;
        }
        std::lock_guard<std::mutex> slot_lock(load_mutexes_[i]);
        if (!is_model_ready_slot(id)) {
            continue;
        }
        reset_model_slot(id);
        std::lock_guard<std::mutex> meta_lock(mutex_);
        clear_slot_metadata_locked(id);
        ++released;
    }
    return released;
}

void ModelRegistry::release_all() noexcept {
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        (void)release(static_cast<ModelId>(i));
    }
}

std::vector<ModelId> ModelRegistry::required_models_for_action(std::string_view action_name,
                                                               bool* out_dual_parallel) {
    if (out_dual_parallel != nullptr) *out_dual_parallel = false;
    if (action_name == "PetitAutoWoodcutting") {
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

void ModelRegistry::prepare_for_action(std::string_view action_name,
                                       double now_s,
                                       std::vector<std::string>* diag_warnings) {
    if (!configured()) {
        return;
    }
    const ModelRegistryConfig cfg_snap = config();
    bool dual_parallel = false;
    const std::vector<ModelId> needed = required_models_for_action(action_name, &dual_parallel);
    release_except(needed);
    for (ModelId id : needed) {
        int threads = 0;
        if (dual_parallel && cfg_snap.inference.allow_parallel_dual_model()) {
            if (id == ModelId::CoastalSeg) threads = cfg_snap.inference.parallel_seg_threads();
            else if (id == ModelId::FishDet) threads = cfg_snap.inference.parallel_fish_threads();
        }
        (void)ensure_loaded(id, now_s, threads, diag_warnings);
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
        if (statuses_[i].ready || is_model_ready_slot(static_cast<ModelId>(i))) {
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

bool ModelRegistry::record_runtime_outcome(ModelId id, bool ok, double elapsed_ms) {
    const std::size_t idx = model_id_index(id);
    std::string trip_reason;
    int count = 0;
    std::string fp;
    std::filesystem::path reload_path;
    int reload_threads = 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (statuses_[idx].active_ep != ActiveExecutionProvider::Nnapi) {
            return false;
        }
        if (!breakers_[idx].record_outcome(ok, elapsed_ms, &trip_reason)) {
            return false;
        }
        count = (trip_reason == "consecutive_infer_errors")
                    ? breakers_[idx].consecutive_failures()
                    : breakers_[idx].consecutive_slow();
        fp = loaded_fingerprints_[idx];
        reload_path = loaded_paths_[idx];
        reload_threads = std::max(1, statuses_[idx].intra_threads);
    }

    // 写盘降级记录与重载 XNNPACK 严格在 mutex_ 之外（仅持本模型 load_mutexes_[idx]），持锁后二次校验防 TOCTOU。
    const ModelDescriptor& desc = model_descriptor(id);
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);
    {
        std::lock_guard<std::mutex> verify_lock(mutex_);
        if (statuses_[idx].active_ep != ActiveExecutionProvider::Nnapi ||
            loaded_paths_[idx] != reload_path || loaded_fingerprints_[idx] != fp) {
            return false;
        }
    }
    if (!fp.empty()) {
        nnapi_cache_.mark_circuit_demoted(desc.name, fp, trip_reason);
    }

    ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Xnnpack;
    std::string reload_err;
    bool reloaded = false;
    if (!reload_path.empty()) {
        reloaded = load_model_path_unlocked(id, reload_path, reload_threads,
                                            InferenceEp::Xnnpack, &reload_err, &actual_ep);
    } else {
        reload_err = "empty reload path for circuit-open fallback";
    }

    if (reloaded) {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        statuses_[idx].active_ep = actual_ep;
        statuses_[idx].ready = true;
        statuses_[idx].fell_back = true;
        statuses_[idx].fallback_reason = "circuit_open:" + trip_reason;
        statuses_[idx].load_error.clear();
    } else {
        // 切回 XNNPACK 失败时，立刻卸载已失效的 NNAPI 会话并显式上报诊断，严禁残留伪 Nnapi 状态。
        reset_model_slot(id);
        actual_ep = ActiveExecutionProvider::Cpu;
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            statuses_[idx].ready = false;
            statuses_[idx].active_ep = actual_ep;
            statuses_[idx].fell_back = true;
            statuses_[idx].fallback_reason = "circuit_open_reload_failed:" + trip_reason;
            statuses_[idx].load_error = reload_err;
        }
        ModelDiagnostics::instance().report_model_error(
            desc.name, ErrorCode::ModelLoadFailed,
            "circuit-open XNNPACK reload failed: " + reload_err);
    }

    const auto emitter = ModelDiagnostics::instance().emitter_copy();
    ModelDiagnostics::emit_ep_circuit_open(emitter, desc.name, actual_ep, trip_reason, count, elapsed_ms);
    return true;
}

void ModelRegistry::set_nnapi_runtime_state_for_tests(ModelId id,
                                                      const std::filesystem::path& reload_path,
                                                      std::string fingerprint,
                                                      int failure_threshold,
                                                      int slow_threshold,
                                                      double slow_limit_ms) {
    const std::size_t idx = model_id_index(id);
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);
    std::lock_guard<std::mutex> meta_lock(mutex_);
    statuses_[idx].active_ep = ActiveExecutionProvider::Nnapi;
    statuses_[idx].intra_threads = std::max(1, statuses_[idx].intra_threads);
    loaded_paths_[idx] = reload_path;
    loaded_fingerprints_[idx] = std::move(fingerprint);
    breakers_[idx].configure(failure_threshold, slow_threshold, slow_limit_ms);
    breakers_[idx].reset();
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

} // namespace petit::perception::onnx
