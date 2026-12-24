#include "petit/fixed_fishing_helper.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <utility>

#include "petit/common/input/input_guards.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/task_recovery.hpp"
#include "../task_internal.hpp"
#include "core/fishing_core.hpp"

namespace petit {
namespace {

constexpr double kMinUsableWaterRatio = 0.03;
constexpr double kRecoveredWaterRatio = 0.03;
constexpr double kMinGoodWaterRatioFloor = 0.08;
constexpr double kMinGoodWaterAnchorScale = 0.60;
constexpr double kMaxStepDx720 = 160.0;
constexpr double kMaxStepDy720 = 95.0;
constexpr double kMinEffectiveStepDx720 = 28.0;
constexpr double kMinEffectiveStepDy720 = 28.0;
constexpr double kLowWaterForceDownDy720 = 65.0;
constexpr double kMaxUnwindDx720 = 260.0;
constexpr double kMaxTotalRecenterDx720 = 480.0;
constexpr double kMaxTotalRecenterDy720 = 280.0;
constexpr double kFixedSpotMaxFishBearingDeg = 65.0;
constexpr double kFixedBodyAlignSettleS = 0.08;
constexpr double kFixedBodyAlignCooldownS = 1.2;

// 若当前线程尚未对同一帧挂载 ScopedFramePerception，则就地建立单帧缓存，使同帧 coastal_seg + beach_seg
// 共享一次降采样；若外层循环已绑定匹配缓存（如 wait_for_fixed_spot_fish），直接复用避免重复 reset。
class ScopedFixedFrameCache {
public:
    explicit ScopedFixedFrameCache(const ImageView& frame) {
        if (frame.empty() || perception::onnx::ScopedFramePerception::matches_frame(frame)) {
            return;
        }
        local_fp_.reset_for_frame(frame, 0u);
        scope_.emplace(local_fp_);
    }

private:
    perception::FramePerception local_fp_{};
    std::optional<perception::onnx::ScopedFramePerception> scope_;
};

// 定点等鱼静止水域 64x36 灰度 EMA 运动门控（零堆分配，生命周期与 FixedWaitSegCache 同步）。
// 仅在水域掩膜覆盖格上做 2x2 子采样绝对差分（<0.2ms）：
// - 若上帧检测为 0 条鱼、水域完全静止且距上次完整 fish_det < 1.5s，直接跳过 fish_det 并平滑更新 EMA；
// - 一旦水域出现暗影/波纹超阈值、上帧有鱼或达到 1.5s 安全重锚定窗，立即执行完整 fish_det 并重播种背景。
struct FixedWaterMotionEmaGate {
    static constexpr int kGridW = 64;
    static constexpr int kGridH = 36;
    static constexpr std::size_t kCellCount = static_cast<std::size_t>(kGridW * kGridH);
    static constexpr double kMaxMeanAbsDiff = 2.2;
    static constexpr int kMaxChangedCells = 2; // changed_water_cells < 2 才判定静止
    static constexpr float kCellChangeDiff = 6.0f;
    static constexpr float kMaxSingleCellDiff = 12.0f;
    static constexpr float kEmaAlpha = 0.08f;
    static constexpr double kReanchorIntervalS = 1.5;

    std::array<float, kCellCount> ema_luma{};
    std::array<std::uint8_t, kCellCount> water_mask_grid{};
    int water_cell_count = 0;
    int bg_w = 0;
    int bg_h = 0;
    bool has_bg = false;
    double last_fish_det_s = -1e9;
    std::size_t last_fish_count = 0;

    void reset() noexcept {
        water_cell_count = 0;
        bg_w = 0;
        bg_h = 0;
        has_bg = false;
        last_fish_det_s = -1e9;
        last_fish_count = 0;
    }

    static std::uint8_t luma_at(const ImageView& frame_bgr, int x, int y) noexcept {
        const std::uint8_t* p = frame_bgr.ptr(x, y);
        return static_cast<std::uint8_t>((p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8);
    }

    // 2x2 子采样在 720p 下间隔约 10px，兼顾抗单像素浪花噪点与小暗鱼影必命中覆盖。
    static float sample_cell_luma_2x2(const ImageView& frame_bgr, int gx, int gy) noexcept {
        const int fw = frame_bgr.width();
        const int fh = frame_bgr.height();
        const int x0 = (gx * fw) / kGridW;
        const int x1 = ((gx + 1) * fw) / kGridW;
        const int y0 = (gy * fh) / kGridH;
        const int y1 = ((gy + 1) * fh) / kGridH;
        const int cw = std::max(1, x1 - x0);
        const int ch = std::max(1, y1 - y0);
        const int sx0 = std::clamp(x0 + cw / 4, 0, fw - 1);
        const int sx1 = std::clamp(x0 + (cw * 3) / 4, 0, fw - 1);
        const int sy0 = std::clamp(y0 + ch / 4, 0, fh - 1);
        const int sy1 = std::clamp(y0 + (ch * 3) / 4, 0, fh - 1);
        const int sum = static_cast<int>(luma_at(frame_bgr, sx0, sy0)) +
                        static_cast<int>(luma_at(frame_bgr, sx1, sy0)) +
                        static_cast<int>(luma_at(frame_bgr, sx0, sy1)) +
                        static_cast<int>(luma_at(frame_bgr, sx1, sy1));
        return static_cast<float>(sum) * 0.25f;
    }

    static bool cell_has_water(const ImageView& water_mask_small, int gx, int gy) noexcept {
        const int mw = water_mask_small.width();
        const int mh = water_mask_small.height();
        const int x0 = (gx * mw) / kGridW;
        const int x1 = ((gx + 1) * mw) / kGridW;
        const int y0 = (gy * mh) / kGridH;
        const int y1 = ((gy + 1) * mh) / kGridH;
        const int cw = std::max(1, x1 - x0);
        const int ch = std::max(1, y1 - y0);
        const int mx0 = std::clamp(x0 + cw / 4, 0, mw - 1);
        const int mx1 = std::clamp(x0 + (cw * 3) / 4, 0, mw - 1);
        const int my0 = std::clamp(y0 + ch / 4, 0, mh - 1);
        const int my1 = std::clamp(y0 + (ch * 3) / 4, 0, mh - 1);
        return water_mask_small.row(my0)[mx0] != 0 ||
               water_mask_small.row(my0)[mx1] != 0 ||
               water_mask_small.row(my1)[mx0] != 0 ||
               water_mask_small.row(my1)[mx1] != 0;
    }

    void anchor_after_full_fish_det(double now_s,
                                    const ImageView& frame_bgr,
                                    const ImageView& water_mask_small,
                                    std::size_t fish_count) noexcept {
        if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
            water_mask_small.empty() || water_mask_small.channels() != 1) {
            reset();
            return;
        }
        int covered = 0;
        for (int gy = 0; gy < kGridH; ++gy) {
            for (int gx = 0; gx < kGridW; ++gx) {
                const std::size_t idx = static_cast<std::size_t>(gy * kGridW + gx);
                if (cell_has_water(water_mask_small, gx, gy)) {
                    water_mask_grid[idx] = 1u;
                    ema_luma[idx] = sample_cell_luma_2x2(frame_bgr, gx, gy);
                    ++covered;
                } else {
                    water_mask_grid[idx] = 0u;
                    ema_luma[idx] = 0.0f;
                }
            }
        }
        water_cell_count = covered;
        bg_w = frame_bgr.width();
        bg_h = frame_bgr.height();
        has_bg = (covered > 0);
        last_fish_det_s = now_s;
        last_fish_count = fish_count;
    }

    // 返回 true 表示水域静止且距上次完整 fish_det < 1.5s，可直接跳过 fish_det 并平滑更新 EMA。
    [[nodiscard]] bool should_skip_fish_det_and_update(double now_s,
                                                       const ImageView& frame_bgr) noexcept {
        if (!has_bg || water_cell_count <= 0 || last_fish_count != 0) {
            return false;
        }
        if (frame_bgr.empty() || frame_bgr.channels() < 3 ||
            frame_bgr.width() != bg_w || frame_bgr.height() != bg_h) {
            return false;
        }
        const double age_s = now_s - last_fish_det_s;
        if (!(age_s >= 0.0 && age_s < kReanchorIntervalS)) {
            return false;
        }

        std::array<float, kCellCount> cur_luma{};
        double sum_abs_diff = 0.0;
        int changed_cells = 0;
        float max_cell_diff = 0.0f;
        for (int gy = 0; gy < kGridH; ++gy) {
            for (int gx = 0; gx < kGridW; ++gx) {
                const std::size_t idx = static_cast<std::size_t>(gy * kGridW + gx);
                if (water_mask_grid[idx] == 0u) {
                    continue;
                }
                const float cur = sample_cell_luma_2x2(frame_bgr, gx, gy);
                cur_luma[idx] = cur;
                const float diff = std::abs(cur - ema_luma[idx]);
                sum_abs_diff += static_cast<double>(diff);
                if (diff >= kCellChangeDiff) {
                    ++changed_cells;
                }
                if (diff > max_cell_diff) {
                    max_cell_diff = diff;
                }
            }
        }
        const double mean_abs_diff = sum_abs_diff / static_cast<double>(water_cell_count);
        if (mean_abs_diff < kMaxMeanAbsDiff &&
            changed_cells < kMaxChangedCells &&
            max_cell_diff < kMaxSingleCellDiff) {
            const float keep = 1.0f - kEmaAlpha;
            for (std::size_t idx = 0; idx < kCellCount; ++idx) {
                if (water_mask_grid[idx] != 0u) {
                    ema_luma[idx] = ema_luma[idx] * keep + cur_luma[idx] * kEmaAlpha;
                }
            }
            return true;
        }
        return false;
    }
};

double compute_min_good_water(const FixedWaterAnchor& anchor,
                              double floor_ratio = kMinGoodWaterRatioFloor) noexcept {
    return anchor.initialized
               ? std::max(floor_ratio, anchor.water_ratio * kMinGoodWaterAnchorScale)
               : floor_ratio;
}

bool is_fixed_spot_fish_in_front_arc(Point fish_pt,
                                     Point player_pt,
                                     double scale,
                                     double max_bearing_deg = kFixedSpotMaxFishBearingDeg) noexcept {
    const double s = std::max(0.25, scale);
    const double dx_720 = (static_cast<double>(fish_pt.x) - static_cast<double>(player_pt.x)) / s;
    const double dy_720 = (static_cast<double>(fish_pt.y) - static_cast<double>(player_pt.y)) / s;
    if (-dy_720 <= 0.0) {
        return false;
    }
    const ReticleSectorAssessment sec = assess_cast_sector_and_facing(dx_720, dy_720, 0.0, false);
    return std::abs(sec.heading_diff_deg) <= max_bearing_deg;
}

const FishDetectorOnnx* resolve_fixed_fish_ai(const TaskContext& ctx, bool use_onnx) {
    if (!use_onnx || ctx.coastal_ai == nullptr) {
        return nullptr;
    }
    return ctx.coastal_ai->resolve_fish_detector(ctx.resolver);
}

const CoastalSegmenterAI* resolve_fixed_coastal_seg_ai(const TaskContext& ctx, bool use_onnx) {
    if (!use_onnx || ctx.coastal_ai == nullptr) {
        return nullptr;
    }
    return ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver);
}

void maybe_apply_lazy_beach_seg_synergy(const TaskContext& ctx,
                                        const ImageView& frame_bgr,
                                        CoastalSceneSegment& scene,
                                        bool use_onnx) {
    if (!use_onnx || ctx.coastal_ai == nullptr || !scene.used_coastal_seg_onnx || scene.used_beach_seg_onnx) {
        return;
    }
    if (!needs_beach_seg_synergy(frame_bgr, scene, /*force_beach_seg=*/false)) {
        return;
    }
    const BeachSegmenterAI* beach_ai = ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver);
    if (beach_ai != nullptr) {
        apply_beach_seg_synergy_if_needed(frame_bgr, scene, beach_ai, ctx.mapper, /*force_beach_seg=*/false);
    }
}

