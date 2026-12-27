#include "petit/perception/onnx/model_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/mobile_exp_models.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

namespace petit::perception::onnx {
namespace {

std::vector<std::string_view> make_fallback_dirs(const ModelDescriptor& desc) {
    std::vector<std::string_view> out;
    if (desc.fallback_dir != nullptr && desc.fallback_dir[0] != '\0') {
        out.emplace_back(desc.fallback_dir);
    }
    return out;
}

template <ModelId Id>
void dispatch_session_outcome(void* ctx, bool ok, double elapsed_ms) {
    if (ctx != nullptr) {
        static_cast<ModelRegistry*>(ctx)->record_runtime_outcome(Id, ok, elapsed_ms);
    }
}

const char* upper_ep_tag(ActiveExecutionProvider ep) noexcept {
    return active_ep_to_upper_string(ep);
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
    BackpackItemRecognizer backpack_item;
};

ModelRegistry::ModelRegistry()
    : owned_(std::make_unique<OwnedModels>()),
      telemetry_observer_(std::make_unique<VisionTelemetryObserver>()) {
    slots_.reticle = &owned_->reticle;
    slots_.coastal_seg = &owned_->coastal_seg;
    slots_.fish_det = &owned_->fish_det;
    slots_.inland_seg = &owned_->inland_seg;
    slots_.beach_seg = &owned_->beach_seg;
    slots_.beach_det = &owned_->beach_det;
    slots_.beach_crop_det = &owned_->beach_crop_det;
    slots_.chop_tile_seg = &owned_->chop_tile_seg;
    slots_.chop_viewgen_seg = &owned_->chop_viewgen_seg;
    slots_.backpack_item = &owned_->backpack_item;
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        statuses_[i].id = id;
        statuses_[i].model_id = model_descriptor(id).name;
    }
    init_resident_slots_locked();
    bind_outcome_hooks();
}

ModelRegistry::ModelRegistry(BoundModels bound)
    : slots_(bound),
      telemetry_observer_(std::make_unique<VisionTelemetryObserver>()) {
    for (std::size_t i = 0; i < kActiveModelCount; ++i) {
        const auto id = static_cast<ModelId>(i);
        statuses_[i].id = id;
        statuses_[i].model_id = model_descriptor(id).name;
    }
    init_resident_slots_locked();
    bind_outcome_hooks();
}

ModelRegistry::~ModelRegistry() {
    // 先等待常驻工作线程安全退出，再解绑各模型槽位回调与观测器指针，从结构上杜绝并发析构竞态。
    worker_.shutdown();
    unbind_outcome_hooks();
}

void ModelRegistry::bind_outcome_hooks() noexcept {
    VisionTelemetryObserver* obs = telemetry_observer_.get();
    if (slots_.reticle) {
        slots_.reticle->set_outcome_hook(&dispatch_session_outcome<ModelId::ReticleCls>, this);
        slots_.reticle->set_telemetry_observer(obs);
    }
    if (slots_.coastal_seg) {
        slots_.coastal_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::CoastalSeg>, this);
        slots_.coastal_seg->set_telemetry_observer(obs);
    }
    if (slots_.fish_det) {
        slots_.fish_det->set_outcome_hook(&dispatch_session_outcome<ModelId::FishDet>, this);
        slots_.fish_det->set_telemetry_observer(obs);
    }
    if (slots_.inland_seg) {
        slots_.inland_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::InlandSeg>, this);
        slots_.inland_seg->set_telemetry_observer(obs);
    }
    if (slots_.beach_seg) {
        slots_.beach_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachSeg>, this);
        slots_.beach_seg->set_telemetry_observer(obs);
    }
    if (slots_.beach_det) {
        slots_.beach_det->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachcombingDet>, this);
        slots_.beach_det->set_telemetry_observer(obs, ModelId::BeachcombingDet);
    }
    if (slots_.beach_crop_det) {
        slots_.beach_crop_det->set_outcome_hook(&dispatch_session_outcome<ModelId::BeachcombingDetCrop>, this);
        slots_.beach_crop_det->set_telemetry_observer(obs, ModelId::BeachcombingDetCrop);
    }
    if (slots_.chop_tile_seg) {
        slots_.chop_tile_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::ChopTileSeg>, this);
        slots_.chop_tile_seg->set_telemetry_observer(obs);
    }
    if (slots_.chop_viewgen_seg) {
        slots_.chop_viewgen_seg->set_outcome_hook(&dispatch_session_outcome<ModelId::ChopViewgenSeg>, this);
        slots_.chop_viewgen_seg->set_telemetry_observer(obs);
    }
    if (slots_.backpack_item) {
        slots_.backpack_item->set_outcome_hook(&dispatch_session_outcome<ModelId::BackpackItem>, this);
        slots_.backpack_item->set_telemetry_observer(obs);
    }
}

