#include "petit/coastal_ai.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <set>
#include <system_error>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace petit {
namespace {

using perception::onnx::LetterboxGeometry;
using perception::onnx::LetterboxMaskBlendOptions;
using perception::onnx::ModelDiagnostics;
using perception::onnx::ModelId;
using perception::onnx::ModelRegistry;
using perception::onnx::ModelRegistryConfig;
using perception::onnx::ModelSlotStatus;
using perception::onnx::OnnxScratch;
using perception::onnx::ScopedFramePerception;
using perception::onnx::tls_onnx_scratch;
using perception::onnx::YoloBox;

bool validate_output_elements(const std::vector<float>& out_data,
                              const std::vector<int64_t>& out_shape) noexcept {
    if (out_data.empty() || out_shape.empty()) return false;
    std::size_t expected = 1u;
    for (int64_t dim : out_shape) {
        if (dim <= 0) return false;
        const std::size_t udim = static_cast<std::size_t>(dim);
        if (expected > std::numeric_limits<std::size_t>::max() / udim) return false;
        expected *= udim;
    }
    return out_data.size() >= expected;
}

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
    out.last_probe_ms = s.last_probe_ms;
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

FishLetterboxMeta to_fish_meta(const LetterboxGeometry& g) noexcept {
    return FishLetterboxMeta{
        g.input_w, g.input_h, g.resized_w, g.resized_h, g.pad_x, g.pad_y,
        g.scale, g.src_w, g.src_h, g.roi_x, g.roi_y, g.roi_w, g.roi_h};
}

LetterboxGeometry from_fish_meta(const FishLetterboxMeta& m) noexcept {
    LetterboxGeometry g{};
    g.input_w = m.input_w;
    g.input_h = m.input_h;
    g.resized_w = m.resized_w;
    g.resized_h = m.resized_h;
    g.pad_x = m.pad_x;
    g.pad_y = m.pad_y;
    g.scale = m.scale;
    g.src_w = m.src_w;
    g.src_h = m.src_h;
    g.roi_x = (m.roi_w > 0 && m.roi_h > 0) ? m.roi_x : 0;
    g.roi_y = (m.roi_w > 0 && m.roi_h > 0) ? m.roi_y : 0;
    g.roi_w = (m.roi_w > 0 && m.roi_h > 0) ? m.roi_w : m.src_w;
    g.roi_h = (m.roi_w > 0 && m.roi_h > 0) ? m.roi_h : m.src_h;
    g.clip_w = m.src_w;
    g.clip_h = m.src_h;
    return g;
}

BeachLetterboxMeta to_beach_meta(const LetterboxGeometry& g) noexcept {
    return BeachLetterboxMeta{
        g.input_w, g.input_h, g.resized_w, g.resized_h, g.pad_x, g.pad_y,
        g.scale, g.src_w, g.src_h, g.roi_x, g.roi_y, g.clip_w, g.clip_h};
}

LetterboxGeometry from_beach_meta(const BeachLetterboxMeta& m) noexcept {
    LetterboxGeometry g{};
    g.input_w = m.input_w;
    g.input_h = m.input_h;
    g.resized_w = m.resized_w;
    g.resized_h = m.resized_h;
    g.pad_x = m.pad_x;
    g.pad_y = m.pad_y;
    g.scale = m.scale;
    g.src_w = m.src_w;
    g.src_h = m.src_h;
    g.roi_x = m.offset_x;
    g.roi_y = m.offset_y;
    g.roi_w = 0;
    g.roi_h = 0;
    g.clip_w = (m.clip_w > 0) ? m.clip_w : (m.offset_x + m.src_w);
    g.clip_h = (m.clip_h > 0) ? m.clip_h : (m.offset_y + m.src_h);
    return g;
}

ModelRegistryConfig to_registry_config(const CoastalAiLoadOptions& opts) {
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(opts.inference.real_cpu_cores, opts.inference.configured_threads);
    cfg.inference_ep = opts.inference_ep;
    cfg.idle_ttl_s = opts.idle_ttl_s;
    cfg.auto_touch_on_inference = opts.auto_touch_on_inference;
    cfg.nnapi_cache_path = opts.nnapi_cache_path;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ReticleCls)] = opts.reticle_cls_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::CoastalSeg)] = opts.coastal_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::FishDet)] = opts.fish_det_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::InlandSeg)] = opts.inland_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachSeg)] = opts.beach_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDet)] = opts.beachcombing_det_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::BeachcombingDetCrop)] = opts.beachcombing_det_crop_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopTileSeg)] = opts.chop_tile_seg_precision;
    cfg.precision_prefs[perception::onnx::model_id_index(ModelId::ChopViewgenSeg)] = opts.chop_viewgen_seg_precision;
    return cfg;
}

} // namespace

// ============================================================================
// 1. ReticleClassifierAI
// ============================================================================

const char* reticle_class_to_string(ReticleClass cls) noexcept {
    switch (cls) {
    case ReticleClass::None: return "none";
    case ReticleClass::Miss: return "miss";
    case ReticleClass::Solid: return "solid";
    case ReticleClass::Red: return "red";
    default: return "none";
    }
}

bool ReticleClassifierAI::load(const std::filesystem::path& model_path,
                               int intra_threads,
                               std::string* err_out,
                               InferenceEp ep) {
    return session_.load(model_path, intra_threads, err_out, ep);
}

Image ReticleClassifierAI::extract_crop_replicate(const ImageView& bgr_frame,
                                                  int cx,
                                                  int cy,
                                                  double ui_scale,
                                                  double vertical_scale) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) return {};
    const int w = bgr_frame.width();
    const int h = bgr_frame.height();
    if (w < 32 || h < 32) return {};

    const double u_scale = (std::isfinite(ui_scale) && ui_scale > 0.0) ? ui_scale : 1.0;
    const double v_scale = std::clamp(std::isfinite(vertical_scale) ? vertical_scale : 1.0, 0.5, 1.5);
    const int crop_w = std::max(32, static_cast<int>(std::lround(static_cast<double>(kBaseCropW) * u_scale)));
    const int crop_h = std::max(32, static_cast<int>(std::lround(static_cast<double>(kBaseCropH) * u_scale * v_scale)));
    const int x0 = cx - crop_w / 2;
    const int y0 = cy - crop_h / 2;
    if (x0 + crop_w <= 0 || x0 >= w || y0 + crop_h <= 0 || y0 >= h) return {};

    Image crop(crop_w, crop_h, PixelFormat::BGR24);
    const int sc = bgr_frame.channels();
    for (int dy = 0; dy < crop_h; ++dy) {
        const int sy = std::clamp(y0 + dy, 0, h - 1);
        const std::uint8_t* srow = bgr_frame.row(sy);
        std::uint8_t* drow = crop.row(dy);
        for (int dx = 0; dx < crop_w; ++dx) {
            const int sx = std::clamp(x0 + dx, 0, w - 1);
            const std::uint8_t* sp = srow + static_cast<std::size_t>(sx) * static_cast<std::size_t>(sc);
            std::uint8_t* dp = drow + static_cast<std::size_t>(dx) * 3u;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return crop;
}

std::vector<float> ReticleClassifierAI::preprocess_crop(const ImageView& bgr_frame,
                                                        int cx,
                                                        int cy,
                                                        double ui_scale,
                                                        double vertical_scale) {
    const Image crop = extract_crop_replicate(bgr_frame, cx, cy, ui_scale, vertical_scale);
    if (crop.empty()) return {};
    Image scratch_bgr;
    std::vector<float> tensor;
    if (!perception::onnx::resize_area_and_pack_nchw_into(crop.view(), kInputSize, kInputSize, scratch_bgr, tensor)) {
        return {};
    }
    return tensor;
}

std::optional<ReticleClassification> ReticleClassifierAI::decode_logits(const float* logits, std::size_t count) {
    if (logits == nullptr || count < 4u) return std::nullopt;
    double vals[4];
    for (int i = 0; i < 4; ++i) {
        vals[i] = static_cast<double>(logits[i]);
        if (!std::isfinite(vals[i])) return std::nullopt;
    }
    const double max_v = std::max({vals[0], vals[1], vals[2], vals[3]});
    double exps[4];
    double sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        exps[i] = std::exp(vals[i] - max_v);
        sum += exps[i];
    }
    const double denom = std::max(sum, 1e-12);
    ReticleClassification out{};
    int best_idx = 0;
    for (int i = 0; i < 4; ++i) {
        out.probs[static_cast<std::size_t>(i)] = exps[i] / denom;
        if (out.probs[static_cast<std::size_t>(i)] > out.probs[static_cast<std::size_t>(best_idx)]) {
            best_idx = i;
        }
    }
    out.label = static_cast<ReticleClass>(best_idx);
    out.confidence = out.probs[static_cast<std::size_t>(best_idx)];
    return out;
}

