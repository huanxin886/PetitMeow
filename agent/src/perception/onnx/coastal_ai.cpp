#include "petit/coastal_ai.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <system_error>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"

namespace petit {
namespace {

using perception::onnx::ModelId;
using perception::onnx::ModelRegistry;
using perception::onnx::ModelRegistryConfig;
using perception::onnx::ModelSlotStatus;

constexpr std::uint64_t kMinValidOnnxBytes = 8u;

std::string normalize_model_dir(std::string_view dir) {
    std::string out(dir);
    std::replace(out.begin(), out.end(), '\\', '/');
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    while (!out.empty() && out.back() == '/') out.pop_back();
    return out;
}

std::string join_model_rel(const std::string& clean_dir, const std::string& filename) {
    return clean_dir.empty() ? filename : (clean_dir + "/" + filename);
}

bool is_valid_onnx_candidate_file(const std::filesystem::path& path) {
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(path);
    return desc.exists && desc.size_bytes >= kMinValidOnnxBytes && desc.has_magic_ok;
}

std::vector<std::string> build_precision_candidates(const ResourceResolver& resolver,
                                                    const std::string& clean_dir,
                                                    std::string_view stem,
                                                    ModelPrecision precision) {
    const std::string s(stem);
    std::vector<std::string> names;
    switch (precision) {
    case ModelPrecision::Fp32:
    case ModelPrecision::Auto:
        names.push_back(s + ".onnx");
        names.push_back(s + "_fp32.onnx");
        break;
    case ModelPrecision::Fp16:
        names.push_back(s + "_fp16.onnx");
        names.push_back(s + "_fp16_weights.onnx");
        break;
    case ModelPrecision::Int8: {
        names.push_back(s + "_int8.onnx");
        names.push_back(s + "_int8_qdq_balanced.onnx");
        names.push_back(s + "_int8_qdq_hiacc.onnx");
        names.push_back(s + "_int8_qdq_fast.onnx");
        const std::string prefix_lower = common::to_lower_ascii(s + "_int8");
        std::set<std::string> known_lower;
        for (const auto& k : names) known_lower.insert(common::to_lower_ascii(k));
        std::set<std::string> extra_names;
        for (const auto& dir_path : resolver.model_search_dirs(clean_dir)) {
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir_path, ec)) {
                if (ec) break;
                std::error_code f_ec;
                if (!entry.is_regular_file(f_ec) || f_ec) continue;
                const std::string fname = entry.path().filename().string();
                const std::string fl = common::to_lower_ascii(fname);
                if (fl.size() > prefix_lower.size() + 5u && fl.rfind(prefix_lower, 0) == 0 &&
                    fl.compare(fl.size() - 5u, 5u, ".onnx") == 0 && known_lower.find(fl) == known_lower.end()) {
                    extra_names.insert(fname);
                }
            }
        }
        for (const auto& extra : extra_names) names.push_back(extra);
        break;
    }
    }
    return names;
}

bool try_pick_precision(const ResourceResolver& resolver,
                        const std::vector<std::string>& search_dirs,
                        std::string_view stem,
                        ModelPrecision precision,
                        ResolvedModelVariant& out,
                        bool& saw_corrupt,
                        std::string& corrupt_file) {
    for (const auto& clean_dir : search_dirs) {
        for (const auto& fname : build_precision_candidates(resolver, clean_dir, stem, precision)) {
            const std::string rel = join_model_rel(clean_dir, fname);
            const auto resolved_path = resolver.resolve_model(rel);
            if (!resolved_path.has_value()) continue;
            if (is_valid_onnx_candidate_file(*resolved_path)) {
                out.path = *resolved_path;
                out.rel_path = rel;
                out.filename = fname;
                out.resolved = precision;
                return true;
            }
            saw_corrupt = true;
            if (corrupt_file.empty()) corrupt_file = fname;
        }
    }
    return false;
}

CoastalAiModelLoadStatus to_legacy_status(const ModelSlotStatus& s) {
    CoastalAiModelLoadStatus out{};
    out.model_id = s.model_id;
    out.requested = s.requested;
    out.resolved = s.resolved;
    out.active_ep = s.active_ep;
    out.filename = s.filename;
    out.rel_path = s.rel_path;
    out.intra_threads = s.intra_threads;
    out.ready = s.ready;
    out.fell_back = s.fell_back;
    out.fallback_reason = s.fallback_reason;
    out.load_error = s.load_error;
    out.last_load_ms = s.last_load_ms;
    return out;
}

