#include "petit/perception/onnx/coastal_models.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace petit {
namespace {

using perception::onnx::LetterboxGeometry;
using perception::onnx::LetterboxMaskBlendOptions;
using perception::onnx::ModelDiagnostics;
using perception::onnx::OnnxScratch;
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

} // namespace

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


} // namespace petit