Result<ReticleClassification> ReticleClassifierAI::classify_result(const ImageView& bgr_frame,
                                                                   int cx,
                                                                   int cy,
                                                                   double ui_scale,
                                                                   double vertical_scale) const {
    if (!ready()) {
        return Result<ReticleClassification>::failure(ErrorCode::ModelLoadFailed, "reticle_cls not loaded");
    }
    const Image crop = extract_crop_replicate(bgr_frame, cx, cy, ui_scale, vertical_scale);
    if (crop.empty()) {
        return Result<ReticleClassification>::failure(ErrorCode::PerceptionEmptyFrame, "empty reticle crop");
    }
    OnnxScratch& sc = tls_onnx_scratch();
    if (!perception::onnx::resize_area_and_pack_nchw_into(crop.view(), kInputSize, kInputSize, sc.resized_bgr, sc.input_nchw)) {
        return Result<ReticleClassification>::failure(ErrorCode::PerceptionEmptyFrame, "reticle preprocess failed");
    }
    const std::vector<int64_t> in_shape = {1, 3, kInputSize, kInputSize};
    auto rr = session_.run_float_into_result("input", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("reticle_cls", rr.code, rr.error);
        return Result<ReticleClassification>::failure(rr.code, std::move(rr.error));
    }
    auto decoded = decode_logits(sc.output_buf.data(), sc.output_buf.size());
    if (!decoded.has_value()) {
        ModelDiagnostics::instance().report_model_error("reticle_cls", ErrorCode::ModelShapeMismatch, "invalid logits");
        return Result<ReticleClassification>::failure(ErrorCode::ModelShapeMismatch, "invalid reticle logits");
    }
    return Result<ReticleClassification>::success(std::move(*decoded));
}

std::optional<ReticleClassification> ReticleClassifierAI::classify(const ImageView& bgr_frame,
                                                                   int cx,
                                                                   int cy,
                                                                   double ui_scale,
                                                                   double vertical_scale) const {
    auto res = classify_result(bgr_frame, cx, cy, ui_scale, vertical_scale);
    return res.ok() ? std::optional<ReticleClassification>(std::move(res.value)) : std::nullopt;
}

// ============================================================================
// 2. CoastalSegmenterAI
// ============================================================================

bool CoastalSegmenterAI::load(const std::filesystem::path& model_path,
                              int intra_threads,
                              std::string* err_out,
                              InferenceEp ep) {
    return session_.load(model_path, intra_threads, err_out, ep);
}

std::vector<float> CoastalSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    Image scratch_bgr;
    std::vector<float> tensor;
    if (!perception::onnx::resize_area_and_pack_nchw_into(bgr_frame, kInputW, kInputH, scratch_bgr, tensor)) {
        return {};
    }
    return tensor;
}

Image CoastalSegmenterAI::morph_open_cross3(const ImageView& mask) {
    return perception::onnx::morph_open_cross3_u8(mask);
}

Point CoastalSegmenterAI::map_mask_point_to_source(double mask_x,
                                                   double mask_y,
                                                   int mask_w,
                                                   int mask_h,
                                                   int src_w,
                                                   int src_h) noexcept {
    if (mask_w <= 0 || mask_h <= 0 || src_w <= 0 || src_h <= 0) return {0, 0};
    const double sx = ((mask_x + 0.5) * static_cast<double>(src_w) / static_cast<double>(mask_w)) - 0.5;
    const double sy = ((mask_y + 0.5) * static_cast<double>(src_h) / static_cast<double>(mask_h)) - 0.5;
    return {
        std::clamp(static_cast<int>(std::lround(sx)), 0, src_w - 1),
        std::clamp(static_cast<int>(std::lround(sy)), 0, src_h - 1),
    };
}

std::optional<CoastalSegResult> CoastalSegmenterAI::postprocess_logits(const float* logits,
                                                                       int grid_w,
                                                                       int grid_h,
                                                                       int out_w,
                                                                       int out_h,
                                                                       double ocean_thr,
                                                                       double pier_thr) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }
    Image ocean_grid;
    Image pier_grid;
    perception::onnx::softmax_threshold_3c_pair(logits, grid_w, grid_h, ocean_thr, pier_thr, ocean_grid, pier_grid);
    const Image ocean_clean = perception::onnx::morph_open_cross3_u8(ocean_grid.view());
    const Image pier_clean = perception::onnx::morph_open_cross3_u8(pier_grid.view());

    std::vector<int> rx;
    std::vector<int> ry;
    perception::onnx::build_nearest_repeat_weights(grid_w, grid_h, out_w, out_h, rx, ry);
    int ocean_px = 0;
    int pier_px = 0;
    int land_px = 0;
    for (int y = 0; y < grid_h; ++y) {
        const int wy = ry[static_cast<std::size_t>(y)];
        if (wy == 0) continue;
        const std::uint8_t* orow = ocean_clean.row(y);
        const std::uint8_t* prow = pier_clean.row(y);
        int row_oc = 0;
        int row_pr = 0;
        int row_ld = 0;
        for (int x = 0; x < grid_w; ++x) {
            const int wx = rx[static_cast<std::size_t>(x)];
            const bool is_oc = (orow[x] != 0u);
            const bool is_pr = (prow[x] != 0u);
            if (is_oc) row_oc += wx;
            if (is_pr) row_pr += wx;
            if (!is_oc && !is_pr) row_ld += wx;
        }
        ocean_px += row_oc * wy;
        pier_px += row_pr * wy;
        land_px += row_ld * wy;
    }

    CoastalSegResult res{};
    res.ocean_mask = perception::onnx::upsample_nearest_u8(ocean_clean.view(), out_w, out_h);
    res.pier_mask = perception::onnx::upsample_nearest_u8(pier_clean.view(), out_w, out_h);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    const double total = static_cast<double>(out_w) * static_cast<double>(out_h);
    res.ocean_ratio = static_cast<double>(ocean_px) / total;
    res.pier_ratio = static_cast<double>(pier_px) / total;
    res.land_ratio = static_cast<double>(land_px) / total;
    res.from_onnx = true;
    return res;
}

