#pragma once

#include <array>
#include <optional>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit::coastal {

enum class CatchToolKind {
    Tongs,
    BugNet,
};

struct CatchIconHit {
    CatchToolKind tool = CatchToolKind::Tongs;
    double score = 0.0;
    double matched_scale = 1.0;
    Point center{};
    Rect candidate_box{};
};

// Shared half-resolution HSV yellow teardrop candidate extractor + 5-scale alpha-masked
// template matcher ported from MaaPetit main@a326d64 (tongs_vision.py) with mobile safe-area scaling.
class TongsCatchDetector {
public:
    static constexpr Rect kCatchSearchRoi720{240, 100, 800, 460};
    static constexpr double kCatchIconThreshold = 0.82;
    // Prevents cross-tool false triggers when both tongs and bug-net templates are loaded.
    static constexpr double kRivalMargin = 0.015;
    static constexpr std::array<double, 5> kCatchScales{0.82, 0.90, 1.00, 1.10, 1.18};

    static constexpr std::uint8_t kYellowHueMin = 18;
    static constexpr std::uint8_t kYellowHueMax = 35;
    static constexpr std::uint8_t kYellowSatMin = 110;
    static constexpr std::uint8_t kYellowValMin = 160;
    static constexpr int kMinHalfResYellowPixels = 55;

    static Rect map_search_roi(const ImageView& frame_bgr, const CoordMapper* mapper = nullptr);

    // Returns padded full-resolution frame rectangles so Tongs and BugNet share one HSV pass per frame.
    static std::vector<Rect> extract_yellow_candidates(const ImageView& frame_bgr,
                                                       const CoordMapper* mapper = nullptr);

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_tongs_template(const Image& bgra_icon);
    void set_bug_net_template(const Image& bgra_icon);

    bool tongs_ready() const noexcept { return !tongs_base_bgr_.empty(); }
    bool bug_net_ready() const noexcept { return !bug_base_bgr_.empty(); }

    std::optional<CatchIconHit> detect_tongs(const ImageView& frame_bgr,
                                             const CoordMapper* mapper = nullptr,
                                             const std::vector<Rect>* shared_candidates = nullptr) const;

    std::optional<CatchIconHit> detect_bug_net(const ImageView& frame_bgr,
                                               const CoordMapper* mapper = nullptr,
                                               const std::vector<Rect>* shared_candidates = nullptr) const;

    struct ScaledTemplate {
        double scale = 1.0;
        Image bgr;
        Image alpha;
    };

private:

    static std::vector<ScaledTemplate> build_pyramid(const Image& base_bgr,
                                                     const Image& base_alpha,
                                                     double ui_scale);

    static std::optional<CatchIconHit> match_candidates(CatchToolKind kind,
                                                        const ImageView& frame_bgr,
                                                        double ui_scale,
                                                        const Image& primary_bgr,
                                                        const Image& primary_alpha,
                                                        const std::vector<ScaledTemplate>* prebuilt_1x,
                                                        const Image& rival_bgr,
                                                        const Image& rival_alpha,
                                                        const std::vector<ScaledTemplate>* rival_1x,
                                                        const std::vector<Rect>& candidates);

    Image tongs_base_bgr_;
    Image tongs_base_alpha_;
    std::vector<ScaledTemplate> tongs_pyramid_1x_;

    Image bug_base_bgr_;
    Image bug_base_alpha_;
    std::vector<ScaledTemplate> bug_pyramid_1x_;
};

} // namespace petit::coastal
