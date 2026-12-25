#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "petit/nav/dock_departure.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 零外部依赖动态位集（std::vector<uint64_t> + std::popcount），用于任意规模水体目标格集合覆盖计算。
class SpotBitset {
public:
    SpotBitset() = default;
    explicit SpotBitset(std::size_t bit_count);

    static SpotBitset from_u64(std::uint64_t mask);
    static SpotBitset from_indices(const std::vector<std::size_t>& bits);

    void set(std::size_t bit);
    void reset(std::size_t bit) noexcept;
    bool test(std::size_t bit) const noexcept;
    bool empty() const noexcept;
    int popcount() const noexcept;
    std::size_t word_count() const noexcept { return words_.size(); }

    SpotBitset operator|(const SpotBitset& rhs) const;
    SpotBitset operator&(const SpotBitset& rhs) const;
    SpotBitset& operator|=(const SpotBitset& rhs);
    // 返回 (this & ~other)，避免构造反码时的位宽歧义。
    SpotBitset and_not(const SpotBitset& other) const;

    bool intersects(const SpotBitset& other) const noexcept;
    int intersection_count(const SpotBitset& other) const noexcept;
    int and_not_count(const SpotBitset& other) const noexcept;

    bool operator==(const SpotBitset& other) const noexcept;
    bool operator!=(const SpotBitset& other) const noexcept { return !(*this == other); }

private:
    void trim_trailing_zeros() noexcept;
    std::vector<std::uint64_t> words_;
};

enum class FishingSpotKind : std::uint8_t {
    Point = 0,
    Sweep = 1,
};

struct WaterBodySpec {
    int body_id = 0;
    SpotBitset mask;
    int total_cells = 0; // <=0 时自动取 mask.popcount()
    SpotBitset unknown_mask;
    SpotBitset unreachable_mask;
    SpotBitset height_mask;
    SpotBitset occluded_mask;

    int effective_total() const noexcept {
        return (total_cells > 0) ? total_cells : mask.popcount();
    }
};

struct FishingSpotCandidate {
    std::string id;
    FishingSpotKind kind = FishingSpotKind::Point;
    Point stand{};
    std::vector<Point> path;   // Sweep 沿岸路径（Point 可留空）
    double body_yaw_deg = 0.0; // 移动端连续朝向角（度，不强绑 PC 8 向）
    double view_yaw_deg = 0.0; // 连续视角朝向角（度）
    std::vector<int> water_body_ids;
    SpotBitset covered;
    double stop_overhead_sec = 1.0;
    double penalty_sec = 0.0;
    double view_visit_sec = 0.0;
    int layer = 0;

    Point end_cell() const noexcept { return path.empty() ? stand : path.back(); }
    double length_cells() const noexcept;
};

struct SpotSelectorConfig {
    double body_coverage_target = 0.85;
    int small_pond_cells = 14;
    double small_pond_single_spot_target = 0.70;
    double meters_per_cell = 0.6;
    double walk_mps = 2.895;          // 对齐 PetitMeow BPP 实测稳态步行速度 2.895 m/s
    int time_limit_ms = 2000;         // 0 表示立即超时（用于覆盖降级路径）
    int pair_pool_limit = 24;         // 单水体 3-for-2 候选池上限（对齐 SpotSelector.cs）
};

struct BodyCoverageReport {
    int body_id = 0;
    int covered = 0;
    int total = 0;
    std::vector<std::string> reasons;

    double ratio() const noexcept {
        return (total > 0) ? (static_cast<double>(covered) / static_cast<double>(total)) : 1.0;
    }
};

struct SpotSelectionResult {
    std::vector<std::size_t> selected_indices;
    std::vector<FishingSpotCandidate> spots;
    std::vector<BodyCoverageReport> coverage;
    bool timed_out = false;
};

// 计算单个候选点的访问耗时（秒）。
double compute_spot_visit_seconds(const FishingSpotCandidate& spot,
                                  const SpotSelectorConfig& cfg) noexcept;

// 加权集合覆盖选点器（对齐 SpotSelector.cs 四阶段流水线）：
// 1) 贪心性价比覆盖 (gain / cost_sec)；
// 2) 按耗时降序冗余剔除；
// 3) 1-for-k 大 Sweep 替换多个重叠 Point；
// 4) 单水体 3-for-2 合并优化。
SpotSelectionResult select_fishing_spots(const std::vector<FishingSpotCandidate>& candidates,
                                         const std::vector<WaterBodySpec>& bodies,
                                         const SpotSelectorConfig& cfg = {});