Result<CoastalSegResult> CoastalSegmenterAI::segment_result(const ImageView& bgr_frame,
                                                            int out_w,
                                                            int out_h,
                                                            double ocean_thr,
                                                            double pier_thr) const {
    if (!ready()) {
        return Result<CoastalSegResult>::failure(ErrorCode::ModelLoadFailed, "coastal_seg not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || out_w <= 0 || out_h <= 0) {
        return Result<CoastalSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "invalid frame or output size");
    }

    OnnxScratch& sc = tls_onnx_scratch();
    const auto cached = ScopedFramePerception::try_get_resized_area(bgr_frame, kInputW, kInputH);
    const bool packed = cached.has_value()
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(*cached, sc.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  bgr_frame, kInputW, kInputH, sc.resized_bgr, sc.input_nchw);
    if (!packed) {
        return Result<CoastalSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "coastal_seg preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("coastal_seg", rr.code, rr.error);
        return Result<CoastalSegResult>::failure(rr.code, std::move(rr.error));
    }

    int grid_h = 0;
    int grid_w = 0;
    if (sc.output_shape.size() == 4u && sc.output_shape[0] == 1 && sc.output_shape[1] == 3) {
        grid_h = static_cast<int>(sc.output_shape[2]);
        grid_w = static_cast<int>(sc.output_shape[3]);
    } else if (sc.output_shape.size() == 3u && sc.output_shape[0] == 3) {
        grid_h = static_cast<int>(sc.output_shape[1]);
        grid_w = static_cast<int>(sc.output_shape[2]);
    } else {
        ModelDiagnostics::instance().report_model_error("coastal_seg", ErrorCode::ModelShapeMismatch, "bad output shape");
        return Result<CoastalSegResult>::failure(ErrorCode::ModelShapeMismatch, "unexpected coastal_seg output shape");
    }

    const std::size_t expected = 3u * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || sc.output_buf.size() < expected) {
        ModelDiagnostics::instance().report_model_error("coastal_seg", ErrorCode::ModelShapeMismatch, "truncated output");
        return Result<CoastalSegResult>::failure(ErrorCode::ModelShapeMismatch, "coastal_seg output truncated");
    }
    auto res = postprocess_logits(sc.output_buf.data(), grid_w, grid_h, out_w, out_h, ocean_thr, pier_thr);
    if (!res.has_value()) {
        return Result<CoastalSegResult>::failure(ErrorCode::ModelInferFailed, "postprocess_logits failed");
    }
    res->src_width = bgr_frame.width();
    res->src_height = bgr_frame.height();
    return Result<CoastalSegResult>::success(std::move(*res));
}

std::optional<CoastalSegResult> CoastalSegmenterAI::segment(const ImageView& bgr_frame,
                                                            int out_w,
                                                            int out_h,
                                                            double ocean_thr,
                                                            double pier_thr) const {
    auto res = segment_result(bgr_frame, out_w, out_h, ocean_thr, pier_thr);
    return res.ok() ? std::optional<CoastalSegResult>(std::move(res.value)) : std::nullopt;
}

// ============================================================================
// 2b. InlandSegmenterAI（彻底收口为现役唯一主力 inland_seg_v7 480x288）
// ============================================================================

std::string normalize_inland_line_model(std::string_view raw) {
    const std::string norm = common::to_lower_ascii(common::compact_ascii_ws(raw));
    // 历史 v6/v4 配置键自动收口至现役唯一主力 v7，未知值返回空串触发配置校验拒绝。
    if (norm.empty() || norm == "v7" || norm == "v6" || norm == "v4") {
        return "v7";
    }
    return {};
}

bool InlandSegmenterAI::load(const std::filesystem::path& model_path,
                             int intra_threads,
                             std::string* err_out,
                             InferenceEp ep) {
    if (!session_.load(model_path, intra_threads, err_out, ep)) {
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
        input_tensor_name_ = "input";
        return false;
    }
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
    const std::vector<int64_t> shape = session_.input_shape(0);
    if (shape.size() == 4u && shape[2] > 0 && shape[3] > 0) {
        input_h_ = static_cast<int>(shape[2]);
        input_w_ = static_cast<int>(shape[3]);
    }
    const std::string probed = session_.input_name(0);
    input_tensor_name_ = probed.empty() ? std::string("input") : probed;
    return true;
}

std::vector<float> InlandSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    return preprocess_frame(bgr_frame, kInputW, kInputH);
}

std::vector<float> InlandSegmenterAI::preprocess_frame(const ImageView& bgr_frame, int input_w, int input_h) {
    Image scratch_bgr;
    std::vector<float> tensor;
    if (!perception::onnx::resize_area_and_pack_nchw_into(bgr_frame, input_w, input_h, scratch_bgr, tensor)) {
        return {};
    }
    return tensor;
}

std::optional<InlandSegResult> InlandSegmenterAI::postprocess_logits(const float* logits,
                                                                     int grid_w,
                                                                     int grid_h,
                                                                     int out_w,
                                                                     int out_h,
                                                                     double white_line_thr,
                                                                     double water_thr,
                                                                     int num_classes,
                                                                     double soil_thr) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0 ||
        (num_classes != 3 && num_classes != 4)) {
        return std::nullopt;
    }

    Image wl_grid;
    Image wa_grid;
    Image so_grid;
    perception::onnx::softmax_threshold_inland(
        logits, grid_w, grid_h, num_classes, white_line_thr, water_thr, soil_thr, wl_grid, wa_grid, so_grid);

    // 仅对水域与耕种土路执行 3x3 十字开运算；严禁对极细白线做开运算。
    Image wa_clean = perception::onnx::morph_open_cross3_u8(wa_grid.view());
    const bool has_soil = (num_classes >= 4 && !so_grid.empty());
    Image so_clean = has_soil ? perception::onnx::morph_open_cross3_u8(so_grid.view()) : Image{};

    // 在原生 480x288 网格预生成按水体擦除后的掩膜并 O(grid_w*grid_h) 精确计数（与 1280x720 后擦除逐像素等价）。
    Image wl_erased_small = wl_grid.clone();
    Image so_erased_small = has_soil ? so_clean.clone() : Image{};
    std::vector<int> rx;
    std::vector<int> ry;
    perception::onnx::build_nearest_repeat_weights(grid_w, grid_h, out_w, out_h, rx, ry);

    int wl_px = 0;
    int wa_px = 0;
    int so_px = 0;
    int land_px = 0;
    for (int y = 0; y < grid_h; ++y) {
        const int wy = ry[static_cast<std::size_t>(y)];
        std::uint8_t* wl_row = wl_erased_small.row(y);
        const std::uint8_t* wa_row = wa_clean.row(y);
        std::uint8_t* so_row = has_soil ? so_erased_small.row(y) : nullptr;
        int r_wl = 0, r_wa = 0, r_so = 0, r_ld = 0;
        for (int x = 0; x < grid_w; ++x) {
            const int wx = rx[static_cast<std::size_t>(x)];
            if (wa_row[x] != 0u) {
                wl_row[x] = 0u;
                if (so_row != nullptr) so_row[x] = 0u;
                r_wa += wx;
                continue;
            }
            const bool is_wl = (wl_row[x] != 0u);
            const bool is_so = (so_row != nullptr && so_row[x] != 0u);
            if (is_wl) r_wl += wx;
            if (is_so) r_so += wx;
            if (!is_wl && !is_so) r_ld += wx;
        }
        wl_px += r_wl * wy;
        wa_px += r_wa * wy;
        so_px += r_so * wy;
        land_px += r_ld * wy;
    }

    InlandSegResult res{};
    res.white_line_mask_small = std::move(wl_grid);
    res.water_mask_small = std::move(wa_clean);
    res.soil_mask_small = std::move(so_clean);
    res.white_line_mask = perception::onnx::upsample_nearest_u8(wl_erased_small.view(), out_w, out_h);
    res.water_mask = perception::onnx::upsample_nearest_u8(res.water_mask_small.view(), out_w, out_h);
    if (has_soil) {
        res.soil_mask = perception::onnx::upsample_nearest_u8(so_erased_small.view(), out_w, out_h);
    }
    res.num_classes = num_classes;
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    const double total = static_cast<double>(out_w) * static_cast<double>(out_h);
    res.white_line_px = wl_px;
    res.water_px = wa_px;
    res.soil_px = so_px;
    res.white_line_ratio = static_cast<double>(wl_px) / total;
    res.water_ratio = static_cast<double>(wa_px) / total;
    res.soil_ratio = static_cast<double>(so_px) / total;
    res.land_ratio = static_cast<double>(land_px) / total;
    res.from_onnx = true;
    return res;
}

