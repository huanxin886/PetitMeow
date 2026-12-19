#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/types.hpp"

namespace petit {

// ---- 树冠遮挡半块砍树点提取与两帧复核追踪（砍树上层业务逻辑；模型推理已下沉至 L1 petit_perception） ----

struct ChopTileThresholds {
    static constexpr int kTaskMinAreaPx720 = 1200;
    static constexpr int kTaskPartialMinAreaPx720 = 450;
    static constexpr int kTaskPartialMinSidePx720 = 22;
    static constexpr double kTaskPartialMinFill = 0.45;
    static constexpr int kTaskAiPartialMinAreaPx720 = 280;
    static constexpr int kTaskAiPartialMinSidePx720 = 16;
    static constexpr double kTaskAiPartialMinFill = 0.36;
    static constexpr int kTaskAiTrustAreaPx720 = 650;
    static constexpr double kTaskPartialMaxDy720 = 80.0;
    static constexpr double kTaskMaxBoxW720 = 130.0;
    static constexpr double kTaskMaxBoxH720 = 100.0;
    static constexpr double kTaskSideDxMin720 = 45.0;
    static constexpr double kTaskSideDxMax720 = 170.0;
    static constexpr int kSeenTileMinHits = 2;
    static constexpr double kOppositePairTol720 = 85.0;
    static constexpr double kBehindRevealMinDy720 = 42.0;
    static constexpr double kBehindRevealMaxDy720 = 260.0;
    static constexpr double kBehindRevealMemoryGuardDy720 = 85.0;
    static constexpr double kBehindRevealMaxBackS = 1.50;
    static constexpr double kLegNearPx720 = 100.0;
    static constexpr int kLegMinInlierRows = 14;
    static constexpr double kLegInlierPx720 = 7.0;
};

struct ChopTileCandidate {
    int side = 0;
    Point center{};
    double along_720 = 0.0;
    double across_720 = 0.0;
    double area_px_720 = 0.0;
    double bbox_w_720 = 0.0;
    double bbox_h_720 = 0.0;
    double fill_ratio = 0.0;
    bool is_partial = false;
};

Image split_oversized_ai_blobs(const ImageView& tile_mask, double scale = 1.0);

std::vector<ChopTileCandidate> extract_chop_tile_candidates(const ImageView& tile_mask,
                                                            Point feet,
                                                            double heading,
                                                            double scale,
                                                            bool using_ai = false);

class ChopTileTrustTracker {
public:
    void reset() noexcept { seen_.clear(); }

    std::vector<ChopTileCandidate> update_and_filter(
        const std::vector<ChopTileCandidate>& fresh,
        double step_along_720 = 0.0,
        double step_across_720 = 0.0,
        int trust_min_area_px_720 = ChopTileThresholds::kTaskMinAreaPx720);

    void rotate_quarter_turns(int quarter_turns);
    std::size_t tracked_count() const noexcept { return seen_.size(); }

private:
    struct SeenTile {
        int side = 0;
        double pred_along_720 = 0.0;
        double pred_across_720 = 0.0;
        int hits = 1;
        int misses = 0;
    };

    std::vector<SeenTile> seen_;
};

struct ChopStationPick {
    bool found = false;
    bool ambiguous = false;
    bool has_opposite_pair = false;
    int side = 0;
    Point station{};
};

ChopStationPick pick_trusted_chop_station(const std::vector<ChopTileCandidate>& trusted,
                                          double max_abs_along_720 = 42.0,
                                          bool allow_opposite_pair = false);

struct BehindRevealPick {
    bool found = false;
    int side = 0;
    Point station{};
    double back_dist_720 = 0.0;
};

BehindRevealPick pick_behind_reveal_station(const std::vector<ChopTileCandidate>& trusted,
                                            bool recently_chopped_behind = false);

struct CornerLegFit {
    double foot_x = 0.0;
    double slope = 0.0;
    int inlier_rows = 0;
    double score = 0.0;
    bool near_feet = false;
};

std::optional<CornerLegFit> fit_corner_anchored_leg(const std::vector<std::pair<int, double>>& row_points,
                                                    double ox,
                                                    double oy,
                                                    double scale = 1.0);

} // namespace petit