const InlandSegmenterAI* resolve_fixed_inland_ai(const TaskContext& ctx, bool use_onnx) {
    if (!use_onnx || ctx.coastal_ai == nullptr) {
        return nullptr;
    }
    return ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver);
}

Point fixed_player_anchor(const CoordMapper& mapper, bool bazaar_layout = false) {
    const double s = std::max(0.25, mapper.scale());
    const Rect safe = mapper.safe_rect();
    return Point{
        static_cast<int>(std::lround(safe.x + safe.w * 0.5)),
        static_cast<int>(std::lround(safe.y + (bazaar_layout ? 445.0 : 410.0) * s)),
    };
}

FixedWaterScene build_ocean_scene(const CoastalSceneSegment& coastal,
                                  const CoordMapper* mapper,
                                  const ImageView& frame_bgr = {}) {
    FixedWaterScene out{};
    out.kind = FixedWaterKind::Ocean;
    out.coastal_scene = coastal;
    out.water_mask_small = coastal.ocean.mask_small.clone();
    out.pier_mask_small = coastal.pier_mask_small.clone();
    out.non_fish_exclusion_mask_small = build_coastal_non_fish_exclusion_mask(coastal, frame_bgr, mapper);
    out.from_onnx = coastal.from_onnx;
    const WaterMaskMetrics metrics = compute_water_mask_metrics(
        out.water_mask_small.view(), mapper, /*bazaar_layout=*/false, out.pier_mask_small.view());
    out.water_ratio = metrics.water_ratio;
    out.centroid_x_norm = metrics.centroid_x_norm;
    out.centroid_y_norm = metrics.centroid_y_norm;
    return out;
}

FixedWaterScene build_bazaar_scene(const Image& canal_mask, const CoordMapper* mapper) {
    FixedWaterScene out{};
    out.kind = FixedWaterKind::BazaarCanal;
    out.water_mask_small = canal_mask.clone();
    out.from_onnx = false;
    const WaterMaskMetrics metrics = compute_water_mask_metrics(
        out.water_mask_small.view(), mapper, /*bazaar_layout=*/true);
    out.water_ratio = metrics.water_ratio;
    out.centroid_x_norm = metrics.centroid_x_norm;
    out.centroid_y_norm = metrics.centroid_y_norm;
    return out;
}

FixedWaterScene build_inland_scene(const InlandWaterSceneSegment& inland, const CoordMapper* mapper) {
    FixedWaterScene out{};
    out.kind = FixedWaterKind::InlandRiverOrPond;
    out.river_water = inland.water;
    out.water_mask_small = inland.water.mask_small.clone();
    out.route_exclusion_mask = inland.white_line_mask.clone();
    out.from_onnx = inland.from_onnx;
    const WaterMaskMetrics metrics = compute_water_mask_metrics(
        out.water_mask_small.view(), mapper, /*bazaar_layout=*/false, out.route_exclusion_mask.view());
    out.water_ratio = metrics.water_ratio;
    out.centroid_x_norm = metrics.centroid_x_norm;
    out.centroid_y_norm = metrics.centroid_y_norm;
    return out;
}

bool try_bazaar_canal_mask(const ImageView& frame_bgr,
                           bool strict_fingerprint,
                           Image& out_mask,
                           double min_usable_water = kMinUsableWaterRatio) {
    double ratio = 0.0;
    double mh = 0.0;
    double ms = 0.0;
    double mr = 255.0;
    Image mask = segment_bazaar_canal(frame_bgr, &ratio, &mh, &ms, &mr);
    const bool matched = strict_fingerprint
                             ? (ratio >= 0.12 && mh >= 99.5 && ms >= 230.0 && mr < 10.0)
                             : (ratio >= min_usable_water && mh >= 95.0 && ms >= 200.0 && mr < 18.0);
    if (!matched) {
        return false;
    }
    out_mask = std::move(mask);
    return true;
}

void filter_and_sort_bazaar_fish(std::vector<FishShadow>& list,
                                 const CoordMapper& mapper,
                                 std::string_view target_quality) {
    std::erase_if(list, [&](const FishShadow& f) { return !matches_target_quality(f, target_quality); });
    sort_fish_shadows(list, fixed_player_anchor(mapper, /*bazaar_layout=*/true), target_quality);
}

std::vector<FishShadow> detect_fish_on_cached_scene(const TaskContext& ctx,
                                                    const ImageView& frame_bgr,
                                                    const FixedWaterScene& scene,
                                                    bool use_onnx,
                                                    std::string_view target_quality,
                                                    bool confirming) {
    if (ctx.mapper == nullptr || frame_bgr.empty()) {
        return {};
    }
    const FishDetectorOnnx* fish_ai = resolve_fixed_fish_ai(ctx, use_onnx);
    switch (scene.kind) {
    case FixedWaterKind::Ocean: {
        const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(scene.coastal_scene);
        const Image fish_excl =
            build_coastal_non_fish_exclusion_mask(scene.coastal_scene, frame_bgr, ctx.mapper);
        return detect_fish_shadows(frame_bgr, *ctx.mapper, &fish_ocean,
                                   ctx.fish_detector, use_onnx, std::nullopt, target_quality,
                                   fish_ai, scene.pier_mask_small.view(), fish_excl.view());
    }
    case FixedWaterKind::BazaarCanal: {
        std::vector<FishShadow> out;
        if (use_onnx && fish_ai != nullptr && !scene.water_mask_small.empty()) {
            const auto boxes = fish_ai->detect(frame_bgr, 0.28, 0.35);
            out = filter_onnx_fish_boxes(
                frame_bgr, *ctx.mapper, boxes, scene.water_mask_small.view(), {},
                std::nullopt, target_quality, /*min_y_720=*/100.0, /*max_y_720=*/600.0,
                /*water_tol_px_720=*/0.0, /*strict_water_inside=*/true,
                /*bazaar_layout=*/true, /*player_y_720=*/445.0);
        } else {
            out = detect_bazaar_canal_fish(frame_bgr, *ctx.mapper, ctx.fish_detector, use_onnx, fish_ai);
            filter_and_sort_bazaar_fish(out, *ctx.mapper, target_quality);
        }
        return out;
    }
    case FixedWaterKind::InlandRiverOrPond: {
        InlandPondFishDetectOptions popts{};
        popts.use_onnx = use_onnx;
        popts.target_quality = target_quality;
        popts.min_y_720 = 55.0;
        popts.max_y_720 = 640.0;
        popts.water_tol_px_720 = 22.0;
        popts.confirming = confirming;
        popts.budget_is_single_core = (ctx.coastal_ai != nullptr && !ctx.coastal_ai->allow_parallel());
        popts.route_exclusion_mask = scene.route_exclusion_mask.view();
        return detect_inland_pond_fish_shadows(
            frame_bgr, *ctx.mapper, scene.river_water, fish_ai, ctx.fish_detector, popts);
    }
    case FixedWaterKind::Unknown:
    default:
        return {};
    }
}

void drag_camera_bounded_horizontal(VirtualJoystick& stick,
                                    double total_dx_720,
                                    int steps,
                                    double step_delay_s,
                                    FixedRecenterResult* stats = nullptr,
                                    double max_step_dx_720 = kMaxStepDx720) {
    double remaining = total_dx_720;
    while (std::abs(remaining) >= 1.0 && !stick.is_stop_locked()) {
        const double step = std::clamp(remaining, -max_step_dx_720, max_step_dx_720);
        (void)stick.drag_camera(step, 0.0, steps, step_delay_s, /*resume_move=*/false);
        remaining -= step;
        if (stats != nullptr) {
            ++stats->steps_taken;
            stats->total_abs_dx_720 += std::abs(step);
        }
    }
}

void drag_camera_bounded_vertical(VirtualJoystick& stick,
                                  double total_dy_720,
                                  int steps,
                                  double step_delay_s,
                                  FixedRecenterResult* stats = nullptr,
                                  double max_step_dy_720 = kMaxStepDy720) {
    double remaining = total_dy_720;
    while (std::abs(remaining) >= 1.0 && !stick.is_stop_locked()) {
        const double step = std::clamp(remaining, -max_step_dy_720, max_step_dy_720);
        (void)stick.drag_camera(0.0, step, steps, step_delay_s, /*resume_move=*/false);
        remaining -= step;
        if (stats != nullptr) {
            ++stats->steps_taken;
            stats->total_abs_dy_720 += std::abs(step);
        }
    }
}