Result<InlandSegResult> InlandSegmenterAI::segment_result(const ImageView& bgr_frame,
                                                          int out_w,
                                                          int out_h,
                                                          double white_line_thr,
                                                          double water_thr,
                                                          double soil_thr) const {
    if (!ready()) {
        return Result<InlandSegResult>::failure(ErrorCode::ModelLoadFailed, "inland_seg_v7 not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<InlandSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    const int target_w = (out_w > 0) ? out_w : bgr_frame.width();
    const int target_h = (out_h > 0) ? out_h : bgr_frame.height();

    OnnxScratch& sc = tls_onnx_scratch();
    const auto cached = ScopedFramePerception::try_get_resized_area(bgr_frame, input_w_, input_h_);
    const bool packed = cached.has_value()
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(*cached, sc.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  bgr_frame, input_w_, input_h_, sc.resized_bgr, sc.input_nchw);
    if (!packed) {
        return Result<InlandSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "inland_seg_v7 preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    auto rr = session_.run_float_into_result(in_name, sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("inland_seg_v7", rr.code, rr.error);
        return Result<InlandSegResult>::failure(rr.code, std::move(rr.error));
    }

    int num_classes = 0;
    int grid_h = 0;
    int grid_w = 0;
    if (sc.output_shape.size() == 4u && sc.output_shape[0] == 1 &&
        (sc.output_shape[1] == 3 || sc.output_shape[1] == 4)) {
        num_classes = static_cast<int>(sc.output_shape[1]);
        grid_h = static_cast<int>(sc.output_shape[2]);
        grid_w = static_cast<int>(sc.output_shape[3]);
    } else if (sc.output_shape.size() == 3u && (sc.output_shape[0] == 3 || sc.output_shape[0] == 4)) {
        num_classes = static_cast<int>(sc.output_shape[0]);
        grid_h = static_cast<int>(sc.output_shape[1]);
        grid_w = static_cast<int>(sc.output_shape[2]);
    } else {
        ModelDiagnostics::instance().report_model_error("inland_seg_v7", ErrorCode::ModelShapeMismatch, "bad shape");
        return Result<InlandSegResult>::failure(ErrorCode::ModelShapeMismatch, "unexpected inland_seg_v7 output shape");
    }

    const std::size_t expected =
        static_cast<std::size_t>(num_classes) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || sc.output_buf.size() < expected) {
        ModelDiagnostics::instance().report_model_error("inland_seg_v7", ErrorCode::ModelShapeMismatch, "truncated");
        return Result<InlandSegResult>::failure(ErrorCode::ModelShapeMismatch, "inland_seg_v7 output truncated");
    }
    auto res = postprocess_logits(sc.output_buf.data(), grid_w, grid_h, target_w, target_h,
                                  white_line_thr, water_thr, num_classes, soil_thr);
    if (!res.has_value()) {
        return Result<InlandSegResult>::failure(ErrorCode::ModelInferFailed, "postprocess_logits failed");
    }
    res->src_width = bgr_frame.width();
    res->src_height = bgr_frame.height();
    return Result<InlandSegResult>::success(std::move(*res));
}

std::optional<InlandSegResult> InlandSegmenterAI::segment(const ImageView& bgr_frame,
                                                          int out_w,
                                                          int out_h,
                                                          double white_line_thr,
                                                          double water_thr,
                                                          double soil_thr) const {
    auto res = segment_result(bgr_frame, out_w, out_h, white_line_thr, water_thr, soil_thr);
    return res.ok() ? std::optional<InlandSegResult>(std::move(res.value)) : std::nullopt;
}

// ============================================================================
// 2c. BeachSegmenterAI
// ============================================================================

BeachSegmenterAI::BeachSegmenterAI(BeachSegmenterAI&& other) noexcept
    : session_(std::move(other.session_)),
      inference_count_(other.inference_count_.exchange(0u, std::memory_order_relaxed)) {}

BeachSegmenterAI& BeachSegmenterAI::operator=(BeachSegmenterAI&& other) noexcept {
    if (this != &other) {
        session_ = std::move(other.session_);
        inference_count_.store(other.inference_count_.exchange(0u, std::memory_order_relaxed),
                               std::memory_order_relaxed);
    }
    return *this;
}

bool BeachSegmenterAI::load(const std::filesystem::path& model_path,
                            int intra_threads,
                            std::string* err_out,
                            InferenceEp ep) {
    inference_count_.store(0u, std::memory_order_relaxed);
    return session_.load(model_path, intra_threads, err_out, ep);
}

void BeachSegmenterAI::reset() noexcept {
    session_.reset();
    inference_count_.store(0u, std::memory_order_relaxed);
}

std::vector<float> BeachSegmenterAI::preprocess_frame(const ImageView& bgr_frame) {
    Image scratch_bgr;
    std::vector<float> tensor;
    if (!perception::onnx::resize_area_and_pack_nchw_into(bgr_frame, kInputW, kInputH, scratch_bgr, tensor)) {
        return {};
    }
    return tensor;
}

std::optional<BeachSegResult> BeachSegmenterAI::postprocess_logits(const float* logits,
                                                                   int grid_w,
                                                                   int grid_h,
                                                                   int out_w,
                                                                   int out_h) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0) return std::nullopt;
    const int target_w = (out_w > 0) ? out_w : grid_w;
    const int target_h = (out_h > 0) ? out_h : grid_h;

    Image cls_grid;
    perception::onnx::argmax_4c_grid(logits, grid_w, grid_h, cls_grid);

    std::vector<int> rx;
    std::vector<int> ry;
    perception::onnx::build_nearest_repeat_weights(grid_w, grid_h, target_w, target_h, rx, ry);
    int counts[4] = {0, 0, 0, 0};
    for (int y = 0; y < grid_h; ++y) {
        const int wy = ry[static_cast<std::size_t>(y)];
        if (wy == 0) continue;
        const std::uint8_t* row = cls_grid.row(y);
        int rc[4] = {0, 0, 0, 0};
        for (int x = 0; x < grid_w; ++x) {
            const std::uint8_t cls = row[x];
            rc[(cls < 4u) ? cls : 0u] += rx[static_cast<std::size_t>(x)];
        }
        for (int k = 0; k < 4; ++k) counts[k] += rc[k] * wy;
    }

    BeachSegResult res{};
    res.class_mask = (target_w == grid_w && target_h == grid_h)
                         ? std::move(cls_grid)
                         : perception::onnx::upsample_nearest_u8(cls_grid.view(), target_w, target_h);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    const double total = static_cast<double>(target_w) * static_cast<double>(target_h);
    res.other_ratio = static_cast<double>(counts[0]) / total;
    res.deep_ocean_ratio = static_cast<double>(counts[1]) / total;
    res.shallow_shoal_ratio = static_cast<double>(counts[2]) / total;
    res.beach_sand_ratio = static_cast<double>(counts[3]) / total;
    res.from_onnx = true;
    return res;
}

