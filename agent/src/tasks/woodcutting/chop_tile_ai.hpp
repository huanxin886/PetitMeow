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
    static constexpr double kBehindRevealMinDy720 = 85.0;
    static constexpr double kBehindRevealMaxDy720 = 260.0;
    static constexpr double kBehindRevealMemoryGuardDy720 = 85.0;
    static constexpr double kBehindRevealLineMargin720 = 35.0;
    static constexpr double kBehindRevealTurnMargin720 = 20.0;
    static constexpr double kBehindRevealClearMargin720 = 40.0;
    static constexpr double kBehindRevealTwinRowTol720 = 45.0;
    static constexpr double kBehindRevealMaxBackS = 1.50;
    static constexpr double kChopMemoryForgetAheadDy720 = -320.0;
    static constexpr double kChopMemoryForgetBehindDy720 = 600.0;
    static constexpr double kChopMemoryMatchPx720 = 55.0;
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

// 已砍沙土点相对坐标记忆条目（720p 归一化屏幕相对脚下坐标：dx>0 向右/东，dy>0 向下/身后，dy<0 向上/前方）。
struct ChopMemoryEntry {
    double pred_dx_720 = 0.0;
    double pred_dy_720 = 0.0;
};

// 坐标级防重砍记忆追踪器（对齐上游 PR #777：-320..600 遗忘窗口、55px 匹配半径、里程平移与 0.75 前缩转角重映射）。
class ChopMemoryTracker {
public:
    ChopMemoryTracker() = default;
    ChopMemoryTracker(double forget_ahead_720,
                      double forget_behind_720,
                      double match_px_720) noexcept;

    void clear() noexcept { entries_.clear(); }
    void record(double dx_720, double dy_720);
    void record_candidate(const ChopTileCandidate& cand);

    [[nodiscard]] bool is_chopped(double dx_720, double dy_720) const noexcept;
    [[nodiscard]] bool is_chopped_candidate(const ChopTileCandidate& cand) const noexcept;
    [[nodiscard]] bool has_same_side_near(int side, double dy_720, double dy_tol_720) const noexcept;

    // 只读过滤已被记忆覆盖的砖块（严禁改动 entries_，供路线终点补砍复查使用，对齐上游 #1801）。
    [[nodiscard]] std::vector<ChopTileCandidate> filter_unchopped(
        const std::vector<ChopTileCandidate>& tiles) const;

    // 向前推进 progress_dy_720（>0 为角色前进、记忆砖向身后移动），重锚吸收命中候选并返回未砍候选。
    [[nodiscard]] std::vector<ChopTileCandidate> absorb_and_filter(
        const std::vector<ChopTileCandidate>& fresh,
        double progress_dy_720 = 0.0);

    // 按屏幕坐标增量平移记忆（前进 dy>0、退步补砍 dy<0），自动裁剪越界条目。
    void shift(double dx_720, double dy_720);
    // 拐角转镜 quarter_turns * 90°（+1 右转、-1 左转、±2 掉头）时按前缩比 0.75 重映射记忆坐标。
    void rotate_quarter_turns(int quarter_turns);

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] const std::vector<ChopMemoryEntry>& entries() const noexcept { return entries_; }

private:
    [[nodiscard]] double eff_forget_ahead() const noexcept;
    [[nodiscard]] double eff_forget_behind() const noexcept;
    [[nodiscard]] double eff_match_px() const noexcept;

    std::vector<ChopMemoryEntry> entries_;
    bool custom_bounds_ = false;
    double forget_ahead_720_ = ChopTileThresholds::kChopMemoryForgetAheadDy720;
    double forget_behind_720_ = ChopTileThresholds::kChopMemoryForgetBehindDy720;
    double match_px_720_ = ChopTileThresholds::kChopMemoryMatchPx720;
};

class ChopTileTrustTracker {
public:
    struct SeenTile {
        int side = 0;
        double pred_along_720 = 0.0;
        double pred_across_720 = 0.0;
        int hits = 1;
        int misses = 0;
    };

    void reset() noexcept { seen_.clear(); }

    std::vector<ChopTileCandidate> update_and_filter(
        const std::vector<ChopTileCandidate>& fresh,
        double step_along_720 = 0.0,
        double step_across_720 = 0.0,
        int trust_min_area_px_720 = 0);