void ModelRegistry::unbind_outcome_hooks() noexcept {
    if (slots_.reticle) {
        slots_.reticle->set_outcome_hook(nullptr, nullptr);
        slots_.reticle->set_telemetry_observer(nullptr);
    }
    if (slots_.coastal_seg) {
        slots_.coastal_seg->set_outcome_hook(nullptr, nullptr);
        slots_.coastal_seg->set_telemetry_observer(nullptr);
    }
    if (slots_.fish_det) {
        slots_.fish_det->set_outcome_hook(nullptr, nullptr);
        slots_.fish_det->set_telemetry_observer(nullptr);
    }
    if (slots_.inland_seg) {
        slots_.inland_seg->set_outcome_hook(nullptr, nullptr);
        slots_.inland_seg->set_telemetry_observer(nullptr);
    }
    if (slots_.beach_seg) {
        slots_.beach_seg->set_outcome_hook(nullptr, nullptr);
        slots_.beach_seg->set_telemetry_observer(nullptr);
    }
    if (slots_.beach_det) {
        slots_.beach_det->set_outcome_hook(nullptr, nullptr);
        slots_.beach_det->set_telemetry_observer(nullptr, ModelId::BeachcombingDet);
    }
    if (slots_.beach_crop_det) {
        slots_.beach_crop_det->set_outcome_hook(nullptr, nullptr);
        slots_.beach_crop_det->set_telemetry_observer(nullptr, ModelId::BeachcombingDetCrop);
    }
    if (slots_.chop_tile_seg) {
        slots_.chop_tile_seg->set_outcome_hook(nullptr, nullptr);
        slots_.chop_tile_seg->set_telemetry_observer(nullptr);
    }
    if (slots_.chop_viewgen_seg) {
        slots_.chop_viewgen_seg->set_outcome_hook(nullptr, nullptr);
        slots_.chop_viewgen_seg->set_telemetry_observer(nullptr);
    }
    if (slots_.backpack_item) {
        slots_.backpack_item->set_outcome_hook(nullptr, nullptr);
        slots_.backpack_item->set_telemetry_observer(nullptr);
    }
}

void ModelRegistry::configure(const ResourceResolver& resolver, const ModelRegistryConfig& cfg) {
    bool telem_enabled = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resolver_ = resolver;
        cfg_ = cfg;
        cfg_.inference = InferenceConfig::from_cores(cfg.inference.real_cpu_cores, cfg.inference.configured_threads);
        configured_ = true;
        telem_enabled = cfg_.vision_telemetry_capture;
        for (std::size_t i = 0; i < kActiveModelCount; ++i) {
            const auto id = static_cast<ModelId>(i);
            statuses_[i].id = id;
            statuses_[i].model_id = model_descriptor(id).name;
            if (model_descriptor(id).resident_builtin) {
                continue;
            }
            statuses_[i].requested = parse_model_precision(cfg_.precision_prefs[i]);
            statuses_[i].load_attempted = false;
        }
        init_resident_slots_locked();
    }
    if (telemetry_observer_) {
        telemetry_observer_->set_enabled(telem_enabled);
    }
}