Result<BeachSegResult> BeachSegmenterAI::segment_result(const ImageView& bgr_frame, int out_w, int out_h) const {
    if (!ready()) {
        return Result<BeachSegResult>::failure(ErrorCode::ModelLoadFailed, "beach_seg not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<BeachSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    const int target_w = (out_w > 0) ? out_w : kInputW;
    const int target_h = (out_h > 0) ? out_h : kInputH;

    OnnxScratch& sc = tls_onnx_scratch();
    const auto cached = ScopedFramePerception::try_get_resized_area(bgr_frame, kInputW, kInputH);
    const bool packed = cached.has_value()
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(*cached, sc.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  bgr_frame, kInputW, kInputH, sc.resized_bgr, sc.input_nchw);
    if (!packed) {
        return Result<BeachSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "beach_seg preprocess failed");
    }

    inference_count_.fetch_add(1u, std::memory_order_relaxed);
    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("beach_seg", rr.code, rr.error);
        return Result<BeachSegResult>::failure(rr.code, std::move(rr.error));
    }

    int grid_h = 0;
    int grid_w = 0;
    if (sc.output_shape.size() == 4u && sc.output_shape[0] == 1 && sc.output_shape[1] == kNumClasses) {
        grid_h = static_cast<int>(sc.output_shape[2]);
        grid_w = static_cast<int>(sc.output_shape[3]);
    } else if (sc.output_shape.size() == 3u && sc.output_shape[0] == kNumClasses) {
        grid_h = static_cast<int>(sc.output_shape[1]);
        grid_w = static_cast<int>(sc.output_shape[2]);
    } else {
        ModelDiagnostics::instance().report_model_error("beach_seg", ErrorCode::ModelShapeMismatch, "bad output shape");
        return Result<BeachSegResult>::failure(ErrorCode::ModelShapeMismatch, "unexpected beach_seg output shape");
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || sc.output_buf.size() < expected) {
        ModelDiagnostics::instance().report_model_error("beach_seg", ErrorCode::ModelShapeMismatch, "truncated output");
        return Result<BeachSegResult>::failure(ErrorCode::ModelShapeMismatch, "beach_seg output truncated");
    }
    auto res = postprocess_logits(sc.output_buf.data(), grid_w, grid_h, target_w, target_h);
    if (!res.has_value()) {
        return Result<BeachSegResult>::failure(ErrorCode::ModelInferFailed, "postprocess_logits failed");
    }
    res->src_width = bgr_frame.width();
    res->src_height = bgr_frame.height();
    return Result<BeachSegResult>::success(std::move(*res));
}

std::optional<BeachSegResult> BeachSegmenterAI::segment(const ImageView& bgr_frame, int out_w, int out_h) const {
    auto res = segment_result(bgr_frame, out_w, out_h);
    return res.ok() ? std::optional<BeachSegResult>(std::move(res.value)) : std::nullopt;
}

// ============================================================================
// 3. FishDetectorOnnx（统一算子库 + 复用缓冲 + 零静默错误）
// ============================================================================

bool FishDetectorOnnx::load(const std::filesystem::path& model_path,
                            int intra_threads,
                            std::string* err_out,
                            InferenceEp ep) {
    return session_.load(model_path, intra_threads, err_out, ep);
}

std::optional<Rect> FishDetectorOnnx::compute_ocean_search_roi(const ImageView& ocean_mask_small,
                                                               int src_w,
                                                               int src_h,
                                                               const FishRoiPreprocessOptions& opts) {
    if (ocean_mask_small.empty() || ocean_mask_small.channels() != 1 || src_w < 16 || src_h < 16) {
        return std::nullopt;
    }
    const int mw = ocean_mask_small.width();
    const int mh = ocean_mask_small.height();
    int min_x = mw, max_x = -1, min_y = mh, max_y = -1, nz = 0;
    for (int y = 0; y < mh; ++y) {
        const std::uint8_t* row = ocean_mask_small.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0u) {
                ++nz;
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }
    }
    if (nz <= 0 || max_x < min_x || max_y < min_y) return std::nullopt;
    if (static_cast<double>(nz) / static_cast<double>(mw * mh) < std::max(0.0, opts.min_ocean_ratio)) {
        return std::nullopt;
    }

    const double sx = static_cast<double>(src_w) / static_cast<double>(mw);
    const double sy = static_cast<double>(src_h) / static_cast<double>(mh);
    const double scale_720 = std::max(0.25, std::min(static_cast<double>(src_w) / 1280.0,
                                                     static_cast<double>(src_h) / 720.0));
    const int pad = std::max(0, static_cast<int>(std::lround(static_cast<double>(opts.pad_px_720) * scale_720)));
    int rx0 = std::clamp(static_cast<int>(std::floor(static_cast<double>(min_x) * sx)) - pad, 0, src_w);
    int ry0 = std::clamp(static_cast<int>(std::floor(static_cast<double>(min_y) * sy)) - pad, 0, src_h);
    int rx1 = std::clamp(static_cast<int>(std::ceil(static_cast<double>(max_x + 1) * sx)) + pad, rx0, src_w);
    int ry1 = std::clamp(static_cast<int>(std::ceil(static_cast<double>(max_y + 1) * sy)) + pad, ry0, src_h);

    const int min_w = std::min(src_w, std::max(64, static_cast<int>(std::lround(opts.min_roi_w_720 * scale_720))));
    const int min_h = std::min(src_h, std::max(64, static_cast<int>(std::lround(opts.min_roi_h_720 * scale_720))));
    if (rx1 - rx0 < min_w) {
        const int cx = (rx0 + rx1) / 2;
        rx0 = std::clamp(cx - min_w / 2, 0, std::max(0, src_w - min_w));
        rx1 = std::min(src_w, rx0 + min_w);
    }
    if (ry1 - ry0 < min_h) {
        const int cy = (ry0 + ry1) / 2;
        ry0 = std::clamp(cy - min_h / 2, 0, std::max(0, src_h - min_h));
        ry1 = std::min(src_h, ry0 + min_h);
    }
    return (rx1 > rx0 && ry1 > ry0) ? std::optional<Rect>(Rect{rx0, ry0, rx1 - rx0, ry1 - ry0}) : std::nullopt;
}