bool is_center_toast_bag_full(TaskContext& ctx, const ImageView& fv,
                              double* io_last_ocr_t = nullptr, double min_interval_s = 0.0) {
    return fishing_core::check_bag_full(ctx, fv, io_last_ocr_t, min_interval_s);
}

bool is_spot_avoided(Point pt, const std::vector<FixedAvoidSpot>& avoid_spots, double now_s, double scale) {
    const double r = 90.0 * std::max(0.25, scale);
    for (const auto& sp : avoid_spots) {
        if (sp.expire_at_s > now_s) {
            const double d = std::hypot(static_cast<double>(pt.x - sp.pt.x),
                                        static_cast<double>(pt.y - sp.pt.y));
            if (d <= r) return true;
        }
    }
    return false;
}

} // namespace

const char* fixed_water_kind_to_string(FixedWaterKind kind) noexcept {
    switch (kind) {
    case FixedWaterKind::Ocean: return "ocean";
    case FixedWaterKind::BazaarCanal: return "bazaar_canal";
    case FixedWaterKind::InlandRiverOrPond: return "inland_river_or_pond";
    case FixedWaterKind::Unknown:
    default: return "unknown";
    }
}

FixedWaterAnchor build_fixed_water_anchor(const FixedWaterScene& scene) noexcept {
    FixedWaterAnchor anchor{};
    if (scene.water_ratio < 0.05 || scene.kind == FixedWaterKind::Unknown) {
        return anchor;
    }
    anchor.initialized = true;
    anchor.anchor_kind = scene.kind;
    anchor.water_ratio = scene.water_ratio;
    if (scene.centroid_x_norm >= 0.30 && scene.centroid_x_norm <= 0.70 &&
        scene.centroid_y_norm >= 0.18 && scene.centroid_y_norm <= 0.56) {
        // 收紧目标中心区间至 [0.44, 0.56] x [0.24, 0.42]，防止斜岸初始偏移放大死区漏放逐竿漂移。
        anchor.target_cx_norm = std::clamp(scene.centroid_x_norm, 0.44, 0.56);
        anchor.target_cy_norm = std::clamp(scene.centroid_y_norm, 0.24, 0.42);
    } else {
        anchor.target_cx_norm = 0.50;
        anchor.target_cy_norm = 0.34;
    }
    return anchor;
}

FixedWaterScene detect_fixed_spot_scene_only(const TaskContext& ctx,
                                             const ImageView& frame_bgr,
                                             bool use_onnx,
                                             FixedWaterKind preferred_kind) {
    FixedWaterScene empty_out{};
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return empty_out;
    }
    ScopedFixedFrameCache frame_cache_guard(frame_bgr);
    // 锚点水域一旦确立，严格锁定同源水域分割器：丢水时绝不跨水域跌落，避免草地/阴影/蓝天被误认作水面反向拽向岸边。
    if (preferred_kind == FixedWaterKind::Ocean) {
        const CoastalSegmenterAI* seg_ai = resolve_fixed_coastal_seg_ai(ctx, use_onnx);
        CoastalSceneSegment coastal =
            segment_coastal_scene(frame_bgr, seg_ai, ctx.mapper, use_onnx, /*beach_seg=*/nullptr,
                                  /*force_beach_seg=*/false);
        maybe_apply_lazy_beach_seg_synergy(ctx, frame_bgr, coastal, use_onnx);
        if (coastal.ocean.ocean_ratio >= 0.01) {
            FixedWaterScene sc = build_ocean_scene(coastal, ctx.mapper, frame_bgr);
            if (sc.water_ratio >= 0.01) {
                return sc;
            }
        }
        return empty_out;
    }
    if (preferred_kind == FixedWaterKind::BazaarCanal) {
        Image canal_mask;
        if (try_bazaar_canal_mask(frame_bgr, /*strict_fingerprint=*/false, canal_mask)) {
            return build_bazaar_scene(canal_mask, ctx.mapper);
        }
        return empty_out;
    }
    if (preferred_kind == FixedWaterKind::InlandRiverOrPond) {
        const InlandSegmenterAI* inland_ai = resolve_fixed_inland_ai(ctx, use_onnx);
        const InlandWaterSceneSegment inland =
            segment_inland_water_scene(frame_bgr, ctx.mapper, inland_ai, use_onnx);
        if (inland.valid) {
            return build_inland_scene(inland, ctx.mapper);
        }
        return empty_out;
    }

    // 尚未建立锚点（Unknown）：按高特异度优先级执行四水域自动识别。
    // 街市运河指纹具有极高特异度（H>=99.5, S>=230, R<10），须先于纯 CV 海面分割判断，防被 DeepOcean 截胡。
    {
        Image canal_mask;
        if (try_bazaar_canal_mask(frame_bgr, /*strict_fingerprint=*/true, canal_mask)) {
            return build_bazaar_scene(canal_mask, ctx.mapper);
        }
    }

    // Priority A：海岸 / 海边栈桥（先仅按需加载 coastal_seg，命中浅滩协同条件再懒加载 beach_seg）
    {
        const CoastalSegmenterAI* seg_ai = resolve_fixed_coastal_seg_ai(ctx, use_onnx);
        CoastalSceneSegment coastal =
            segment_coastal_scene(frame_bgr, seg_ai, ctx.mapper, use_onnx, /*beach_seg=*/nullptr,
                                  /*force_beach_seg=*/false);
        maybe_apply_lazy_beach_seg_synergy(ctx, frame_bgr, coastal, use_onnx);
        if (coastal.ocean.ocean_ratio >= 0.04) {
            return build_ocean_scene(coastal, ctx.mapper, frame_bgr);
        }
    }

    // Priority C：内陆河流 / 湖泊 / 鱼塘（仅海面未命中时按需加载内陆模型）
    {
        const InlandSegmenterAI* inland_ai = resolve_fixed_inland_ai(ctx, use_onnx);
        const InlandWaterSceneSegment inland =
            segment_inland_water_scene(frame_bgr, ctx.mapper, inland_ai, use_onnx);
        if (inland.valid) {
            return build_inland_scene(inland, ctx.mapper);
        }
    }

    return empty_out;
}

