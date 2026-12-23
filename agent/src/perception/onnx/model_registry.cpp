#include "petit/perception/onnx/model_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_probe.hpp"

namespace petit::perception::onnx {
namespace {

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
    case ModelId::ChopViewgenSeg:
    default:
        return "logits";
    }
}

const char* default_input_name_for_model(ModelId id) noexcept {
    switch (id) {
    case ModelId::ReticleCls:
    case ModelId::InlandSeg:
    case ModelId::ChopTileSeg:
    case ModelId::ChopViewgenSeg:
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

const char* upper_ep_tag(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Nnapi: return "NNAPI";
    case ActiveExecutionProvider::Xnnpack: return "XNNPACK";
    case ActiveExecutionProvider::Cpu:
    default: return "CPU";
    }
}

std::string format_ms_1(double ms) {
    char buf[32];
    const double safe = (std::isfinite(ms) && ms > 0.0) ? ms : 0.0;
    std::snprintf(buf, sizeof(buf), "%.1f", safe);
    return std::string(buf);
}

} // namespace

struct ModelRegistry::OwnedModels {
    ReticleClassifierAI reticle;
    CoastalSegmenterAI coastal_seg;
    FishDetectorOnnx fish_det;
    InlandSegmenterAI inland_seg;
    BeachSegmenterAI beach_seg;
    BeachDetectorAI beach_det{BeachDetectorAI::kDefaultFullW, BeachDetectorAI::kDefaultFullH};
    BeachDetectorAI beach_crop_det{BeachDetectorAI::kDefaultCropInputW, BeachDetectorAI::kDefaultCropInputH};
    ChopTileSegmenterAI chop_tile_seg;
    ChopViewGenSegmenterAI chop_viewgen_seg;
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
    slots_.chop_viewgen_seg = &owned_->chop_viewgen_seg;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        statuses_[i].id = id;
        statuses_[i].model_id = model_descriptor(id).name;
    }
    bind_outcome_hooks();
}

