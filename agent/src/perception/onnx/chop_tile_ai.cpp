#include "petit/perception/onnx/chop_tile_segmenter.hpp"

#include <algorithm>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

namespace petit {

Result<void> ChopTileSegmenterAI::load_result(const std::filesystem::path& model_path,
                                              int intra_threads,
                                              InferenceEp ep) {
    return perception::onnx::load_ort_session_with_input_name(
        session_, input_tensor_name_, "input", model_path, intra_threads, ep);
}

bool ChopTileSegmenterAI::load(const std::filesystem::path& model_path,
                               int intra_threads,
                               std::string* err_out,
                               InferenceEp ep) {
    auto res = load_result(model_path, intra_threads, ep);
    if (!res.ok()) {
        if (err_out != nullptr) *err_out = res.error;
        return false;
    }
    if (err_out != nullptr) err_out->clear();
    return true;
}

bool ChopTileSegmenterAI::load_from_resolver(const ResourceResolver& resolver,
                                             std::string_view precision_pref,
                                             int intra_threads,
                                             std::vector<std::string>* diag_warnings,
                                             std::string* resolved_filename_out,
                                             InferenceEp ep) {
    perception::onnx::ModelRegistry::BoundModels bound{};
    bound.chop_tile_seg = this;
    return perception::onnx::load_single_model_from_resolver(
        perception::onnx::ModelId::ChopTileSeg,
        bound,
        resolver,
        precision_pref,
        intra_threads,
        diag_warnings,
        resolved_filename_out,
        ep);
}

std::vector<float> ChopTileSegmenterAI::preprocess_frame(const ImageView& bgr_frame,
                                                         int input_w,
                                                         int input_h) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || input_w <= 0 || input_h <= 0) {
        return {};
    }
    Image scratch_bgr;
    std::vector<float> blob;
    if (!perception::onnx::resize_area_and_pack_nchw_into(bgr_frame, input_w, input_h, scratch_bgr, blob)) {
        return {};
    }
    return blob;
}

void ChopTileSegmenterAI::apply_chop_hud_and_player_mask(Image& mask, const CoordMapper* mapper) {
    if (mask.empty() || mask.channels() != 1) return;
    perception::onnx::apply_chop_hud_and_player_mask_grid(mask, mask.width(), mask.height(), mapper);
}

std::optional<ChopTileSegResult> ChopTileSegmenterAI::postprocess_logits(const float* logits,
                                                                         int grid_w,
                                                                         int grid_h,
                                                                         int out_w,
                                                                         int out_h,
                                                                         double tile_thr,
                                                                         double soil_thr,
                                                                         bool mask_hud_and_player,
                                                                         const CoordMapper* mapper,
                                                                         double grow_thr) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }

    // 1. 原生 480x288 网格直接产出双阈值滞后状态图与耕土掩膜（零 float 概率图与零 double std::exp）。
    Image tile_state;
    Image soil_small;
    perception::onnx::softmax_threshold_chop_grid(
        logits, grid_w, grid_h, tile_thr, grow_thr, soil_thr, tile_state, soil_small);

    // 2. 在原生 480x288 网格执行 HUD/角色立绘遮罩擦除与 8-连通滞后 BFS（计算量降 6.67 倍，零整图拷贝）。
    if (mask_hud_and_player) {
        perception::onnx::apply_chop_hud_and_player_mask_grid(tile_state, out_w, out_h, mapper);
    }
    Image tile_small = perception::onnx::hysteresis_8conn_from_state_u8(tile_state.view());

    // 3. 稀疏行最近邻上采样至目标分辨率并融合统计非零像素。
    ChopTileSegResult res{};
    res.tile_mask = perception::onnx::upsample_nearest_u8(tile_small.view(), out_w, out_h, &res.tile_px);
    res.soil_mask = perception::onnx::upsample_nearest_u8(soil_small.view(), out_w, out_h, &res.soil_px);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    res.from_onnx = true;
    return res;
}