FixedSpotDetection detect_fixed_spot_scene_and_fish_impl(const TaskContext& ctx,
                                                         const ImageView& frame_bgr,
                                                         bool use_onnx,
                                                         std::string_view target_quality,
                                                         FixedWaterKind preferred_kind,
                                                         bool confirming,
                                                         const FixedWaterScene* cached_scene,
                                                         const CoastalSegResult* cached_coastal_seg,
                                                         CoastalSegResult* out_coastal_seg,
                                                         FixedWaterMotionEmaGate* motion_gate,
                                                         double now_s,
                                                         double min_usable_water_ratio) {
    FixedSpotDetection out{};
    if (ctx.mapper == nullptr || frame_bgr.empty() || frame_bgr.channels() < 3) {
        if (motion_gate != nullptr) {
            motion_gate->reset();
        }
        return out;
    }
    ScopedFixedFrameCache frame_cache_guard(frame_bgr);

    const FishDetectorOnnx* fish_ai = resolve_fixed_fish_ai(ctx, use_onnx);
    out.missing_fish_model_fallback = use_onnx && (fish_ai == nullptr);
    const CoastalSegmenterAI* seg_ai = resolve_fixed_coastal_seg_ai(ctx, use_onnx);
    bool skipped_by_ema_gate = false;

    auto finalize_gate = [&]() {
        if (motion_gate == nullptr || skipped_by_ema_gate) {
            return;
        }
        if (out.scene.kind != FixedWaterKind::Unknown &&
            !out.scene.water_mask_small.empty() &&
            out.scene.water_ratio >= min_usable_water_ratio) {
            motion_gate->anchor_after_full_fish_det(
                now_s, frame_bgr, out.scene.water_mask_small.view(), out.shadows.size());
        } else {
            motion_gate->reset();
        }
    };

    // 静止机位缓存命中时跳过水域重分割（海岸走 skip_seg_when_cached 并行接口，其余走掩膜复用）。
    if (cached_scene != nullptr && cached_scene->kind != FixedWaterKind::Unknown &&
        !cached_scene->water_mask_small.empty() &&
        (preferred_kind == FixedWaterKind::Unknown || cached_scene->kind == preferred_kind)) {
        out.scene = *cached_scene;
        out.reused_seg_cache = true;
        // 静止水域且上帧 0 鱼、距上次完整 fish_det < 1.5s 时跳过 fish_det 并平滑更新 EMA。
        if (motion_gate != nullptr && motion_gate->should_skip_fish_det_and_update(now_s, frame_bgr)) {
            skipped_by_ema_gate = true;
            return out;
        }
        if (cached_scene->kind == FixedWaterKind::Ocean && seg_ai != nullptr && fish_ai != nullptr &&
            ctx.coastal_ai != nullptr && cached_coastal_seg != nullptr &&
            !cached_coastal_seg->ocean_mask.empty() && cached_coastal_seg->ocean_mask.channels() == 1) {
            CoastalParallelOptions par_opts{};
            par_opts.use_prev_mask_roi = true;
            par_opts.skip_seg_when_cached = true;
            // 对齐 detect_fish_via_onnx_primary 尺度上限，避免缓存海面 ROI 过度放大导致小鱼影掉检。
            par_opts.roi_opts.max_scale_720 = 0.72;
            const CoastalParallelResult par =
                ctx.coastal_ai->segment_and_detect_fish_parallel(frame_bgr, cached_coastal_seg, par_opts);
            if (par.reused_cached_seg) {
                const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(cached_scene->coastal_scene);
                out.shadows = filter_onnx_fish_boxes(
                    frame_bgr, *ctx.mapper, par.fish_boxes, fish_ocean.mask_small.view(),
                    cached_scene->coastal_scene.pier_mask_small.view(), std::nullopt, target_quality,
                    /*min_y_720=*/55.0, /*max_y_720=*/595.0, /*water_tol_px_720=*/6.0,
                    /*strict_water_inside=*/false, /*bazaar_layout=*/false, /*player_y_720=*/410.0,
                    out.scene.non_fish_exclusion_mask_small.view());
                finalize_gate();
                return out;
            }
        }
        out.shadows = detect_fish_on_cached_scene(ctx, frame_bgr, out.scene, use_onnx, target_quality, confirming);
        finalize_gate();
        return out;
    }

    auto finish_bazaar = [&](const Image& canal_mask) -> FixedSpotDetection {
        out.scene = build_bazaar_scene(canal_mask, ctx.mapper);
        out.shadows = detect_fish_on_cached_scene(ctx, frame_bgr, out.scene, use_onnx, target_quality, confirming);
        finalize_gate();
        return out;
    };

    auto finish_inland = [&](const InlandWaterSceneSegment& inland) -> FixedSpotDetection {
        out.scene = build_inland_scene(inland, ctx.mapper);
        out.shadows = detect_fish_on_cached_scene(ctx, frame_bgr, out.scene, use_onnx, target_quality, confirming);
        finalize_gate();
        return out;
    };

    // 已确立会话水域锚点时严格锁定同源分割器，禁止丢水看岸时误回落其他分割器屏蔽丢水自愈。
    if (preferred_kind == FixedWaterKind::BazaarCanal) {
        Image canal_mask;
        if (try_bazaar_canal_mask(frame_bgr, /*strict_fingerprint=*/false, canal_mask)) {
            return finish_bazaar(canal_mask);
        }
        finalize_gate();
        return out;
    }
    if (preferred_kind == FixedWaterKind::InlandRiverOrPond) {
        const InlandSegmenterAI* inland_ai = resolve_fixed_inland_ai(ctx, use_onnx);
        const InlandWaterSceneSegment inland =
            segment_inland_water_scene(frame_bgr, ctx.mapper, inland_ai, use_onnx);
        if (inland.valid) {
            return finish_inland(inland);
        }
        finalize_gate();
        return out;
    }

    // 高特异街市运河指纹优先（仅未锚定时启用），防止纯视觉段被 DeepOcean 误归类。
    if (preferred_kind == FixedWaterKind::Unknown) {
        Image canal_mask;
        if (try_bazaar_canal_mask(frame_bgr, /*strict_fingerprint=*/true, canal_mask)) {
            return finish_bazaar(canal_mask);
        }
    }

    // Priority A：海岸 / 海边栈桥（双模型就绪且线程预算满足时并发执行 coastal_seg + fish_det；beach_seg 按协同门控懒加载）。
    const auto ff_prof = load_fishing_tuning_profile(ctx.resolver);
    const double min_usable_water = ff_prof->cast_aim.fixed_fishing.min_usable_water_ratio;
    const double ocean_min_ratio =
        (preferred_kind == FixedWaterKind::Ocean) ? min_usable_water : 0.04;
    CoastalSceneSegment coastal{};
    bool ocean_parallel_filtered = false;
    if (seg_ai != nullptr && fish_ai != nullptr && ctx.coastal_ai != nullptr) {
        CoastalParallelOptions par_opts{};
        par_opts.use_prev_mask_roi = false;
        par_opts.skip_seg_when_cached = false;
        const CoastalParallelResult par =
            ctx.coastal_ai->segment_and_detect_fish_parallel(frame_bgr, nullptr, par_opts);
        if (par.seg.has_value() && !par.seg->ocean_mask.empty() && !par.seg->pier_mask.empty()) {
            if (out_coastal_seg != nullptr) *out_coastal_seg = *par.seg;
            coastal = build_coastal_scene_from_onnx_seg(frame_bgr, *par.seg, ctx.mapper);
            maybe_apply_lazy_beach_seg_synergy(ctx, frame_bgr, coastal, use_onnx);
            if (coastal.ocean.ocean_ratio >= ocean_min_ratio) {
                out.scene = build_ocean_scene(coastal, ctx.mapper, frame_bgr);
                const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(coastal);
                out.shadows = filter_onnx_fish_boxes(
                    frame_bgr, *ctx.mapper, par.fish_boxes, fish_ocean.mask_small.view(),
                    coastal.pier_mask_small.view(), std::nullopt, target_quality,
                    /*min_y_720=*/55.0, /*max_y_720=*/595.0, /*water_tol_px_720=*/6.0,
                    /*strict_water_inside=*/false, /*bazaar_layout=*/false, /*player_y_720=*/410.0,
                    out.scene.non_fish_exclusion_mask_small.view());
                ocean_parallel_filtered = true;
            }
        }
    }
    if (ocean_parallel_filtered) {
        finalize_gate();
        return out;
    }

    if (coastal.ocean.mask_small.empty()) {
        coastal = segment_coastal_scene(frame_bgr, seg_ai, ctx.mapper, use_onnx, /*beach_seg=*/nullptr,
                                        /*force_beach_seg=*/false);
        maybe_apply_lazy_beach_seg_synergy(ctx, frame_bgr, coastal, use_onnx);
    }
    if (coastal.ocean.ocean_ratio >= ocean_min_ratio) {
        out.scene = build_ocean_scene(coastal, ctx.mapper, frame_bgr);
        const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(coastal);
        out.shadows = detect_fish_shadows(frame_bgr, *ctx.mapper, &fish_ocean,
                                          ctx.fish_detector, use_onnx, std::nullopt,
                                          target_quality, fish_ai, coastal.pier_mask_small.view(),
                                          out.scene.non_fish_exclusion_mask_small.view());
        finalize_gate();
        return out;
    }

    if (preferred_kind == FixedWaterKind::Ocean) {
        finalize_gate();
        return out;
    }

    // Priority C：内陆河流 / 湖泊 / 鱼塘（仅未锚定且海面未命中时按需探测）
    {
        const InlandSegmenterAI* inland_ai = resolve_fixed_inland_ai(ctx, use_onnx);
        const InlandWaterSceneSegment inland =
            segment_inland_water_scene(frame_bgr, ctx.mapper, inland_ai, use_onnx);
        if (inland.valid) {
            return finish_inland(inland);
        }
    }

    finalize_gate();
    return out;
}

FixedSpotDetection detect_fixed_spot_scene_and_fish(const TaskContext& ctx,
                                                    const ImageView& frame_bgr,
                                                    bool use_onnx,
                                                    std::string_view target_quality,
                                                    FixedWaterKind preferred_kind,
                                                    bool confirming,
                                                    const FixedWaterScene* cached_scene,
                                                    const CoastalSegResult* cached_coastal_seg,
                                                    CoastalSegResult* out_coastal_seg) {
    return detect_fixed_spot_scene_and_fish_impl(
        ctx, frame_bgr, use_onnx, target_quality, preferred_kind, confirming,
        cached_scene, cached_coastal_seg, out_coastal_seg,
        /*motion_gate=*/nullptr, /*now_s=*/0.0, kMinUsableWaterRatio);
}

std::function<std::vector<FishShadow>(const ImageView&)> make_fixed_spot_live_fish_fn(
    const TaskContext& ctx,
    const FixedWaterScene& cached_scene,
    bool use_onnx,
    std::string_view target_quality) {
    const FixedWaterScene scene_copy = cached_scene;
    const std::string quality_copy(target_quality);
    return [&ctx, scene_copy, use_onnx, quality_copy](const ImageView& rf) -> std::vector<FishShadow> {
        if (scene_copy.kind == FixedWaterKind::Unknown) {
            return detect_fixed_spot_scene_and_fish(ctx, rf, use_onnx, quality_copy, FixedWaterKind::Unknown, true)
                .shadows;
        }
        return detect_fish_on_cached_scene(ctx, rf, scene_copy, use_onnx, quality_copy, /*confirming=*/true);
    };
}

LocalFishDetectFn make_fixed_spot_local_fish_fn(const TaskContext& ctx,
                                                const FixedWaterScene& cached_scene,
                                                bool use_onnx,
                                                std::string_view target_quality) {
    if (ctx.mapper == nullptr || !use_onnx) {
        return {};
    }
    const FishDetectorOnnx* fish_ai = resolve_fixed_fish_ai(ctx, use_onnx);
    if (fish_ai == nullptr) {
        return {};
    }
    if (cached_scene.kind == FixedWaterKind::Ocean) {
        const OceanSegmentResult fish_ocean = build_fish_shadow_ocean_mask(cached_scene.coastal_scene);
        const Image fallback_excl = cached_scene.non_fish_exclusion_mask_small.empty()
                                        ? build_coastal_non_fish_exclusion_mask(cached_scene.coastal_scene)
                                        : Image{};
        const ImageView excl_view = cached_scene.non_fish_exclusion_mask_small.empty()
                                        ? fallback_excl.view()
                                        : cached_scene.non_fish_exclusion_mask_small.view();
        return make_coastal_local_fish_detect_fn(
            *ctx.mapper, fish_ocean, fish_ai, target_quality,
            cached_scene.pier_mask_small.view(), /*water_tol_px_720=*/6.0, excl_view);
    }
    if (!cached_scene.water_mask_small.empty() &&
        (cached_scene.kind == FixedWaterKind::InlandRiverOrPond || cached_scene.kind == FixedWaterKind::BazaarCanal)) {
        LocalFishCropFilterOptions opts{};
        opts.bypass_ocean_cyan_fallback = true;
        double tol = 22.0;
        if (cached_scene.kind == FixedWaterKind::BazaarCanal) {
            opts.conf_fish = 0.28;
            opts.conf_gold = 0.35;
            opts.min_y_720 = 100.0;
            opts.max_y_720 = 600.0;
            opts.strict_water_inside = true;
            opts.bazaar_layout = true;
            opts.player_y_720 = 445.0;
            tol = 0.0;
        } else {
            opts.min_y_720 = 55.0;
            opts.max_y_720 = 640.0;
            opts.strict_water_inside = false;
            opts.bazaar_layout = false;
            opts.player_y_720 = 410.0;
            opts.route_exclusion_mask = cached_scene.route_exclusion_mask.view();
            tol = 22.0;
        }
        return make_water_mask_local_fish_detect_fn(
            *ctx.mapper, cached_scene.water_mask_small.view(), fish_ai, target_quality, {}, tol, opts);
    }
    return {};
}