void ModelRegistry::init_resident_slots_locked() noexcept {
    // 纯 C++ 静态常驻模型（hud_icon_tiny）启动/配置时即完成一次性无堆反量化预热并锁定为常驻就绪态。
    HudIconTinyClassifier::warmup();
    const std::size_t idx = model_id_index(ModelId::HudIconTiny);
    auto& st = statuses_[idx];
    st.id = ModelId::HudIconTiny;
    st.model_id = model_descriptor(ModelId::HudIconTiny).name;
    st.requested = ModelPrecision::Int8;
    st.resolved = ModelPrecision::Int8;
    st.active_ep = ActiveExecutionProvider::BuiltinTiny;
    st.filename = "builtin_hud_icon_tiny";
    st.rel_path = "builtin://hud_icon_tiny";
    st.intra_threads = 1;
    st.ready = HudIconTinyClassifier::is_ready();
    st.used_mobile_exp = false;
    st.attempted_mobile_exp = false;
    st.fell_back = false;
    st.fallback_reason.clear();
    st.load_error.clear();
    st.load_attempted = true;
    if (st.load_count == 0u) {
        st.load_count = 1u;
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
    case ModelId::BackpackItem: if (slots_.backpack_item) slots_.backpack_item->reset(); break;
    case ModelId::HudIconTiny: break;
    }
}