std::vector<float> FishDetectorOnnx::preprocess_letterbox(const ImageView& bgr_frame,
                                                          FishLetterboxMeta* out_meta,
                                                          const FishDetLutTable* lut) {
    std::vector<float> tensor;
    LetterboxGeometry geom{};
    const bool ok = perception::onnx::letterbox_bgr_to_nchw_into(
        bgr_frame, kInputW, kInputH, tensor, &geom, nullptr, 0.0, lut);
    if (out_meta != nullptr) *out_meta = to_fish_meta(geom);
    return ok ? tensor : std::vector<float>{};
}

std::vector<float> FishDetectorOnnx::preprocess_letterbox_roi(const ImageView& bgr_frame,
                                                              const Rect& roi_rect,
                                                              FishLetterboxMeta* out_meta,
                                                              const ImageView& water_mask_small,
                                                              const ImageView& pier_mask_small,
                                                              const FishRoiPreprocessOptions& opts,
                                                              const FishDetLutTable* lut) {
    std::vector<float> tensor;
    LetterboxGeometry geom{};
    double max_scale = 0.0;
    if (opts.max_scale_720 > 0.0 && !bgr_frame.empty()) {
        const double scale_720 = std::max(0.25, std::min(static_cast<double>(bgr_frame.width()) / 1280.0,
                                                         static_cast<double>(bgr_frame.height()) / 720.0));
        max_scale = opts.max_scale_720 / scale_720;
    }
    LetterboxMaskBlendOptions mask_opts{};
    const LetterboxMaskBlendOptions* mask_ptr = nullptr;
    if (opts.suppress_non_water && (!water_mask_small.empty() || !pier_mask_small.empty())) {
        mask_opts.water_mask_small = water_mask_small;
        mask_opts.pier_mask_small = pier_mask_small;
        mask_opts.mask_dilate_small_px = opts.mask_dilate_small_px;
        mask_opts.suppress_blend = static_cast<float>(opts.suppress_blend);
        mask_opts.full_src_w = bgr_frame.width();
        mask_opts.full_src_h = bgr_frame.height();
        mask_ptr = &mask_opts;
    }
    const bool ok = perception::onnx::letterbox_bgr_to_nchw_into(
        bgr_frame, kInputW, kInputH, tensor, &geom, &roi_rect, max_scale, lut, mask_ptr);
    if (out_meta != nullptr) *out_meta = to_fish_meta(geom);
    return ok ? tensor : std::vector<float>{};
}

std::vector<FishDetBox> FishDetectorOnnx::nms_per_class(std::vector<FishDetBox> candidates, double nms_iou) {
    std::vector<YoloBox> tmp;
    tmp.reserve(candidates.size());
    for (const auto& c : candidates) {
        tmp.push_back(YoloBox{c.x1, c.y1, c.x2, c.y2, static_cast<float>(c.score), c.class_id});
    }
    const auto kept = perception::onnx::nms_yolo_boxes(std::move(tmp), nms_iou, true);
    std::vector<FishDetBox> out;
    out.reserve(kept.size());
    for (const auto& b : kept) {
        out.push_back(FishDetBox{b.x1, b.y1, b.x2, b.y2, static_cast<double>(b.score), b.class_id, b.class_id == 1});
    }
    return out;
}

std::vector<FishDetBox> FishDetectorOnnx::decode_output(const float* raw_output,
                                                        const std::vector<int64_t>& out_shape,
                                                        const FishLetterboxMeta& meta,
                                                        double conf_fish,
                                                        double conf_gold,
                                                        double nms_iou) {
    const std::array<float, 2> per_cls = {static_cast<float>(conf_fish), static_cast<float>(conf_gold)};
    const auto boxes = perception::onnx::decode_yolo_ultralytics(
        raw_output, out_shape, from_fish_meta(meta), static_cast<float>(conf_fish), nms_iou, 2, per_cls, true);
    std::vector<FishDetBox> out;
    out.reserve(boxes.size());
    for (const auto& b : boxes) {
        out.push_back(FishDetBox{b.x1, b.y1, b.x2, b.y2, static_cast<double>(b.score), b.class_id, b.class_id == 1});
    }
    return out;
}

Result<std::vector<FishDetBox>> FishDetectorOnnx::detect_result(const ImageView& bgr_frame,
                                                                double conf_fish,
                                                                double conf_gold,
                                                                double nms_iou) const {
    if (!ready()) {
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::ModelLoadFailed, "fish_det not loaded");
    }
    FishDetLutTable lut_table{};
    const FishDetLutTable* lut_ptr = nullptr;
    if (lut_controller_.is_enabled()) {
        lut_table = lut_controller_.observe_and_get_lut(bgr_frame, {}, {});
        if (!lut_table.is_identity) lut_ptr = &lut_table;
    }

    OnnxScratch& sc = tls_onnx_scratch();
    LetterboxGeometry geom{};
    if (!perception::onnx::letterbox_bgr_to_nchw_into(
            bgr_frame, kInputW, kInputH, sc.input_nchw, &geom, nullptr, 0.0, lut_ptr)) {
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::PerceptionEmptyFrame, "fish_det preprocess failed");
    }
    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "output0", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("fish_det", rr.code, rr.error);
        return Result<std::vector<FishDetBox>>::failure(rr.code, std::move(rr.error));
    }
    if (!validate_output_elements(sc.output_buf, sc.output_shape)) {
        ModelDiagnostics::instance().report_model_error("fish_det", ErrorCode::ModelShapeMismatch, "invalid output tensor");
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::ModelShapeMismatch, "invalid fish_det output");
    }
    return Result<std::vector<FishDetBox>>::success(
        decode_output(sc.output_buf.data(), sc.output_shape, to_fish_meta(geom), conf_fish, conf_gold, nms_iou));
}

std::vector<FishDetBox> FishDetectorOnnx::detect(const ImageView& bgr_frame,
                                                 double conf_fish,
                                                 double conf_gold,
                                                 double nms_iou,
                                                 bool* infer_ok) const {
    if (infer_ok != nullptr) *infer_ok = false;
    auto res = detect_result(bgr_frame, conf_fish, conf_gold, nms_iou);
    if (!res.ok()) return {};
    if (infer_ok != nullptr) *infer_ok = true;
    return std::move(res.value);
}