std::optional<TrackedFish> select_fixed_spot_target_fish(const FishShadowTracker& tracker,
                                                         Point player_pt,
                                                         std::string_view target_quality,
                                                         double scale,
                                                         bool require_confirmed,
                                                         bool include_high_conf_first_frame,
                                                         const std::vector<FixedAvoidSpot>& avoid_spots,
                                                         double now_s,
                                                         double max_fish_bearing_deg) {
    const double s = std::max(0.25, scale);
    std::vector<TrackedFish> pool =
        require_confirmed ? tracker.confirmed_tracks(include_high_conf_first_frame) : tracker.active_tracks();
    if (pool.empty()) {
        return std::nullopt;
    }

    auto collect_filtered = [&](bool enforce_avoid) -> std::vector<TrackedFish> {
        std::vector<TrackedFish> filtered;
        filtered.reserve(pool.size());
        for (const auto& tr : pool) {
            if (require_confirmed && tr.miss_streak > 0) continue;
            if (!matches_target_quality(tr.latest, target_quality)) continue;
            // 硬拦截角色背后（dy_up <= 0）与极端侧方（|bearing| > max_fish_bearing_deg）鱼影，防止侧抛把 3D 躯干逐竿扭偏。
            if (!is_fixed_spot_fish_in_front_arc({tr.latest.cx, tr.latest.cy}, player_pt, s, max_fish_bearing_deg)) {
                continue;
            }
            if (enforce_avoid && is_spot_avoided({tr.latest.cx, tr.latest.cy}, avoid_spots, now_s, s)) {
                continue;
            }
            filtered.push_back(tr);
        }
        return filtered;
    };

    std::vector<TrackedFish> cands = collect_filtered(/*enforce_avoid=*/true);
    if (cands.empty()) {
        // 仅当全部鱼影都被暂避时不再放行仍在冷却期内的超距点，交由外层等待刷新或冷却到期。
        return std::nullopt;
    }

    // gold_priority 模式下若存在匹配金色鱼影，强制优先锁定金鱼。
    if (target_quality == "gold_priority") {
        const bool has_gold = std::any_of(cands.begin(), cands.end(),
                                          [](const TrackedFish& t) { return t.latest.is_gold; });
        if (has_gold) {
            std::erase_if(cands, [](const TrackedFish& t) { return !t.latest.is_gold; });
        }
    }

    auto score_track = [&](const TrackedFish& tr) -> double {
        const double dx_720 = (static_cast<double>(tr.latest.cx) - static_cast<double>(player_pt.x)) / s;
        const double dy_720 = (static_cast<double>(tr.latest.cy) - static_cast<double>(player_pt.y)) / s;
        const ReticleSectorAssessment sec = assess_cast_sector_and_facing(dx_720, dy_720, 0.0, false);
        const double abs_bearing = std::abs(sec.heading_diff_deg);

        // 综合代价越低越优：优先正前可抛扇区 [173,510]x[-55°,+55°]，再看距离、置信度与活体状态。
        double cost = sec.dist_720;
        if (sec.in_distance_band && sec.in_body_sector) {
            cost -= 180.0;
        } else if (sec.in_distance_band && abs_bearing <= 75.0) {
            cost -= 80.0;
        } else if (sec.dist_720 > kReticleMaxDist720) {
            cost += (sec.dist_720 - kReticleMaxDist720) * 1.5 + 120.0;
        }
        cost += abs_bearing * 0.8;
        cost -= std::clamp(tr.latest.score, 0.0, 1.0) * 90.0;
        cost -= std::clamp(tr.liveness_score, 0.0, 1.0) * 60.0;
        if (tr.is_stationary_suspect) {
            cost += 140.0;
        }
        if (tr.latest.is_gold) {
            cost -= 120.0;
        }
        return cost;
    };

    const auto best_it = std::min_element(cands.begin(), cands.end(), [&](const TrackedFish& a, const TrackedFish& b) {
        return score_track(a) < score_track(b);
    });
    return *best_it;
}

void emit_fixed_missing_fish_model_warning(TaskContext& ctx) {
    detail::emit_warn(
        ctx,
        "未加载鱼影 ONNX 模型（fish_det.onnx 缺失，可能为精简版安装包），已切换为纯视觉水域+鱼影门控模式；"
        "仍仅在识别到明确鱼影时才抛竿，绝不无鱼盲抛。若当前水域反光/夜色导致长期未检出鱼影，"
        "请确认镜头对准水面或改用完整模型包。");
}

