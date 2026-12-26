#include "petit/perception/onnx/chop_viewgen_ai.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

namespace petit {
namespace {

void apply_low_angle_masks_grid(Image& white_line_mask,
                                Image& soil_mask,
                                Image& chop_tile_mask,
                                int target_ref_w,
                                int target_ref_h,
                                const CoordMapper* mapper) {
    auto mask_one = [&](Image& m, double y_min_frac, double x_min_frac, double x_max_frac) {
        if (m.empty() || m.channels() != 1) return;
        const Rect safe = perception::onnx::map_safe_rect_to_grid(
            m.width(), m.height(), target_ref_w, target_ref_h, mapper);
        perception::onnx::keep_only_rect_u8(
            m,
            safe.x + static_cast<int>(std::lround(safe.w * x_min_frac)),
            safe.y + static_cast<int>(std::lround(safe.h * y_min_frac)),
            safe.x + static_cast<int>(std::lround(safe.w * x_max_frac)),
            safe.bottom());
        perception::onnx::apply_hud_corners_mask_grid(m, safe);
        // 低视角角色立绘屏蔽：x in [0.43, 0.57], y in [0.34, 0.808]（PR #787）。
        perception::onnx::zero_rect_u8(
            m,
            safe.x + static_cast<int>(std::lround(safe.w * 0.43)),
            safe.y + static_cast<int>(std::lround(safe.h * 0.34)),
            safe.x + static_cast<int>(std::lround(safe.w * 0.57)),
            safe.y + static_cast<int>(std::lround(safe.h * 0.808)));
    };

    mask_one(white_line_mask, 0.694, 0.085, 0.915);
    mask_one(soil_mask, 0.694, 0.085, 0.915);
    mask_one(chop_tile_mask, 0.625, 0.105, 0.895);
}

} // namespace

Result<void> ChopViewGenSegmenterAI::load_result(const std::filesystem::path& model_path,
                                                 int intra_threads,
                                                 InferenceEp ep) {
    return perception::onnx::load_ort_session_with_input_name(
        session_, input_tensor_name_, "input", model_path, intra_threads, ep);
}

bool ChopViewGenSegmenterAI::load(const std::filesystem::path& model_path,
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

bool ChopViewGenSegmenterAI::load_from_resolver(const ResourceResolver& resolver,
                                                std::string_view precision_pref,
                                                int intra_threads,
                                                std::vector<std::string>* diag_warnings,
                                                std::string* resolved_filename_out,
                                                InferenceEp ep) {
    // 统一经由 ModelRegistry 走变体解析、EP 策略、回退链与诊断上报，避免重复造轮子。
    perception::onnx::ModelRegistry::BoundModels bound{};
    bound.chop_viewgen_seg = this;
    return perception::onnx::load_single_model_from_resolver(
        perception::onnx::ModelId::ChopViewgenSeg,
        bound,
        resolver,
        precision_pref,
        intra_threads,
        diag_warnings,
        resolved_filename_out,
        ep);
}

std::vector<float> ChopViewGenSegmenterAI::preprocess_frame(const ImageView& bgr_frame,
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

void ChopViewGenSegmenterAI::apply_low_angle_masks(Image& white_line_mask,
                                                   Image& soil_mask,
                                                   Image& chop_tile_mask,
                                                   const CoordMapper* mapper) {
    const int ref_w = !white_line_mask.empty() ? white_line_mask.width()
                      : (!soil_mask.empty() ? soil_mask.width() : chop_tile_mask.width());
    const int ref_h = !white_line_mask.empty() ? white_line_mask.height()
                      : (!soil_mask.empty() ? soil_mask.height() : chop_tile_mask.height());
    apply_low_angle_masks_grid(white_line_mask, soil_mask, chop_tile_mask, ref_w, ref_h, mapper);
}

std::optional<ChopViewGenSegResult> ChopViewGenSegmenterAI::postprocess_logits(
    const float* logits,
    int grid_w,
    int grid_h,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }

    Image wl_small;
    Image water_small;
    Image soil_small;
    Image tile_small;
    perception::onnx::softmax_threshold_viewgen_5c(
        logits, grid_w, grid_h,
        white_line_thr, water_thr, soil_thr, tile_thr,
        wl_small, water_small, soil_small, tile_small);

    // 先在原生网格阶段执行 ROI/HUD/角色立绘屏蔽，再一次完成上采样与非零像素融合统计，消除全分辨率二次扫描。
    if (apply_roi_and_hud) {
        apply_low_angle_masks_grid(wl_small, soil_small, tile_small, out_w, out_h, mapper);
    }

    auto upsample = [&](Image&& small, int* nz_out) -> Image {
        if (out_w == grid_w && out_h == grid_h) {
            if (nz_out != nullptr) *nz_out = count_nonzero(small.view());
            return std::move(small);
        }
        return perception::onnx::upsample_nearest_u8(small.view(), out_w, out_h, nz_out);
    };

    ChopViewGenSegResult res{};
    res.white_line_mask = upsample(std::move(wl_small), &res.white_line_px);
    res.water_mask = upsample(std::move(water_small), &res.water_px);
    res.soil_mask = upsample(std::move(soil_small), &res.soil_px);
    res.chop_tile_mask = upsample(std::move(tile_small), &res.chop_tile_px);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    res.from_onnx = true;
    return res;
}

Result<ChopViewGenSegResult> ChopViewGenSegmenterAI::segment_from_resized_result(
    const ImageView& resized_bgr_480x288,
    int src_w,
    int src_h,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) const {
    if (!ready()) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::ModelLoadFailed, "chop_viewgen_seg not loaded");
    }
    if (resized_bgr_480x288.empty() || resized_bgr_480x288.channels() < 3) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    const int target_w = (out_w > 0) ? out_w : std::max(1, src_w);
    const int target_h = (out_h > 0) ? out_h : std::max(1, src_h);