std::string format_model_status_tag(const CoastalAiModelLoadStatus& st) {
    if (!st.ready) return "absent";
    std::string tag = "ready:";
    tag += st.filename.empty() ? "unknown" : st.filename;
    tag += "(";
    tag += model_precision_to_string(st.resolved);
    tag += ",";
    tag += active_ep_to_string(st.active_ep);
    tag += ",";
    tag += std::to_string(st.intra_threads);
    tag += "T";
    if (st.fell_back) tag += ",fallback";
    tag += ")";
    return tag;
}

ModelRegistryConfig to_registry_config(const CoastalAiLoadOptions& opts) {
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(opts.inference.real_cpu_cores, opts.inference.configured_threads);
    cfg.inference_ep = opts.inference_ep;
    cfg.idle_ttl_s = opts.idle_ttl_s;
    cfg.auto_touch_on_inference = opts.auto_touch_on_inference;
    cfg.vision_telemetry_capture = opts.vision_telemetry_capture;
    cfg.experimental_mobile_models = opts.experimental_mobile_models;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ReticleCls)] = opts.reticle_cls_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::CoastalSeg)] = opts.coastal_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::FishDet)] = opts.fish_det_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::InlandSeg)] = opts.inland_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachSeg)] = opts.beach_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDet)] = opts.beachcombing_det_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDetCrop)] = opts.beachcombing_det_crop_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopTileSeg)] = opts.chop_tile_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopViewgenSeg)] = opts.chop_viewgen_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BackpackItem)] = opts.backpack_item_precision;
    return cfg;
}

} // namespace

// ============================================================================
// 4. 变体解析与 CoastalAiBundle（统一委托 ModelRegistry）
// ============================================================================

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view dir,
                                           std::string_view stem,
                                           std::string_view precision_pref) {
    return resolve_model_variant(resolver, dir, {}, stem, precision_pref);
}

ResolvedModelVariant resolve_model_variant(const ResourceResolver& resolver,
                                           std::string_view primary_dir,
                                           const std::vector<std::string_view>& fallback_dirs,
                                           std::string_view stem,
                                           std::string_view precision_pref) {
    ResolvedModelVariant out{};
    out.requested = parse_model_precision(precision_pref);
    if (stem.empty()) return out;

    std::vector<std::string> search_dirs;
    auto push_unique = [&](std::string_view raw) {
        std::string clean = normalize_model_dir(raw);
        if (std::find(search_dirs.begin(), search_dirs.end(), clean) == search_dirs.end()) {
            search_dirs.push_back(std::move(clean));
        }
    };
    push_unique(primary_dir);
    for (std::string_view fb : fallback_dirs) push_unique(fb);

    bool saw_corrupt = false;
    std::string corrupt_file;
    if (out.requested == ModelPrecision::Int8 || out.requested == ModelPrecision::Fp16) {
        if (try_pick_precision(resolver, search_dirs, stem, out.requested, out, saw_corrupt, corrupt_file)) return out;
        out.fell_back = true;
        out.fallback_reason = saw_corrupt ? ("variant_corrupt:" + corrupt_file) : std::string("variant_missing");
        const ModelPrecision other = (out.requested == ModelPrecision::Int8) ? ModelPrecision::Fp16 : ModelPrecision::Int8;
        bool ign = false;
        std::string ign_f;
        if (try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Fp32, out, ign, ign_f)) return out;
        (void)try_pick_precision(resolver, search_dirs, stem, other, out, ign, ign_f);
        return out;
    }

    if (out.requested == ModelPrecision::Auto) {
        if (try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Int8, out, saw_corrupt, corrupt_file) ||
            try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Fp16, out, saw_corrupt, corrupt_file) ||
            try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Fp32, out, saw_corrupt, corrupt_file)) {
            return out;
        }
        if (saw_corrupt) {
            out.fell_back = true;
            out.fallback_reason = "variant_corrupt:" + corrupt_file;
        }
        return out;
    }

    if (try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Fp32, out, saw_corrupt, corrupt_file)) return out;
    bool ign = false;
    std::string ign_f;
    if (try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Fp16, out, ign, ign_f) ||
        try_pick_precision(resolver, search_dirs, stem, ModelPrecision::Int8, out, ign, ign_f)) {
        out.fell_back = true;
        out.fallback_reason = saw_corrupt ? ("variant_corrupt:" + corrupt_file) : std::string("variant_missing");
        return out;
    }
    if (saw_corrupt) {
        out.fell_back = true;
        out.fallback_reason = "variant_corrupt:" + corrupt_file;
    }
    return out;
}