void center_camera_yaw_only(TaskContext& ctx,
                            VirtualJoystick& stick,
                            FishShadow& target,
                            const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                            double& io_total_cam_dx,
                            double max_total_cam_dx,
                            int max_iters,
                            CastStrategy cast_strategy) {
    if (!ctx.mapper || !ctx.clock || ctx.should_stop()) return;
    auto cam_guard = common::make_scope_guard([&stick]() {
        stick.release_camera(TouchReleaseReason::Interact);
    });

    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const FixedFishingTuningProfile& ff = fishing_prof->cast_aim.fixed_fishing;
    const CastStrategyProfile prof = resolve_effective_cast_strategy_profile(cast_strategy, ctx.resolver);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    const double player_y = static_cast<double>(safe.y) + 420.0 * s;

    const bool has_online = stick.calibrated_deg_per_camera_px720().has_value() ||
                            global_calibrated_deg_per_camera_px720().has_value();
    const CastCameraSensitivity cam_sens =
        make_cast_camera_sensitivity(stick.effective_deg_per_camera_px720(), has_online);
    const double kPxPerDeg = cam_sens.px_per_deg;
    const double kDegPerPx = cam_sens.deg_per_px;
    constexpr double kRadToDeg = 180.0 / VirtualJoystick::kPi;
    constexpr double kDegToRad = VirtualJoystick::kPi / 180.0;

    const double capped_total = std::clamp(max_total_cam_dx, 60.0, kMaxUnwindDx720);
    const int iters = std::clamp(max_iters, 1, 3);

    for (int iter = 0; iter < iters && !ctx.should_stop(); ++iter) {
        const double dx_720 = (static_cast<double>(target.cx) - center_x) / s;
        const double dy_up_720 = (player_y - static_cast<double>(target.cy)) / s;
        if (std::abs(dx_720) <= prof.cam_center_tol_px && dy_up_720 >= prof.cam_min_dy_up) {
            break;
        }
        const double bearing_deg = std::atan2(dx_720, std::max(12.0, dy_up_720)) * kRadToDeg;
        double step_dx = std::clamp(bearing_deg * kPxPerDeg, -ff.max_step_dx_720, ff.max_step_dx_720);
        const double remain_pos = capped_total - io_total_cam_dx;
        const double remain_neg = -capped_total - io_total_cam_dx;
        step_dx = std::clamp(step_dx, remain_neg, remain_pos);
        if (std::abs(step_dx) < prof.cam_min_step_dx) {
            break;
        }
        if (iter == 0) {
            detail::emit_info(ctx, "定点纯镜头微偏对准鱼影（方位角 " +
                                       std::to_string(static_cast<int>(std::lround(bearing_deg))) +
                                       "°，drag_dx=" + std::to_string(static_cast<int>(std::lround(step_dx))) +
                                       "，0 左摇杆位移）");
        }
        (void)stick.drag_camera(step_dx, 0.0, 5, 0.018, /*resume_move=*/false);
        io_total_cam_dx += step_dx;
        ctx.clock->sleep_s(prof.cam_step_sleep_s);

        const double rot_rad = step_dx * kDegPerPx * kDegToRad;
        const double cr = std::cos(rot_rad);
        const double sr = std::sin(rot_rad);
        const double pred_x = center_x + (dx_720 * cr - dy_up_720 * sr) * s;
        const double pred_y = player_y - (dx_720 * sr + dy_up_720 * cr) * s;
        target.cx = std::clamp(static_cast<int>(std::lround(pred_x)), safe.x + 8, safe.right() - 8);
        target.cy = std::clamp(static_cast<int>(std::lround(pred_y)), safe.y + 8, safe.bottom() - 8);

        if (!detect_fn || !ctx.frames || ctx.should_stop()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        perception::FramePerception aim_fp;
        aim_fp.reset_for_frame(cap.value.view(), 0u);
        perception::onnx::ScopedFramePerception aim_fp_scope(aim_fp);
        const auto fresh = detect_fn(cap.value.view());
        if (fresh.empty()) break;

        const FishShadow* best_f = nullptr;
        double best_score = 1e18;
        for (const auto& f : fresh) {
            const double d_pred = std::hypot(static_cast<double>(f.cx) - pred_x, static_cast<double>(f.cy) - pred_y);
            const double d_mid = std::hypot(static_cast<double>(f.cx) - center_x,
                                            static_cast<double>(f.cy) - (safe.y + 260.0 * s));
            double sc = (d_pred <= 260.0 * s) ? d_pred : (300.0 * s + d_mid);
            if (f.is_gold != target.is_gold) sc += 200.0 * s;
            if (sc < best_score) {
                best_score = sc;
                best_f = &f;
            }
        }
        if (best_f == nullptr) break;
        const double new_dx_720 = (static_cast<double>(best_f->cx) - center_x) / s;
        const double new_dy_up_720 = (player_y - static_cast<double>(best_f->cy)) / s;
        const double prev_abs_bearing = std::abs(bearing_deg);
        const double new_abs_bearing = std::abs(std::atan2(new_dx_720, std::max(12.0, new_dy_up_720)) * kRadToDeg);
        target = *best_f;
        if ((prev_abs_bearing - new_abs_bearing) < 6.0 && (std::abs(dx_720) - std::abs(new_dx_720)) < 15.0) {
            break;
        }
    }
}

FixedRecenterResult recenter_camera_on_water(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             FixedWaterAnchor& anchor,
                                             double aim_cam_dx_720,
                                             bool use_onnx,
                                             double tol_norm,
                                             const Image* initial_frame) {
    FixedRecenterResult out{};
    if (!ctx.frames || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return out;
    }

    auto cam_guard = common::make_scope_guard([&stick]() {
        stick.release_camera(TouchReleaseReason::Interact);
    });

    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }

    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const FixedFishingTuningProfile& ff = fishing_prof->cast_aim.fixed_fishing;
    const double min_usable_water = ff.min_usable_water_ratio;
    const double recovered_water = std::max(kRecoveredWaterRatio, min_usable_water);

    double target_cx = anchor.initialized ? anchor.target_cx_norm : 0.50;
    double target_cy = anchor.initialized ? anchor.target_cy_norm : 0.34;
    double min_good_water = compute_min_good_water(anchor, ff.min_good_water_ratio_floor);
    const double tol = std::clamp(tol_norm, 0.02, 0.25);

    auto sync_anchor_targets = [&]() {
        target_cx = anchor.initialized ? anchor.target_cx_norm : 0.50;
        target_cy = anchor.initialized ? anchor.target_cy_norm : 0.34;
        min_good_water = compute_min_good_water(anchor, ff.min_good_water_ratio_floor);
    };

    perception::FramePerception recenter_fp;
    std::uint64_t recenter_frame_seq = 0u;
    auto measure_scene = [&](const Image* reused_frame) -> std::optional<FixedWaterScene> {
        if (ctx.should_stop()) return std::nullopt;
        const FixedWaterKind locked_kind =
            anchor.initialized ? anchor.anchor_kind : FixedWaterKind::Unknown;
        if (reused_frame != nullptr && !reused_frame->empty()) {
            recenter_fp.reset_for_frame(reused_frame->view(), ++recenter_frame_seq);
            perception::onnx::ScopedFramePerception scope(recenter_fp);
            return detect_fixed_spot_scene_only(ctx, reused_frame->view(), use_onnx, locked_kind);
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return std::nullopt;
        }
        recenter_fp.reset_for_frame(cap.value.view(), ++recenter_frame_seq);
        perception::onnx::ScopedFramePerception scope(recenter_fp);
        return detect_fixed_spot_scene_only(ctx, cap.value.view(), use_onnx, locked_kind);
    };

    auto update_final = [&](const FixedWaterScene& sc) {
        out.final_water_ratio = sc.water_ratio;
        out.final_cx_norm = sc.centroid_x_norm;
        out.final_cy_norm = sc.centroid_y_norm;
    };

    auto is_within_deadzone = [&](const FixedWaterScene& sc) -> bool {
        return sc.water_ratio >= min_good_water &&
               std::abs(sc.centroid_x_norm - target_cx) <= tol &&
               std::abs(sc.centroid_y_norm - target_cy) <= tol;
    };

    // Step 2：先反拉本轮主动瞄准记录的偏航角，零成本抵消主动转镜漂移。
    bool unwound = false;
    if (std::abs(aim_cam_dx_720) >= 12.0 && !ctx.should_stop()) {
        out.attempted = true;
        const double unwind_dx = std::clamp(-aim_cam_dx_720, -kMaxUnwindDx720, kMaxUnwindDx720);
        drag_camera_bounded_horizontal(stick, unwind_dx, 5, 0.018, &out, ff.max_step_dx_720);
        unwound = true;
        ctx.clock->sleep_s(ff.camera_settle_sleep_s);
    }

    // Step 3：提取实时水域质心与死区判定。
    auto cur_opt = measure_scene(unwound ? nullptr : initial_frame);
    if (!cur_opt.has_value()) {
        return out;
    }
    FixedWaterScene cur = std::move(*cur_opt);
    update_final(cur);
    if (!anchor.initialized && cur.water_ratio >= 0.05) {
        anchor = build_fixed_water_anchor(cur);
        sync_anchor_targets();
    }
    if (is_within_deadzone(cur)) {
        out.aligned = true;
        return out;
    }

    out.attempted = true;

    // Step 4：低水面丢失保护探寻（有界下压 + 分级对称扇区扫 ±95/±210/±340px≈±73° + 方向记忆，绝不 360° 无限空转）。
    if (cur.water_ratio < min_usable_water) {
        bool recovered = false;
        // 4a：最多 2 步下压俯视探索（+dy 压向俯视使水面向上进入前向可抛区）；无改善即刻分段撤回。
        double pushed_down_dy = 0.0;
        for (int p = 0; p < 2 && !ctx.should_stop(); ++p) {
            const double prev_ratio = cur.water_ratio;
            constexpr double kProbeDownDy = 85.0;
            (void)stick.drag_camera(0.0, kProbeDownDy, 4, 0.018, /*resume_move=*/false);
            ++out.steps_taken;
            out.total_abs_dy_720 += kProbeDownDy;
            pushed_down_dy += kProbeDownDy;
            ctx.clock->sleep_s(ff.camera_settle_sleep_s);
            auto next_opt = measure_scene(nullptr);
            if (!next_opt.has_value()) return out;
            cur = std::move(*next_opt);
            update_final(cur);
            if (cur.water_ratio >= recovered_water) {
                recovered = true;
                break;
            }
            if (cur.water_ratio <= prev_ratio + 0.005) {
                // 下压后未出现更多水面（例如纯陆地或已到俯视限位），立刻分段撤回避免超单步限幅。
                drag_camera_bounded_vertical(stick, -pushed_down_dy, 4, 0.018, &out, ff.max_step_dy_720);
                pushed_down_dy = 0.0;
                ctx.clock->sleep_s(0.08);
                break;
            }
        }

        // 4b：分级有界扇区探寻（先沿记忆有效方向探测 +95/+210/+340，再探反方向 -95/-210/-340；未见水严格归位原点）。
        if (!recovered && cur.water_ratio < min_usable_water && !ctx.should_stop()) {
            int pref_dir = anchor.last_recovery_dir;
            if (pref_dir == 0) {
                pref_dir = (aim_cam_dx_720 > 12.0) ? -1 : 1;
            } else {
                pref_dir = (pref_dir < 0) ? -1 : 1;
            }
            const double d = static_cast<double>(pref_dir);
            const double probe_targets[6] = {
                95.0 * d, 210.0 * d, 340.0 * d,
                -95.0 * d, -210.0 * d, -340.0 * d,
            };
            double cur_offset = 0.0;
            for (const double target_offset : probe_targets) {
                if (ctx.should_stop()) {
                    break;
                }
                const double delta = target_offset - cur_offset;
                drag_camera_bounded_horizontal(stick, delta, 4, 0.018, &out, ff.max_step_dx_720);
                cur_offset = target_offset;
                ctx.clock->sleep_s(ff.camera_settle_sleep_s);
                auto probe_opt = measure_scene(nullptr);
                if (!probe_opt.has_value()) {
                    return out;
                }
                cur = std::move(*probe_opt);
                update_final(cur);
                if (cur.water_ratio >= recovered_water) {
                    recovered = true;
                    anchor.last_recovery_dir = (cur_offset >= 0.0) ? 1 : -1;
                    break;
                }
            }

            if (!recovered && !ctx.should_stop()) {
                if (std::abs(cur_offset) >= 1.0) {
                    drag_camera_bounded_horizontal(stick, -cur_offset, 4, 0.018, &out);
                    ctx.clock->sleep_s(0.08);
                }
                out.water_lost = true;
                detail::emit_warn(ctx, "钓后未在视野周边检测到足够水面（占比 " +
                                           std::to_string(static_cast<int>(std::lround(cur.water_ratio * 100.0))) +
                                           "%），停止视角修正以防空转");
                return out;
            }
        }
    }

    // Step 5：纯右侧镜头有界 P-Loop 闭环归位（+dx 水左移，+dy 压俯视水体上移）。
    double loop_abs_dx = 0.0;
    double loop_abs_dy = 0.0;
    int no_improve_streak = 0;

    auto apply_min_step = [](double raw, double min_abs, double max_abs) -> double {
        if (std::abs(raw) < 1e-6) return 0.0;
        const double mag = std::clamp(std::abs(raw), min_abs, max_abs);
        return std::copysign(mag, raw);
    };

    for (int iter = 0; iter < ff.max_recenter_iters && !ctx.should_stop(); ++iter) {
        if (is_within_deadzone(cur)) {
            out.aligned = true;
            break;
        }
        const double ex_norm = cur.centroid_x_norm - target_cx;
        const double ey_norm = cur.centroid_y_norm - target_cy;
        const double prev_err = std::hypot(ex_norm, ey_norm);
        const bool low_water = (cur.water_ratio < min_good_water);

        double step_dx = 0.0;
        double step_dy = 0.0;
        if (std::abs(ex_norm) > tol || (low_water && std::abs(ex_norm) >= 0.015)) {
            step_dx = apply_min_step(ex_norm * 1280.0 * 0.55, kMinEffectiveStepDx720, ff.max_step_dx_720);
        }
        if (std::abs(ey_norm) > tol) {
            step_dy = apply_min_step(ey_norm * 720.0 * 0.70, kMinEffectiveStepDy720, ff.max_step_dy_720);
        }
        // 面积不足但质心已落入死区时，禁止双轴归零直接 break：强制正 dy 下压俯视拉回水面面积。
        if (low_water && std::abs(ey_norm) <= tol) {
            step_dy = kLowWaterForceDownDy720;
        } else if (low_water && std::abs(step_dx) < 1.0 && std::abs(step_dy) < 1.0) {
            step_dy = kLowWaterForceDownDy720;
        }

        const double rem_x = std::max(0.0, kMaxTotalRecenterDx720 - loop_abs_dx);
        const double rem_y = std::max(0.0, kMaxTotalRecenterDy720 - loop_abs_dy);
        step_dx = std::clamp(step_dx, -rem_x, rem_x);
        step_dy = std::clamp(step_dy, -rem_y, rem_y);
        if (std::abs(step_dx) < 1.0 && std::abs(step_dy) < 1.0) {
            break;
        }

        (void)stick.drag_camera(step_dx, step_dy, 4, 0.018, /*resume_move=*/false);
        ++out.steps_taken;
        loop_abs_dx += std::abs(step_dx);
        loop_abs_dy += std::abs(step_dy);
        out.total_abs_dx_720 += std::abs(step_dx);
        out.total_abs_dy_720 += std::abs(step_dy);
        ctx.clock->sleep_s(ff.camera_settle_sleep_s);

        auto next_opt = measure_scene(nullptr);
        if (!next_opt.has_value()) {
            break;
        }
        const FixedWaterScene next = std::move(*next_opt);
        const double new_err = std::hypot(next.centroid_x_norm - target_cx, next.centroid_y_norm - target_cy);
        const bool water_grew = (next.water_ratio > cur.water_ratio + 0.01);

        cur = next;
        update_final(cur);

        if (is_within_deadzone(cur)) {
            out.aligned = true;
            break;
        }

        // 静态帧/撞限位早停保护：须连续 >= 2 步误差无收敛且水面未扩张才早停，避免单帧缓冲滞后误杀。
        if ((prev_err - new_err) < 0.015 && !water_grew) {
            ++no_improve_streak;
            if (no_improve_streak >= 2) {
                out.stopped_early_static = true;
                break;
            }
        } else {
            no_improve_streak = 0;
        }
    }

    if (!out.aligned && is_within_deadzone(cur)) {
        out.aligned = true;
    }
    return out;
}

