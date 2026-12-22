#pragma once

#include <array>
#include <optional>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

struct BiteHit {
    Rect box;
    double cc_score = 0.0;
    double sq_score = 0.0;
    double scale = 1.0;
    bool from_dim_mode = false;
    bool from_pyramid = false;
};

// 诊断统计：供性能监控与单测验证「亮金铺屏绝不触发全分辨率全图回退」。
struct BiteDetectStats {
    bool used_dim_mode = false;
    bool used_pyramid_fallback = false;
    bool used_full_frame_full_res = false;
    int candidate_boxes = 0;
    int coarse_peaks = 0;
    int searched_area_px = 0;
};

// 超快 HSV 等咬钩门控结果（总采样严格 < 2,000 px，目标耗时 < 0.2 ms/frame）。
struct BiteGateResult {
    bool triggered = false;
    bool ring_triggered = false;
    bool ring_confirmed = false;
    bool bobber_triggered = false;
    double gold_ring_ratio = 0.0;
    double bobber_gold_ratio = 0.0;
    double bobber_bright_ratio = 0.0;
    int bobber_gold_hits = 0;
    int sampled_pixels = 0;
    double elapsed_ms = 0.0;
};

// 抛竿后右下角主按钮小 ROI（230x230*s）极速黄波/金环检测配置。
struct CastButtonWatchConfig {
    double baseline_settle_min_s = 0.12;
    double baseline_stable_l1_max = 12.0;
    int baseline_stable_frames = 2;

    double tier1_min_ratio = 0.58;
    double tier1_transient_full_ratio = 0.72;
    double tier1_max_inner_ratio = 0.25;
    double tier2_min_ratio = 0.38;
    double wave_min_ratio = 0.50;
    double base_clean_ring_max = 0.20;
    double delta_warm_min_ratio = 0.42;
    double wave_delta_warm_min_ratio = 0.35;
    double max_inner_ratio = 0.35;
    double spool_white_reject_ratio = 0.40;
    double env_warm_static_block_ratio = 0.30;
    double env_shift_l1_threshold = 22.0;
    int tier2_confirm_frames = 2;
};

enum class CastButtonWatchTier {
    None = 0,
    Tier2Pending = 1,
    Tier2Confirmed = 2,
    Tier1Instant = 3,
};

struct CastButtonWatchResult {
    bool triggered = false; // Tier1Instant 或 Tier2Confirmed
    bool candidate = false; // 任意 Tier >= Tier2Pending
    CastButtonWatchTier tier = CastButtonWatchTier::None;
    bool baseline_ready = false;
    bool rejected_by_inner = false;
    bool rejected_by_spool = false;
    double ring_ratio = 0.0;
    double wave_ratio = 0.0;
    double delta_warm_ratio = 0.0;
    double inner_gold_ratio = 0.0;
    double spool_white_ratio = 0.0;
    double env_warm_ratio = 0.0;
    double env_delta_luma = 0.0;
    int ring_quadrants = 0;
    int wave_quadrants = 0;
    int sampled_pixels = 0;
    double elapsed_ms = 0.0;
};

// 零浮点预计算 LUT + 动态基线 + 四象限一致性按钮黄波极速监视器（单帧 <= 289 px / < 0.05 ms）。
class CastButtonWatcher {
public:
    static constexpr int kRingBandCount = 5;
    static constexpr int kWaveBandCount = 3;
    static constexpr int kRingPtsPerBand = 32;
    static constexpr int kWavePtsPerBand = 28;
    static constexpr int kInnerGuardPts = 16;
    static constexpr int kSpoolCorePts = 13;
    static constexpr int kEnvRefPts = 16;
    static constexpr int kMaxLutPixels =
        kSpoolCorePts + kInnerGuardPts + kRingBandCount * kRingPtsPerBand +
        kWaveBandCount * kWavePtsPerBand + kEnvRefPts; // 289 <= 290

    explicit CastButtonWatcher(CastButtonWatchConfig cfg = {});

    void reset();
    CastButtonWatchResult step(const ImageView& frame_bgr,
                               const CoordMapper& mapper,
                               double now_s);

    const CastButtonWatchConfig& config() const { return cfg_; }
    bool baseline_ready() const { return baseline_ready_; }
    int lut_pixel_count() const;

private:
    struct LutSample {
        std::size_t byte_offset = 0;
        std::uint8_t quadrant = 0;
    };

    struct CenterLut {
        int cx = 0;
        int cy = 0;
        std::vector<LutSample> spool_pts;
        std::vector<LutSample> inner_pts;
        std::array<std::vector<LutSample>, kRingBandCount> ring_bands;
        std::array<std::vector<LutSample>, kWaveBandCount> wave_bands;
        std::vector<LutSample> env_pts;

        std::vector<std::uint8_t> prev_ring_bgr;
        std::vector<std::uint8_t> base_ring_bgr;
        std::vector<std::uint8_t> prev_wave_bgr;
        std::vector<std::uint8_t> base_wave_bgr;
        std::vector<std::uint8_t> prev_env_bgr;
        double base_ring_ratio = 0.0;
        double base_wave_ratio = 0.0;
        int base_env_luma = 0;
        int total_pixels = 0;
    };