CoastalAiLoadOptions CoastalAiLoadOptions::from_env(int real_cores_override) noexcept {
    const auto reg_cfg = perception::onnx::ModelRegistryConfig::from_env(real_cores_override);
    CoastalAiLoadOptions opts{};
    opts.inference = reg_cfg.inference;
    opts.inference_ep = reg_cfg.inference_ep;
    opts.auto_touch_on_inference = reg_cfg.auto_touch_on_inference;
    opts.vision_telemetry_capture = reg_cfg.vision_telemetry_capture;
    opts.experimental_mobile_models = reg_cfg.experimental_mobile_models;
    opts.coastal_seg_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::CoastalSeg)];
    opts.fish_det_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::FishDet)];
    opts.reticle_cls_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ReticleCls)];
    opts.inland_seg_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::InlandSeg)];
    opts.beach_seg_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachSeg)];
    opts.beachcombing_det_precision =
        reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDet)];
    opts.beachcombing_det_crop_precision =
        reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDetCrop)];
    opts.chop_tile_seg_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopTileSeg)];
    opts.chop_viewgen_seg_precision =
        reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopViewgenSeg)];
    opts.backpack_item_precision = reg_cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BackpackItem)];
    opts.fish_det_lut = fish_det_lut_config_from_env();
    opts.fish_det_lut_enabled = opts.fish_det_lut.enabled;
    return opts;
}

std::string CoastalAiLoadReport::format_diag_summary() const {
    return "real_cores=" + std::to_string(inference.real_cpu_cores) +
           " hard_cap=" + std::to_string(inference.hard_cap_threads) +
           " cfg_threads=" + std::to_string(inference.configured_threads) +
           " budget=" + std::to_string(inference.effective_budget()) +
           " mode=" + std::string(allow_parallel ? "parallel" : "serial") +
           " reticle_cls=" + format_model_status_tag(reticle) +
           " coastal_seg=" + format_model_status_tag(coastal_seg) +
           " fish_det=" + format_model_status_tag(fish_det) +
           " inland_seg=" + format_model_status_tag(inland_seg) +
           (active_inland_version.empty() ? std::string{} : ("[" + active_inland_version + "]")) +
           " beach_seg=" + format_model_status_tag(beach_seg) +
           " beachcombing_det=" + format_model_status_tag(beachcombing_det) +
           " beachcombing_det_crop=" + format_model_status_tag(beachcombing_det_crop) +
           " chop_tile_seg=" + format_model_status_tag(chop_tile_seg) +
           " chop_viewgen_seg=" + format_model_status_tag(chop_viewgen_seg) +
           " backpack_item=" + format_model_status_tag(backpack_item) +
           " hud_icon_tiny=" + format_model_status_tag(hud_icon_tiny);
}

CoastalAiBundle::CoastalAiBundle() {
    ModelRegistry::BoundModels bound{
        &reticle, &segmenter, &fish, &inland_seg, &beach_seg, &beach_det, &beach_crop_det,
        &chop_tile, &chop_viewgen, &backpack_item_ai};
    registry_ = std::make_unique<ModelRegistry>(bound);
    sync_load_report_from_registry();
}

CoastalAiBundle::~CoastalAiBundle() = default;