ModelRegistry::ModelRegistry(BoundModels bound) : slots_(bound) {
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        statuses_[i].id = id;
        statuses_[i].model_id = model_descriptor(id).name;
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
    if (slots_.chop_viewgen_seg) {
        slots_.chop_viewgen_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::ChopViewgenSeg>, this);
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
    if (slots_.chop_viewgen_seg) slots_.chop_viewgen_seg->set_outcome_hook(nullptr, nullptr);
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
            const auto id = static_cast<ModelId>(i);
            statuses_[i].id = id;
            statuses_[i].model_id = model_descriptor(id).name;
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

void ModelRegistry::set_precision_pref(ModelId id, std::string_view precision_pref) {
    const std::size_t idx = model_id_index(id);
    std::lock_guard<std::mutex> lock(mutex_);
    cfg_.precision_prefs[idx] = std::string(precision_pref);
    if (!statuses_[idx].ready) {
        statuses_[idx].requested = parse_model_precision(cfg_.precision_prefs[idx]);
        statuses_[idx].load_attempted = false;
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
    case ModelId::ChopViewgenSeg: if (slots_.chop_viewgen_seg) slots_.chop_viewgen_seg->reset(); break;
    }
}

void ModelRegistry::clear_slot_metadata_locked(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    statuses_[idx].ready = false;
    statuses_[idx].intra_threads = 0;
    statuses_[idx].active_ep = ActiveExecutionProvider::Cpu;
    // 卸载释放后复位 load_attempted，允许后续按需任务重新加载；失败场景会紧随其后覆写为 true。
    statuses_[idx].load_attempted = false;
    statuses_[idx].load_error.clear();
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
    case ModelId::ChopViewgenSeg: return slots_.chop_viewgen_seg && slots_.chop_viewgen_seg->ready();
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
    case ModelId::ChopViewgenSeg: return slots_.chop_viewgen_seg ? slots_.chop_viewgen_seg->intra_threads() : 0;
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
    case ModelId::ChopViewgenSeg:
        if (!slots_.chop_viewgen_seg) return false;
        return finish(slots_.chop_viewgen_seg->load(path, threads, err_out, ep), slots_.chop_viewgen_seg->active_ep());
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
    const double effective_now_s = resolve_now_s(now_s);

    ModelRegistryConfig cfg_snap{};
    ResourceResolver resolver_copy{};
    const ResourceResolver* active_resolver = resolver_override;
    int target_threads = 1;
    std::uint64_t prev_load_count = 0;
    std::uint64_t prev_reuse_count = 0;
    std::uint64_t prev_evict_count = 0;
    {
        std::unique_lock<std::mutex> meta_lock(mutex_);
        if (!configured_ && resolver_override == nullptr) {
            return Result<void>::failure(ErrorCode::EnvResourceMissing, "ModelRegistry not configured");
        }
        cfg_snap = cfg_;
        if (active_resolver == nullptr) {
            resolver_copy = resolver_;
            active_resolver = &resolver_copy;
        }
        const int budget = cfg_snap.inference.effective_budget();
        const int default_threads = (id == ModelId::ReticleCls) ? std::min(2, budget) : budget;
        target_threads = (thread_override > 0) ? std::clamp(thread_override, 1, budget) : default_threads;
        const ModelPrecision desired_prec = parse_model_precision(cfg_snap.precision_prefs[idx]);
        if (is_model_ready_slot(id) &&
            model_threads_slot(id) == target_threads &&
            statuses_[idx].requested == desired_prec) {
            statuses_[idx].last_used_s = effective_now_s;
            ++statuses_[idx].reuse_count;
            const ActiveExecutionProvider reused_ep = statuses_[idx].active_ep;
            const std::string reused_file = statuses_[idx].filename;
            const std::uint64_t reuse_n = statuses_[idx].reuse_count;
            meta_lock.unlock();
            if (common::is_debug_log_enabled()) {
                const std::string msg =
                    "模型复用命中: " + std::string(desc.name) + " (" + reused_file + ") ep=" +
                    active_ep_to_string(reused_ep) + " threads=" + std::to_string(target_threads) +
                    " reuse=" + std::to_string(reuse_n);
                ModelDiagnostics::instance().emit_log(common::LogLevel::Debug, msg);
            }
            return Result<void>::success();
        }
        prev_load_count = statuses_[idx].load_count;
        prev_reuse_count = statuses_[idx].reuse_count;
        prev_evict_count = statuses_[idx].evict_count;
    }

    const auto load_t0 = std::chrono::steady_clock::now();
    const std::string load_tag = common::normalize_op_tag(std::string("load_") + desc.name, "model_load");
    common::ScopedOpSpan load_span(common::OpCategory::ModelLoad, load_tag);

    ModelSlotStatus st{};
    st.id = id;
    st.model_id = desc.name;
    const std::string& raw_pref = cfg_snap.precision_prefs[idx];
    st.requested = parse_model_precision(raw_pref);
    st.intra_threads = target_threads;
    st.load_attempted = true;
    st.last_used_s = effective_now_s;
    st.load_count = prev_load_count;
    st.reuse_count = prev_reuse_count;
    st.evict_count = prev_evict_count;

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
        load_span.mark_error();
        const double fail_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();
        st.fell_back = primary.fell_back;
        st.fallback_reason = primary.fallback_reason;
        st.load_error = "model file missing";
        st.last_load_ms = fail_ms;
        st.last_probe_ms = 0.0;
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
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "模型加载缺失: " + std::string(desc.name) + " load=" + format_ms_1(fail_ms) + "ms");
        return Result<void>::failure(ErrorCode::ModelFileMissing, st.load_error);
    }

    if (primary.fell_back && diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(desc.name) + " 选定精度 " +
                                 model_precision_to_string(st.requested) +
                                 " 不可用(" + primary.fallback_reason + ")，已回退 " + primary.filename);
    }

    // 决定最终执行后端（严格位于 mutex_ 外）：仅显式请求 InferenceEp::Nnapi 时进入缓存前置决策与探针门禁；
    // Auto / Xnnpack / Cpu / Ncnn 一律跳过 rt.nnapi_available()，杜绝默认路径触碰 libneuralnetworks.so。
    auto choose_effective_ep = [&](const std::filesystem::path& model_path,
                                   std::string_view fname,
                                   double& out_probe_ms) -> NnapiEpResolution {
        out_probe_ms = 0.0;
        const auto& rt = OrtRuntime::instance();
        return resolve_nnapi_ep_with_cache(
            cfg_snap.inference_ep,
            desc.name,
            nnapi_cache_,
            [&]() {
                const auto file_desc = inspect_onnx_model_descriptor(model_path);
                return NnapiProbeCache::make_fingerprint(fname, file_desc.size_bytes, rt.version_string());
            },
            [&]() { return rt.nnapi_available(); },
            [&](std::string_view fp) -> NnapiProbeVerdict {
                const auto emitter = ModelDiagnostics::instance().emitter_copy();
                // 缓存未命中时对基线与 NNAPI 各仅建 1 个临时会话并复用跑完 warmup + iters：
                // - NNAPI 探针严禁静默回退（allow_ep_fallback=false + 强检 using_nnapi()）；
                // - 基线会话记录真实 active_ep（CPU 或 XNNPACK），跑完即释放再建 NNAPI，防双会话峰值内存并存。
                const int probe_total_runs =
                    std::max(0, cfg_snap.nnapi_probe.probe_warmup) + std::max(1, cfg_snap.nnapi_probe.probe_iters);
                struct ProbeSessionBundle {
                    OrtSession session;
                    std::vector<int64_t> in_shape;
                    std::vector<float> input;
                    std::string in_name;
                };
                auto probe_runner = [&](InferenceEp target_ep) -> ProbeBackendRunner {
                    return make_reused_probe_runner<ProbeSessionBundle>(
                        probe_total_runs,
                        [model_path, target_threads, target_ep, id](ProbeSessionBundle& b) -> Result<void> {
                            auto lr = b.session.load_result(
                                model_path, target_threads, target_ep, 0u, target_ep != InferenceEp::Nnapi);
                            if (!lr.ok()) return lr;
                            if (target_ep == InferenceEp::Nnapi && !b.session.using_nnapi()) {
                                return Result<void>::failure(ErrorCode::ModelEpFallback, "nnapi fell back during probe");
                            }
                            b.in_shape = b.session.input_shape(0);
                            b.input = make_deterministic_probe_input(b.in_shape);
                            if (b.input.empty()) {
                                return Result<void>::failure(ErrorCode::ModelShapeMismatch, "dynamic or empty input shape");
                            }
                            b.in_name = b.session.input_name(0);
                            if (b.in_name.empty()) b.in_name = default_input_name_for_model(id);
                            return Result<void>::success();
                        },
                        [id](ProbeSessionBundle& b) -> Result<ProbeRunOutput> {
                            ProbeRunOutput out{};
                            out.active_ep = b.session.active_ep();
                            auto rr = b.session.run_float_into_result(
                                b.in_name.c_str(), b.input.data(), b.in_shape,
                                output_tensor_name_for_model(id), out.tensor, out.shape, &out.elapsed_ms);
                            return rr.ok() ? Result<ProbeRunOutput>::success(std::move(out))
                                           : Result<ProbeRunOutput>::failure(rr.code, rr.error);
                        },
                        [](ProbeSessionBundle& b) noexcept {
                            b.session.reset(); b.input.clear(); b.in_shape.clear(); b.in_name.clear();
                        });
                };

                const std::string probe_tag = common::normalize_op_tag(std::string("probe_") + desc.name, "model_probe");
                const auto probe_t0 = std::chrono::steady_clock::now();
                NnapiProbeVerdict verdict{};
                {
                    common::ScopedOpSpan probe_span(common::OpCategory::ModelLoad, probe_tag);
                    verdict = nnapi_cache_.probe_or_get(
                        desc.name, fp,
                        probe_runner(InferenceEp::Xnnpack),
                        probe_runner(InferenceEp::Nnapi),
                        cfg_snap.nnapi_probe, &emitter, desc.mask_num_classes);
                    probe_span.set_inference_meta(
                        verdict.enable_nnapi ? "NNAPI" : upper_ep_tag(verdict.baseline_ep), /*cold=*/true);
                }
                out_probe_ms =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - probe_t0).count();
                return verdict;
            });
    };

    double total_probe_ms = 0.0;
    auto try_variant = [&](const ResolvedModelVariant& variant,
                           bool is_fallback_variant,
                           std::string& err_accum) -> bool {
        double probe_ms = 0.0;
        NnapiEpResolution ep_res = choose_effective_ep(variant.path, variant.filename, probe_ms);
        total_probe_ms += probe_ms;
        std::string load_err;
        ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Cpu;
        const auto session_t0 = std::chrono::steady_clock::now();
        if (!load_model_path_unlocked(id, variant.path, target_threads, ep_res.effective_ep, &load_err, &actual_ep)) {
            if (ep_res.emit_unavailable_fallback && !is_fallback_variant) {
                const auto emitter = ModelDiagnostics::instance().emitter_copy();
                ModelDiagnostics::emit_ep_fallback(emitter, desc.name, InferenceEp::Nnapi,
                                                   ActiveExecutionProvider::Cpu, "nnapi_unavailable");
            }
            if (!err_accum.empty()) err_accum += "; ";
            err_accum += (is_fallback_variant ? ("fallback(" + variant.filename + "): ") : std::string{}) + load_err;
            return false;
        }
        const double session_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - session_t0).count();
        const double total_load_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();
        st.resolved = variant.resolved;
        st.active_ep = actual_ep;
        st.filename = variant.filename;
        st.rel_path = variant.rel_path;
        st.ready = true;
        st.fell_back = is_fallback_variant || variant.fell_back;
        st.last_load_ms = total_load_ms;
        st.last_probe_ms = total_probe_ms;
        st.load_count = prev_load_count + 1u;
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
            loaded_fingerprints_[idx] = std::move(ep_res.fingerprint);
            const double slow_limit = std::max(cfg_snap.nnapi_probe.circuit_slow_floor_ms,
                                               ep_res.baseline_p50_ms * cfg_snap.nnapi_probe.circuit_slow_multiplier);
            breakers_[idx].configure(cfg_snap.nnapi_probe.circuit_failure_threshold,
                                     cfg_snap.nnapi_probe.circuit_slow_threshold,
                                     slow_limit);
            breakers_[idx].reset();
        }
        load_span.set_inference_meta(upper_ep_tag(actual_ep), /*cold=*/true);
        ModelLoadTelemetry telem{};
        telem.load_ms = total_load_ms;
        telem.session_ms = session_ms;
        telem.probe_ms = total_probe_ms;
        telem.reused = false;
        telem.nnapi_probe_hit_cache = ep_res.probe_hit_cache;
        const auto emitter = ModelDiagnostics::instance().emitter_copy();
        if (ep_res.emit_unavailable_fallback) {
            ModelDiagnostics::emit_ep_fallback(emitter, desc.name, InferenceEp::Nnapi,
                                               actual_ep, "nnapi_unavailable");
        }
        ModelDiagnostics::emit_ep_summary(emitter, desc.name, cfg_snap.inference_ep, actual_ep,
                                          target_threads, variant.filename, &telem);
        const common::LogLevel log_lvl = st.fell_back ? common::LogLevel::Warn : common::LogLevel::Info;
        if (common::is_log_enabled(log_lvl)) {
            std::string log_msg = "模型加载完成: " + std::string(desc.name) + " (" + variant.filename + ") prec=" +
                                  model_precision_to_string(variant.resolved) + " ep=" +
                                  active_ep_to_string(actual_ep) + " threads=" + std::to_string(target_threads) +
                                  " load=" + format_ms_1(total_load_ms) + "ms session=" + format_ms_1(session_ms) + "ms";
            if (total_probe_ms > 0.0) {
                log_msg += " probe=" + format_ms_1(total_probe_ms) + "ms";
            }
            if (st.fell_back && !st.fallback_reason.empty()) {
                log_msg += " fallback=" + st.fallback_reason;
            }
            ModelDiagnostics::emit_log_with_emitter(emitter, log_lvl, log_msg);
        }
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
    load_span.mark_error();
    const double fail_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();
    st.resolved = primary.resolved;
    st.filename = primary.filename;
    st.rel_path = primary.rel_path;
    st.fell_back = primary.fell_back;
    st.fallback_reason = primary.fallback_reason;
    st.load_error = load_err;
    st.last_load_ms = fail_ms;
    st.last_probe_ms = total_probe_ms;
    {
        std::lock_guard<std::mutex> meta_lock(mutex_);
        clear_slot_metadata_locked(id);
        statuses_[idx] = st;
    }
    if (diag_warnings != nullptr) {
        diag_warnings->push_back(std::string(desc.name) + " 模型加载失败(" + primary.filename + "): " + load_err);
    }
    ModelDiagnostics::instance().report_model_error(desc.name, ErrorCode::ModelLoadFailed, load_err);
    ModelDiagnostics::instance().emit_log(
        common::LogLevel::Warn,
        "模型加载失败: " + std::string(desc.name) + " (" + primary.filename + ") load=" + format_ms_1(fail_ms) +
            "ms err=" + load_err);
    return Result<void>::failure(ErrorCode::ModelLoadFailed, load_err);
}