    // 与 ChopMemoryTracker 统一 (dx, dy) 里程增量口径：dx>0 向右偏移、dy>0 前进（pred_along 减小）、dy<0 后退。
    void shift(double dx_720, double dy_720);
    // 对齐上游 _rotate_seen_tiles：kForeshorten=0.75、|gx|∈[45,170]、pred_dy∈[-260,85]。
    void rotate_quarter_turns(int quarter_turns);
    // 预登记同排对侧成对砖块（置 hits >= seen_tile_min_hits 且 misses=0），避免退步或砍完一侧后对侧缩回树冠漏砍。
    void promote_twin(int side, double across_720, double along_720, int min_hits = 0);
    // 清除已被 ChopMemoryTracker 吸收的追踪项，防止已砍砖块触发遮挡隐匿复核。
    void prune_chopped(const ChopMemoryTracker& memory);
    // 查找曾连续多次看到、当前恰好被树冠短暂遮挡在脚下行的未砍砖块。
    [[nodiscard]] std::optional<ChopTileCandidate> find_hidden_ready(
        Point feet,
        double heading,
        double scale,
        double max_abs_along_720,
        const ChopMemoryTracker* memory = nullptr,
        int masked_side_bits = 0) const;

    std::size_t tracked_count() const noexcept { return seen_.size(); }
    [[nodiscard]] const std::vector<SeenTile>& tracked_tiles() const noexcept { return seen_; }

private:
    std::vector<SeenTile> seen_;
};

// 原地二次复核首见未信任露角砖（同侧 + 欧氏距离 <= match_px + 未在已砍记忆中）；
// 严格不触碰 ChopTileTrustTracker，避免连坐其他遮挡追踪项的 misses 或抬高瞬时噪点 hits。
[[nodiscard]] std::optional<ChopTileCandidate> confirm_untrusted_ready_tile(
    const ChopTileCandidate& untrusted_ready,
    const std::vector<ChopTileCandidate>& confirm_fresh,
    const ChopMemoryTracker& memory);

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

struct BehindRevealContext {
    double behind_px_720 = 0.0;                 // 脚下身后可见白线长度（720p px）
    double leg_pos_px_720 = 0.0;                // 本段白线自起点/上一拐角以来累计推进里程（720p px）
    double cleared_up_to_720[2] = {-1e9, -1e9}; // [0]=左侧(-1), [1]=右侧(+1) 单调已清扫水位
    const ChopMemoryTracker* chop_memory = nullptr;
    std::optional<double> turn_margin_override_720 = std::nullopt; // 非空时覆写转角边距（终点补砍置 0.0）
};

struct BehindRevealPick {
    bool found = false;
    int side = 0;
    Point station{};
    double back_dist_720 = 0.0;
    double across_720 = 0.0;
    double area_px_720 = 0.0;
};

BehindRevealPick pick_behind_reveal_station(const std::vector<ChopTileCandidate>& fresh,
                                            const BehindRevealContext& ctx);

struct RouteEndCatchupPick {
    bool found = false;
    bool needs_backup = false;
    bool blind_canopy = false;
    int side = 0;
    Point station{};
    double back_dist_720 = 0.0;
    double across_720 = 0.0;
};

// 对齐上游 #1801：在路线终点判定前按「脚下旁信任砖 -> 树冠遮挡隐匿砖 -> 身后晚露砖(turn_margin=0)」检出未砍任务点。
[[nodiscard]] RouteEndCatchupPick select_route_end_catchup_tile(
    const std::vector<ChopTileCandidate>& fresh_unchopped,
    const ChopTileTrustTracker& tracker,
    const ChopMemoryTracker& memory,
    const BehindRevealContext& behind_ctx,
    Point feet,
    double heading,
    double scale,
    int trust_min_area_px_720,
    double ready_ahead_dy_720 = 45.0,
    double ready_behind_dy_720 = 85.0);

// 为选中的身后晚露站点预登记同排对侧完整砖块（|twin.dy - chosen.dy| <= behind_reveal_twin_row_tol_720），返回预登记数量。
int promote_behind_reveal_twins(const std::vector<ChopTileCandidate>& fresh,
                                const BehindRevealPick& chosen,
                                const BehindRevealContext& ctx,
                                ChopTileTrustTracker& tracker);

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
