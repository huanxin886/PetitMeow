#include "petit/perception/onnx/chop_viewgen_ai.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#include "petit/coastal_ai.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace petit {
namespace {

struct ViewgenScratch {
    Image resized_bgr;
    std::vector<float> input_nchw;
    std::vector<float> output_buf;
    std::vector<int64_t> output_shape;
};

ViewgenScratch& tls_viewgen_scratch() {
    thread_local ViewgenScratch scratch;
    return scratch;
}

void zero_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept {
    if (mask.empty() || mask.channels() != 1) return;
    const int cx0 = std::clamp(x0, 0, mask.width());
    const int cy0 = std::clamp(y0, 0, mask.height());
    const int cx1 = std::clamp(x1, cx0, mask.width());
    const int cy1 = std::clamp(y1, cy0, mask.height());
    if (cx1 <= cx0 || cy1 <= cy0) return;
    const std::size_t span = static_cast<std::size_t>(cx1 - cx0);
    for (int y = cy0; y < cy1; ++y) {
        std::memset(mask.row(y) + cx0, 0, span);
    }
}

void keep_only_rect_u8(Image& mask, int x0, int y0, int x1, int y1) noexcept {
    if (mask.empty() || mask.channels() != 1) return;
    const int w = mask.width();
    const int h = mask.height();
    const int cx0 = std::clamp(x0, 0, w);
    const int cy0 = std::clamp(y0, 0, h);
    const int cx1 = std::clamp(x1, cx0, w);
    const int cy1 = std::clamp(y1, cy0, h);
    zero_rect_u8(mask, 0, 0, w, cy0);
    zero_rect_u8(mask, 0, cy1, w, h);
    zero_rect_u8(mask, 0, cy0, cx0, cy1);
    zero_rect_u8(mask, cx1, cy0, w, cy1);
}

} // namespace

Result<void> ChopViewGenSegmenterAI::load_result(const std::filesystem::path& model_path,
                                                 int intra_threads,
                                                 InferenceEp ep) {
    auto res = session_.load_result(model_path, std::max(1, intra_threads), ep);
    if (!res.ok()) {
        return res;
    }
    input_tensor_name_ = "input";
    if (const std::string detected = session_.input_name(0); !detected.empty()) {
        input_tensor_name_ = detected;
    }
    return Result<void>::success();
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
    using namespace perception::onnx;
    const int safe_threads = std::max(1, intra_threads);
    ModelRegistry::BoundModels bound{};
    bound.chop_viewgen_seg = this;
    ModelRegistry reg(bound);
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(std::max(probe_real_cpu_cores(), safe_threads * 2), safe_threads);
    cfg.inference_ep = ep;
    cfg.precision_prefs[model_id_index(ModelId::ChopViewgenSeg)] = std::string(precision_pref);
    reg.configure(resolver, cfg);
    const auto res = reg.ensure_loaded(ModelId::ChopViewgenSeg, 0.0, safe_threads, diag_warnings);
    if (!res.ok()) {
        if (resolved_filename_out != nullptr) resolved_filename_out->clear();
        return false;
    }
    if (resolved_filename_out != nullptr) {
        *resolved_filename_out = reg.status(ModelId::ChopViewgenSeg).filename;
    }
    return true;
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
    auto mask_one = [&](Image& m, double y_min_frac, double x_min_frac, double x_max_frac) {
        if (m.empty() || m.channels() != 1) return;
        const int w = m.width();
        const int h = m.height();
        const Rect safe = (mapper != nullptr && !mapper->safe_rect().empty() &&
                           mapper->frame_width() == w && mapper->frame_height() == h)
                              ? mapper->safe_rect()
                              : Rect{0, 0, w, h};
        const double sx = static_cast<double>(safe.w) / 1280.0;
        const double sy = static_cast<double>(safe.h) / 720.0;

        keep_only_rect_u8(m,
                          safe.x + static_cast<int>(std::lround(safe.w * x_min_frac)),
                          safe.y + static_cast<int>(std::lround(safe.h * y_min_frac)),
                          safe.x + static_cast<int>(std::lround(safe.w * x_max_frac)),
                          safe.bottom());

        // 四个 HUD 角落屏蔽。
        zero_rect_u8(m, safe.x, safe.y, safe.x + static_cast<int>(std::lround(230.0 * sx)),
                     safe.y + static_cast<int>(std::lround(135.0 * sy)));
        zero_rect_u8(m, safe.right() - static_cast<int>(std::lround(260.0 * sx)), safe.y,
                     safe.right(), safe.y + static_cast<int>(std::lround(120.0 * sy)));
        zero_rect_u8(m, safe.x, safe.bottom() - static_cast<int>(std::lround(220.0 * sy)),
                     safe.x + static_cast<int>(std::lround(260.0 * sx)), safe.bottom());
        zero_rect_u8(m, safe.right() - static_cast<int>(std::lround(280.0 * sx)),
                     safe.bottom() - static_cast<int>(std::lround(240.0 * sy)), safe.right(), safe.bottom());

        // 低视角角色立绘屏蔽：x in [0.43, 0.57], y in [0.34, 0.808]（PR #787）。
        zero_rect_u8(m,
                     safe.x + static_cast<int>(std::lround(safe.w * 0.43)),
                     safe.y + static_cast<int>(std::lround(safe.h * 0.34)),
                     safe.x + static_cast<int>(std::lround(safe.w * 0.57)),
                     safe.y + static_cast<int>(std::lround(safe.h * 0.808)));
    };

    mask_one(white_line_mask, 0.694, 0.085, 0.915);
    mask_one(soil_mask, 0.694, 0.085, 0.915);
    mask_one(chop_tile_mask, 0.625, 0.105, 0.895);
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

    auto upsample = [&](Image&& small, int* nz_out) -> Image {
        if (out_w == grid_w && out_h == grid_h) {
            if (nz_out != nullptr) *nz_out = count_nonzero(small.view());
            return std::move(small);
        }
        return perception::onnx::upsample_nearest_u8(small.view(), out_w, out_h, nz_out);
    };

    ChopViewGenSegResult res{};
    res.white_line_mask = upsample(std::move(wl_small), apply_roi_and_hud ? nullptr : &res.white_line_px);
    res.water_mask = upsample(std::move(water_small), &res.water_px);
    res.soil_mask = upsample(std::move(soil_small), apply_roi_and_hud ? nullptr : &res.soil_px);
    res.chop_tile_mask = upsample(std::move(tile_small), apply_roi_and_hud ? nullptr : &res.chop_tile_px);

    if (apply_roi_and_hud) {
        apply_low_angle_masks(res.white_line_mask, res.soil_mask, res.chop_tile_mask, mapper);
        res.white_line_px = count_nonzero(res.white_line_mask.view());
        res.soil_px = count_nonzero(res.soil_mask.view());
        res.chop_tile_px = count_nonzero(res.chop_tile_mask.view());
    }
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

    ViewgenScratch& scratch = tls_viewgen_scratch();
    const bool packed = (resized_bgr_480x288.width() == kInputW && resized_bgr_480x288.height() == kInputH)
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(resized_bgr_480x288, scratch.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  resized_bgr_480x288, kInputW, kInputH, scratch.resized_bgr, scratch.input_nchw);
    if (!packed) {
        return Result<ChopViewGenSegResult>::failure(ErrorCode::PerceptionEmptyFrame, "chop_viewgen_seg preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    auto run_res = session_.run_float_into_result(
        in_name, scratch.input_nchw.data(), in_shape, "logits", scratch.output_buf, scratch.output_shape);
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
        ModelRegistryConfig cfg{};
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