    perception::onnx::OnnxScratch& scratch = perception::onnx::tls_onnx_scratch();
    const bool packed = (resized_bgr_480x288.width() == kInputW && resized_bgr_480x288.height() == kInputH)
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(resized_bgr_480x288, scratch.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  resized_bgr_480x288, kInputW, kInputH, scratch.resized_bgr, scratch.input_nchw);
    if (!packed) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "chop_viewgen_seg preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    double ort_ms = 0.0;
    auto run_res = session_.run_float_into_result(
        in_name, scratch.input_nchw.data(), in_shape, "logits", scratch.output_buf, scratch.output_shape, &ort_ms);
    if (!run_res.ok()) {
        perception::onnx::ModelDiagnostics::instance().report_model_error("chop_viewgen_seg", run_res.code, run_res.error);
        return Result<ChopViewGenSegResult>::failure(run_res.code, std::move(run_res.error));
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
            "chop_viewgen_seg", ErrorCode::ModelShapeMismatch, "unexpected chop_viewgen_seg output shape");
        return Result<ChopViewGenSegResult>::failure(ErrorCode::ModelShapeMismatch, "unexpected output shape");
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || scratch.output_buf.size() < expected) {
        perception::onnx::ModelDiagnostics::instance().report_model_error(
            "chop_viewgen_seg", ErrorCode::ModelShapeMismatch, "chop_viewgen_seg output tensor truncated");
        return Result<ChopViewGenSegResult>::failure(ErrorCode::ModelShapeMismatch, "output tensor truncated");
    }

    auto res = postprocess_logits(scratch.output_buf.data(), grid_w, grid_h, target_w, target_h,
                                  white_line_thr, water_thr, soil_thr, tile_thr, apply_roi_and_hud, mapper);
    if (!res.has_value()) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::ModelInferFailed, "postprocess_logits failed");
    }
    res->src_width = src_w;
    res->src_height = src_h;
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            scratch.output_buf.data(), kNumClasses, grid_w, grid_h);
        const double total = std::max(1.0, static_cast<double>(target_w) * static_cast<double>(target_h));
        const double fg_ratio = std::clamp(
            static_cast<double>(res->white_line_px + res->water_px + res->soil_px + res->chop_tile_px) / total,
            0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::ChopViewgenSeg,
            perception::onnx::SegObservation{
                fg_ratio, unc.mean_norm_entropy, unc.low_conf_ratio, ort_ms, "classic", nullptr, active_ep()});
    }
    return Result<ChopViewGenSegResult>::success(std::move(*res));
}

Result<ChopViewGenSegResult> ChopViewGenSegmenterAI::segment_result(
    const ImageView& bgr_frame,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) const {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "empty input frame");
    }
    if (auto cached = perception::onnx::ScopedFramePerception::try_get_resized_area(bgr_frame, kInputW, kInputH);
        cached.has_value()) {
        return segment_from_resized_result(*cached, bgr_frame.width(), bgr_frame.height(),
                                           out_w, out_h, white_line_thr, water_thr, soil_thr, tile_thr,
                                           apply_roi_and_hud, mapper);
    }
    return segment_from_resized_result(bgr_frame, bgr_frame.width(), bgr_frame.height(),
                                       out_w, out_h, white_line_thr, water_thr, soil_thr, tile_thr,
                                       apply_roi_and_hud, mapper);
}

std::optional<ChopViewGenSegResult> ChopViewGenSegmenterAI::segment(
    const ImageView& bgr_frame,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) const {
    auto res = segment_result(bgr_frame, out_w, out_h, white_line_thr, water_thr, soil_thr, tile_thr,
                              apply_roi_and_hud, mapper);
    if (!res.ok()) return std::nullopt;
    return std::move(res.value);
}

// ============================================================================
// ChopViewgenAI（业务兼容门面：严格经由 ModelRegistry 托管）
// ============================================================================