void CoastalAiBundle::sync_load_report_from_registry() const {
    CoastalAiLoadReport next{};
    next.inference = registry_->config().inference;
    next.allow_parallel = allow_parallel_;
    next.reticle = to_legacy_status(registry_->status(ModelId::ReticleCls));
    next.coastal_seg = to_legacy_status(registry_->status(ModelId::CoastalSeg));
    next.fish_det = to_legacy_status(registry_->status(ModelId::FishDet));
    next.inland_seg = to_legacy_status(registry_->status(ModelId::InlandSeg));
    next.active_inland_version = inland_seg.ready() ? std::string("v7") : std::string{};
    next.beach_seg = to_legacy_status(registry_->status(ModelId::BeachSeg));
    next.beachcombing_det = to_legacy_status(registry_->status(ModelId::BeachcombingDet));
    next.beachcombing_det_crop = to_legacy_status(registry_->status(ModelId::BeachcombingDetCrop));
    next.chop_tile_seg = to_legacy_status(registry_->status(ModelId::ChopTileSeg));
    next.chop_viewgen_seg = to_legacy_status(registry_->status(ModelId::ChopViewgenSeg));
    next.backpack_item = to_legacy_status(registry_->status(ModelId::BackpackItem));
    next.hud_icon_tiny = to_legacy_status(registry_->status(ModelId::HudIconTiny));
    std::lock_guard<std::mutex> lock(report_mu_);
    load_report_ = std::move(next);
}

void CoastalAiBundle::configure_lazy(const ResourceResolver& resolver, const CoastalAiLoadOptions& opts) {
    const ModelRegistryConfig reg_cfg = to_registry_config(opts);
    allow_parallel_ = reg_cfg.inference.allow_parallel_dual_model();
    registry_->release_all();
    registry_->configure(resolver, reg_cfg);
    FishDetLutConfig lut_cfg = opts.fish_det_lut;
    lut_cfg.enabled = opts.fish_det_lut.enabled || opts.fish_det_lut_enabled;
    fish.set_lut_config(lut_cfg);
    sync_load_report_from_registry();
}

bool CoastalAiBundle::load_from_resolver(const ResourceResolver& resolver, int intra_threads) {
    CoastalAiLoadOptions opts{};
    const int threads = std::max(1, intra_threads);
    opts.inference = InferenceConfig::from_cores(std::max(probe_real_cpu_cores(), threads * 2), threads);
    opts.lazy_load = false;
    return load_from_resolver_with_options(resolver, opts, nullptr);
}

bool CoastalAiBundle::load_from_resolver_with_options(const ResourceResolver& resolver,
                                                      const CoastalAiLoadOptions& opts,
                                                      std::vector<std::string>* diag_warnings) {
    configure_lazy(resolver, opts);
    if (opts.lazy_load) {
        return OrtRuntime::instance().available();
    }

    const InferenceConfig& safe_cfg = registry_->config().inference;
    bool any_loaded = false;
    auto load_one = [&](ModelId id, int threads) {
        if (registry_->ensure_loaded(id, -1.0, threads, diag_warnings).ok()) any_loaded = true;
    };

    // 轻模型（reticle_cls / coastal_seg / beach_seg）统一封顶 min(2, budget)，降低多核线程池同步与功耗开销。
    load_one(ModelId::ReticleCls,
             perception::onnx::default_intra_threads_for_model(ModelId::ReticleCls, safe_cfg.single_model_threads()));
    load_one(ModelId::CoastalSeg, std::min(2, safe_cfg.parallel_seg_threads()));
    load_one(ModelId::FishDet, safe_cfg.parallel_fish_threads());
    load_one(ModelId::InlandSeg, safe_cfg.single_model_threads());
    if (opts.enable_beach_seg && !segmenter.is_unified_5class()) {
        load_one(ModelId::BeachSeg,
                 perception::onnx::default_intra_threads_for_model(ModelId::BeachSeg, safe_cfg.single_model_threads()));
    }
    if (opts.load_beachcombing_detectors) {
        load_one(ModelId::BeachcombingDet, safe_cfg.single_model_threads());
        load_one(ModelId::BeachcombingDetCrop, safe_cfg.single_model_threads());
    }
    sync_load_report_from_registry();
    return any_loaded;
}

bool CoastalAiBundle::ensure_lazy_slot(ModelId id,
                                       const ResourceResolver* resolver,
                                       std::vector<std::string>* diag_warnings) const {
    if (registry_->is_loaded(id)) {
        return true;
    }
    if (!registry_->configured()) {
        if (resolver == nullptr) {
            return false;
        }
        CoastalAiLoadOptions opts = CoastalAiLoadOptions::from_env();
        opts.auto_touch_on_inference = true;
        registry_->configure(*resolver, to_registry_config(opts));
    } else {
        const ModelSlotStatus st = registry_->status(id);
        // 同一会话内已尝试加载且失败时不再逐帧重复读盘/刷错，直到重新配置或手动释放。
        if (st.load_attempted && !st.ready) {
            return false;
        }
    }
    const auto res = registry_->ensure_loaded(id, -1.0, 0, diag_warnings, resolver);
    sync_load_report_from_registry();
    return res.ok();
}