FixedBodyAlignResult align_fixed_spot_body_to_camera(TaskContext& ctx,
                                                     VirtualJoystick& stick,
                                                     const FixedRecenterResult& recenter,
                                                     const FixedWaterAnchor& anchor,
                                                     bool trigger_reason_met,
                                                     int cast_epoch,
                                                     FixedBodyAlignState& state) {
    FixedBodyAlignResult out{};
    if (!trigger_reason_met || !ctx.clock || ctx.should_stop() || stick.is_stop_locked()) {
        return out;
    }
    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const FixedFishingTuningProfile& ff = fishing_prof->cast_aim.fixed_fishing;
    const double min_good_water = compute_min_good_water(anchor, ff.min_good_water_ratio_floor);
    if (!recenter.aligned || recenter.water_lost || recenter.final_water_ratio < min_good_water) {
        out.skipped_unsafe_water = true;
        return out;
    }
    const double now_s = ctx.clock->now_s();
    if ((now_s - state.last_align_t_s) < kFixedBodyAlignCooldownS ||
        (state.last_align_cast_epoch == cast_epoch && state.aligns_in_current_epoch >= 1)) {
        out.skipped_cooldown = true;
        return out;
    }

    if (stick.is_camera_held()) {
        stick.release_camera(TouchReleaseReason::Interact);
    }
    const bool ok = stick.step_move(-VirtualJoystick::kPi * 0.5, ff.body_align_mag,
                                    ff.body_align_dur_s, /*release_after=*/true);
    stick.release_move(TouchReleaseReason::Interact);
    if (!ok) {
        return out;
    }
    ctx.clock->sleep_s(kFixedBodyAlignSettleS);

    out.triggered = true;
    out.duration_s = ff.body_align_dur_s;
    out.magnitude = ff.body_align_mag;
    state.last_align_t_s = ctx.clock->now_s();
    if (state.last_align_cast_epoch != cast_epoch) {
        state.last_align_cast_epoch = cast_epoch;
        state.aligns_in_current_epoch = 1;
    } else {
        ++state.aligns_in_current_epoch;
    }
    return out;
}