Result<std::vector<FishDetBox>> FishDetectorOnnx::detect_in_roi_result(
    const ImageView& bgr_frame,
    const Rect& roi_rect,
    double conf_fish,
    double conf_gold,
    double nms_iou,
    const ImageView& water_mask_small,
    const ImageView& pier_mask_small,
    const FishRoiPreprocessOptions& opts) const {
    if (!ready()) {
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::ModelLoadFailed, "fish_det not loaded");
    }
    FishDetLutTable lut_table{};
    const FishDetLutTable* lut_ptr = nullptr;
    if (lut_controller_.is_enabled()) {
        lut_table = lut_controller_.observe_and_get_lut(bgr_frame, roi_rect, water_mask_small);
        if (!lut_table.is_identity) lut_ptr = &lut_table;
    }

    double max_scale = 0.0;
    if (opts.max_scale_720 > 0.0 && !bgr_frame.empty()) {
        const double scale_720 = std::max(0.25, std::min(static_cast<double>(bgr_frame.width()) / 1280.0,
                                                         static_cast<double>(bgr_frame.height()) / 720.0));
        max_scale = opts.max_scale_720 / scale_720;
    }
    LetterboxMaskBlendOptions mask_opts{};
    const LetterboxMaskBlendOptions* mask_ptr = nullptr;
    if (opts.suppress_non_water && (!water_mask_small.empty() || !pier_mask_small.empty())) {
        mask_opts.water_mask_small = water_mask_small;
        mask_opts.pier_mask_small = pier_mask_small;
        mask_opts.mask_dilate_small_px = opts.mask_dilate_small_px;
        mask_opts.suppress_blend = static_cast<float>(opts.suppress_blend);
        mask_opts.full_src_w = bgr_frame.width();
        mask_opts.full_src_h = bgr_frame.height();
        mask_ptr = &mask_opts;
    }

    OnnxScratch& sc = tls_onnx_scratch();
    LetterboxGeometry geom{};
    if (!perception::onnx::letterbox_bgr_to_nchw_into(
            bgr_frame, kInputW, kInputH, sc.input_nchw, &geom, &roi_rect, max_scale, lut_ptr, mask_ptr)) {
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::PerceptionEmptyFrame, "fish_det roi preprocess failed");
    }
    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "output0", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("fish_det", rr.code, rr.error);
        return Result<std::vector<FishDetBox>>::failure(rr.code, std::move(rr.error));
    }
    if (!validate_output_elements(sc.output_buf, sc.output_shape)) {
        ModelDiagnostics::instance().report_model_error("fish_det", ErrorCode::ModelShapeMismatch, "invalid roi output");
        return Result<std::vector<FishDetBox>>::failure(ErrorCode::ModelShapeMismatch, "invalid fish_det output");
    }
    return Result<std::vector<FishDetBox>>::success(
        decode_output(sc.output_buf.data(), sc.output_shape, to_fish_meta(geom), conf_fish, conf_gold, nms_iou));
}

std::vector<FishDetBox> FishDetectorOnnx::detect_in_roi(const ImageView& bgr_frame,
                                                        const Rect& roi_rect,
                                                        double conf_fish,
                                                        double conf_gold,
                                                        double nms_iou,
                                                        const ImageView& water_mask_small,
                                                        const ImageView& pier_mask_small,
                                                        const FishRoiPreprocessOptions& opts,
                                                        bool* infer_ok) const {
    if (infer_ok != nullptr) *infer_ok = false;
    auto res = detect_in_roi_result(
        bgr_frame, roi_rect, conf_fish, conf_gold, nms_iou, water_mask_small, pier_mask_small, opts);
    if (!res.ok()) return {};
    if (infer_ok != nullptr) *infer_ok = true;
    return std::move(res.value);
}

std::vector<FishDetBox> FishDetectorOnnx::detect_with_ocean_mask(const ImageView& bgr_frame,
                                                                 const ImageView& ocean_mask_small,
                                                                 const ImageView& pier_mask_small,
                                                                 double conf_fish,
                                                                 double conf_gold,
                                                                 double nms_iou,
                                                                 bool fallback_full_frame,
                                                                 const FishRoiPreprocessOptions& opts,
                                                                 Rect* out_used_roi,
                                                                 bool* infer_ok) const {
    if (infer_ok != nullptr) *infer_ok = false;
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) return {};
    if (const auto roi = compute_ocean_search_roi(ocean_mask_small, bgr_frame.width(), bgr_frame.height(), opts);
        roi.has_value()) {
        if (out_used_roi != nullptr) *out_used_roi = *roi;
        return detect_in_roi(
            bgr_frame, *roi, conf_fish, conf_gold, nms_iou, ocean_mask_small, pier_mask_small, opts, infer_ok);
    }
    if (!fallback_full_frame) {
        if (infer_ok != nullptr) *infer_ok = true;
        return {};
    }
    if (out_used_roi != nullptr) *out_used_roi = Rect{0, 0, bgr_frame.width(), bgr_frame.height()};
    return detect(bgr_frame, conf_fish, conf_gold, nms_iou, infer_ok);
}

// ============================================================================
// 3b. BeachDetectorAI（15 类全图与裁窗共用统一算子库）
// ============================================================================

const char* beach_class_to_string(int class_id) noexcept {
    switch (class_id) {
    case kBeachClassShrimp: return "shrimp";
    case kBeachClassCrab: return "crab";
    case kBeachClassHermitCrab: return "hermit_crab";
    case kBeachClassSeaUrchin: return "sea_urchin";
    case kBeachClassShell: return "shell";
    case kBeachClassLangoustine: return "langoustine";
    case kBeachClassLangoustineFront: return "langoustine_front";
    case kBeachClassClawedLobster: return "clawed_lobster";
    case kBeachClassClawedLobsterFront: return "clawed_lobster_front";
    case kBeachClassClawedLobsterRaised: return "clawed_lobster_raised";
    case kBeachClassSpinyLobster: return "spiny_lobster";
    case kBeachClassUnknown: return "unknown";
    case kBeachClassOther: return "other";
    case kBeachClassFishShadow: return "fish_shadow";
    case kBeachClassReefRock: return "reef_rock";
    default: return "unknown";
    }
}

BeachDetectorAI::BeachDetectorAI(int default_input_w, int default_input_h) noexcept
    : default_input_w_(std::max(32, default_input_w)),
      default_input_h_(std::max(32, default_input_h)),
      input_w_(std::max(32, default_input_w)),
      input_h_(std::max(32, default_input_h)) {}

bool BeachDetectorAI::load(const std::filesystem::path& model_path,
                           int intra_threads,
                           std::string* err_out,
                           InferenceEp ep) {
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
    if (!session_.load(model_path, intra_threads, err_out, ep)) return false;
    const std::vector<int64_t> shape = session_.input_shape(0);
    if (shape.size() == 4u && shape[2] > 0 && shape[3] > 0) {
        input_h_ = static_cast<int>(shape[2]);
        input_w_ = static_cast<int>(shape[3]);
    }
    return true;
}

void BeachDetectorAI::reset() noexcept {
    session_.reset();
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
}

Rect BeachDetectorAI::compute_crop_rect(int frame_w, int frame_h, Point center_xy, int crop_size) noexcept {
    if (frame_w <= 0 || frame_h <= 0) return {};
    const int min_dim = std::min(frame_w, frame_h);
    const int side = std::clamp(crop_size, std::min(128, min_dim), min_dim);
    const int cx0 = std::clamp(center_xy.x - side / 2, 0, std::max(0, frame_w - side));
    const int cy0 = std::clamp(center_xy.y - side / 2, 0, std::max(0, frame_h - side));
    return Rect{cx0, cy0, side, side};
}

std::vector<float> BeachDetectorAI::letterbox_bgr(const ImageView& bgr_frame,
                                                  int input_w,
                                                  int input_h,
                                                  BeachLetterboxMeta* out_meta,
                                                  int offset_x,
                                                  int offset_y,
                                                  int clip_w,
                                                  int clip_h) {
    std::vector<float> tensor;
    LetterboxGeometry geom{};
    const bool ok = perception::onnx::letterbox_bgr_to_nchw_into(
        bgr_frame, input_w, input_h, tensor, &geom, nullptr, 0.0, nullptr, nullptr, offset_x, offset_y, clip_w, clip_h);
    if (out_meta != nullptr) *out_meta = to_beach_meta(geom);
    return ok ? tensor : std::vector<float>{};
}