ChopViewgenAI::ChopViewgenAI(perception::onnx::ModelRegistry* external_registry)
    : registry_(external_registry) {
    if (registry_ == nullptr) {
        owned_registry_ = std::make_unique<perception::onnx::ModelRegistry>();
        registry_ = owned_registry_.get();
    }
}

ChopViewgenAI::~ChopViewgenAI() = default;

void ChopViewgenAI::configure(const ResourceResolver& resolver,
                              const perception::onnx::ModelRegistryConfig& cfg) {
    registry_->configure(resolver, cfg);
}

bool ChopViewgenAI::load_from_resolver(const ResourceResolver& resolver,
                                       std::string_view precision_pref,
                                       int intra_threads,
                                       std::vector<std::string>* diag_warnings,
                                       std::string* resolved_filename_out,
                                       InferenceEp ep,
                                       double now_s) {
    using namespace perception::onnx;
    const int safe_threads = std::max(1, intra_threads);
    if (!registry_->configured()) {
        // 先经由 from_env() 继承 PETIT_VISION_TELEMETRY_CAPTURE 等环境变量，再覆写显式入参。
        ModelRegistryConfig cfg = ModelRegistryConfig::from_env();
        cfg.inference = InferenceConfig::from_cores(std::max(probe_real_cpu_cores(), safe_threads * 2), safe_threads);
        cfg.inference_ep = ep;
        cfg.precision_prefs[model_id_index(ModelId::ChopViewgenSeg)] = std::string(precision_pref);
        registry_->configure(resolver, cfg);
    } else if (!precision_pref.empty()) {
        // 已配置的共享 ModelRegistry 严禁重复 configure() 覆盖全局 EP/线程配置或重置其余 8 槽位状态，仅更新本槽位精度偏好。
        registry_->set_precision_pref(ModelId::ChopViewgenSeg, precision_pref);
    }
    const auto res = registry_->ensure_loaded(
        ModelId::ChopViewgenSeg, now_s, safe_threads, diag_warnings, &resolver);
    if (!res.ok()) {
        if (resolved_filename_out != nullptr) resolved_filename_out->clear();
        return false;
    }
    if (resolved_filename_out != nullptr) {
        *resolved_filename_out = registry_->status(ModelId::ChopViewgenSeg).filename;
    }
    return true;
}

Result<void> ChopViewgenAI::ensure_loaded(double now_s,
                                          int thread_override,
                                          std::vector<std::string>* diag_warnings) {
    return registry_->ensure_loaded(
        perception::onnx::ModelId::ChopViewgenSeg, now_s, thread_override, diag_warnings);
}

bool ChopViewgenAI::release() noexcept {
    return registry_->release(perception::onnx::ModelId::ChopViewgenSeg);
}

std::size_t ChopViewgenAI::release_idle(double now_s, double idle_ttl_s) noexcept {
    return registry_->release_idle(now_s, idle_ttl_s);
}

bool ChopViewgenAI::ready() const noexcept {
    return registry_->is_loaded(perception::onnx::ModelId::ChopViewgenSeg);
}

perception::onnx::ModelSlotStatus ChopViewgenAI::status() const {
    return registry_->status(perception::onnx::ModelId::ChopViewgenSeg);
}

perception::onnx::ModelRegistry& ChopViewgenAI::registry() noexcept {
    return *registry_;
}

const perception::onnx::ModelRegistry& ChopViewgenAI::registry() const noexcept {
    return *registry_;
}

Result<ChopViewGenSegResult> ChopViewgenAI::segment_result(const ImageView& bgr_frame,
                                                           double now_s,
                                                           int out_w,
                                                           int out_h,
                                                           double white_line_thr,
                                                           double water_thr,
                                                           double soil_thr,
                                                           double tile_thr,
                                                           bool apply_roi_and_hud,
                                                           const CoordMapper* mapper) {
    auto* seg = registry_->get_chop_viewgen_seg(now_s);
    if (seg == nullptr) {
        const auto st = registry_->status(perception::onnx::ModelId::ChopViewgenSeg);
        return Result<ChopViewGenSegResult>::failure(
            ErrorCode::ModelLoadFailed,
            st.load_error.empty() ? "chop_viewgen_seg unavailable" : st.load_error);
    }
    return seg->segment_result(bgr_frame, out_w, out_h, white_line_thr, water_thr, soil_thr, tile_thr,
                               apply_roi_and_hud, mapper);
}

std::optional<ChopViewGenSegResult> ChopViewgenAI::segment(const ImageView& bgr_frame,
                                                           int out_w,
                                                           int out_h,
                                                           double white_line_thr,
                                                           double water_thr,
                                                           double soil_thr,
                                                           double tile_thr,
                                                           bool apply_roi_and_hud,
                                                           const CoordMapper* mapper,
                                                           double now_s) {
    auto res = segment_result(bgr_frame, now_s, out_w, out_h, white_line_thr, water_thr, soil_thr, tile_thr,
                              apply_roi_and_hud, mapper);
    if (!res.ok()) return std::nullopt;
    return std::move(res.value);
}

} // namespace petit