bool CoastalAiBundle::ensure_beachcombing_detectors_loaded(const ResourceResolver& resolver,
                                                           std::vector<std::string>* diag_warnings) const {
    bool any_ready = beach_det.ready() || beach_crop_det.ready();
    if (ensure_lazy_slot(ModelId::BeachcombingDet, &resolver, diag_warnings)) {
        any_ready = true;
    }
    if (ensure_lazy_slot(ModelId::BeachcombingDetCrop, &resolver, diag_warnings)) {
        any_ready = true;
    }
    return any_ready;
}

const CoastalSegmenterAI* CoastalAiBundle::resolve_coastal_segmenter(const ResourceResolver* resolver,
                                                                     std::vector<std::string>* diag_warnings) const {
    if (!segmenter.ready() && !ensure_lazy_slot(ModelId::CoastalSeg, resolver, diag_warnings)) {
        return nullptr;
    }
    return segmenter.ready() ? &segmenter : nullptr;
}

const BeachSegmenterAI* CoastalAiBundle::resolve_beach_segmenter(const ResourceResolver* resolver,
                                                                 std::vector<std::string>* diag_warnings) const {
    if (!beach_seg.ready() && !ensure_lazy_slot(ModelId::BeachSeg, resolver, diag_warnings)) {
        return nullptr;
    }
    return beach_seg.ready() ? &beach_seg : nullptr;
}

const FishDetectorOnnx* CoastalAiBundle::resolve_fish_detector(const ResourceResolver* resolver,
                                                               std::vector<std::string>* diag_warnings) const {
    if (!fish.ready() && !ensure_lazy_slot(ModelId::FishDet, resolver, diag_warnings)) {
        return nullptr;
    }
    return fish.ready() ? &fish : nullptr;
}

const ReticleClassifierAI* CoastalAiBundle::resolve_reticle_classifier(const ResourceResolver* resolver,
                                                                       std::vector<std::string>* diag_warnings) const {
    if (!reticle.ready() && !ensure_lazy_slot(ModelId::ReticleCls, resolver, diag_warnings)) {
        return nullptr;
    }
    return reticle.ready() ? &reticle : nullptr;
}

std::string CoastalAiBundle::active_inland_version() const {
    return inland_seg.ready() ? std::string("v7") : std::string{};
}

const InlandSegmenterAI* CoastalAiBundle::resolve_inland_segmenter(
    std::string_view line_model,
    const ResourceResolver* resolver,
    bool* used_v4_out,
    std::vector<std::string>* diag_warnings,
    std::string* active_version_out,
    bool* fell_back_out) const {
    (void)line_model;
    if (used_v4_out != nullptr) *used_v4_out = false;
    if (active_version_out != nullptr) active_version_out->clear();
    if (fell_back_out != nullptr) *fell_back_out = false;

    if (!inland_seg.ready()) {
        (void)ensure_lazy_slot(ModelId::InlandSeg, resolver, diag_warnings);
    }
    if (!inland_seg.ready()) {
        return nullptr;
    }
    if (active_version_out != nullptr) *active_version_out = "v7";
    return &inland_seg;
}

const ChopTileSegmenterAI* CoastalAiBundle::resolve_chop_tile_segmenter(
    const ResourceResolver* resolver,
    std::vector<std::string>* diag_warnings,
    std::string* resolved_filename_out) const {
    if (resolved_filename_out != nullptr) resolved_filename_out->clear();
    if (!chop_tile.ready()) {
        (void)ensure_lazy_slot(ModelId::ChopTileSeg, resolver, diag_warnings);
    }
    if (!chop_tile.ready()) {
        return nullptr;
    }
    if (resolved_filename_out != nullptr) {
        *resolved_filename_out = registry_->status(ModelId::ChopTileSeg).filename;
    }
    return &chop_tile;
}

const ChopViewGenSegmenterAI* CoastalAiBundle::resolve_chop_viewgen_segmenter(
    const ResourceResolver* resolver,
    std::vector<std::string>* diag_warnings,
    std::string* resolved_filename_out) const {
    if (resolved_filename_out != nullptr) resolved_filename_out->clear();
    if (!chop_viewgen.ready()) {
        (void)ensure_lazy_slot(ModelId::ChopViewgenSeg, resolver, diag_warnings);
    }
    if (!chop_viewgen.ready()) {
        return nullptr;
    }
    if (resolved_filename_out != nullptr) {
        *resolved_filename_out = registry_->status(ModelId::ChopViewgenSeg).filename;
    }
    return &chop_viewgen;
}

