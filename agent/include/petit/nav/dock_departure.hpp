#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/session_obstacle_overlay.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 大码头桥面中心线 Dijkstra 脱困与 4 格安全围裙常量（严格对齐 DockDeparture.cs / CoastPatrolPlanner.cs）。
inline constexpr double kDockStepBaseCost = 1.0;
inline constexpr double kDockZeroFlankPenalty = 0.80;      // 贴边/贴围栏 (flank == 0) 重罚
inline constexpr double kDockOpenFlankBonusPerCell = 0.02; // 开阔桥面微奖励 -min(flank, 3) * 0.02
inline constexpr int kDockOpenFlankBonusCap = 3;
inline constexpr int kDockFlankProbeLimit = 6;
inline constexpr double kDockLowClearanceThreshM = 0.50;   // 净空 < 0.50m 触发低净空惩罚
inline constexpr double kDockLowClearancePenalty = 0.45;
inline constexpr int kDockStartSnapRadiusCells = 5;        // 不可行走码头格同层吸附半径
inline constexpr int kDockSafetyApronRadiusCells = 4;      // 码头外围 4 格安全围裙
inline constexpr double kDockSafetyApronPenaltyCost = 5.0; // 安全围裙路由经过加罚

struct DockDepartureGridInput {
    const GridData* grid = nullptr;
    // 可选显式码头掩膜（size == w*h，非 0 表示 Region.Dock）；
    // 为空时自动从离线栅格中识别与外海相连的 Bridge 连通分量作为码头（不误伤内陆河桥）。
    std::vector<std::uint8_t> dock_mask;
    // 可选显式干沙滩掩膜（size == w*h，非 0 表示 Region.Beach）；
    // 为空时将非码头、非障碍、低高程 (elev <= 1) 的 Walkable 格视作干燥海滩出口。
    std::vector<std::uint8_t> beach_mask;
    // 可选显式逐格净空（米，size == w*h）；为空时按 meters_per_cell 通过 Chebyshev BFS 自动估算。
    std::vector<double> clearance_m;
    double meters_per_cell = 0.6;
    int snap_radius_cells = kDockStartSnapRadiusCells;
    int apron_radius_cells = kDockSafetyApronRadiusCells;
    double apron_penalty_cost = kDockSafetyApronPenaltyCost;
};

struct DockDepartureResult {
    bool started_on_dock = false;
    bool found = false;
    Point requested_start{};
    Point snapped_origin{};
    Point exit_cell{};
    double total_cost = 0.0;
    std::vector<Point> path;                          // 从 snapped_origin 到 exit_cell 的桥面中心线脱困路径
    std::set<std::pair<int, int>> forbidden_dock;     // 码头本体禁行区（常规巡航严禁进入）
    std::set<std::pair<int, int>> safety_apron;       // 码头外围 4 格安全围裙（禁停靠、路由加罚）
    std::set<std::pair<int, int>> departure_exempt;   // 仅对本次脱困路径临时豁免的码头格
    std::string failure_reason;

    bool is_dock_cell(int gx, int gy) const noexcept {
        return forbidden_dock.find({gx, gy}) != forbidden_dock.end();
    }

    bool is_in_safety_apron(int gx, int gy) const noexcept {
        return safety_apron.find({gx, gy}) != safety_apron.end();
    }

    // 常规巡航禁行；仅在执行本次脱困时临时放行 path 经过的码头格。
    bool is_exempt_for_departure(int gx, int gy) const noexcept {
        return departure_exempt.find({gx, gy}) != departure_exempt.end();
    }
};

// 基于 Chebyshev 距离从不可行走格向外 8-邻域 BFS 估算每格内切半宽净空（米，对齐 IslandGridAdapter.MeasureClearance）。
std::vector<double> compute_grid_clearance_m(const GridData& grid,
                                             double meters_per_cell = 0.6,
                                             const ObstacleSnapshot* obstacles = nullptr);

// 从离线栅格自动推断沿海码头掩膜：仅标记与外海相连的 Bridge 连通分量，绝不误伤内陆河桥。
std::vector<std::uint8_t> infer_coastal_dock_mask(const GridData& grid);

// 围绕码头本体构建 Chebyshev 半径 apron_radius（默认 4 格）的安全围裙（不含码头本体）。
std::set<std::pair<int, int>> build_dock_safety_apron(
    const GridData& grid,
    const std::set<std::pair<int, int>>& forbidden_dock,
    int apron_radius = kDockSafetyApronRadiusCells);

// 大码头桥面中心线 Dijkstra 脱困求解器：
// - 若起点在不可行走码头格（如摊位/栏杆），在同高程层 snap_radius_cells 内吸附至最近可行走桥面格；
// - 沿 4 向桥面搜索至最近干燥海滩出口：基础步代价 1.0，两侧横向跨度 flank==0 罚 +0.80，
//   开阔桥面微奖励 -min(flank, 3)*0.02，低净空 (<0.50m) 罚 +0.45；
// - 同步输出码头本体禁行集合、4 格安全围裙以及仅对本次脱困路径临时豁免的码头格集合。
DockDepartureResult find_dock_departure(const DockDepartureGridInput& input,
                                        Point start,
                                        const ObstacleSnapshot* obstacles = nullptr);

// 将大码头禁行区与 4 格安全围裙路由加罚应用到规划栅格副本：
// - forbid_dock_cells=true 时封禁码头本体（若 exempt_departure_path=true 则临时豁免 dep.path 上的码头格）；
// - 对 safety_apron 内全部可通行格施加 >= apron_penalty 软绕行代价，同时保持 exit_cell 可通行防卡死出口。
void apply_dock_apron_policy(WeightedTraversableGrid& grid,
                             const DockDepartureResult& dep,
                             bool forbid_dock_cells = true,
                             bool exempt_departure_path = false,
                             double apron_penalty = kDockSafetyApronPenaltyCost);

} // namespace petit::nav
