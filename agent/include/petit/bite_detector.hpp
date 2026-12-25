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
    bool from_morph_fallback = false;
};

// 诊断统计：供性能监控与单测验证「亮金铺屏绝不触发全分辨率全图回退」。
struct BiteDetectStats {
    bool used_dim_mode = false;
    bool used_pyramid_fallback = false;
    bool used_full_frame_full_res = false;
    bool used_morph_fallback = false;
    int candidate_boxes = 0;
    int coarse_peaks = 0;
    int searched_area_px = 0;
};

struct BiteDetectThresholds {
    double cc_threshold = 0.78;
    double sq_threshold = 0.70;
    double coarse_margin = 0.14;
    double audio_relax_margin = 0.06;
};

// 鱼钩落点黄色咬钩气泡图标高速检测器（零 resize / 零大核膨胀，目标单帧 < 2-3 ms 全屏无漏检）。
class BiteDetector {
public:
    static constexpr double kCcThreshold = 0.78;
    static constexpr double kSqThreshold = 0.70;
    static constexpr double kCoarseMargin = 0.14;
    static constexpr double kAudioRelaxMargin = 0.06;
    // 优先匹配 1.00 原生尺度再向两侧微调，命中即早退避免被 0.92 次优尺度截胡并削减 ~3x 耗时。
    static constexpr std::array<double, 5> kScales = {1.00, 0.92, 1.08, 0.82, 1.18};

    BiteDetector() = default;

    // 设置基准 bite_icon.png（720p 26x34 / 1080p 39x51 BGR24）并预构建 5 尺度紧凑模板。
    bool set_template(const Image& template_bgr, double ui_scale = 1.0);
    Result<bool> load_from_resolver(const ResourceResolver& resolver, double ui_scale = 1.0);

    // 若屏幕缩放因子变化则自动重建多尺度模板。
    void ensure_ui_scale(double ui_scale);
    bool ready() const { return !base_template_.empty() && !templates_full_.empty(); }
    int max_template_dim() const { return max_bite_dim_; }

    // 以浮漂坐标为中心生成 240x240*s（向上偏移 40*s 覆盖黄钩气泡）局部检索 ROI，并裁剪至 bite_search 区间内。
    static Rect fast_bite_local_roi(Point bobber,
                                    const CoordMapper& mapper,
                                    int frame_w,
                                    int frame_h);

    std::optional<BiteHit> detect(const ImageView& frame,
                                  const CoordMapper& mapper,
                                  BiteDetectStats* out_stats = nullptr,
                                  const Rect* override_search_roi = nullptr,
                                  const BiteDetectThresholds* thresholds = nullptr,
                                  std::optional<Point> bobber_hint = std::nullopt);

private:
    struct ScaledTemplate {
        double scale = 1.0;
        Image bgr;
    };

    void rebuild_templates(double ui_scale);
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
    std::vector<ScaledTemplate> templates_full_;
};

} // namespace petit