FixedWaitFishResult wait_for_fish_shadow(TaskContext& ctx,
                                         const FixedFishingConfig& cfg,
                                         VirtualJoystick& stick,
                                         FixedWaterAnchor& anchor,
                                         FishShadowTracker& tracker,
                                         const std::vector<FixedAvoidSpot>& avoid_spots,
                                         bool use_custom_stop,
                                         double custom_deadline_s,
                                         FixedWaitFishState& state,
                                         const FixedWaitCallbacks& cbs) {
    FixedWaitFishResult out{};
    if (!ctx.frames || !ctx.clock || !ctx.mapper) {
        out.status = FixedWaitStatus::CaptureFailed;
        out.message = "TaskContext 缺少截屏/时钟/坐标依赖";
        return out;
    }

    const double poll_s = std::clamp(cfg.wait_fish_poll_s, 0.05, 2.0);
    const double wait_start_t = ctx.clock->now_s();
    double last_progress_log_t = wait_start_t;
    double last_bag_ocr_t = -1e9;
    double no_water_since_t = -1.0;
    int no_water_streak = 0;
    bool wait_recentered_once = false;
    bool warned_no_water_no_model = false;
    const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
    const FixedFishingTuningProfile& ff = fishing_prof->cast_aim.fixed_fishing;
    const CastStrategyProfile cast_prof = resolve_effective_cast_strategy_profile(cfg.cast_strategy, ctx.resolver);
    const double s = std::max(0.25, ctx.mapper->scale());
    perception::FramePerception wait_fp;
    std::uint64_t wait_frame_seq = 0u;
    FixedWaitSegCache seg_cache{};
    FixedWaterMotionEmaGate motion_gate{};
    auto invalidate_seg_cache = [&]() noexcept {
        seg_cache.invalidate();
        motion_gate.reset();
    };

    while (true) {
        const double iter_start_t = ctx.clock->now_s();
        if (ctx.should_stop()) {
            out.status = FixedWaitStatus::Stopped;
            return out;
        }
        if (use_custom_stop && iter_start_t >= custom_deadline_s) {
            out.status = FixedWaitStatus::CustomDurationReached;
            return out;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            out.status = FixedWaitStatus::CaptureFailed;
            out.message = cap.error;
            return out;
        }
        const double cap_t = ctx.clock->now_s();
        ++out.poll_iterations;
        const ImageView fv = cap.value.view();
        // 主线程绑定单帧共享缓存：双模并行时 worker 线程看不到主线程 TLS 保持无竞争，主线程 coastal_seg+beach_seg 复用降采样。
        wait_fp.reset_for_frame(fv, ++wait_frame_seq);
        perception::onnx::ScopedFramePerception wait_fp_scope(wait_fp);

        // 1. 挂断来电（1.5s 节流；来电界面可能伴随镜头/画面变动，主动失效水域缓存）
        if (detail::dismiss_incoming_call_if_present(ctx, fv, state.last_call_check_t, 1.5)) {
            tracker.reset();
            invalidate_seg_cache();
            continue;
        }

        // 2. 断线与 8s 顶号无条件 OCR 兜底（复用主线 check_fixed_network）
        if (cbs.check_network) {
            FishingStopReason nr_reason = FishingStopReason::NetworkFatal;
            std::string nr_code;
            std::string nr_msg;
            const int net_rc = cbs.check_network(fv, /*require_visual_hint=*/true, nr_reason, nr_code, nr_msg);
            if (net_rc < 0) {
                out.status = (nr_reason == FishingStopReason::Stopped) ? FixedWaitStatus::Stopped
                                                                       : FixedWaitStatus::NetworkFatal;
                out.error_code = std::move(nr_code);
                out.message = std::move(nr_msg);
                return out;
            }
            if (net_rc > 0) {
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
        }

        // 3. 胶囊视觉门控 + 1.0s 节流核查背包满 / 工具损坏（无胶囊零 OCR）
        if (is_center_toast_bag_full(ctx, fv, &last_bag_ocr_t, 1.0)) {
            out.status = FixedWaitStatus::BagFullOrToolBroken;
            out.message = "检测到背包已满或鱼竿耐久/鱼饵不足";
            return out;
        }

        // 4. 误触对白 / 过饱 / 星光播报自愈（传 nullptr 严守 0 左摇杆）
        {
            const auto rec = recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &fv);
            if (rec.was_blocked) {
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
        }

        // 5. 非空闲 HUD 处理（先全帧断线检查 -> 安全遮挡弹窗 -> 已抛竿态续接）
        const bool idle_now = (ctx.hud_probe == nullptr) || ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
        if (!idle_now) {
            if (cbs.check_network) {
                FishingStopReason nr_reason = FishingStopReason::NetworkFatal;
                std::string nr_code;
                std::string nr_msg;
                const int net_rc = cbs.check_network(fv, /*require_visual_hint=*/false, nr_reason, nr_code, nr_msg);
                if (net_rc < 0) {
                    out.status = (nr_reason == FishingStopReason::Stopped) ? FixedWaitStatus::Stopped
                                                                           : FixedWaitStatus::NetworkFatal;
                    out.error_code = std::move(nr_code);
                    out.message = std::move(nr_msg);
                    return out;
                }
                if (net_rc > 0) {
                    tracker.reset();
                    invalidate_seg_cache();
                    continue;
                }
            }
            if (detail::dismiss_blocking_overlay_if_safe(ctx, fv)) {
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
            bool zero_stamina_non_idle = false;
            if (ctx.food != nullptr) {
                const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
                zero_stamina_non_idle = fst.hunger_zero || fst.low_stamina_toast;
            }
            if (!zero_stamina_non_idle && out.poll_iterations == 1 && ctx.hud_probe != nullptr) {
                out.status = FixedWaitStatus::AlreadyCast;
                out.confirm_frame = std::move(cap.value);
                out.confirm_t_s = cap_t;
                return out;
            }
        }

        // 6. 首竿前持竿/去备忘录准备
        if (!state.first_cast_prepared) {
            state.first_cast_prepared = true;
            if (cbs.prepare_before_first_cast && cbs.prepare_before_first_cast(fv)) {
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
        }

        // 7. 补食检查
        if (ctx.food != nullptr) {
            const FoodStatus fst = ctx.food->inspect(fv, *ctx.mapper);
            if (fst.hunger_zero || fst.low_stamina_toast) {
                if (cbs.try_eat) {
                    if (const auto stop_r = cbs.try_eat(/*force=*/false, fv); stop_r.has_value()) {
                        switch (*stop_r) {
                        case FishingStopReason::OutOfStaminaNoFood:
                            out.status = FixedWaitStatus::OutOfStaminaNoFood;
                            break;
                        case FishingStopReason::EatCircuitBroken:
                            out.status = FixedWaitStatus::EatCircuitBroken;
                            break;
                        case FishingStopReason::CaptureFailed:
                            out.status = FixedWaitStatus::CaptureFailed;
                            break;
                        default:
                            out.status = FixedWaitStatus::Stopped;
                            break;
                        }
                        return out;
                    }
                }
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
        }

        // 8. 空闲等待窗顺手领足迹（Startup / PatrolGap 3s 节流）
        if (cfg.auto_claim_footprints && idle_now && cbs.claim_footprints && !ctx.should_stop() &&
            (!state.startup_fp_checked || (cap_t - state.last_fp_poll_t) >= 3.0)) {
            const bool is_startup = !state.startup_fp_checked;
            state.startup_fp_checked = true;
            state.last_fp_poll_t = cap_t;
            const FixedWaitFootprintsStatus fp_st = cbs.claim_footprints(fv, is_startup);
            if (fp_st == FixedWaitFootprintsStatus::FailedReturnHud) {
                out.status = FixedWaitStatus::Stopped;
                out.message = "足迹领奖后未能确认返回主世界 HUD，安全停止定点钓鱼";
                return out;
            }
            if (fp_st == FixedWaitFootprintsStatus::ClaimedReturnedHud) {
                tracker.reset();
                invalidate_seg_cache();
                if (cfg.recenter_water_after_catch && !ctx.should_stop()) {
                    (void)recenter_camera_on_water(ctx, stick, anchor, 0.0, cfg.use_onnx, cfg.recenter_tol_norm);
                }
                continue;
            }
        }

        // 9. 四水域统一检测与鱼影跟踪（静止机位 18s 内复用缓存分割结果；缩略灰度帧差超阈值或丢水/切场景单帧立即失效）
        const bool use_seg_cache = seg_cache.usable(cap_t, fv.width(), fv.height(), anchor.anchor_kind, fv);
        if (!use_seg_cache) {
            motion_gate.reset();
        }
        CoastalSegResult fresh_coastal_raw{};
        const FixedSpotDetection det = detect_fixed_spot_scene_and_fish_impl(
            ctx, fv, cfg.use_onnx, cfg.target_quality, anchor.anchor_kind, /*confirming=*/false,
            use_seg_cache ? &seg_cache.scene : nullptr,
            (use_seg_cache && seg_cache.has_coastal_raw) ? &seg_cache.coastal_raw : nullptr,
            &fresh_coastal_raw,
            &motion_gate,
            cap_t,
            ff.min_usable_water_ratio);
        if (det.scene.water_ratio >= ff.min_usable_water_ratio &&
            det.scene.kind != FixedWaterKind::Unknown && !det.scene.water_mask_small.empty()) {
            if (!det.reused_seg_cache) {
                seg_cache.store(cap_t, fv.width(), fv.height(), det.scene,
                                fresh_coastal_raw.ocean_mask.empty() ? nullptr : &fresh_coastal_raw, fv);
            }
        } else {
            invalidate_seg_cache();
        }
        if (!anchor.initialized && det.scene.water_ratio >= 0.05) {
            anchor = build_fixed_water_anchor(det.scene);
        }
        if (det.missing_fish_model_fallback && !state.warned_missing_model) {
            state.warned_missing_model = true;
            emit_fixed_missing_fish_model_warning(ctx);
        }

        // 水面丢失早诊：等待期内最多触发 1 次有界回正，避免关闭弹窗/来电后视角歪掉干等。
        if (det.scene.water_ratio < ff.min_usable_water_ratio) {
            ++no_water_streak;
            if (no_water_since_t < 0.0) {
                no_water_since_t = cap_t;
            }
            if (no_water_streak >= 2 && !wait_recentered_once && cfg.recenter_water_after_catch && !ctx.should_stop()) {
                wait_recentered_once = true;
                detail::emit_info(ctx, "原地等鱼期间检测到前方水面丢失（占比 " +
                                           std::to_string(static_cast<int>(std::lround(det.scene.water_ratio * 100.0))) +
                                           "%），尝试纯镜头回正对准水面……");
                (void)recenter_camera_on_water(ctx, stick, anchor, 0.0, cfg.use_onnx, cfg.recenter_tol_norm);
                tracker.reset();
                invalidate_seg_cache();
                continue;
            }
            if (det.missing_fish_model_fallback && !warned_no_water_no_model && (cap_t - no_water_since_t) >= 20.0) {
                warned_no_water_no_model = true;
                detail::emit_warn(
                    ctx,
                    "无 ONNX 模型且连续 20s 未在当前视角检出清晰水域（占比 < 3%），请将镜头对准清晰水面，"
                    "或在设置中关闭「仅见鱼影才抛竿」切回经典定时定点直抛。");
            }
        } else {
            no_water_streak = 0;
            no_water_since_t = -1.0;
        }

        (void)tracker.update(cap_t, det.shadows, s, det.scene.water_mask_small.view(), fv.width(), fv.height());
        const Point player_pt = fixed_player_anchor(*ctx.mapper, det.scene.kind == FixedWaterKind::BazaarCanal);

        // 先看是否已有跨轮次确认（>=2 帧且间隔 >=100ms）的目标鱼影。
        const auto already_confirmed = select_fixed_spot_target_fish(
            tracker, player_pt, cfg.target_quality, s,
            /*require_confirmed=*/true, /*include_high_conf_first_frame=*/false, avoid_spots, cap_t,
            ff.max_fish_bearing_deg);
        if (already_confirmed.has_value() && already_confirmed->confirm_streak >= 2 &&
            (cap_t - already_confirmed->first_seen_s) >= 0.10) {
            out.status = FixedWaitStatus::Found;
            out.scene = det.scene;
            out.target_track = *already_confirmed;
            if (cast_prof.predictive_lead && already_confirmed->has_reliable_velocity()) {
                out.init_vel = std::make_pair(already_confirmed->vx, already_confirmed->vy);
            }
            out.confirm_frame = std::move(cap.value);
            out.confirm_t_s = cap_t;
            out.visible_shadow_count = static_cast<int>(det.shadows.size());
            return out;
        }

        // 首帧候选鱼影必须经过 120ms / 第 2 帧复检确认（杜绝单帧浪花闪斑/反光误抛）。
        const auto first_cand = select_fixed_spot_target_fish(
            tracker, player_pt, cfg.target_quality, s,
            /*require_confirmed=*/false, /*include_high_conf_first_frame=*/true, avoid_spots, cap_t,
            ff.max_fish_bearing_deg);
        if (first_cand.has_value()) {
            const FishShadow ref_fish = first_cand->latest;
            ctx.clock->sleep_s(0.12);
            if (ctx.should_stop()) {
                out.status = FixedWaitStatus::Stopped;
                return out;
            }
            auto cap2 = ctx.frames->capture();
            if (!cap2.ok() || cap2.value.empty()) {
                out.status = FixedWaitStatus::CaptureFailed;
                out.message = cap2.error;
                return out;
            }
            const double cap2_t = ctx.clock->now_s();
            const double dt = cap2_t - cap_t;
            perception::FramePerception confirm_fp;
            confirm_fp.reset_for_frame(cap2.value.view(), ++wait_frame_seq);
            perception::onnx::ScopedFramePerception confirm_fp_scope(confirm_fp);
            const auto live_fn = make_fixed_spot_live_fish_fn(ctx, det.scene, cfg.use_onnx, cfg.target_quality);
            const auto f2s = live_fn(cap2.value.view());
            (void)tracker.update(cap2_t, f2s, s, det.scene.water_mask_small.view(),
                                 cap2.value.width(), cap2.value.height());

            std::optional<TrackedFish> confirmed = select_fixed_spot_target_fish(
                tracker, player_pt, cfg.target_quality, s,
                /*require_confirmed=*/true, /*include_high_conf_first_frame=*/false, avoid_spots, cap2_t,
                ff.max_fish_bearing_deg);
            if (!confirmed.has_value() && !f2s.empty()) {
                // 兼容极快游动鱼影在 120ms 内发生 track ID 切换但仍落在 130px 匹配半径内的情况；仍严格遵守暂避点约束。
                const double match_r = 130.0 * s;
                const FishShadow* near_f = nullptr;
                double best_d = match_r + 1.0;
                for (const auto& f : f2s) {
                    if (!matches_target_quality(f, cfg.target_quality)) continue;
                    if (!is_fixed_spot_fish_in_front_arc({f.cx, f.cy}, player_pt, s, ff.max_fish_bearing_deg)) continue;
                    if (is_spot_avoided({f.cx, f.cy}, avoid_spots, cap2_t, s)) continue;
                    const double d = std::hypot(static_cast<double>(f.cx - ref_fish.cx),
                                                static_cast<double>(f.cy - ref_fish.cy));
                    if (d <= match_r && d < best_d) {
                        best_d = d;
                        near_f = &f;
                    }
                }
                if (near_f != nullptr) {
                    TrackedFish synth{};
                    synth.latest = *near_f;
                    synth.x = near_f->cx;
                    synth.y = near_f->cy;
                    synth.confirm_streak = 2;
                    synth.confirmed = true;
                    confirmed = synth;
                }
            }

            if (confirmed.has_value()) {
                out.status = FixedWaitStatus::Found;
                out.scene = det.scene;
                out.target_track = *confirmed;
                const bool same_track_id = (confirmed->track_id != 0 && confirmed->track_id == first_cand->track_id);
                if (cast_prof.predictive_lead) {
                    if (same_track_id && confirmed->has_reliable_velocity()) {
                        out.init_vel = std::make_pair(confirmed->vx, confirmed->vy);
                    } else if (same_track_id && dt >= 0.04) {
                        const double match_r = 130.0 * s;
                        const double prev_d = std::hypot(
                            static_cast<double>(confirmed->latest.cx - ref_fish.cx),
                            static_cast<double>(confirmed->latest.cy - ref_fish.cy));
                        if (prev_d <= match_r) {
                            const double vx = static_cast<double>(confirmed->latest.cx - ref_fish.cx) / dt;
                            const double vy = static_cast<double>(confirmed->latest.cy - ref_fish.cy) / dt;
                            const double sp = std::hypot(vx, vy);
                            if (sp >= 4.0 * s && sp <= 220.0 * s) {
                                out.init_vel = std::make_pair(vx, vy);
                            }
                        }
                    } else {
                        // 跨 ID 切换时清零初速，避免将不同鱼影位移误算成目标速度。
                        out.init_vel.reset();
                    }
                }
                out.confirm_frame = std::move(cap2.value);
                out.confirm_t_s = cap2_t;
                out.visible_shadow_count = static_cast<int>(f2s.size());
                return out;
            }

            detail::emit_info(ctx, "首帧候选鱼影在 120ms 复检中消失（疑似浪花闪斑），弃置并继续原地等待");
        }

        // 定期诊断进度（每 15s 输出一次）
        if ((cap_t - last_progress_log_t) >= 15.0) {
            last_progress_log_t = cap_t;
            detail::emit_info(ctx, "原地等待前方水域刷新鱼影（已等 " +
                                       std::to_string(static_cast<int>(std::lround(cap_t - wait_start_t))) +
                                       "s，当前水面 " +
                                       std::to_string(static_cast<int>(std::lround(det.scene.water_ratio * 100.0))) +
                                       "%，绝不移动离开站位）");
        }

        detail::sleep_until_deadline(ctx.clock, iter_start_t + poll_s);
    }
}

} // namespace petit