std::vector<BeachDetection> BeachDetectorAI::nms_per_class(std::vector<BeachDetection> candidates, float nms_iou) {
    std::vector<YoloBox> tmp;
    tmp.reserve(candidates.size());
    for (const auto& c : candidates) {
        tmp.push_back(YoloBox{c.x1, c.y1, c.x2, c.y2, c.confidence, c.class_id});
    }
    const auto kept = perception::onnx::nms_yolo_boxes(std::move(tmp), static_cast<double>(nms_iou), true);
    std::vector<BeachDetection> out;
    out.reserve(kept.size());
    for (const auto& b : kept) {
        out.push_back(BeachDetection{
            b.class_id, b.score, b.x1, b.y1, b.x2, b.y2, is_beach_lobster_warning(b.class_id) ? b.class_id : -1});
    }
    return out;
}

std::vector<BeachDetection> BeachDetectorAI::decode_yolo15(const float* raw_output,
                                                           const std::vector<int64_t>& out_shape,
                                                           const BeachLetterboxMeta& meta,
                                                           float conf,
                                                           float nms_iou) {
    const auto boxes = perception::onnx::decode_yolo_ultralytics(
        raw_output, out_shape, from_beach_meta(meta), conf, static_cast<double>(nms_iou), kNumClasses, {}, true);
    std::vector<BeachDetection> out;
    out.reserve(boxes.size());
    for (const auto& b : boxes) {
        out.push_back(BeachDetection{
            b.class_id, b.score, b.x1, b.y1, b.x2, b.y2, is_beach_lobster_warning(b.class_id) ? b.class_id : -1});
    }
    return out;
}

Result<std::vector<BeachDetection>> BeachDetectorAI::detect_result(const ImageView& bgr_frame,
                                                                   float conf,
                                                                   float nms_iou) const {
    if (!ready()) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::ModelLoadFailed, "beachcombing_det not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    OnnxScratch& sc = tls_onnx_scratch();
    LetterboxGeometry geom{};
    if (!perception::onnx::letterbox_bgr_to_nchw_into(
            bgr_frame, input_w_, input_h_, sc.input_nchw, &geom, nullptr, 0.0, nullptr, nullptr,
            0, 0, bgr_frame.width(), bgr_frame.height())) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::PerceptionEmptyFrame, "beachcombing preprocess failed");
    }
    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "output0", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("beachcombing_det", rr.code, rr.error);
        return Result<std::vector<BeachDetection>>::failure(rr.code, std::move(rr.error));
    }
    if (!validate_output_elements(sc.output_buf, sc.output_shape)) {
        ModelDiagnostics::instance().report_model_error("beachcombing_det", ErrorCode::ModelShapeMismatch, "invalid output");
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::ModelShapeMismatch, "invalid beachcombing_det output");
    }
    return Result<std::vector<BeachDetection>>::success(
        decode_yolo15(sc.output_buf.data(), sc.output_shape, to_beach_meta(geom), conf, nms_iou));
}

std::vector<BeachDetection> BeachDetectorAI::detect(const ImageView& bgr_frame, float conf, float nms_iou) const {
    auto res = detect_result(bgr_frame, conf, nms_iou);
    return res.ok() ? std::move(res.value) : std::vector<BeachDetection>{};
}

Result<std::vector<BeachDetection>> BeachDetectorAI::detect_crop_result(const ImageView& bgr_frame,
                                                                        Point center_xy,
                                                                        int crop_size,
                                                                        float conf,
                                                                        float nms_iou) const {
    if (!ready()) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::ModelLoadFailed, "beachcombing_det_crop not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    const Rect crop_rect = compute_crop_rect(bgr_frame.width(), bgr_frame.height(), center_xy, crop_size);
    const ImageView sub = bgr_frame.subview(crop_rect);
    if (sub.empty()) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::PerceptionEmptyFrame, "empty crop rect");
    }
    OnnxScratch& sc = tls_onnx_scratch();
    LetterboxGeometry geom{};
    if (!perception::onnx::letterbox_bgr_to_nchw_into(
            sub, input_w_, input_h_, sc.input_nchw, &geom, nullptr, 0.0, nullptr, nullptr,
            crop_rect.x, crop_rect.y, bgr_frame.width(), bgr_frame.height())) {
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::PerceptionEmptyFrame, "crop preprocess failed");
    }
    const std::vector<int64_t> in_shape = {1, 3, input_h_, input_w_};
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "output0", sc.output_buf, sc.output_shape);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("beachcombing_det_crop", rr.code, rr.error);
        return Result<std::vector<BeachDetection>>::failure(rr.code, std::move(rr.error));
    }
    if (!validate_output_elements(sc.output_buf, sc.output_shape)) {
        ModelDiagnostics::instance().report_model_error("beachcombing_det_crop", ErrorCode::ModelShapeMismatch, "invalid output");
        return Result<std::vector<BeachDetection>>::failure(ErrorCode::ModelShapeMismatch, "invalid crop output");
    }
    return Result<std::vector<BeachDetection>>::success(
        decode_yolo15(sc.output_buf.data(), sc.output_shape, to_beach_meta(geom), conf, nms_iou));
}

std::vector<BeachDetection> BeachDetectorAI::detect_crop(const ImageView& bgr_frame,
                                                         Point center_xy,
                                                         int crop_size,
                                                         float conf,
                                                         float nms_iou) const {
    auto res = detect_crop_result(bgr_frame, center_xy, crop_size, conf, nms_iou);
    return res.ok() ? std::move(res.value) : std::vector<BeachDetection>{};
}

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
    opts.nnapi_cache_path = reg_cfg.nnapi_cache_path;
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
           " chop_viewgen_seg=" + format_model_status_tag(chop_viewgen_seg);
}

CoastalAiBundle::CoastalAiBundle() {
    ModelRegistry::BoundModels bound{
        &reticle, &segmenter, &fish, &inland_seg, &beach_seg, &beach_det, &beach_crop_det, &chop_tile, &chop_viewgen};
    registry_ = std::make_unique<ModelRegistry>(bound);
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

    // #836: reticle_cls 为极小分类网络，多核设备上封顶 2 线程以降低线程池同步开销（同时保持 allow_spinning=0）。
    load_one(ModelId::ReticleCls, std::min(2, safe_cfg.single_model_threads()));
    load_one(ModelId::CoastalSeg, safe_cfg.parallel_seg_threads());
    load_one(ModelId::FishDet, safe_cfg.parallel_fish_threads());
    load_one(ModelId::InlandSeg, safe_cfg.single_model_threads());
    if (opts.enable_beach_seg) {
        load_one(ModelId::BeachSeg, safe_cfg.single_model_threads());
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

    if (opts.skip_seg_when_cached && has_valid_prev) {
        out.seg = *prev_or_cached_seg;
        out.reused_cached_seg = true;
        if (fish.ready()) {
            const auto ft0 = std::chrono::steady_clock::now();
            Rect used_roi{};
            out.fish_boxes = fish.detect_with_ocean_mask(
                bgr_frame, prev_or_cached_seg->ocean_mask.view(), prev_or_cached_seg->pier_mask.view(),
                opts.conf_fish, opts.conf_gold, opts.nms_iou, opts.fallback_full_frame_if_no_roi,
                opts.roi_opts, &used_roi);
            if (!used_roi.empty()) out.fish_search_roi = used_roi;
            out.fish_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ft0).count();
        }
        out.total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - total_t0).count();
        return out;
    }

    const bool can_seg = segmenter.ready();
    const bool can_fish = fish.ready();
    if (!can_seg && !can_fish) return out;

    FishRoiPreprocessOptions prev_roi_opts = opts.roi_opts;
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
                opts.roi_opts, &used_roi);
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