bool CoastalAiBundle::ensure_backpack_item(const ResourceResolver* resolver,
                                           std::vector<std::string>* diag_warnings) const {
    if (backpack_item_ai.ready()) {
        return true;
    }
    return ensure_lazy_slot(ModelId::BackpackItem, resolver, diag_warnings);
}

const BackpackItemRecognizer* CoastalAiBundle::backpack_item() const {
    if (backpack_item_ai.ready()) {
        return &backpack_item_ai;
    }
    if (!ensure_lazy_slot(ModelId::BackpackItem, nullptr, nullptr)) {
        return nullptr;
    }
    return backpack_item_ai.ready() ? &backpack_item_ai : nullptr;
}

const BackpackItemRecognizer* CoastalAiBundle::resolve_backpack_item_recognizer(
    const ResourceResolver* resolver,
    std::vector<std::string>* diag_warnings) const {
    if (!backpack_item_ai.ready() && !ensure_lazy_slot(ModelId::BackpackItem, resolver, diag_warnings)) {
        return nullptr;
    }
    return backpack_item_ai.ready() ? &backpack_item_ai : nullptr;
}

void CoastalAiBundle::prepare_for_action(std::string_view action_name,
                                         double now_s,
                                         std::vector<std::string>* diag_warnings) const {
    registry_->prepare_for_action(action_name, now_s, diag_warnings);
    sync_load_report_from_registry();
}

bool CoastalAiBundle::release_model(ModelId id) const noexcept {
    const bool r = registry_->release(id);
    sync_load_report_from_registry();
    return r;
}

std::size_t CoastalAiBundle::release_idle(double now_s, double idle_ttl_s) const noexcept {
    const std::size_t n = registry_->release_idle(now_s, idle_ttl_s);
    if (n > 0u) sync_load_report_from_registry();
    return n;
}

void CoastalAiBundle::release_all() const noexcept {
    registry_->release_all();
    sync_load_report_from_registry();
}