    struct LutKey {
        int w = 0;
        int h = 0;
        std::size_t stride = 0;
        int channels = 0;
        int scale_milli = 0;
        int vscale_milli = 0;
        Point stick_pt{};
        Point cast_pt{};
        bool operator==(const LutKey& o) const = default;
    };

    void ensure_luts(const ImageView& frame_bgr, const CoordMapper& mapper);

    CastButtonWatchConfig cfg_{};
    LutKey lut_key_{};
    std::vector<CenterLut> luts_;
    bool initialized_ = false;
    bool baseline_ready_ = false;
    double start_s_ = 0.0;
    int stable_streak_ = 0;
    int tier2_streak_ = 0;
};

struct BiteDetectThresholds {
    double cc_threshold = 0.78;
    double sq_threshold = 0.70;
    double coarse_margin = 0.14;
    double gold_ring_ratio_threshold = 0.55;
    double gold_ring_gate_threshold = 0.25;
    double gold_ring_max_inner_ratio = 0.35;
};

class BiteDetector {
public:
    static constexpr double kCcThreshold = 0.78;
    static constexpr double kSqThreshold = 0.70;
    static constexpr double kCoarseMargin = 0.14; // coarse_thresh = 0.64
    static constexpr double kGoldRingRatioThreshold = 0.55;
    static constexpr double kGoldRingGateThreshold = 0.25;
    static constexpr double kGoldRingMaxInnerRatio = 0.35;
    static constexpr int kGateMaxSampledPixels = 1999;
    static constexpr std::array<double, 8> kScales = {0.72, 0.80, 0.88, 0.96, 1.00, 1.08, 1.18, 1.30};

    BiteDetector() = default;

    // 设置原始 1280x720 基准 bite_icon.png (21x22 BGR24) 并预构建多尺度及 0.5x 金字塔模板。
    bool set_template(const Image& template_bgr, double ui_scale = 1.0);
    Result<bool> load_from_resolver(const ResourceResolver& resolver, double ui_scale = 1.0);

    // 若屏幕缩放因子变化则自动重建模板金字塔。
    void ensure_ui_scale(double ui_scale);
    bool ready() const { return !base_template_.empty() && !templates_full_.empty(); }
    int max_template_dim() const { return max_bite_dim_; }

    // #1068：以浮漂坐标为中心生成 240x240*s（向上偏移 40*s 覆盖感叹号）局部检索 ROI，并裁剪至 bite_search 区间内。
    static Rect fast_bite_local_roi(Point bobber,
                                    const CoordMapper& mapper,
                                    int frame_w,
                                    int frame_h);

    std::optional<BiteHit> detect(const ImageView& frame,
                                  const CoordMapper& mapper,
                                  BiteDetectStats* out_stats = nullptr,
                                  const Rect* override_search_roi = nullptr,
                                  const BiteDetectThresholds* thresholds = nullptr);

    // WaitBite 超快 HSV 门控：可选采样主动作钮外圈亮金环 + 紧凑浮标邻域（或无 hint 时稀疏网格），总计 < 2,000 px。
    // 已由 CastButtonWatcher 单独监控按钮环的 30Hz 等咬主回路可传 sample_cast_ring=false 省去重复 252px 采样。
    static BiteGateResult evaluate_bite_gate(const ImageView& frame_bgr,
                                             const CoordMapper& mapper,
                                             std::optional<Point> bobber_hint = std::nullopt,
                                             bool sample_cast_ring = true,
                                             const BiteDetectThresholds* thresholds = nullptr);

    // 手机端等咬钩兜底判据：检测主动作大圆钮外圈亮金脉冲环占比（36 点采样，排除实心亮金铺屏）。
    static double cast_button_gold_ring_ratio(const ImageView& frame_bgr,
                                              const CoordMapper& mapper,
                                              double max_inner_ratio = kGoldRingMaxInnerRatio);
    static bool detect_cast_button_gold_ring(const ImageView& frame_bgr,
                                             const CoordMapper& mapper,
                                             const BiteDetectThresholds* thresholds = nullptr);

private:
    struct ScaledTemplate {
        double scale = 1.0;
        Image bgr;
    };

    void rebuild_pyramid(double ui_scale);
    std::optional<BiteHit> match_in_crop(const ImageView& crop,
                                         int offset_x,
                                         int offset_y,
                                         std::optional<BiteHit> current_best,
                                         bool from_dim,
                                         bool from_pyramid,
                                         const BiteDetectThresholds& thr) const;

    Image base_template_;
    double tpl_scale_ = 1.0;
    double built_ui_scale_ = 0.0;
    int max_bite_dim_ = 0;
    Image ellipse_kernel_15_;
    std::vector<ScaledTemplate> templates_full_;
    std::vector<ScaledTemplate> templates_half_;
};

// 自由函数便捷入口：直接转发至 BiteDetector::evaluate_bite_gate。
inline BiteGateResult evaluate_bite_gate(const ImageView& frame_bgr,
                                         const CoordMapper& mapper,
                                         std::optional<Point> bobber_hint = std::nullopt,
                                         bool sample_cast_ring = true) {
    return BiteDetector::evaluate_bite_gate(frame_bgr, mapper, bobber_hint, sample_cast_ring);
}

} // namespace petit