void ModelRegistry::clear_slot_metadata_locked(ModelId id) noexcept {
    const std::size_t idx = model_id_index(id);
    statuses_[idx].ready = false;
    statuses_[idx].used_mobile_exp = false;
    statuses_[idx].attempted_mobile_exp = false;
    statuses_[idx].intra_threads = 0;
    statuses_[idx].active_ep = ActiveExecutionProvider::Cpu;
    // 卸载释放后复位 load_attempted，允许后续按需任务重新加载；失败场景会紧随其后覆写为 true。
    statuses_[idx].load_attempted = false;
    statuses_[idx].load_error.clear();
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
    case ModelId::BackpackItem: return slots_.backpack_item && slots_.backpack_item->ready();
    case ModelId::HudIconTiny: return HudIconTinyClassifier::is_ready();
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
    case ModelId::BackpackItem: return slots_.backpack_item ? slots_.backpack_item->intra_threads() : 0;
    case ModelId::HudIconTiny: return 1;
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
    case ModelId::BackpackItem:
        if (!slots_.backpack_item) return false;
        return finish(slots_.backpack_item->load_onnx(path, threads, err_out, ep), slots_.backpack_item->active_ep());
    case ModelId::HudIconTiny:
        HudIconTinyClassifier::warmup();
        return finish(HudIconTinyClassifier::is_ready(), ActiveExecutionProvider::BuiltinTiny);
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

    // 仅持本模型加载锁，绝不持全局 mutex_ 执行 ORT 会话创建或文件 I/O。
    std::lock_guard<std::mutex> slot_lock(load_mutexes_[idx]);
    const double effective_now_s = resolve_now_s(now_s);

    // 静态常驻纯 C++ 内置模型（hud_icon_tiny）零盘依赖、恒就绪，直接命中常驻复用途径。
    if (desc.resident_builtin) {
        std::unique_lock<std::mutex> meta_lock(mutex_);
        init_resident_slots_locked();
        statuses_[idx].last_used_s = effective_now_s;
        ++statuses_[idx].reuse_count;
        return Result<void>::success();
    }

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
        const int default_threads = default_intra_threads_for_model(id, budget);
        target_threads = (thread_override > 0) ? std::clamp(thread_override, 1, budget) : default_threads;
        const ModelPrecision desired_prec = parse_model_precision(cfg_snap.precision_prefs[idx]);
        // backpack_item 等无经典重模型替代的专属轻模型常驻启用，不受 experimental_mobile_models 开关门控；
        // coastal_seg / inland_seg / fish_det 仍严格受 experimental_mobile_models 灰度开关控制。
        const bool attempt_mobile_exp =
            is_mobile_exp_only_model(id) || (cfg_snap.experimental_mobile_models && is_mobile_exp_eligible_model(id));
        if (is_model_ready_slot(id) &&
            model_threads_slot(id) == target_threads &&
            statuses_[idx].requested == desired_prec &&
            statuses_[idx].attempted_mobile_exp == attempt_mobile_exp) {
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
    const bool attempt_mobile_exp =
        is_mobile_exp_only_model(id) || (cfg_snap.experimental_mobile_models && is_mobile_exp_eligible_model(id));
    st.load_attempted = true;
    st.attempted_mobile_exp = attempt_mobile_exp;
    st.last_used_s = effective_now_s;
    st.load_count = prev_load_count;
    st.reuse_count = prev_reuse_count;
    st.evict_count = prev_evict_count;

    // 默认纯 C++ 静态 INT8 内核（BuiltinTiny）不依赖任何磁盘 .onnx 文件，直接就绪并跳过磁盘解析；
    // 仅当显式指定 PETIT_RETICLE_CLS_BACKEND=ort 时才走原磁盘 .onnx 变体解析路径。
    if (id == ModelId::ReticleCls && slots_.reticle != nullptr &&
        slots_.reticle->configured_backend() == ReticleClassifierAI::Backend::BuiltinTiny) {
        const auto session_t0 = std::chrono::steady_clock::now();
        slots_.reticle->load_builtin(target_threads);
        const auto now_tp = std::chrono::steady_clock::now();
        const double session_ms = std::chrono::duration<double, std::milli>(now_tp - session_t0).count();
        const double total_load_ms = std::chrono::duration<double, std::milli>(now_tp - load_t0).count();
        st.resolved = ModelPrecision::Int8;
        st.active_ep = ActiveExecutionProvider::BuiltinTiny;
        st.filename = "builtin_reticle_tiny";
        st.rel_path = "builtin://reticle_tiny";
        st.ready = true;
        st.used_mobile_exp = false;
        st.fell_back = false;
        st.fallback_reason.clear();
        st.load_error.clear();
        st.last_load_ms = total_load_ms;
        st.load_count = prev_load_count + 1u;
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            statuses_[idx] = st;
        }
        load_span.set_inference_meta(upper_ep_tag(ActiveExecutionProvider::BuiltinTiny), /*cold=*/true);
        ModelLoadTelemetry telem{};
        telem.load_ms = total_load_ms;
        telem.session_ms = session_ms;
        telem.reused = false;
        ModelDiagnostics::instance().emit_ep_summary(desc.name, cfg_snap.inference_ep,
                                                     ActiveExecutionProvider::BuiltinTiny,
                                                     target_threads, st.filename, &telem);
        if (common::is_log_enabled(common::LogLevel::Info)) {
            const std::string log_msg =
                "模型加载完成: " + std::string(desc.name) + " (" + st.filename + ") prec=" +
                model_precision_to_string(st.resolved) + " ep=" + active_ep_to_string(st.active_ep) +
                " threads=" + std::to_string(target_threads) +
                " load=" + format_ms_1(total_load_ms) + "ms session=" + format_ms_1(session_ms) + "ms";
            ModelDiagnostics::instance().emit_log(common::LogLevel::Info, log_msg);
        }
        return Result<void>::success();
    }

    const auto fb_dirs = make_fallback_dirs(desc);

    // 1) 常驻专属轻模型（如 backpack_item）不依赖极速灰度开关，只要模型与原型库齐全即启用；
    // 2) 其余可替换槽位（coastal_seg / inland_seg / fish_det）在 experimental_mobile_models == false 时保持经典路径零改动。
    bool fell_back_from_mobile_exp = false;
    std::string mobile_exp_fallback_detail;
    if (attempt_mobile_exp) {
        const MobileExpSlotTargets exp_targets{
            slots_.coastal_seg, slots_.inland_seg, slots_.fish_det, slots_.backpack_item};
        const MobileExpLoadOutcome exp = try_load_mobile_exp_slot(
            id, exp_targets, *active_resolver, target_threads, cfg_snap.inference_ep, diag_warnings);
        if (exp.loaded) {
            const double total_load_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();
            st.resolved = exp.resolved;
            st.active_ep = exp.active_ep;
            st.filename = exp.filename;
            st.rel_path = exp.rel_path;
            st.ready = true;
            st.used_mobile_exp = true;
            st.fell_back = exp.fell_back;
            st.fallback_reason = exp.fallback_reason;
            st.last_load_ms = total_load_ms;
            st.load_count = prev_load_count + 1u;
            {
                std::lock_guard<std::mutex> meta_lock(mutex_);
                statuses_[idx] = st;
            }
            load_span.set_inference_meta(upper_ep_tag(exp.active_ep), /*cold=*/true);
            ModelLoadTelemetry telem{};
            telem.load_ms = total_load_ms;
            telem.session_ms = exp.session_ms;
            telem.reused = false;
            ModelDiagnostics::instance().emit_ep_summary(desc.name, cfg_snap.inference_ep, exp.active_ep,
                                                         target_threads, exp.filename, &telem);
            const common::LogLevel log_lvl = st.fell_back ? common::LogLevel::Warn : common::LogLevel::Info;
            if (common::is_log_enabled(log_lvl)) {
                std::string log_msg = "手游极速模型加载完成: " + std::string(desc.name) + " (" + exp.filename +
                                      ") ep=" + active_ep_to_string(exp.active_ep) +
                                      " threads=" + std::to_string(target_threads) +
                                      " load=" + format_ms_1(total_load_ms) + "ms session=" +
                                      format_ms_1(exp.session_ms) + "ms";
                if (st.fell_back && !st.fallback_reason.empty()) {
                    log_msg += " fallback=" + st.fallback_reason;
                }
                ModelDiagnostics::instance().emit_log(log_lvl, log_msg);
            }
            return Result<void>::success();
        }
        if (is_mobile_exp_only_model(id)) {
            reset_model_slot(id);
            const double fail_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_t0).count();
            st.ready = false;
            st.used_mobile_exp = false;
            st.fell_back = false;
            st.fallback_reason = exp.fallback_reason.empty() ? std::string("mobile_exp_unavailable") : exp.fallback_reason;
            st.load_error = exp.detail.empty() ? st.fallback_reason : exp.detail;
            st.last_load_ms = fail_ms;
            {
                std::lock_guard<std::mutex> meta_lock(mutex_);
                clear_slot_metadata_locked(id);
                statuses_[idx] = st;
            }
            if (common::is_log_enabled(common::LogLevel::Info)) {
                ModelDiagnostics::instance().emit_log(
                    common::LogLevel::Info,
                    "可选极速模型未就绪（上层无感回退传统逻辑）: " + std::string(desc.name) +
                        " reason=" + st.fallback_reason + " detail=" + st.load_error);
            }
            return Result<void>::failure(ErrorCode::ModelFileMissing, st.load_error);
        }
        fell_back_from_mobile_exp = true;
        mobile_exp_fallback_detail = exp.detail.empty() ? std::string("mobile_exp_unavailable") : exp.detail;
        if (diag_warnings != nullptr) {
            diag_warnings->push_back(std::string(desc.name) + " 手游极速模型(" +
                                     std::string(mobile_exp_stem_for_model(id)) +
                                     ")不可用(" + mobile_exp_fallback_detail + ")，已安全回退经典模型");
        }
        ModelDiagnostics::instance().emit_log(
            common::LogLevel::Warn,
            "手游极速模型回退经典路径: " + std::string(desc.name) + " detail=" + mobile_exp_fallback_detail);
    }

    std::string_view effective_pref = raw_pref;
    if (desc.auto_budget_aware && st.requested == ModelPrecision::Auto) {
        const auto int8_probe = resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, "int8");
        const bool has_valid_int8 =
            !int8_probe.path.empty() && int8_probe.resolved == ModelPrecision::Int8 && !int8_probe.fell_back;
        // 单核低配机或经 CPU MLAS 门禁验证的现代 QDQ（s8s8 / u8s8）INT8 模型在多核下同样优于 FP32，直接优先选用；
        // 仅当盘面为未标记元数据的旧版遗留 *_int8.onnx 时多核机安全回退 FP32。
        if (has_valid_int8 && (target_threads <= 1 || should_prefer_int8_for_cpu_mlas(int8_probe.path))) {
            effective_pref = "int8";
        } else {
            const auto fp_probe = resolve_model_variant(*active_resolver, desc.primary_dir, fb_dirs, desc.stem, "fp32");
            if (!fp_probe.path.empty() && fp_probe.resolved == ModelPrecision::Fp32 && !fp_probe.fell_back) {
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

    auto try_variant = [&](const ResolvedModelVariant& variant,
                           bool is_fallback_variant,
                           std::string& err_accum) -> bool {
        std::string load_err;
        ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Cpu;
        const auto session_t0 = std::chrono::steady_clock::now();
        if (!load_model_path_unlocked(id, variant.path, target_threads, cfg_snap.inference_ep, &load_err, &actual_ep)) {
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
        st.fell_back = is_fallback_variant || variant.fell_back || fell_back_from_mobile_exp;
        st.last_load_ms = total_load_ms;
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
        } else if (fell_back_from_mobile_exp) {
            st.fallback_reason = "mobile_exp_fallback_to_classic";
        } else {
            st.fallback_reason = variant.fallback_reason;
        }
        {
            std::lock_guard<std::mutex> meta_lock(mutex_);
            statuses_[idx] = st;
        }
        load_span.set_inference_meta(upper_ep_tag(actual_ep), /*cold=*/true);
        ModelLoadTelemetry telem{};
        telem.load_ms = total_load_ms;
        telem.session_ms = session_ms;
        telem.reused = false;
        ModelDiagnostics::instance().emit_ep_summary(desc.name, cfg_snap.inference_ep, actual_ep,
                                                     target_threads, variant.filename, &telem);
        const common::LogLevel log_lvl = st.fell_back ? common::LogLevel::Warn : common::LogLevel::Info;
        if (common::is_log_enabled(log_lvl)) {
            std::string log_msg = "模型加载完成: " + std::string(desc.name) + " (" + variant.filename + ") prec=" +
                                  model_precision_to_string(variant.resolved) + " ep=" +
                                  active_ep_to_string(actual_ep) + " threads=" + std::to_string(target_threads) +
                                  " load=" + format_ms_1(total_load_ms) + "ms session=" + format_ms_1(session_ms) + "ms";
            if (st.fell_back && !st.fallback_reason.empty()) {
                log_msg += " fallback=" + st.fallback_reason;
            }
            ModelDiagnostics::instance().emit_log(log_lvl, log_msg);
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

bool ModelRegistry::record_runtime_outcome(ModelId id, bool /*ok*/, double /*elapsed_ms*/) {
    const std::size_t idx = model_id_index(id);
    bool need_touch = false;
    ClockFn clk_fn = nullptr;
    void* clk_ctx = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        need_touch = (cfg_.auto_touch_on_inference || clock_fn_ != nullptr);
        clk_fn = clock_fn_;
        clk_ctx = clock_ctx_;
    }
    if (need_touch) {
        const double touched_now_s = (clk_fn != nullptr) ? clk_fn(clk_ctx) : steady_now_s();
        std::lock_guard<std::mutex> lock(mutex_);
        statuses_[idx].last_used_s = touched_now_s;
    }
    return false;
}

} // namespace petit::perception::onnx