CoastalParallelResult CoastalAiBundle::segment_and_detect_fish_parallel(
    const ImageView& bgr_frame,
    const CoastalSegResult* prev_or_cached_seg,
    const CoastalParallelOptions& opts) const {
    CoastalParallelResult out{};
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return out;

    const auto total_t0 = std::chrono::steady_clock::now();
    const bool has_valid_prev =
        (prev_or_cached_seg != nullptr && !prev_or_cached_seg->ocean_mask.empty() &&
         prev_or_cached_seg->ocean_mask.channels() == 1);

    FishRoiPreprocessOptions eff_roi_opts = opts.roi_opts;
    if (eff_roi_opts.max_scale_720 <= 0.0) {
        // 默认收口与 water_fish_vision / patrol_coastal 对齐的 720p 尺度上限 0.72，防止窄海带 ROI 过度放大掉检。
        eff_roi_opts.max_scale_720 = 0.72;
    }

    if (opts.skip_seg_when_cached && has_valid_prev) {
        out.seg = *prev_or_cached_seg;
        out.reused_cached_seg = true;
        if (fish.ready()) {
            const auto ft0 = std::chrono::steady_clock::now();
            Rect used_roi{};
            out.fish_boxes = fish.detect_with_ocean_mask(
                bgr_frame, prev_or_cached_seg->ocean_mask.view(), prev_or_cached_seg->pier_mask.view(),
                opts.conf_fish, opts.conf_gold, opts.nms_iou, opts.fallback_full_frame_if_no_roi,
                eff_roi_opts, &used_roi);
            if (!used_roi.empty()) out.fish_search_roi = used_roi;
            out.fish_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ft0).count();
        }
        out.total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - total_t0).count();
        return out;
    }

    const bool can_seg = segmenter.ready();
    const bool can_fish = fish.ready();
    if (!can_seg && !can_fish) return out;

    FishRoiPreprocessOptions prev_roi_opts = eff_roi_opts;
    prev_roi_opts.pad_px_720 = std::max(prev_roi_opts.pad_px_720, 48);
    prev_roi_opts.mask_dilate_small_px = std::max(prev_roi_opts.mask_dilate_small_px, 4);

    std::optional<Rect> prev_roi;
    if (opts.use_prev_mask_roi && has_valid_prev) {
        prev_roi = FishDetectorOnnx::compute_ocean_search_roi(
            prev_or_cached_seg->ocean_mask.view(), bgr_frame.width(), bgr_frame.height(), prev_roi_opts);
    }

    auto run_fish_task = [&]() -> std::pair<std::vector<FishDetBox>, double> {
        const auto ft0 = std::chrono::steady_clock::now();
        std::vector<FishDetBox> boxes;
        if (prev_roi.has_value() && has_valid_prev) {
            boxes = fish.detect_in_roi(bgr_frame, *prev_roi, opts.conf_fish, opts.conf_gold, opts.nms_iou,
                                       prev_or_cached_seg->ocean_mask.view(), prev_or_cached_seg->pier_mask.view(),
                                       prev_roi_opts);
        } else if (opts.fallback_full_frame_if_no_roi || !has_valid_prev || !opts.use_prev_mask_roi) {
            boxes = fish.detect(bgr_frame, opts.conf_fish, opts.conf_gold, opts.nms_iou);
        }
        return {std::move(boxes),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ft0).count()};
    };

    // 硬不变量守门：仅当双模型各自线程数之和不超过总核数预算时才允许并发，
    // 防止按需懒加载的全预算单跑模型（如定点钓鱼）叠加并行导致 2x ORT 线程超订。
    const bool threads_fit_parallel =
        !registry_->configured() ||
        (segmenter.intra_threads() + fish.intra_threads() <= registry_->config().inference.effective_budget());
    if (can_seg && can_fish && allow_parallel_ && threads_fit_parallel) {
        // 使用常驻轻量工作线程并行派发 fish_det，彻底消除每帧 std::async 建/毁 OS 线程开销。
        std::vector<FishDetBox> fish_boxes;
        double fish_ms = 0.0;
        registry_->worker().run_parallel(
            [&]() {
                auto [boxes, fms] = run_fish_task();
                fish_boxes = std::move(boxes);
                fish_ms = fms;
            },
            [&]() {
                const auto st0 = std::chrono::steady_clock::now();
                out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
                out.seg_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st0).count();
            });
        out.fish_boxes = std::move(fish_boxes);
        out.fish_ms = fish_ms;
        out.fish_search_roi = prev_roi.has_value()
                                  ? prev_roi
                                  : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
        out.ran_in_parallel = true;
    } else if (can_seg && can_fish) {
        const auto st0 = std::chrono::steady_clock::now();
        out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
        out.seg_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st0).count();

        const auto ft0 = std::chrono::steady_clock::now();
        if (out.seg.has_value() && !out.seg->ocean_mask.empty() && out.seg->ocean_mask.channels() == 1) {
            Rect used_roi{};
            out.fish_boxes = fish.detect_with_ocean_mask(
                bgr_frame, out.seg->ocean_mask.view(), out.seg->pier_mask.view(),
                opts.conf_fish, opts.conf_gold, opts.nms_iou, opts.fallback_full_frame_if_no_roi,
                eff_roi_opts, &used_roi);
            if (!used_roi.empty()) out.fish_search_roi = used_roi;
        } else {
            auto [boxes, fms] = run_fish_task();
            (void)fms;
            out.fish_boxes = std::move(boxes);
            out.fish_search_roi = prev_roi.has_value()
                                      ? prev_roi
                                      : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
        }
        out.fish_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ft0).count();
        out.ran_in_parallel = false;
    } else if (can_seg) {
        const auto st0 = std::chrono::steady_clock::now();
        out.seg = segmenter.segment(bgr_frame, opts.seg_out_w, opts.seg_out_h, opts.ocean_thr, opts.pier_thr);
        out.seg_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - st0).count();
    } else {
        auto [boxes, fms] = run_fish_task();
        out.fish_boxes = std::move(boxes);
        out.fish_ms = fms;
        out.fish_search_roi = prev_roi.has_value()
                                  ? prev_roi
                                  : std::optional<Rect>(Rect{0, 0, bgr_frame.width(), bgr_frame.height()});
    }

    out.total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - total_t0).count();
    return out;
}

} // namespace petit