Result<ChopTileSegResult> ChopTileSegmenterAI::segment_from_resized_result(
    const ImageView& resized_bgr_480x288,
    int src_w,
    int src_h,
    int out_w,
    int out_h,
    double tile_thr,
    double soil_thr,
    bool mask_hud_and_player,
    const CoordMapper* mapper,
    double grow_thr) const {
    if (!ready()) {
        return Result<ChopTileSegResult>::failure(ErrorCode::ModelLoadFailed, "chop_tile_seg not loaded");
    }
    if (resized_bgr_480x288.empty() || resized_bgr_480x288.channels() < 3) {
        return Result<ChopTileSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    const int target_w = (out_w > 0) ? out_w : std::max(1, src_w);
    const int target_h = (out_h > 0) ? out_h : std::max(1, src_h);

    perception::onnx::OnnxScratch& scratch = perception::onnx::tls_onnx_scratch();
    const bool packed = (resized_bgr_480x288.width() == kInputW && resized_bgr_480x288.height() == kInputH)
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(resized_bgr_480x288, scratch.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  resized_bgr_480x288, kInputW, kInputH, scratch.resized_bgr, scratch.input_nchw);
    if (!packed) {
        return Result<ChopTileSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    double ort_ms = 0.0;
    auto run_res = session_.run_float_into_result(
        in_name, scratch.input_nchw.data(), in_shape, "logits", scratch.output_buf, scratch.output_shape, &ort_ms);
    if (!run_res.ok()) {
        perception::onnx::ModelDiagnostics::instance().report_model_error("chop_tile_seg", run_res.code, run_res.error);
        return Result<ChopTileSegResult>::failure(run_res.code, std::move(run_res.error));
    }

    int grid_h = 0;
    int grid_w = 0;
    const auto& out_shape = scratch.output_shape;
    if (out_shape.size() == 4u && out_shape[0] == 1 && out_shape[1] >= kNumClasses) {
        grid_h = static_cast<int>(out_shape[2]);
        grid_w = static_cast<int>(out_shape[3]);
    } else if (out_shape.size() == 3u && out_shape[0] >= kNumClasses) {
        grid_h = static_cast<int>(out_shape[1]);
        grid_w = static_cast<int>(out_shape[2]);
    } else {
        perception::onnx::ModelDiagnostics::instance().report_model_error(
            "chop_tile_seg", ErrorCode::ModelShapeMismatch, "unexpected chop_tile_seg output shape");
        return Result<ChopTileSegResult>::failure(ErrorCode::ModelShapeMismatch, "unexpected output shape");
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || scratch.output_buf.size() < expected) {
        perception::onnx::ModelDiagnostics::instance().report_model_error(
            "chop_tile_seg", ErrorCode::ModelShapeMismatch, "chop_tile_seg output tensor truncated");
        return Result<ChopTileSegResult>::failure(ErrorCode::ModelShapeMismatch, "output tensor truncated");
    }

    auto res = postprocess_logits(scratch.output_buf.data(), grid_w, grid_h, target_w, target_h,
                                  tile_thr, soil_thr, mask_hud_and_player, mapper, grow_thr);
    if (!res.has_value()) {
        return Result<ChopTileSegResult>::failure(ErrorCode::ModelInferFailed, "postprocess_logits failed");
    }
    res->src_width = src_w;
    res->src_height = src_h;
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            scratch.output_buf.data(), kNumClasses, grid_w, grid_h);
        const double total = std::max(1.0, static_cast<double>(target_w) * static_cast<double>(target_h));
        const double fg_ratio = std::clamp(static_cast<double>(res->tile_px + res->soil_px) / total, 0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::ChopTileSeg,
            perception::onnx::SegObservation{
                fg_ratio, unc.mean_norm_entropy, unc.low_conf_ratio, ort_ms, "classic", nullptr, active_ep()});
    }
    return Result<ChopTileSegResult>::success(std::move(*res));
}

Result<ChopTileSegResult> ChopTileSegmenterAI::segment_result(const ImageView& bgr_frame,
                                                              int out_w,
                                                              int out_h,
                                                              double tile_thr,
                                                              double soil_thr,
                                                              bool mask_hud_and_player,
                                                              const CoordMapper* mapper,
                                                              double grow_thr) const {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<ChopTileSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    if (auto cached = perception::onnx::ScopedFramePerception::try_get_resized_area(bgr_frame, kInputW, kInputH);
        cached.has_value()) {
        return segment_from_resized_result(*cached, bgr_frame.width(), bgr_frame.height(),
                                           out_w, out_h, tile_thr, soil_thr,
                                           mask_hud_and_player, mapper, grow_thr);
    }
    return segment_from_resized_result(bgr_frame, bgr_frame.width(), bgr_frame.height(),
                                       out_w, out_h, tile_thr, soil_thr,
                                       mask_hud_and_player, mapper, grow_thr);
}

std::optional<ChopTileSegResult> ChopTileSegmenterAI::segment(const ImageView& bgr_frame,
                                                              int out_w,
                                                              int out_h,
                                                              double tile_thr,
                                                              double soil_thr,
                                                              bool mask_hud_and_player,
                                                              const CoordMapper* mapper,
                                                              double grow_thr) const {
    auto res = segment_result(bgr_frame, out_w, out_h, tile_thr, soil_thr, mask_hud_and_player, mapper, grow_thr);
    if (!res.ok()) {
        return std::nullopt;
    }
    return std::move(res.value);
}

} // namespace petit