// 生成水体覆盖诊断报告（支持传入执行期失败覆盖位集）。
std::vector<BodyCoverageReport> report_body_coverage(
    const std::vector<WaterBodySpec>& bodies,
    const std::vector<FishingSpotCandidate>& selected,
    const SpotSelectorConfig& cfg,
    bool timed_out = false,
    const SpotBitset& failed_mask = {});

// 显式记录不可达断边数 (gaps) 与有限秒数 (seconds)，避免 inf - inf = NaN。
struct DirectedCostDelta {
    int gaps = 0;
    double seconds = 0.0;

    DirectedCostDelta operator+(const DirectedCostDelta& rhs) const noexcept {
        return {gaps + rhs.gaps, seconds + rhs.seconds};
    }
    DirectedCostDelta operator-(const DirectedCostDelta& rhs) const noexcept {
        return {gaps - rhs.gaps, seconds - rhs.seconds};
    }
    bool better_than(const DirectedCostDelta& other) const noexcept {
        return gaps < other.gaps || (gaps == other.gaps && seconds < other.seconds);
    }
};

struct DirectedTourRequest {
    std::size_t node_count = 0;
    // row-major n x n 不对称转移耗时矩阵：cost_matrix[a * n + b] = a -> b 耗时（秒），+INF 表示不可达。
    std::vector<double> cost_matrix;
    // 当前玩家起点到各节点的切入耗时（长度 n，+INF 表示不可达；为空视为全 0）。
    std::vector<double> entry_costs;
    // 可选聚类键（如按高程层或水体分区聚类，用于构造聚类引导初始种子；为空则跳过）。
    std::vector<int> cluster_keys;
    bool closed_cycle = true;
    int improvement_passes = 8;
    int max_nn_starts = 12;
    std::size_t cheapest_insertion_max_n = 40;
    std::size_t exact_cluster_limit = 12;
    double reverse_orientation_tolerance_sec = 5.0;
};

struct DirectedTourResult {
    std::vector<std::size_t> order;
    DirectedCostDelta cycle_cost{};
    DirectedCostDelta loop1_cost{};
    bool reversed_orientation_chosen = false;
};

// 有向闭环/开环路径优化器（对齐 FishingTourPlanner.cs）：
// - 多起点种子（聚类引导 + 多起点最近邻 + 最远对起手的最廉价插入）；
// - 前缀和反转代价的 O(1) 有向 2-opt + 长度 1..4 正/反序 Or-opt；
// - 反向环再优化与最优首圈切入点旋转（最小化 Loop-1 = CycleCost + entry[k] - edge(prev, k)）。
DirectedTourResult optimize_directed_tour(const DirectedTourRequest& req);

struct GridTransferMatrix {
    std::size_t node_count = 0;
    std::vector<double> cost_matrix; // n x n 不对称转移耗时（秒）
    std::vector<double> entry_costs; // start -> stand 耗时（秒）
};

// 在离线加权栅格上通过多源单向 Dijkstra 构建不对称转移耗时矩阵：
// 自然保留高程爬坡/下跳不对称、有向步进封禁、Sweep 起终点偏移、4 格码头围裙加罚与移动端连续摇杆转向代价。
GridTransferMatrix build_grid_transfer_matrix(const WeightedTraversableGrid& grid,
                                              Vec2d start_xy,
                                              const std::vector<FishingSpotCandidate>& spots,
                                              double meters_per_cell = 0.6,
                                              double walk_mps = 2.895,
                                              double heading_turn_sec_per_180 = 0.35,
                                              bool allow_diagonal = true);

struct SpotTourPlanConfig {
    SpotSelectorConfig selector{};
    bool closed_cycle = true;
    bool allow_diagonal = true;
    double heading_turn_sec_per_180 = 0.35; // 移动端连续摇杆转向软代价（0..180° 线性，不绑 8 向）
    int improvement_passes = 8;
    int max_nn_starts = 12;
    double reverse_orientation_tolerance_sec = 5.0;
};

struct SpotTourPlanResult {
    std::vector<FishingSpotCandidate> ordered_spots;
    std::vector<BodyCoverageReport> coverage;
    DirectedCostDelta cycle_cost{};
    DirectedCostDelta loop1_cost{};
    bool selector_timed_out = false;
};

// 端到端 SpotTour 规划：选点（加权集合覆盖）-> 不对称栅格转移矩阵 -> 有向 2-opt/Or-opt 闭环优化与首圈切入点旋转。
SpotTourPlanResult plan_spot_tour(const WeightedTraversableGrid& grid,
                                  Vec2d start_xy,
                                  const std::vector<FishingSpotCandidate>& candidates,
                                  const std::vector<WaterBodySpec>& bodies,
                                  const SpotTourPlanConfig& cfg = {},
                                  const DockDepartureResult* dock_dep = nullptr);

} // namespace petit::nav
