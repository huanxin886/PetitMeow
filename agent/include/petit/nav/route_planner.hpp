#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "petit/nav/nav_types.hpp"
#include "petit/nav/session_obstacle_overlay.hpp"
#include "petit/types.hpp"

namespace petit::nav {

// 分类精确欧氏距离变换（EDT）障碍安全余量参数（单位：格，BPP 网格 1 格 = 0.6m）。
// 房屋/陡崖与树木默认要求硬排斥 >= 2.0 格（1.2m），并以凸势场将通道推向 2.4–2.7m 中轴；
// 遇极窄门廊/独木桥时由双阶段 A* 自动回退至 Pass 2 仅保留高额软斥力保连通。
struct ObstacleClearanceConfig {
    double building_hard_radius = 2.0;  // 房屋/高崖硬排斥半径（格，1.2m）
    double building_soft_radius = 4.0;  // 房屋/高崖外圈中轴引导半径（格，2.4m）
    double building_soft_weight = 2.4;  // 外圈温和中轴斥力权重（保持 A* g*/h 紧致不扩散；内圈 <2 格叠加高额回退罚分）
    double trunk_hard_radius = 2.0;     // 树木/树干硬排斥半径（格，1.2m）
    double trunk_soft_radius = 3.6;     // 树木/树干外圈中轴引导半径（格，2.16m）
    double trunk_soft_weight = 2.0;     // 外圈温和中轴斥力权重
};

// 对紧邻 CliffHigh / WaterDeep / Building / Trunk 的 Walkable 格施加软绕行附加代价
// （房屋/树木采用 O(WH) 精确欧氏距离变换多格势场，深水保持 1 格海岸沿线与夹缝缓冲不污染干沙滩巡逻车道）；
// 绝不修改 Bridge 或将格设为 +INF。
void apply_hazard_soft_buffer(GridData& grid,
                              double edge_cost = 2.2,
                              double corridor_cost = 4.5);

// 加权可通行栅格（支持 user_overrides.cell_overrides、软绕行缓冲与当次会话连跳失败动态封边）。
class WeightedTraversableGrid {
public:
    static constexpr int kJumpFailBlacklistThreshold = 2;

    WeightedTraversableGrid() = default;
    explicit WeightedTraversableGrid(GridData data);

    int width() const { return data_.width; }
    int height() const { return data_.height; }
    double tile_size_px() const { return data_.tile_size_px; }
    bool empty() const { return data_.empty(); }
    bool in_bounds(int gx, int gy) const { return data_.in_bounds(gx, gy); }

    const GridData& data() const { return data_; }
    GridCellKind cell_kind(int gx, int gy) const { return data_.get(gx, gy); }
    void set_cell_kind(int gx, int gy, GridCellKind kind) {
        data_.set(gx, gy, kind);
        rebuild_fast_cost_and_components();
        ++geometry_version_;
    }
    bool has_elevation() const { return data_.has_elevation(); }
    std::uint8_t elevation_at(int gx, int gy) const { return data_.elevation_at(gx, gy); }
    void set_elevation(int gx, int gy, std::uint8_t level) { data_.set_elevation(gx, gy, level); }

