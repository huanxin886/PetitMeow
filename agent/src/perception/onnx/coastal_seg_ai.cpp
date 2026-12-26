#include "petit/perception/onnx/coastal_models.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/reticle_tiny_classifier.hpp"

namespace petit {
namespace {

using perception::onnx::ModelDiagnostics;
using perception::onnx::OnnxScratch;
using perception::onnx::ScopedFramePerception;
using perception::onnx::tls_onnx_scratch;

// 环境变量开关：默认启用内置零 ORT 纯 C++ 极速分类器；设为 "ort" 时回退原 OrtSession 便于 A/B 对照。
ReticleClassifierAI::Backend resolve_default_reticle_backend() noexcept {
    const auto raw = common::get_runtime_env("PETIT_RETICLE_CLS_BACKEND");
    if (!raw.has_value() || raw->empty()) {
        return ReticleClassifierAI::Backend::BuiltinTiny;
    }
    const std::string norm = common::to_lower_ascii(common::compact_ascii_ws(*raw));
    if (norm == "ort" || norm == "onnx") {
        return ReticleClassifierAI::Backend::Ort;
    }
    return ReticleClassifierAI::Backend::BuiltinTiny;
}

// 零 ORT 轻量校验模型文件基本完整性：过滤空文件与测试用残缺 protobuf stub（< 4 KB），
// 确保 ModelRegistry 在变体损坏时保持与原 ORT 路径一致的自动回退语义，同时免去 26 MB ORT Session 建毁。
bool validate_reticle_model_file_for_builtin(const std::filesystem::path& model_path,
                                             std::string* err_out) {
    if (model_path.empty()) {
        if (err_out != nullptr) *err_out = "reticle_cls model path is empty";
        return false;
    }
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(model_path);
    // 真实 reticle_cls.onnx (~224 KB) 与 reticle_cls_int8.onnx (~71 KB) 均远大于 4 KB。
    if (!desc.exists || !desc.has_magic_ok || desc.size_bytes < 4096u) {
        if (err_out != nullptr) *err_out = "reticle_cls model missing, truncated, or invalid ONNX header";
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// 1. ReticleClassifierAI
// ============================================================================

ReticleClassifierAI::ReticleClassifierAI() noexcept
    : backend_(resolve_default_reticle_backend()) {}

const char* reticle_class_to_string(ReticleClass cls) noexcept {
    switch (cls) {
    case ReticleClass::None: return "none";
    case ReticleClass::Miss: return "miss";
    case ReticleClass::Solid: return "solid";
    case ReticleClass::Red: return "red";
    default: return "none";
    }
}

void ReticleClassifierAI::load_builtin(int intra_threads) noexcept {
    session_.reset();
    builtin_loaded_ = true;
    builtin_threads_ = std::max(1, intra_threads);
}

bool ReticleClassifierAI::load(const std::filesystem::path& model_path,
                               int intra_threads,
                               std::string* err_out,
                               InferenceEp ep) {
    if (backend_ == Backend::Ort) {
        builtin_loaded_ = false;
        builtin_threads_ = 0;
        return session_.load(model_path, intra_threads, err_out, ep);
    }
    session_.reset();
    builtin_loaded_ = false;
    builtin_threads_ = 0;
    if (!validate_reticle_model_file_for_builtin(model_path, err_out)) {
        return false;
    }
    builtin_loaded_ = true;
    builtin_threads_ = std::max(1, intra_threads);
    return true;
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
    if (builtin_loaded_) {
        const bool need_telem = (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled());
        const bool need_clock = (outcome_hook_ != nullptr || need_telem);
        const auto t0 = need_clock ? std::chrono::steady_clock::now()
                                   : std::chrono::steady_clock::time_point{};
        auto res = ReticleTinyClassifier::classify_result(bgr_frame, cx, cy, ui_scale, vertical_scale);
        double elapsed_ms = 0.0;
        if (need_clock) {
            elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
        if (outcome_hook_ != nullptr) {
            outcome_hook_(outcome_ctx_, res.ok(), elapsed_ms);
        }
        if (need_telem && res.ok()) {
            telemetry_observer_->observe_classification(
                perception::onnx::ModelId::ReticleCls,
                perception::onnx::ClassificationObservation{
                    static_cast<int>(res.value.label), res.value.confidence, elapsed_ms});
        }
        return res;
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
    double ort_ms = 0.0;
    auto rr = session_.run_float_into_result("input", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &ort_ms);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("reticle_cls", rr.code, rr.error);
        return Result<ReticleClassification>::failure(rr.code, std::move(rr.error));
    }
    auto decoded = decode_logits(sc.output_buf.data(), sc.output_buf.size());
    if (!decoded.has_value()) {
        ModelDiagnostics::instance().report_model_error("reticle_cls", ErrorCode::ModelShapeMismatch, "invalid logits");
        return Result<ReticleClassification>::failure(ErrorCode::ModelShapeMismatch, "invalid reticle logits");
    }
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        telemetry_observer_->observe_classification(
            perception::onnx::ModelId::ReticleCls,
            perception::onnx::ClassificationObservation{
                static_cast<int>(decoded->label), decoded->confidence, ort_ms});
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
    unified_.reset();
    return session_.load(model_path, intra_threads, err_out, ep);
}

bool CoastalSegmenterAI::load_unified_ncnn(const std::filesystem::path& param_path,
                                           const std::filesystem::path& bin_path,
                                           int intra_threads,
                                           std::string* err_out) {
    session_.reset();
    return unified_.load_ncnn(param_path, bin_path, intra_threads, err_out);
}

bool CoastalSegmenterAI::load_unified_onnx(const std::filesystem::path& model_path,
                                           int intra_threads,
                                           std::string* err_out,
                                           InferenceEp ep) {
    session_.reset();
    return unified_.load_onnx(model_path, intra_threads, err_out, ep);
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
    if (unified_.ready()) {
        auto ures = unified_.segment_result(bgr_frame, out_w, out_h);
        if (!ures.ok()) {
            return Result<CoastalSegResult>::failure(ures.code, std::move(ures.error));
        }
        CoastalSegResult out{};
        out.ocean_mask = std::move(ures.value.deep_ocean_mask);
        out.pier_mask = std::move(ures.value.wooden_pier_mask);
        out.shallow_shoal_mask = std::move(ures.value.shallow_shoal_mask);
        out.beach_sand_mask = std::move(ures.value.beach_sand_mask);
        out.ocean_ratio = ures.value.deep_ocean_ratio;
        out.pier_ratio = ures.value.wooden_pier_ratio;
        out.land_ratio = std::max(0.0, 1.0 - out.ocean_ratio - out.pier_ratio);
        out.src_width = ures.value.src_width;
        out.src_height = ures.value.src_height;
        out.grid_width = ures.value.grid_width;
        out.grid_height = ures.value.grid_height;
        out.from_onnx = true;
        out.is_unified_5class = true;
        return Result<CoastalSegResult>::success(std::move(out));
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
    double ort_ms = 0.0;
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &ort_ms);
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
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            sc.output_buf.data(), 3, grid_w, grid_h);
        const double fg_ratio = std::clamp(res->ocean_ratio + res->pier_ratio, 0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::CoastalSeg,
            perception::onnx::SegObservation{fg_ratio, unc.mean_norm_entropy, unc.low_conf_ratio, ort_ms});
    }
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
    ncnn_session_.reset();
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

bool InlandSegmenterAI::load_ncnn(const std::filesystem::path& param_path,
                                  const std::filesystem::path& bin_path,
                                  int intra_threads,
                                  std::string* err_out) {
    session_.reset();
    if (!ncnn_session_.load(param_path, bin_path, intra_threads, err_out, default_input_w_, default_input_h_, 3)) {
        input_w_ = default_input_w_;
        input_h_ = default_input_h_;
        input_tensor_name_ = "input";
        return false;
    }
    input_w_ = default_input_w_;
    input_h_ = default_input_h_;
    const std::vector<int64_t> shape = ncnn_session_.input_shape(0);
    if (shape.size() == 4u && shape[2] > 0 && shape[3] > 0) {
        input_h_ = static_cast<int>(shape[2]);
        input_w_ = static_cast<int>(shape[3]);
    }
    const std::string probed = ncnn_session_.input_name(0);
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
    double ort_ms = 0.0;
    auto rr = ncnn_session_.loaded()
                  ? ncnn_session_.run_float_into_result(
                        in_name, sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &ort_ms)
                  : session_.run_float_into_result(
                        in_name, sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &ort_ms);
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
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            sc.output_buf.data(), num_classes, grid_w, grid_h);
        const double fg_ratio = std::clamp(res->white_line_ratio + res->water_ratio + res->soil_ratio, 0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::InlandSeg,
            perception::onnx::SegObservation{fg_ratio, unc.mean_norm_entropy, unc.low_conf_ratio, ort_ms});
    }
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
      inference_count_(other.inference_count_.exchange(0u, std::memory_order_relaxed)),
      telemetry_observer_(std::exchange(other.telemetry_observer_, nullptr)) {}

BeachSegmenterAI& BeachSegmenterAI::operator=(BeachSegmenterAI&& other) noexcept {
    if (this != &other) {
        session_ = std::move(other.session_);
        inference_count_.store(other.inference_count_.exchange(0u, std::memory_order_relaxed),
                               std::memory_order_relaxed);
        telemetry_observer_ = std::exchange(other.telemetry_observer_, nullptr);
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
    double ort_ms = 0.0;
    auto rr = session_.run_float_into_result("images", sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &ort_ms);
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
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            sc.output_buf.data(), kNumClasses, grid_w, grid_h);
        const double fg_ratio =
            std::clamp(res->deep_ocean_ratio + res->shallow_shoal_ratio + res->beach_sand_ratio, 0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::BeachSeg,
            perception::onnx::SegObservation{fg_ratio, unc.mean_norm_entropy, unc.low_conf_ratio, ort_ms});
    }
    return Result<BeachSegResult>::success(std::move(*res));
}

std::optional<BeachSegResult> BeachSegmenterAI::segment(const ImageView& bgr_frame, int out_w, int out_h) const {
    auto res = segment_result(bgr_frame, out_w, out_h);
    return res.ok() ? std::optional<BeachSegResult>(std::move(res.value)) : std::nullopt;
}


} // namespace petit