bool ModelRegistry::record_runtime_outcome(ModelId id, bool ok, double elapsed_ms) {
    const std::size_t idx = model_id_index(id);
    std::string trip_reason;
    int count = 0;
    std::string fp;
    std::filesystem::path reload_path;
    int reload_threads = 1;
    // 先短持 mutex_ 拷贝时钟回调并在锁外求值，严禁持锁调用外部回调防重入死锁。
    bool need_touch = false;
    ClockFn clk_fn = nullptr;
    void* clk_ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        need_touch = (cfg_.auto_touch_on_inference || clock_fn_ != nullptr);
        clk_fn = clock_fn_;
        clk_ctx = clock_ctx_;
    }
    const double touched_now_s = need_touch ? ((clk_fn != nullptr) ? clk_fn(clk_ctx) : steady_now_s()) : 0.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // 全后端推理自动刷新 last_used_s，防止长任务运行超过 idle_ttl_s 后被 release_idle 误卸载。
        if (need_touch) {
            statuses_[idx].last_used_s = touched_now_s;
        }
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

    const std::string reload_tag = common::normalize_op_tag(std::string("reload_") + desc.name, "model_reload");
    const auto reload_t0 = std::chrono::steady_clock::now();
    common::ScopedOpSpan reload_span(common::OpCategory::ModelLoad, reload_tag);

    ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Xnnpack;
    std::string reload_err;
    bool reloaded = false;
    if (!reload_path.empty()) {
        reloaded = load_model_path_unlocked(id, reload_path, reload_threads,
                                            InferenceEp::Xnnpack, &reload_err, &actual_ep);
    } else {
        reload_err = "empty reload path for circuit-open fallback";
    }
    const double reload_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - reload_t0).count();

    if (reloaded) {
        reload_span.set_inference_meta(upper_ep_tag(actual_ep), /*cold=*/true);
        std::lock_guard<std::mutex> meta_lock(mutex_);
        statuses_[idx].active_ep = actual_ep;
        statuses_[idx].ready = true;
        statuses_[idx].fell_back = true;
        statuses_[idx].fallback_reason = "circuit_open:" + trip_reason;
        statuses_[idx].load_error.clear();
        statuses_[idx].last_load_ms = reload_ms;
        ++statuses_[idx].load_count;
    } else {
        // 切回 XNNPACK 失败时，立刻卸载已失效的 NNAPI 会话并显式上报诊断，严禁残留伪 Nnapi 状态。
        reload_span.mark_error();
        reset_model_slot(id);
        actual_ep = ActiveExecutionProvider::Cpu;
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            statuses_[idx].ready = false;
            statuses_[idx].active_ep = actual_ep;
            statuses_[idx].fell_back = true;
            statuses_[idx].fallback_reason = "circuit_open_reload_failed:" + trip_reason;
            statuses_[idx].load_error = reload_err;
            statuses_[idx].last_load_ms = reload_ms;
        }
        ModelDiagnostics::instance().report_model_error(
            desc.name, ErrorCode::ModelLoadFailed,
            "circuit-open XNNPACK reload failed: " + reload_err);
    }

    const auto emitter = ModelDiagnostics::instance().emitter_copy();
    ModelDiagnostics::emit_ep_circuit_open(emitter, desc.name, actual_ep, trip_reason, count, elapsed_ms);
    ModelDiagnostics::emit_log_with_emitter(
        emitter, common::LogLevel::Warn,
        "NNAPI 熔断切回 " + std::string(active_ep_to_string(actual_ep)) + ": model=" + std::string(desc.name) +
            " reason=" + trip_reason + " count=" + std::to_string(count) +
            " last=" + format_ms_1(elapsed_ms) + "ms reload=" + format_ms_1(reload_ms) + "ms" +
            (reloaded ? std::string{} : (" err=" + reload_err)));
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

} // namespace petit::perception::onnx