    // Walkable 格附加分类 EDT 软绕行缓冲与会话动态障碍软惩罚；
    // 通过平铺稠密镜像将热路径查询压至 O(1)（零红黑树查找）。
    double cell_cost(int gx, int gy) const {
        if (!in_bounds(gx, gy)) {
            return kInfCost;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(data_.width) +
                                static_cast<std::size_t>(gx);
        if (!overlay_blocked_mask_.empty() && overlay_blocked_mask_[idx] != 0u) {
            return kInfCost;
        }
        const GridCellKind kind = static_cast<GridCellKind>(data_.cells[idx]);
        const double base = cell_base_cost(kind);
        if (!std::isfinite(base)) {
            return kInfCost;
        }
        double cost = (kind == GridCellKind::Walkable) ? (base + data_.soft_cost_at(gx, gy)) : base;
        if (!overlay_soft_dense_.empty()) {
            cost += static_cast<double>(overlay_soft_dense_[idx]);
        }
        return cost;
    }
    bool is_walkable(int gx, int gy) const {
        if (!in_bounds(gx, gy)) {
            return false;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(data_.width) +
                                static_cast<std::size_t>(gx);
        if (!overlay_blocked_mask_.empty() && overlay_blocked_mask_[idx] != 0u) {
            return false;
        }
        return cell_is_walkable(static_cast<GridCellKind>(data_.cells[idx]));
    }
    bool requires_jump(int gx, int gy) const { return cell_requires_jump(data_.get(gx, gy)); }

    // 查询单格总软绕行附加代价（静态软缓冲 + 动态会话软惩罚），O(1) 平铺访问。
    double total_soft_cost_at(int gx, int gy) const {
        if (!in_bounds(gx, gy)) {
            return 0.0;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(data_.width) +
                                static_cast<std::size_t>(gx);
        double soft = data_.soft_cost_at(gx, gy);
        if (!overlay_soft_dense_.empty()) {
            soft += static_cast<double>(overlay_soft_dense_[idx]);
        }
        return soft;
    }

    // 融合栅格障碍（Building/CliffHigh/Trunk）与 objects.json 房屋/果树足迹，
    // 计算 O(WH) 精确欧氏距离场与硬安全排斥掩膜（自动豁免木桥本体、桥头与 1 层起跳崖边）。
    void apply_classified_obstacle_clearance(const std::vector<MapObject>& objects,
                                             const ObstacleClearanceConfig& cfg = {});

    bool has_hard_avoid() const noexcept { return has_hard_avoid_cells_; }
    bool is_hard_avoid(int gx, int gy) const noexcept {
        if (!has_hard_avoid_cells_ || !in_bounds(gx, gy)) {
            return false;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(data_.width) +
                                static_cast<std::size_t>(gx);
        return hard_avoid_mask_[idx] != 0u;
    }
    bool is_hard_avoid_idx(std::size_t idx) const noexcept {
        return has_hard_avoid_cells_ && idx < hard_avoid_mask_.size() && hard_avoid_mask_[idx] != 0u;
    }
    // 返回静态几何版本号（任一栅格/覆写/安全余量变更即递增），供 NavSession 缓存码头等静态派生层。
    std::uint64_t geometry_version() const noexcept { return geometry_version_; }

    // 热路径 O(1) 平铺只读视图（仅供 A* / Dijkstra 内循环零抽象直读）。
    bool has_overlay_blocked() const noexcept { return !overlay_blocked_mask_.empty(); }
    bool is_overlay_blocked_idx(std::size_t idx) const noexcept {
        return !overlay_blocked_mask_.empty() && overlay_blocked_mask_[idx] != 0u;
    }
    float overlay_soft_idx(std::size_t idx) const noexcept {
        return overlay_soft_dense_.empty() ? 0.0f : overlay_soft_dense_[idx];
    }
    bool has_blocked_dirs() const noexcept { return !blocked_dir_mask_.empty(); }
    std::uint8_t blocked_dir_bits_idx(std::size_t idx) const noexcept {
        return blocked_dir_mask_.empty() ? 0u : blocked_dir_mask_[idx];
    }
    // 预计算平铺单格通行代价（<=0 表示不可通行，>0 表示 base + static_soft + overlay_soft），消除内循环分支。
    const float* fast_walk_cost_data() const noexcept {
        return fast_walk_cost_.empty() ? nullptr : fast_walk_cost_.data();
    }
    // 预计算 O(1) 连通分量 ID（0 表示不可达/未建立），支持不可达查询与 Pass1->Pass2 切换零展开秒判。
    bool has_component_cache() const noexcept {
        return !comp_pass2_id_.empty() && blocked_dir_mask_.empty() && overlay_blocked_mask_.empty();
    }
    std::uint16_t comp_pass2_at(std::size_t idx) const noexcept {
        return idx < comp_pass2_id_.size() ? comp_pass2_id_[idx] : 0u;
    }
    std::uint16_t comp_pass1_at(std::size_t idx) const noexcept {
        return idx < comp_pass1_id_.size() ? comp_pass1_id_[idx] : 0u;
    }

    // 同步会话级动态障碍快照（仅叠加运行态阻塞格、软惩罚与有向步进封禁，不破坏基础栅格）。
    void apply_obstacle_snapshot(const ObstacleSnapshot& snap);
    void clear_obstacle_snapshot();

    // 有向步进边封禁：(from -> to) 封禁不影响逆向 (to -> from)。
    bool blacklist_directed_step(const DirectedGridStep& step);
    bool unblock_directed_step(const DirectedGridStep& step);
    bool is_directed_step_blacklisted(const DirectedGridStep& step) const;
    std::size_t blacklisted_directed_step_count() const {
        return blacklisted_directed_steps_.size() + overlay_blocked_steps_.size();
    }

    // 重新计算 data_.soft_cost（构造时若 soft_cost 为空与 apply_cell_overrides 后自动调用）。
    void refresh_soft_buffer();

    // 抬高单格静态软绕行附加代价至至少 min_soft_cost（用于 4 格大码头安全围裙路由加罚）。
    void raise_soft_cost(int gx, int gy, double min_soft_cost);

    void apply_cell_overrides(const std::vector<CellOverride>& overrides);

    // 在 Chebyshev 半径 <= max_radius 内查找最近可通行格（支持出界起点吸附）。
    std::optional<Point> nearest_walkable_cell(int gx,
                                               int gy,
                                               int max_radius = 6,
                                               bool prefer_no_jump = false) const;

    // 计算相邻两格的转移代价；若不可达或被会话封边则返回 +INF。
    double edge_cost(int x0, int y0, int x1, int y1, bool* out_jump = nullptr) const;

    // 连续 2 次起跳失败将无向边加入当次会话黑名单（返回 true 表示已封边）。
    bool record_jump_failure(const GridEdge& edge);
    // 立即将单条无向边加入当次会话黑名单（返回 true 表示首次封边）。
    bool blacklist_edge(const GridEdge& edge);
    // 将以 (gx, gy) 为端点的全部 8 邻域无向边加入当次会话黑名单，返回新增封边数。
    int block_jump_cell_edges(int gx, int gy);
    void record_jump_success(const GridEdge& edge);
    bool is_edge_blacklisted(const GridEdge& edge) const;
    void clear_session_blacklist();
    std::size_t blacklisted_edge_count() const { return blacklisted_edges_.size(); }

private:
    void rebuild_blocked_dir_mask();
    void rebuild_overlay_dense_mirrors();
    void rebuild_hard_avoid_from_grid(const ObstacleClearanceConfig& cfg = {});
    void rebuild_fast_cost_and_components();

    GridData data_;
    std::map<GridEdge, int> jump_fail_counts_;
    std::set<GridEdge> blacklisted_edges_;
    std::set<DirectedGridStep> blacklisted_directed_steps_;
    std::set<std::pair<int, int>> overlay_blocked_cells_;
    std::map<std::pair<int, int>, double> overlay_soft_costs_;
    std::set<DirectedGridStep> overlay_blocked_steps_;

    // O(1) 平铺热路径镜像（空表示当前无动态阻塞/软罚，零内存与零分支开销）。
    std::vector<std::uint8_t> overlay_blocked_mask_;
    std::vector<float> overlay_soft_dense_;
    std::vector<std::uint8_t> blocked_dir_mask_;
    std::vector<std::uint8_t> hard_avoid_mask_;
    std::vector<float> fast_walk_cost_;
    std::vector<std::uint16_t> comp_pass2_id_;
    std::vector<std::uint16_t> comp_pass1_id_;
    bool has_hard_avoid_cells_ = false;
    std::uint64_t geometry_version_ = 1;
};

struct AStarResult {
    bool found = false;
    double total_cost = kInfCost;
    std::vector<Waypoint> waypoints;
    int expanded_nodes = 0;
};

// 零拷贝 A* 查询覆盖参数：允许在不深拷贝 WeightedTraversableGrid 的前提下按次施加
// 禁跳、禁码头掩膜、码头围裙软惩罚、区域允许谓词与双阶段安全余量控制。
struct AStarQueryOptions {
    bool allow_diagonal = true;
    bool allow_cliff_jump = true;
    int snap_radius = 0;
    bool enforce_clearance_pass1 = true;
    // 可选每格禁止进入掩膜（长度 == W*H，非 0 不可进入）。
    const std::vector<std::uint8_t>* forbidden_mask = nullptr;
    // 可选每格额外软代价抬升（长度 == W*H，按 max(base_soft, extra) 叠加，用于码头安全围裙）。
    const std::vector<float>* min_soft_mask = nullptr;
    // 可选区域过滤回调（返回 false 时禁止进入该格）。
    std::function<bool(int gx, int gy)> cell_allowed;
};

// 零拷贝扩展版加权 A*（支持双阶段房屋/树木硬安全余量优先 + 窄口自动退避）。
AStarResult plan_path_astar(const WeightedTraversableGrid& grid,
                            Point start,
                            Point goal,
                            const AStarQueryOptions& options);

// 加权 A* 寻路（支持 8 邻域防穿角、jump=true 路点标记；起点越界或落入 WaterDeep/Blocked 时
// 自动放宽至 max(snap_radius, 14) 格吸附到最近可通行岸边）。
AStarResult plan_path_astar(const WeightedTraversableGrid& grid,
                            Point start,
                            Point goal,
                            bool allow_diagonal = true,
                            int snap_radius = 0);

struct ApproachSpot {
    int gx = 0;
    int gy = 0;
    double x = 0.0;
    double y = 0.0;
    double face_yaw_deg = 0.0;
    int adjacent_obstacles = 0;
};

// 在树干周围挑选最靠近开放通道（邻域障碍最少、优先平地非跳跃格）的站位格。
std::optional<ApproachSpot> select_approach_xy(const WeightedTraversableGrid& grid,
                                               const MapObject& obj,
                                               int max_radius = 2);

struct TargetFilterResult {
    std::vector<MapObject> active_targets;
    std::vector<std::string> active_ids;
    std::vector<std::string> excluded_by_zone_ids;
    std::vector<std::string> excluded_manual_ids;
    std::vector<std::string> false_positive_ids;
    std::vector<std::string> completed_ids;
    int total_trees = 0;
    int active_include_zone_count = 0;
    int active_exclude_zone_count = 0;
};

// 严格优先级过滤（与 Android Kotlin IslandTargetFilter.evaluate 严格对齐）：
// 合并 custom_nodes & type_overrides -> 跳过 completed_ids -> 跳过 excluded_ids ->
// 保留 force_included_ids -> 若存在匹配 task_tag（或 "*"）的 include_zones 则仅保留框内目标 ->
// 排除匹配 exclude_zones 内目标 -> 排除 runtime_false_positives（force_included 除外）。
// species_mode: "all" | "plain_only" | "fruit_only" | "shake_then_chop" | "shake_only"。
TargetFilterResult filter_targets_with_overrides(
    const std::vector<MapObject>& objects,
    const UserMapOverrides& overrides,
    std::string_view task_tag,
    const std::set<std::string>& completed_ids,
    std::string_view species_mode = "all");

struct TspPlanResult {
    std::vector<std::size_t> ordered_indices; // 指向输入 targets 的下标
    std::vector<std::string> ordered_ids;
    double total_cost = 0.0;
    int cluster_count = 0;
};

// 平地/木桥连通区聚类（忽略软缓冲附加代价防碎片化）+ 最近邻 + 2-opt 局部优化 TSP
// （支持 max_targets 截断与海边/越界起点自动放宽吸附）。
TspPlanResult plan_partitioned_tsp(const WeightedTraversableGrid& grid,
                                   Vec2d start_xy,
                                   const std::vector<MapObject>& targets,
                                   int max_targets = 0,
                                   int snap_radius = 6);

// 计算树点列表中某目标到最近其他树点的欧氏距离（tile 单位；无邻树返回 +INF）。
double min_neighbor_tree_distance(const std::vector<MapObject>& objects, std::size_t target_idx);

// 平地多速度标定开阔走廊（16 方向 22.5° 射线扫描结果，tile 坐标，正北 0° 顺时针为正）。
struct CalibrationCorridor {
    double heading_deg = 0.0;
    double clear_tiles = 0.0;
    Vec2d start_xy{};
    Vec2d end_xy{};
    bool valid = false;
};

// 沿 16 方向（每 22.5°）扫描宽走廊（半宽 ±0.5 tile，细格栅下 ±2 格），要求全宽 Walkable、
// 无跳跃、cell_cost <= 1.25 且避开树木/建筑障碍。
CalibrationCorridor find_open_calibration_corridor(const WeightedTraversableGrid& grid,
                                                   Vec2d start_xy,
                                                   const std::vector<MapObject>& obstacles,
                                                   double min_clear_tiles = 2.0);

// 在与 start_xy 同连通的 4 邻域平地/木桥域内，寻找距离最近且具备开阔标定直道的平地站位。
std::optional<Vec2d> find_nearest_calibration_spot(const WeightedTraversableGrid& grid,
                                                   Vec2d start_xy,
                                                   const std::vector<MapObject>& obstacles,
                                                   double min_clear_tiles = 2.0,
                                                   int max_search_radius = 24);

// 4 邻域纯平无跳跃 A* 迁址路径（仅允许 Walkable / Bridge，绝不翻崖或跨河起跳）。
AStarResult plan_flat_calibration_path(const WeightedTraversableGrid& grid,
                                       Point start,
                                       Point goal);

} // namespace petit::nav
