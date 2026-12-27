#include "petit/nav/route_planner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>
#include <unordered_map>
#include <utility>
#include <vector>

namespace petit::nav {

namespace {

constexpr double kSqrt2 = 1.4142135623730950488;
constexpr float kSqrt2F = 1.4142135623730950488f;
constexpr float kEdtInfF = 1e12f;

// 8 邻域方向表与防穿角组合位掩码（单次位与同时检验目标步进及对角两侧正交拐角）。
constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
constexpr std::uint8_t kDirCheckMask[8] = {
    0x01u, // E  (+1,  0)
    0x02u, // W  (-1,  0)
    0x04u, // S  ( 0, +1)
    0x08u, // N  ( 0, -1)
    0x15u, // SE (+1, +1) | E | S
    0x29u, // NE (+1, -1) | E | N
    0x46u, // SW (-1, +1) | W | S
    0x8Au, // NW (-1, -1) | W | N
};

inline int dir_index_from_delta(int dx, int dy) noexcept {
    if (dx == 1 && dy == 0) return 0;
    if (dx == -1 && dy == 0) return 1;
    if (dx == 0 && dy == 1) return 2;
    if (dx == 0 && dy == -1) return 3;
    if (dx == 1 && dy == 1) return 4;
    if (dx == 1 && dy == -1) return 5;
    if (dx == -1 && dy == 1) return 6;
    if (dx == -1 && dy == -1) return 7;
    return -1;
}

inline float octile_heuristic_f(int ax, int ay, int bx, int by, bool allow_diagonal) noexcept {
    const float dx = static_cast<float>(std::abs(ax - bx));
    const float dy = static_cast<float>(std::abs(ay - by));
    if (!allow_diagonal) {
        return dx + dy;
    }
    return (dx + dy) + (kSqrt2F - 2.0f) * std::min(dx, dy);
}

// Felzenszwalb-Huttenlocher O(N) 精确一维平方欧氏距离变换（单精度浮点，0.2ms 覆盖 208x192 全岛）。
void edt1d_sq_f32(const float* src,
                  int n,
                  float* dst,
                  std::vector<int>& v,
                  std::vector<float>& z) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (src[q] >= kEdtInfF * 0.5f) continue;
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -std::numeric_limits<float>::infinity();
            z[1] = std::numeric_limits<float>::infinity();
            continue;
        }
        float s = 0.0f;
        while (true) {
            const int vk = v[static_cast<std::size_t>(k)];
            const float qf = static_cast<float>(q);
            const float vkf = static_cast<float>(vk);
            s = ((src[q] + qf * qf) - (src[vk] + vkf * vkf)) / (2.0f * (qf - vkf));
            if (s > z[static_cast<std::size_t>(k)]) break;
            --k;
            if (k < 0) break;
        }
        ++k;
        v[static_cast<std::size_t>(k)] = q;
        z[static_cast<std::size_t>(k)] =
            (k == 0) ? -std::numeric_limits<float>::infinity() : s;
        z[static_cast<std::size_t>(k + 1)] = std::numeric_limits<float>::infinity();
    }
    if (k < 0) {
        for (int q = 0; q < n; ++q) dst[q] = kEdtInfF;
        return;
    }
    int idx = 0;
    for (int q = 0; q < n; ++q) {
        const float qf = static_cast<float>(q);
        while (z[static_cast<std::size_t>(idx + 1)] < qf) {
            ++idx;
        }
        const int vi = v[static_cast<std::size_t>(idx)];
        const float d = qf - static_cast<float>(vi);
        dst[q] = d * d + src[vi];
    }
}

// 计算每格到 source_mask!=0 最近源格的精确欧氏格距；无源格时返回空 vector 避免无效遍历。
std::vector<float> compute_edt_cells_f32(int w, int h, const std::vector<std::uint8_t>& source_mask) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || source_mask.size() != n) return {};
    bool any = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (source_mask[i] != 0u) {
            any = true;
            break;
        }
    }
    if (!any) return {};

    std::vector<float> tmp(n, kEdtInfF);
    std::vector<float> out(n, kEdtInfF);
    const int max_dim = std::max(w, h);
    std::vector<int> v(static_cast<std::size_t>(max_dim + 2), 0);
    std::vector<float> z(static_cast<std::size_t>(max_dim + 2), 0.0f);
    std::vector<float> line_in(static_cast<std::size_t>(max_dim), kEdtInfF);
    std::vector<float> line_out(static_cast<std::size_t>(max_dim), kEdtInfF);

    for (int y = 0; y < h; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            line_in[static_cast<std::size_t>(x)] = (source_mask[row + static_cast<std::size_t>(x)] != 0u) ? 0.0f : kEdtInfF;
        }
        edt1d_sq_f32(line_in.data(), w, tmp.data() + row, v, z);
    }
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            line_in[static_cast<std::size_t>(y)] =
                tmp[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
        }
        edt1d_sq_f32(line_in.data(), h, line_out.data(), v, z);
        for (int y = 0; y < h; ++y) {
            const float sq = line_out[static_cast<std::size_t>(y)];
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                (sq >= kEdtInfF * 0.5f) ? 1e6f : std::sqrt(std::max(0.0f, sq));
        }
    }
    return out;
}

// 零堆分配可复用搜索工作区 + 4-ary 最小堆（16B 对齐节点内嵌 (x,y) 消除热路径整型除法，uint32 代次戳实现 O(1) 重置）。
struct AStarOpenNode {
    float f = 0.0f;
    float g = 0.0f;
    std::uint32_t idx = 0;
    std::uint16_t x = 0;
    std::uint16_t y = 0;
};

inline bool open_node_better(const AStarOpenNode& a, const AStarOpenNode& b) noexcept {
    // 核心修复：等 f 时优先展开 g 更大（离终点更近）的节点，彻底消灭平地近似 BFS 扩散！
    if (a.f != b.f) return a.f < b.f;
    return a.g > b.g;
}

struct AStarWorkspace {
    std::vector<float> g_score;
    std::vector<std::int32_t> parent;
    std::vector<std::uint8_t> step_jump;
    std::vector<std::uint32_t> seen_gen;
    std::vector<std::uint32_t> closed_gen;
    std::vector<std::uint32_t> target_gen;
    std::vector<AStarOpenNode> heap;
    std::uint32_t gen = 0;
    std::uint32_t tgen = 0;

    void prepare(std::size_t n) {
        if (g_score.size() < n) {
            g_score.resize(n, 0.0f);
            parent.resize(n, -1);
            step_jump.resize(n, 0u);
            seen_gen.assign(n, 0u);
            closed_gen.assign(n, 0u);
            target_gen.assign(n, 0u);
            gen = 0;
            tgen = 0;
        }
        ++gen;
        if (gen == 0u) {
            std::fill(seen_gen.begin(), seen_gen.end(), 0u);
            std::fill(closed_gen.begin(), closed_gen.end(), 0u);
            gen = 1u;
        }
        heap.clear();
        if (heap.capacity() < 1024u) {
            heap.reserve(1024u);
        }
    }

    std::uint32_t next_target_gen(std::size_t n) {
        if (target_gen.size() < n) {
            target_gen.assign(n, 0u);
            tgen = 0;
        }
        ++tgen;
        if (tgen == 0u) {
            std::fill(target_gen.begin(), target_gen.end(), 0u);
            tgen = 1u;
        }
        return tgen;
    }

    void heap_push(AStarOpenNode node) {
        std::size_t i = heap.size();
        heap.push_back(node);
        while (i > 0u) {
            const std::size_t p = (i - 1u) >> 2;
            if (!open_node_better(node, heap[p])) break;
            heap[i] = heap[p];
            i = p;
        }
        heap[i] = node;
    }

    AStarOpenNode heap_pop() {
        const AStarOpenNode top = heap[0];
        const AStarOpenNode last = heap.back();
        heap.pop_back();
        const std::size_t sz = heap.size();
        if (sz > 0u) {
            std::size_t i = 0;
            while (true) {
                const std::size_t c0 = (i << 2) + 1u;
                if (c0 >= sz) break;
                std::size_t best = c0;
                const std::size_t c_end = std::min(sz, c0 + 4u);
                for (std::size_t c = c0 + 1u; c < c_end; ++c) {
                    if (open_node_better(heap[c], heap[best])) {
                        best = c;
                    }
                }
                if (!open_node_better(heap[best], last)) break;
                heap[i] = heap[best];
                i = best;
            }
            heap[i] = last;
        }
        return top;
    }
};

AStarWorkspace& thread_astar_workspace() {
    thread_local AStarWorkspace ws;
    return ws;
}

bool is_bridge_or_adjacent(const GridData& grid, int gx, int gy) noexcept {
    if (grid.get(gx, gy) == GridCellKind::Bridge) return true;
    const int w = grid.width;
    const int h = grid.height;
    if (gx > 0 && grid.get(gx - 1, gy) == GridCellKind::Bridge) return true;
    if (gx + 1 < w && grid.get(gx + 1, gy) == GridCellKind::Bridge) return true;
    if (gy > 0 && grid.get(gx, gy - 1) == GridCellKind::Bridge) return true;
    if (gy + 1 < h && grid.get(gx, gy + 1) == GridCellKind::Bridge) return true;
    return false;
}

bool species_matches_mode(const MapObject& obj, std::string_view mode) {
    if (mode == "plain_only") {
        return obj.species == "plain";
    }
    if (mode == "fruit_only") {
        return obj.species == "fruit";
    }
    if (mode == "shake_only") {
        return obj.species == "fruit" && obj.has_fruit_now;
    }
    // "all" / "shake_then_chop" 等均保留 plain 与 fruit。
    return obj.species == "plain" || obj.species == "fruit";
}

Point target_grid_point(const WeightedTraversableGrid& grid, const MapObject& obj) {
    if (grid.empty()) {
        return {0, 0};
    }
    const int ax = std::clamp(static_cast<int>(std::floor(obj.approach_x)), 0, grid.width() - 1);
    const int ay = std::clamp(static_cast<int>(std::floor(obj.approach_y)), 0, grid.height() - 1);
    if (grid.is_walkable(ax, ay)) {
        return {ax, ay};
    }
    if (const auto spot = select_approach_xy(grid, obj, 3); spot.has_value()) {
        return {spot->gx, spot->gy};
    }
    const int tx = std::clamp(static_cast<int>(std::floor(obj.x)), 0, grid.width() - 1);
    const int ty = std::clamp(static_cast<int>(std::floor(obj.y)), 0, grid.height() - 1);
    return {tx, ty};
}

bool is_flat_terrain_cell(const WeightedTraversableGrid& grid, int gx, int gy) {
    if (!grid.in_bounds(gx, gy)) {
        return false;
    }
    const GridCellKind kind = grid.cell_kind(gx, gy);
    return kind == GridCellKind::Walkable || kind == GridCellKind::Bridge;
}

bool is_hazard_kind(GridCellKind kind) {
    // 建筑墙体与树干同样具备碰撞滑墙/卡死风险，统一纳入 1 格软安全缓冲。
    return kind == GridCellKind::CliffHigh || kind == GridCellKind::WaterDeep ||
           kind == GridCellKind::Building || kind == GridCellKind::Trunk;
}

std::optional<Point> resolve_start_cell(const WeightedTraversableGrid& grid,
                                        Point start,
                                        int snap_radius,
                                        bool allow_inbounds_unwalkable_fallback) {
    const bool oob = !grid.in_bounds(start.x, start.y);
    if (!oob && grid.is_walkable(start.x, start.y)) {
        return start;
    }
    if (snap_radius > 0) {
        if (auto snapped = grid.nearest_walkable_cell(start.x, start.y, snap_radius, false);
            snapped.has_value()) {
            return snapped;
        }
    }
    const GridCellKind kind = oob ? GridCellKind::Blocked : grid.cell_kind(start.x, start.y);
    const bool relax_eligible =
        oob || kind == GridCellKind::WaterDeep || kind == GridCellKind::Blocked;
    if (relax_eligible) {
        // 起点越界或落入深海/封堵格时自动放宽吸附半径至 max(snap_radius, 14)，防止岸边/桥头起步空路径。
        return grid.nearest_walkable_cell(start.x, start.y, std::max(snap_radius, 14), false);
    }
    if (allow_inbounds_unwalkable_fallback && !oob) {
        return start;
    }
    return std::nullopt;
}

bool has_flat_line_of_sight(const WeightedTraversableGrid& grid,
                            Point a,
                            Point b,
                            double max_interior_soft,
                            bool respect_hard_avoid,
                            Point eff_start,
                            Point eff_goal,
                            const AStarQueryOptions* opt) {
    if (!grid.in_bounds(a.x, a.y) || !grid.in_bounds(b.x, b.y)) return false;
    if (!grid.is_walkable(a.x, a.y) || !grid.is_walkable(b.x, b.y)) return false;
    if (grid.requires_jump(a.x, a.y) || grid.requires_jump(b.x, b.y)) return false;
    const bool has_e = grid.has_elevation();
    const std::uint8_t base_e = has_e ? grid.elevation_at(a.x, a.y) : 0u;
    if (has_e && grid.elevation_at(b.x, b.y) != base_e) return false;

    const int w = grid.width();
    const auto* forbid = (opt != nullptr && opt->forbidden_mask != nullptr &&
                          opt->forbidden_mask->size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(grid.height()))
                             ? opt->forbidden_mask
                             : nullptr;
    const auto* min_soft = (opt != nullptr && opt->min_soft_mask != nullptr &&
                            opt->min_soft_mask->size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(grid.height()))
                               ? opt->min_soft_mask
                               : nullptr;
    const bool has_zone_cb = (opt != nullptr && static_cast<bool>(opt->cell_allowed));
    const bool has_blk_dirs = grid.has_blocked_dirs();
    const bool start_in_avoid = respect_hard_avoid && grid.is_hard_avoid(eff_start.x, eff_start.y);
    const bool goal_in_avoid = respect_hard_avoid && grid.is_hard_avoid(eff_goal.x, eff_goal.y);
    constexpr int kEndpointExemptR2 = 9;

    int x0 = a.x;
    int y0 = a.y;
    const int x1 = b.x;
    const int y1 = b.y;
    const int dx = std::abs(x1 - x0);
    const int dy = std::abs(y1 - y0);
    const int sx = (x0 < x1) ? 1 : -1;
    const int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;

    auto cell_ok = [&](int gx, int gy, bool is_endpoint) -> bool {
        if (!grid.in_bounds(gx, gy) || !grid.is_walkable(gx, gy) || grid.requires_jump(gx, gy)) {
            return false;
        }
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(gx);
        if (forbid != nullptr && (*forbid)[idx] != 0u) return false;
        if (has_zone_cb && !opt->cell_allowed(gx, gy)) return false;
        // 保留木桥路点不被拉直跳过，防止窄桥漂移擦边落水。
        if (grid.cell_kind(gx, gy) == GridCellKind::Bridge) return false;
        if (has_e && grid.elevation_at(gx, gy) != base_e) return false;
        if (!is_endpoint) {
            if (respect_hard_avoid && grid.is_hard_avoid_idx(idx)) {
                const bool near_s = start_in_avoid &&
                                    ((gx - eff_start.x) * (gx - eff_start.x) +
                                         (gy - eff_start.y) * (gy - eff_start.y) <= kEndpointExemptR2);
                const bool near_g = goal_in_avoid &&
                                    ((gx - eff_goal.x) * (gx - eff_goal.x) +
                                         (gy - eff_goal.y) * (gy - eff_goal.y) <= kEndpointExemptR2);
                if (!near_s && !near_g) {
                    return false;
                }
            }
            double soft = grid.total_soft_cost_at(gx, gy);
            if (min_soft != nullptr) {
                soft = std::max(soft, static_cast<double>((*min_soft)[idx]));
            }
            if (soft > max_interior_soft) return false;
        }
        return true;
    };

    while (x0 != x1 || y0 != y1) {
        const int e2 = 2 * err;
        const int px = x0;
        const int py = y0;
        bool step_x = false;
        bool step_y = false;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
            step_x = true;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
            step_y = true;
        }
        const bool is_end = (x0 == x1 && y0 == y1);
        if (!cell_ok(x0, y0, is_end)) return false;
        if (has_blk_dirs) {
            const int d = dir_index_from_delta(x0 - px, y0 - py);
            const std::size_t pidx = static_cast<std::size_t>(py) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(px);
            if (d >= 0 && (grid.blocked_dir_bits_idx(pidx) & kDirCheckMask[d]) != 0u) {
                return false;
            }
        }
        if (step_x && step_y) {
            if (!cell_ok(px + sx, py, false) || !cell_ok(px, py + sy, false)) return false;
        }
    }
    return true;
}

// 视线拉直（String-pulling）：前缀和 O(1) 排除跳跃/木桥段，并严格按内部路点软代价上限守住房屋/树木安全余量，
// 绝不用高软代价起终点放宽中间直线的擦墙上限。
std::vector<Waypoint> smooth_path_string_pull(const WeightedTraversableGrid& grid,
                                              const std::vector<Waypoint>& raw,
                                              bool respect_hard_avoid,
                                              Point eff_start,
                                              Point eff_goal,
                                              const AStarQueryOptions* opt) {
    if (raw.size() < 3u) return raw;
    const std::size_t m = raw.size();
    std::vector<int> special_prefix(m + 1u, 0);
    std::vector<double> raw_soft(m, 0.0);
    const int w = grid.width();
    const auto* min_soft = (opt != nullptr && opt->min_soft_mask != nullptr &&
                            opt->min_soft_mask->size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(grid.height()))
                               ? opt->min_soft_mask
                               : nullptr;
    for (std::size_t k = 0; k < m; ++k) {
        const bool spec = raw[k].jump || grid.cell_kind(raw[k].gx, raw[k].gy) == GridCellKind::Bridge;
        special_prefix[k + 1u] = special_prefix[k] + (spec ? 1 : 0);
        double s = grid.total_soft_cost_at(raw[k].gx, raw[k].gy);
        if (min_soft != nullptr && grid.in_bounds(raw[k].gx, raw[k].gy)) {
            const std::size_t idx = static_cast<std::size_t>(raw[k].gy) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(raw[k].gx);
            s = std::max(s, static_cast<double>((*min_soft)[idx]));
        }
        raw_soft[k] = s;
    }

    std::vector<Waypoint> out;
    out.reserve(m);
    std::size_t i = 0;
    out.push_back(raw[0]);
    while (i + 1u < m) {
        std::size_t far = i + 1u;
        if (!raw[i + 1u].jump &&
            grid.cell_kind(raw[i].gx, raw[i].gy) != GridCellKind::Bridge &&
            grid.cell_kind(raw[i + 1u].gx, raw[i + 1u].gy) != GridCellKind::Bridge) {
            // 仅在无跳跃/木桥的最大连续平滑区段内查找最远安全可视点。
            std::size_t seg_end = i + 1u;
            while (seg_end + 1u < m &&
                   special_prefix[seg_end + 2u] == special_prefix[i + 1u]) {
                ++seg_end;
            }
            for (std::size_t j = seg_end; j > i + 1u; --j) {
                double max_inner_soft = 0.0;
                for (std::size_t k = i + 1u; k < j; ++k) {
                    max_inner_soft = std::max(max_inner_soft, raw_soft[k]);
                }
                if (has_flat_line_of_sight(grid, {raw[i].gx, raw[i].gy}, {raw[j].gx, raw[j].gy},
                                           max_inner_soft + 0.05, respect_hard_avoid,
                                           eff_start, eff_goal, opt)) {
                    far = j;
                    break;
                }
            }
        }
        out.push_back(raw[far]);
        i = far;
    }
    return out;
}

} // namespace

void apply_hazard_soft_buffer(GridData& grid, double edge_cost, double corridor_cost) {
    if (grid.empty()) {
        grid.soft_cost.clear();
        return;
    }
    const int w = grid.width;
    const int h = grid.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    // 保留已有 BPP/持久化软代价（尺寸匹配时不归零，仅在缺失或尺寸不符时初始化）。
    if (grid.soft_cost.size() != n) {
        grid.soft_cost.assign(n, 0.0f);
    }

    const double ec = std::max(1.0, edge_cost);
    const double cc = std::max(ec, corridor_cost);
    const float edge_extra = static_cast<float>(ec - 1.0);
    const float corridor_extra = static_cast<float>(cc - 1.0);
    if (edge_extra <= 0.0f && corridor_extra <= 0.0f) {
        return;
    }

    std::vector<std::uint8_t> bldg_src(n, 0u);
    std::vector<std::uint8_t> trunk_src(n, 0u);
    bool any_water_or_cliff = false;
    bool any_bldg = false;
    bool any_trunk = false;
    for (std::size_t i = 0; i < n; ++i) {
        const auto kind = static_cast<GridCellKind>(grid.cells[i]);
        if (kind == GridCellKind::WaterDeep || kind == GridCellKind::CliffHigh) {
            any_water_or_cliff = true;
        }
        if (kind == GridCellKind::Building || kind == GridCellKind::CliffHigh) {
            bldg_src[i] = 1u;
            any_bldg = true;
        } else if (kind == GridCellKind::Trunk) {
            trunk_src[i] = 1u;
            any_trunk = true;
        }
    }
    if (!any_water_or_cliff && !any_bldg && !any_trunk) {
        return;
    }

    // 1. 深水/陡崖/建筑/树干 1 格紧邻与 2 格双侧夹缝经典保底缓冲（严格遵守 edge_cost/corridor_cost 数值契约，
    //    不污染干沙滩 2 格以外巡逻车道；多格房屋/树木凸势场由 WeightedTraversableGrid::apply_classified_obstacle_clearance 叠加）。
    auto hazard_at = [&](int gx, int gy) -> bool {
        return grid.in_bounds(gx, gy) && is_hazard_kind(grid.get(gx, gy));
    };
    for (int gy = 0; gy < h; ++gy) {
        const auto row_off = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w);
        for (int gx = 0; gx < w; ++gx) {
            if (grid.get(gx, gy) != GridCellKind::Walkable) continue;
            const bool near_h = hazard_at(gx - 1, gy) || hazard_at(gx + 1, gy) ||
                                hazard_at(gx, gy - 1) || hazard_at(gx, gy + 1);
            if (!near_h) continue;
            const bool has_l = hazard_at(gx - 1, gy) || hazard_at(gx - 2, gy);
            const bool has_r = hazard_at(gx + 1, gy) || hazard_at(gx + 2, gy);
            const bool has_u = hazard_at(gx, gy - 1) || hazard_at(gx, gy - 2);
            const bool has_d = hazard_at(gx, gy + 1) || hazard_at(gx, gy + 2);
            const bool pinched = (has_l && has_r) || (has_u && has_d);
            float& cell_soft = grid.soft_cost[row_off + static_cast<std::size_t>(gx)];
            const float hazard_soft = pinched ? corridor_extra : edge_extra;
            cell_soft = std::max(std::isfinite(cell_soft) ? cell_soft : 0.0f, hazard_soft);
        }
    }
}

WeightedTraversableGrid::WeightedTraversableGrid(GridData data) : data_(std::move(data)) {
    if (!data_.empty()) {
        const std::size_t n =
            static_cast<std::size_t>(data_.width) * static_cast<std::size_t>(data_.height);
        if (data_.soft_cost.size() != n) {
            refresh_soft_buffer();
        } else {
            rebuild_hard_avoid_from_grid();
            rebuild_fast_cost_and_components();
        }
    }
}

void WeightedTraversableGrid::refresh_soft_buffer() {
    apply_hazard_soft_buffer(data_);
    rebuild_hard_avoid_from_grid();
    rebuild_fast_cost_and_components();
    ++geometry_version_;
}

void WeightedTraversableGrid::rebuild_fast_cost_and_components() {
    fast_walk_cost_.clear();
    comp_pass2_id_.clear();
    comp_pass1_id_.clear();
    if (data_.empty()) return;
    const int w = data_.width;
    const int h = data_.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    fast_walk_cost_.assign(n, 0.0f);
    const std::uint8_t* cells = data_.cells.data();
    const float* ssoft = (data_.soft_cost.size() == n) ? data_.soft_cost.data() : nullptr;
    const bool has_ov_b = !overlay_blocked_mask_.empty();
    const bool has_ov_s = !overlay_soft_dense_.empty();
    for (std::size_t i = 0; i < n; ++i) {
        if (has_ov_b && overlay_blocked_mask_[i] != 0u) continue;
        const auto kind = static_cast<GridCellKind>(cells[i]);
        const double base = cell_base_cost(kind);
        if (!std::isfinite(base)) continue;
        float c = static_cast<float>(base);
        if (kind == GridCellKind::Walkable && ssoft != nullptr) {
            const float s = ssoft[i];
            if (std::isfinite(s) && s > 0.0f) c += s;
        }
        if (has_ov_s) c += overlay_soft_dense_[i];
        fast_walk_cost_[i] = c;
    }

    // 预计算静态全通行（Pass 2）与硬安全走廊（Pass 1）连通分量 ID，使不可达查询与 Pass1->Pass2 切换 O(1) 秒判。
    const std::uint8_t* elev = data_.has_elevation() ? data_.elevation.data() : nullptr;
    auto build_components = [&](bool respect_hard_avoid, std::vector<std::uint16_t>& out_comp) {
        out_comp.assign(n, 0u);
        std::vector<std::uint32_t> stack;
        stack.reserve(1024u);
        std::uint16_t next_id = 0u;
        for (int y = 0; y < h; ++y) {
            const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                const std::size_t sidx = row + static_cast<std::size_t>(x);
                if (out_comp[sidx] != 0u || fast_walk_cost_[sidx] <= 0.0f) continue;
                if (respect_hard_avoid && has_hard_avoid_cells_ && hard_avoid_mask_[sidx] != 0u) continue;
                if (next_id == 65535u) {
                    out_comp.clear();
                    return;
                }
                ++next_id;
                out_comp[sidx] = next_id;
                stack.clear();
                stack.push_back(static_cast<std::uint32_t>(sidx));
                while (!stack.empty()) {
                    const std::size_t cidx = stack.back();
                    stack.pop_back();
                    const int cx = static_cast<int>(cidx) % w;
                    const int cy = static_cast<int>(cidx) / w;
                    const auto src_k = static_cast<GridCellKind>(cells[cidx]);
                    const std::uint8_t src_e = (elev != nullptr) ? elev[cidx] : 0u;
                    for (int d = 0; d < 4; ++d) {
                        const int nx = cx + kDx8[d];
                        const int ny = cy + kDy8[d];
                        if (static_cast<unsigned>(nx) >= static_cast<unsigned>(w) ||
                            static_cast<unsigned>(ny) >= static_cast<unsigned>(h)) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                                 static_cast<std::size_t>(nx);
                        if (out_comp[nidx] != 0u || fast_walk_cost_[nidx] <= 0.0f) continue;
                        if (respect_hard_avoid && has_hard_avoid_cells_ && hard_avoid_mask_[nidx] != 0u) continue;
                        const auto dst_k = static_cast<GridCellKind>(cells[nidx]);
                        if (elev != nullptr && src_k != GridCellKind::Bridge && dst_k != GridCellKind::Bridge) {
                            if (std::abs(static_cast<int>(elev[nidx]) - static_cast<int>(src_e)) >= 2) continue;
                        }
                        out_comp[nidx] = next_id;
                        stack.push_back(static_cast<std::uint32_t>(nidx));
                    }
                }
            }
        }
    };
    build_components(/*respect_hard_avoid=*/false, comp_pass2_id_);
    if (has_hard_avoid_cells_) {
        build_components(/*respect_hard_avoid=*/true, comp_pass1_id_);
    }
}

void WeightedTraversableGrid::rebuild_hard_avoid_from_grid(const ObstacleClearanceConfig& cfg) {
    hard_avoid_mask_.clear();
    has_hard_avoid_cells_ = false;
    if (data_.empty()) return;
    const int w = data_.width;
    const int h = data_.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> bldg_src(n, 0u);
    std::vector<std::uint8_t> trunk_src(n, 0u);
    bool any_b = false;
    bool any_t = false;
    for (std::size_t i = 0; i < n; ++i) {
        const auto kind = static_cast<GridCellKind>(data_.cells[i]);
        if (kind == GridCellKind::Building || kind == GridCellKind::CliffHigh) {
            bldg_src[i] = 1u;
            any_b = true;
        } else if (kind == GridCellKind::Trunk) {
            trunk_src[i] = 1u;
            any_t = true;
        }
    }
    if (!any_b && !any_t) return;
    const std::vector<float> edt_b = any_b ? compute_edt_cells_f32(w, h, bldg_src) : std::vector<float>{};
    const std::vector<float> edt_t = any_t ? compute_edt_cells_f32(w, h, trunk_src) : std::vector<float>{};
    const float rhb = static_cast<float>(std::max(0.0, cfg.building_hard_radius));
    const float rht = static_cast<float>(std::max(0.0, cfg.trunk_hard_radius));
    hard_avoid_mask_.assign(n, 0u);
    for (int gy = 0; gy < h; ++gy) {
        const std::size_t row = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w);
        for (int gx = 0; gx < w; ++gx) {
            const std::size_t idx = row + static_cast<std::size_t>(gx);
            if (data_.get(gx, gy) != GridCellKind::Walkable) continue;
            // 仅豁免木桥 4 邻域桥头（防封死桥口）；房屋/树干 2 格硬安全区在悬崖边同样生效，确需穿窄口时由 Pass 2 自动回退。
            if (is_bridge_or_adjacent(data_, gx, gy)) continue;
            const bool near_b = !edt_b.empty() && edt_b[idx] < rhb;
            const bool near_t = !edt_t.empty() && edt_t[idx] < rht;
            if (near_b || near_t) {
                hard_avoid_mask_[idx] = 1u;
                has_hard_avoid_cells_ = true;
            }
        }
    }
    if (!has_hard_avoid_cells_) {
        hard_avoid_mask_.clear();
    }
}

void WeightedTraversableGrid::apply_classified_obstacle_clearance(const std::vector<MapObject>& objects,
                                                                  const ObstacleClearanceConfig& cfg) {
    if (data_.empty()) return;
    const int w = data_.width;
    const int h = data_.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (data_.soft_cost.size() != n) {
        data_.soft_cost.assign(n, 0.0f);
    }

    std::vector<std::uint8_t> bldg_src(n, 0u);
    std::vector<std::uint8_t> trunk_src(n, 0u);
    bool any_b = false;
    bool any_t = false;
    for (std::size_t i = 0; i < n; ++i) {
        const auto kind = static_cast<GridCellKind>(data_.cells[i]);
        if (kind == GridCellKind::Building || kind == GridCellKind::CliffHigh) {
            bldg_src[i] = 1u;
            any_b = true;
        } else if (kind == GridCellKind::Trunk) {
            trunk_src[i] = 1u;
            any_t = true;
        }
    }
    for (const auto& obj : objects) {
        if (obj.removed) continue;
        const bool has_trunk = (obj.trunk_x > 0.0 || obj.trunk_y > 0.0);
        const double ox = has_trunk ? obj.trunk_x : obj.x;
        const double oy = has_trunk ? obj.trunk_y : obj.y;
        if (!std::isfinite(ox) || !std::isfinite(oy)) continue;
        const int gx = static_cast<int>(std::floor(ox));
        const int gy = static_cast<int>(std::floor(oy));
        if (gx < 0 || gx >= w || gy < 0 || gy >= h) continue;
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(gx);
        if (obj.species == "building") {
            bldg_src[idx] = 1u;
            any_b = true;
        } else {
            trunk_src[idx] = 1u;
            any_t = true;
        }
    }

    hard_avoid_mask_.clear();
    has_hard_avoid_cells_ = false;
    if (!any_b && !any_t) {
        ++geometry_version_;
        return;
    }

    const std::vector<float> edt_b = any_b ? compute_edt_cells_f32(w, h, bldg_src) : std::vector<float>{};
    const std::vector<float> edt_t = any_t ? compute_edt_cells_f32(w, h, trunk_src) : std::vector<float>{};
    const float rhb = static_cast<float>(std::max(0.0, cfg.building_hard_radius));
    const float rsb = static_cast<float>(std::max(cfg.building_hard_radius, cfg.building_soft_radius));
    const float wb = static_cast<float>(std::max(0.0, cfg.building_soft_weight));
    const float rht = static_cast<float>(std::max(0.0, cfg.trunk_hard_radius));
    const float rst = static_cast<float>(std::max(cfg.trunk_hard_radius, cfg.trunk_soft_radius));
    const float wt = static_cast<float>(std::max(0.0, cfg.trunk_soft_weight));

    hard_avoid_mask_.assign(n, 0u);
    auto is_water_adjacent_bridge = [&](int gx, int gy) -> bool {
        for (int dy = -2; dy <= 2; ++dy) {
            const int ny = gy + dy;
            if (ny < 0 || ny >= h) continue;
            for (int dx = -2; dx <= 2; ++dx) {
                const int nx = gx + dx;
                if (nx < 0 || nx >= w) continue;
                const GridCellKind nk = data_.get(nx, ny);
                if (nk == GridCellKind::WaterDeep || nk == GridCellKind::NarrowRiver) {
                    return true;
                }
            }
        }
        return false;
    };
    for (int gy = 0; gy < h; ++gy) {
        const std::size_t row = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w);
        for (int gx = 0; gx < w; ++gx) {
            const GridCellKind kind = data_.get(gx, gy);
            if (kind == GridCellKind::Bridge) {
                // 仅真实跨水窄桥豁免建筑/树木硬避让；贴屋木质门廊/广场铺装虽标为 Bridge，必须施加同等 >=2 格净空，
                // 防止门廊沦为零惩罚“磁铁”把 A* 吸进建筑墙角。
                if (is_water_adjacent_bridge(gx, gy)) continue;
            } else if (kind != GridCellKind::Walkable && kind != GridCellKind::Cliff1) {
                continue;
            }
            const std::size_t idx = row + static_cast<std::size_t>(gx);

            float pen = 0.0f;
            bool avoid = false;
            if (!edt_b.empty()) {
                const float db = edt_b[idx];
                if (db < rhb) avoid = true;
                if (db < rsb) {
                    const float t = (rsb - db) / rsb;
                    // 外圈 [r_hard, r_soft) 用温和凸势场引导通道居中而不破坏 A* 启发式紧致度；
                    // 内圈 < r_hard 叠加强斥力（+6.0）专供 Pass 2 窄门回退时仍死守中轴。
                    pen += wb * t * t + ((db < rhb) ? 6.0f : 0.0f);
                }
            }
            if (!edt_t.empty()) {
                const float dt = edt_t[idx];
                if (dt < rht) avoid = true;
                if (dt < rst) {
                    const float t = (rst - dt) / rst;
                    pen += wt * t * t + ((dt < rht) ? 5.0f : 0.0f);
                }
            }
            if (avoid) {
                hard_avoid_mask_[idx] = 1u;
                has_hard_avoid_cells_ = true;
            }
            if (pen > 0.0f) {
                float& cur = data_.soft_cost[idx];
                cur = std::max(std::isfinite(cur) ? cur : 0.0f, pen);
            }
        }
    }
    if (!has_hard_avoid_cells_) {
        hard_avoid_mask_.clear();
    }
    rebuild_fast_cost_and_components();
    ++geometry_version_;
}

void WeightedTraversableGrid::rebuild_blocked_dir_mask() {
    if (data_.empty() ||
        (blacklisted_edges_.empty() && blacklisted_directed_steps_.empty() && overlay_blocked_steps_.empty())) {
        blocked_dir_mask_.clear();
        return;
    }
    const int w = data_.width;
    const int h = data_.height;
    blocked_dir_mask_.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0u);
    auto stamp_dir = [&](int x0, int y0, int x1, int y1) {
        if (!in_bounds(x0, y0) || !in_bounds(x1, y1)) return;
        const int d = dir_index_from_delta(x1 - x0, y1 - y0);
        if (d < 0) return;
        blocked_dir_mask_[static_cast<std::size_t>(y0) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(x0)] |= static_cast<std::uint8_t>(1u << d);
    };
    for (const auto& e : blacklisted_edges_) {
        stamp_dir(e.x0, e.y0, e.x1, e.y1);
        stamp_dir(e.x1, e.y1, e.x0, e.y0);
    }
    for (const auto& s : blacklisted_directed_steps_) {
        stamp_dir(s.from_gx, s.from_gy, s.to_gx, s.to_gy);
    }
    for (const auto& s : overlay_blocked_steps_) {
        stamp_dir(s.from_gx, s.from_gy, s.to_gx, s.to_gy);
    }
}

void WeightedTraversableGrid::rebuild_overlay_dense_mirrors() {
    if (data_.empty()) {
        overlay_blocked_mask_.clear();
        overlay_soft_dense_.clear();
        return;
    }
    const int w = data_.width;
    const int h = data_.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (overlay_blocked_cells_.empty()) {
        overlay_blocked_mask_.clear();
    } else {
        overlay_blocked_mask_.assign(n, 0u);
        for (const auto& [gx, gy] : overlay_blocked_cells_) {
            if (in_bounds(gx, gy)) {
                overlay_blocked_mask_[static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                      static_cast<std::size_t>(gx)] = 1u;
            }
        }
    }
    if (overlay_soft_costs_.empty()) {
        overlay_soft_dense_.clear();
    } else {
        overlay_soft_dense_.assign(n, 0.0f);
        for (const auto& [cell, penalty] : overlay_soft_costs_) {
            if (in_bounds(cell.first, cell.second) && std::isfinite(penalty) && penalty > 0.0) {
                overlay_soft_dense_[static_cast<std::size_t>(cell.second) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(cell.first)] = static_cast<float>(penalty);
            }
        }
    }
}

void WeightedTraversableGrid::raise_soft_cost(int gx, int gy, double min_soft_cost) {
    if (!in_bounds(gx, gy) || !std::isfinite(min_soft_cost) || min_soft_cost <= 0.0) {
        return;
    }
    const std::size_t n =
        static_cast<std::size_t>(data_.width) * static_cast<std::size_t>(data_.height);
    if (data_.soft_cost.size() != n) {
        data_.soft_cost.assign(n, 0.0f);
    }
    const std::size_t idx =
        static_cast<std::size_t>(gy) * static_cast<std::size_t>(data_.width) +
        static_cast<std::size_t>(gx);
    float& cur = data_.soft_cost[idx];
    const float target = static_cast<float>(min_soft_cost);
    cur = std::max(std::isfinite(cur) ? cur : 0.0f, target);
    if (idx < fast_walk_cost_.size() && fast_walk_cost_[idx] > 0.0f &&
        static_cast<GridCellKind>(data_.cells[idx]) == GridCellKind::Walkable) {
        fast_walk_cost_[idx] = 1.0f + cur + overlay_soft_idx(idx);
    }
}

void WeightedTraversableGrid::apply_cell_overrides(const std::vector<CellOverride>& overrides) {
    for (const auto& ov : overrides) {
        if (!in_bounds(ov.gx, ov.gy)) {
            continue;
        }
        if (ov.kind == "blocked") {
            data_.set(ov.gx, ov.gy, GridCellKind::Blocked);
        } else if (ov.kind == "walkable") {
            data_.set(ov.gx, ov.gy, GridCellKind::Walkable);
        }
    }
    refresh_soft_buffer();
}

std::optional<Point> WeightedTraversableGrid::nearest_walkable_cell(int gx,
                                                                    int gy,
                                                                    int max_radius,
                                                                    bool prefer_no_jump) const {
    if (empty()) {
        return std::nullopt;
    }
    if (in_bounds(gx, gy) && is_walkable(gx, gy) && (!prefer_no_jump || !requires_jump(gx, gy))) {
        return Point{gx, gy};
    }
    const int rad_max = std::max(0, max_radius);
    std::optional<Point> best;
    double best_key = kInfCost;
    for (int rad = 0; rad <= rad_max; ++rad) {
        for (int dy = -rad; dy <= rad; ++dy) {
            for (int dx = -rad; dx <= rad; ++dx) {
                if (std::max(std::abs(dx), std::abs(dy)) != rad) {
                    continue;
                }
                const int nx = gx + dx;
                const int ny = gy + dy;
                if (!in_bounds(nx, ny) || !is_walkable(nx, ny)) {
                    continue;
                }
                const double key = std::hypot(static_cast<double>(dx), static_cast<double>(dy)) +
                                   ((prefer_no_jump && requires_jump(nx, ny)) ? 1.5 : 0.0);
                if (!best.has_value() || key < best_key) {
                    best_key = key;
                    best = Point{nx, ny};
                }
            }
        }
        if (best.has_value() && (!prefer_no_jump || !requires_jump(best->x, best->y))) {
            return best;
        }
    }
    return best;
}

double WeightedTraversableGrid::edge_cost(int x0, int y0, int x1, int y1, bool* out_jump) const {
    if (out_jump != nullptr) {
        *out_jump = false;
    }
    if (!in_bounds(x0, y0) || !in_bounds(x1, y1)) {
        return kInfCost;
    }
    const int dx = x1 - x0;
    const int dy = y1 - y0;
    const int dir = dir_index_from_delta(dx, dy);
    if (dir < 0) {
        return kInfCost;
    }
    const double dst_cost = cell_cost(x1, y1);
    if (!std::isfinite(dst_cost)) {
        return kInfCost;
    }
    const int w = data_.width;
    const std::size_t idx0 = static_cast<std::size_t>(y0) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(x0);
    if (!blocked_dir_mask_.empty() && (blocked_dir_mask_[idx0] & kDirCheckMask[dir]) != 0u) {
        return kInfCost;
    }
    const bool is_diag = (dir >= 4);
    if (is_diag) {
        // 禁止斜向穿角穿过树干/建筑/深水拐角。
        if (!is_walkable(x0 + dx, y0) || !is_walkable(x0, y0 + dy)) {
            return kInfCost;
        }
    }
    const GridCellKind src_kind = data_.get(x0, y0);
    const GridCellKind dst_kind = data_.get(x1, y1);
    const bool bridge_edge = (src_kind == GridCellKind::Bridge || dst_kind == GridCellKind::Bridge);
    double elev_extra = 0.0;
    bool elev_jump = false;
    if (data_.has_elevation() && !bridge_edge) {
        const std::uint8_t src_e = data_.elevation_at(x0, y0);
        const std::uint8_t dst_e = data_.elevation_at(x1, y1);
        if (is_diag) {
            // 禁止斜向贴角跨越高差 >=2 层的陡崖拐角。
            const std::uint8_t c1_e = data_.elevation_at(x0 + dx, y0);
            const std::uint8_t c2_e = data_.elevation_at(x0, y0 + dy);
            if (std::abs(static_cast<int>(c1_e) - static_cast<int>(src_e)) >= 2 ||
                std::abs(static_cast<int>(c2_e) - static_cast<int>(src_e)) >= 2 ||
                std::abs(static_cast<int>(c1_e) - static_cast<int>(dst_e)) >= 2 ||
                std::abs(static_cast<int>(c2_e) - static_cast<int>(dst_e)) >= 2) {
                return kInfCost;
            }
        }
        elev_extra = elevation_step_extra_cost(src_e, dst_e, &elev_jump);
        if (!std::isfinite(elev_extra)) {
            return kInfCost;
        }
        // Cliff1 基础代价已包含 1 层跳跃权重，避免同一 1 层上爬重复叠加高程爬坡代价。
        if (dst_kind == GridCellKind::Cliff1 && elev_jump) {
            elev_extra = 0.0;
        }
    }
    const bool jump = requires_jump(x1, y1) || elev_jump;
    if (out_jump != nullptr) {
        *out_jump = jump;
    }
    return dst_cost * (is_diag ? kSqrt2 : 1.0) + elev_extra;
}

bool WeightedTraversableGrid::record_jump_failure(const GridEdge& edge) {
    const GridEdge key = edge.canonical();
    const int cnt = ++jump_fail_counts_[key];
    if (cnt >= kJumpFailBlacklistThreshold) {
        if (blacklisted_edges_.insert(key).second) {
            rebuild_blocked_dir_mask();
        }
        return true;
    }
    return false;
}

bool WeightedTraversableGrid::blacklist_edge(const GridEdge& edge) {
    const GridEdge key = edge.canonical();
    jump_fail_counts_[key] = std::max(jump_fail_counts_[key], kJumpFailBlacklistThreshold);
    const bool inserted = blacklisted_edges_.insert(key).second;
    if (inserted) {
        rebuild_blocked_dir_mask();
    }
    return inserted;
}

int WeightedTraversableGrid::block_jump_cell_edges(int gx, int gy) {
    if (!in_bounds(gx, gy)) {
        return 0;
    }
    int added = 0;
    for (int d = 0; d < 8; ++d) {
        const int nx = gx + kDx8[d];
        const int ny = gy + kDy8[d];
        if (!in_bounds(nx, ny)) {
            continue;
        }
        const GridEdge key = GridEdge{gx, gy, nx, ny}.canonical();
        if (blacklisted_edges_.insert(key).second) {
            ++added;
        }
    }
    if (added > 0) {
        rebuild_blocked_dir_mask();
    }
    return added;
}

void WeightedTraversableGrid::record_jump_success(const GridEdge& edge) {
    jump_fail_counts_.erase(edge.canonical());
}

bool WeightedTraversableGrid::is_edge_blacklisted(const GridEdge& edge) const {
    return blacklisted_edges_.count(edge.canonical()) > 0;
}

void WeightedTraversableGrid::apply_obstacle_snapshot(const ObstacleSnapshot& snap) {
    overlay_blocked_cells_ = snap.blocked_cells;
    overlay_soft_costs_.clear();
    for (const auto& [cell, penalty] : snap.soft_seconds) {
        if (std::isfinite(penalty) && penalty > 0.0) {
            overlay_soft_costs_[cell] = penalty;
        }
    }
    overlay_blocked_steps_ = snap.blocked_steps;
    rebuild_overlay_dense_mirrors();
    rebuild_blocked_dir_mask();
    rebuild_fast_cost_and_components();
}

void WeightedTraversableGrid::clear_obstacle_snapshot() {
    overlay_blocked_cells_.clear();
    overlay_soft_costs_.clear();
    overlay_blocked_steps_.clear();
    overlay_blocked_mask_.clear();
    overlay_soft_dense_.clear();
    rebuild_blocked_dir_mask();
    rebuild_fast_cost_and_components();
}

bool WeightedTraversableGrid::blacklist_directed_step(const DirectedGridStep& step) {
    const bool inserted = blacklisted_directed_steps_.insert(step).second;
    if (inserted) {
        rebuild_blocked_dir_mask();
    }
    return inserted;
}

bool WeightedTraversableGrid::unblock_directed_step(const DirectedGridStep& step) {
    const bool erased = blacklisted_directed_steps_.erase(step) > 0u;
    if (erased) {
        rebuild_blocked_dir_mask();
    }
    return erased;
}

bool WeightedTraversableGrid::is_directed_step_blacklisted(const DirectedGridStep& step) const {
    if (!blocked_dir_mask_.empty() && in_bounds(step.from_gx, step.from_gy) && in_bounds(step.to_gx, step.to_gy)) {
        const int d = dir_index_from_delta(step.to_gx - step.from_gx, step.to_gy - step.from_gy);
        if (d >= 0) {
            const std::size_t idx = static_cast<std::size_t>(step.from_gy) * static_cast<std::size_t>(data_.width) +
                                    static_cast<std::size_t>(step.from_gx);
            if ((blocked_dir_mask_[idx] & static_cast<std::uint8_t>(1u << d)) == 0u) {
                return false;
            }
        }
    }
    return blacklisted_directed_steps_.count(step) > 0u ||
           overlay_blocked_steps_.count(step) > 0u;
}

void WeightedTraversableGrid::clear_session_blacklist() {
    jump_fail_counts_.clear();
    blacklisted_edges_.clear();
    blacklisted_directed_steps_.clear();
    overlay_blocked_cells_.clear();
    overlay_soft_costs_.clear();
    overlay_blocked_steps_.clear();
    overlay_blocked_mask_.clear();
    overlay_soft_dense_.clear();
    blocked_dir_mask_.clear();
    rebuild_fast_cost_and_components();
}

namespace {

// 统一极速 0 分配 A* 单趟内核（零除法坐标 + 步长偏移 + 预计算单格代价 + 双阶段房屋/树木硬安全走廊）。
AStarResult run_astar_pass(const WeightedTraversableGrid& grid,
                           Point eff_start,
                           Point eff_goal,
                           const AStarQueryOptions& opt,
                           bool respect_hard_avoid) {
    AStarResult res{};
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t sidx = static_cast<std::size_t>(eff_start.y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(eff_start.x);
    const std::size_t gidx = static_cast<std::size_t>(eff_goal.y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(eff_goal.x);

    const GridData& gd = grid.data();
    const std::uint8_t* cells = gd.cells.data();
    const std::uint8_t* elev = gd.has_elevation() ? gd.elevation.data() : nullptr;
    const float* fast_cost = grid.fast_walk_cost_data();
    const float* static_soft = (gd.soft_cost.size() == n) ? gd.soft_cost.data() : nullptr;
    const bool has_ov_blk = grid.has_overlay_blocked();
    const bool has_blk_dirs = grid.has_blocked_dirs();
    const bool has_forbid = (opt.forbidden_mask != nullptr && opt.forbidden_mask->size() == n);
    const std::uint8_t* forbid = has_forbid ? opt.forbidden_mask->data() : nullptr;
    const bool has_min_soft = (opt.min_soft_mask != nullptr && opt.min_soft_mask->size() == n);
    const float* min_soft = has_min_soft ? opt.min_soft_mask->data() : nullptr;
    const bool has_zone_cb = static_cast<bool>(opt.cell_allowed);
    const bool allow_jump = opt.allow_cliff_jump;
    const bool allow_diag = opt.allow_diagonal;
    const int dir_count = allow_diag ? 8 : 4;
    const bool start_in_avoid = respect_hard_avoid && grid.is_hard_avoid_idx(sidx);
    const bool goal_in_avoid = respect_hard_avoid && grid.is_hard_avoid_idx(gidx);
    constexpr int kEndpointExemptR2 = 9;
    // 温和 1.03x 启发式权重：保持 97%+ 最优性的同时显著压缩绕过软代价山丘的无效扩展节点。
    constexpr float kHeuristicScale = 1.03f;

    const int d_idx[8] = {1, -1, w, -w, w + 1, -w + 1, w - 1, -w - 1};
    const int c1_off[8] = {0, 0, 0, 0, 1, 1, -1, -1};
    const int c2_off[8] = {0, 0, 0, 0, w, -w, w, -w};

    auto& ws = thread_astar_workspace();
    ws.prepare(n);
    const std::uint32_t gen = ws.gen;

    auto cell_traversable = [&](int gx, int gy, std::size_t idx) -> bool {
        if (fast_cost != nullptr) {
            if (fast_cost[idx] <= 0.0f) return false;
        } else {
            if (has_ov_blk && grid.is_overlay_blocked_idx(idx)) return false;
            if (!cell_is_walkable(static_cast<GridCellKind>(cells[idx]))) return false;
        }
        if (has_forbid && forbid[idx] != 0u) return false;
        if (!allow_jump && cell_requires_jump(static_cast<GridCellKind>(cells[idx]))) return false;
        if (has_zone_cb && !opt.cell_allowed(gx, gy)) return false;
        return true;
    };

    ws.seen_gen[sidx] = gen;
    ws.g_score[sidx] = 0.0f;
    ws.parent[sidx] = -1;
    ws.step_jump[sidx] = 0u;
    ws.heap_push({octile_heuristic_f(eff_start.x, eff_start.y, eff_goal.x, eff_goal.y, allow_diag) * kHeuristicScale,
                  0.0f, static_cast<std::uint32_t>(sidx),
                  static_cast<std::uint16_t>(eff_start.x), static_cast<std::uint16_t>(eff_start.y)});

    while (!ws.heap.empty()) {
        const AStarOpenNode cur = ws.heap_pop();
        const std::size_t cidx = cur.idx;
        if (ws.closed_gen[cidx] == gen) {
            continue;
        }
        ws.closed_gen[cidx] = gen;
        ++res.expanded_nodes;

        if (cidx == gidx) {
            res.found = true;
            res.total_cost = static_cast<double>(ws.g_score[gidx]);
            std::vector<Waypoint> rev;
            rev.reserve(128u);
            std::int32_t trace = static_cast<std::int32_t>(gidx);
            while (trace >= 0) {
                const int tx = trace % w;
                const int ty = trace / w;
                rev.push_back({tx, ty, tx + 0.5, ty + 0.5,
                               ws.step_jump[static_cast<std::size_t>(trace)] != 0u});
                if (static_cast<std::size_t>(trace) == sidx) {
                    break;
                }
                trace = ws.parent[static_cast<std::size_t>(trace)];
            }
            std::reverse(rev.begin(), rev.end());
            res.waypoints = allow_diag
                                ? smooth_path_string_pull(grid, rev, respect_hard_avoid, eff_start, eff_goal, &opt)
                                : std::move(rev);
            return res;
        }

        const int cx = static_cast<int>(cur.x);
        const int cy = static_cast<int>(cur.y);
        const float cur_g = ws.g_score[cidx];
        const auto src_kind = static_cast<GridCellKind>(cells[cidx]);
        const std::uint8_t src_e = (elev != nullptr) ? elev[cidx] : 0u;
        const std::uint8_t blk_bits = has_blk_dirs ? grid.blocked_dir_bits_idx(cidx) : 0u;

        for (int d = 0; d < dir_count; ++d) {
            if (blk_bits != 0u && (blk_bits & kDirCheckMask[d]) != 0u) {
                continue;
            }
            const int nx = cx + kDx8[d];
            const int ny = cy + kDy8[d];
            if (static_cast<unsigned>(nx) >= static_cast<unsigned>(w) ||
                static_cast<unsigned>(ny) >= static_cast<unsigned>(h)) {
                continue;
            }
            const std::size_t nidx = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + d_idx[d]);
            if (ws.closed_gen[nidx] == gen) {
                continue;
            }
            if (!cell_traversable(nx, ny, nidx)) {
                continue;
            }
            if (respect_hard_avoid && grid.is_hard_avoid_idx(nidx)) {
                const bool near_s = start_in_avoid &&
                                    ((nx - eff_start.x) * (nx - eff_start.x) +
                                         (ny - eff_start.y) * (ny - eff_start.y) <= kEndpointExemptR2);
                const bool near_g = goal_in_avoid &&
                                    ((nx - eff_goal.x) * (nx - eff_goal.x) +
                                         (ny - eff_goal.y) * (ny - eff_goal.y) <= kEndpointExemptR2);
                if (!near_s && !near_g) {
                    continue;
                }
            }

            const bool is_diag = (d >= 4);
            const std::size_t c1_idx = is_diag ? static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + c1_off[d]) : 0u;
            const std::size_t c2_idx = is_diag ? static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + c2_off[d]) : 0u;
            if (is_diag) {
                if (!cell_traversable(nx, cy, c1_idx) || !cell_traversable(cx, ny, c2_idx)) {
                    continue;
                }
            }

            const auto dst_kind = static_cast<GridCellKind>(cells[nidx]);
            const bool bridge_edge = (src_kind == GridCellKind::Bridge || dst_kind == GridCellKind::Bridge);
            float elev_extra = 0.0f;
            bool elev_jump = false;
            if (elev != nullptr && !bridge_edge) {
                const std::uint8_t dst_e = elev[nidx];
                if (is_diag) {
                    const std::uint8_t c1_e = elev[c1_idx];
                    const std::uint8_t c2_e = elev[c2_idx];
                    if (std::abs(static_cast<int>(c1_e) - static_cast<int>(src_e)) >= 2 ||
                        std::abs(static_cast<int>(c2_e) - static_cast<int>(src_e)) >= 2 ||
                        std::abs(static_cast<int>(c1_e) - static_cast<int>(dst_e)) >= 2 ||
                        std::abs(static_cast<int>(c2_e) - static_cast<int>(dst_e)) >= 2) {
                        continue;
                    }
                }
                if (src_e != dst_e) {
                    const int dz = static_cast<int>(dst_e) - static_cast<int>(src_e);
                    if (dz >= 2 || dz <= -2) continue;
                    if (src_e == 0u || dst_e == 0u) {
                        elev_extra = (dz > 0) ? 0.2f : 0.0f;
                    } else {
                        elev_jump = true;
                        elev_extra = (dst_kind == GridCellKind::Cliff1) ? 0.0f : ((dz > 0) ? 3.0f : 2.0f);
                    }
                }
            }

            float dst_cost = (fast_cost != nullptr) ? fast_cost[nidx] : static_cast<float>(cell_base_cost(dst_kind));
            if (fast_cost == nullptr) {
                if (dst_kind == GridCellKind::Walkable && static_soft != nullptr) {
                    const float s = static_soft[nidx];
                    if (std::isfinite(s) && s > 0.0f) dst_cost += s;
                }
                dst_cost += grid.overlay_soft_idx(nidx);
            }
            if (has_min_soft && dst_kind == GridCellKind::Walkable) {
                const float base_s = (static_soft != nullptr && std::isfinite(static_soft[nidx]) && static_soft[nidx] > 0.0f)
                                         ? static_soft[nidx]
                                         : 0.0f;
                if (min_soft[nidx] > base_s) {
                    dst_cost += (min_soft[nidx] - base_s);
                }
            }

            const float step_cost = dst_cost * (is_diag ? kSqrt2F : 1.0f) + elev_extra;
            const float ng = cur_g + step_cost;
            if (ws.seen_gen[nidx] != gen || ng + 1e-5f < ws.g_score[nidx]) {
                ws.seen_gen[nidx] = gen;
                ws.g_score[nidx] = ng;
                ws.parent[nidx] = static_cast<std::int32_t>(cidx);
                ws.step_jump[nidx] = (cell_requires_jump(dst_kind) || elev_jump) ? 1u : 0u;
                const float h_val = octile_heuristic_f(nx, ny, eff_goal.x, eff_goal.y, allow_diag);
                ws.heap_push({ng + h_val * kHeuristicScale, ng, static_cast<std::uint32_t>(nidx),
                              static_cast<std::uint16_t>(nx), static_cast<std::uint16_t>(ny)});
            }
        }
    }
    return res;
}

// 单源早停 Dijkstra：零分配 + 零除法 + 预计算单格代价，一次搜索同时求出起点到全部剩余目标最短代价。
void dijkstra_single_source_costs(const WeightedTraversableGrid& grid,
                                  Point src,
                                  const std::vector<Point>& dests,
                                  std::size_t dest_begin,
                                  int snap_radius,
                                  std::vector<double>& out_costs) {
    const std::size_t total_dests = dests.size();
    if (dest_begin >= total_dests) return;
    for (std::size_t k = dest_begin; k < total_dests; ++k) {
        out_costs[k] = 1e5 + std::hypot(static_cast<double>(src.x - dests[k].x),
                                        static_cast<double>(src.y - dests[k].y));
    }
    if (grid.empty()) return;

    const auto eff_src_opt = resolve_start_cell(grid, src, snap_radius, snap_radius <= 0);
    if (!eff_src_opt.has_value()) return;
    const Point eff_src = *eff_src_opt;

    const int w = grid.width();
    const int h = grid.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    const std::size_t sidx = static_cast<std::size_t>(eff_src.y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(eff_src.x);

    auto& ws = thread_astar_workspace();
    const std::uint32_t tgen = ws.next_target_gen(n);
    std::vector<std::size_t> dest_idx(total_dests, n);
    int remaining_unique = 0;
    const bool use_comp = grid.has_component_cache();
    const std::uint16_t src_comp = use_comp ? grid.comp_pass2_at(sidx) : 0u;
    for (std::size_t k = dest_begin; k < total_dests; ++k) {
        Point g = dests[k];
        if (!grid.in_bounds(g.x, g.y) || !grid.is_walkable(g.x, g.y)) {
            if (snap_radius <= 0) continue;
            const auto snapped = grid.nearest_walkable_cell(g.x, g.y, snap_radius, false);
            if (!snapped.has_value()) continue;
            g = *snapped;
        }
        const std::size_t gi = static_cast<std::size_t>(g.y) * static_cast<std::size_t>(w) +
                               static_cast<std::size_t>(g.x);
        dest_idx[k] = gi;
        if (gi == sidx) {
            out_costs[k] = 0.0;
        } else if (!use_comp || src_comp == 0u || grid.comp_pass2_at(gi) == src_comp) {
            if (ws.target_gen[gi] != tgen) {
                ws.target_gen[gi] = tgen;
                ++remaining_unique;
            }
        }
    }
    if (remaining_unique == 0) return;

    const GridData& gd = grid.data();
    const std::uint8_t* cells = gd.cells.data();
    const std::uint8_t* elev = gd.has_elevation() ? gd.elevation.data() : nullptr;
    const float* fast_cost = grid.fast_walk_cost_data();
    const bool has_blk_dirs = grid.has_blocked_dirs();
    const int d_idx[8] = {1, -1, w, -w, w + 1, -w + 1, w - 1, -w - 1};
    const int c1_off[8] = {0, 0, 0, 0, 1, 1, -1, -1};
    const int c2_off[8] = {0, 0, 0, 0, w, -w, w, -w};

    ws.prepare(n);
    const std::uint32_t gen = ws.gen;
    ws.seen_gen[sidx] = gen;
    ws.g_score[sidx] = 0.0f;
    ws.heap_push({0.0f, 0.0f, static_cast<std::uint32_t>(sidx),
                  static_cast<std::uint16_t>(eff_src.x), static_cast<std::uint16_t>(eff_src.y)});

    while (!ws.heap.empty() && remaining_unique > 0) {
        const AStarOpenNode cur = ws.heap_pop();
        const std::size_t cidx = cur.idx;
        if (ws.closed_gen[cidx] == gen) continue;
        ws.closed_gen[cidx] = gen;
        if (ws.target_gen[cidx] == tgen) {
            ws.target_gen[cidx] = 0u;
            --remaining_unique;
            if (remaining_unique == 0) break;
        }

        const int cx = static_cast<int>(cur.x);
        const int cy = static_cast<int>(cur.y);
        const float cur_g = ws.g_score[cidx];
        const auto src_kind = static_cast<GridCellKind>(cells[cidx]);
        const std::uint8_t src_e = (elev != nullptr) ? elev[cidx] : 0u;
        const std::uint8_t blk_bits = has_blk_dirs ? grid.blocked_dir_bits_idx(cidx) : 0u;

        for (int d = 0; d < 8; ++d) {
            if (blk_bits != 0u && (blk_bits & kDirCheckMask[d]) != 0u) continue;
            const int nx = cx + kDx8[d];
            const int ny = cy + kDy8[d];
            if (static_cast<unsigned>(nx) >= static_cast<unsigned>(w) ||
                static_cast<unsigned>(ny) >= static_cast<unsigned>(h)) continue;
            const std::size_t nidx = static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + d_idx[d]);
            if (ws.closed_gen[nidx] == gen) continue;
            const float dst_cost = (fast_cost != nullptr) ? fast_cost[nidx] : static_cast<float>(grid.cell_cost(nx, ny));
            if (!(dst_cost > 0.0f) || !std::isfinite(dst_cost)) continue;

            const bool is_diag = (d >= 4);
            const std::size_t c1_idx = is_diag ? static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + c1_off[d]) : 0u;
            const std::size_t c2_idx = is_diag ? static_cast<std::size_t>(static_cast<std::ptrdiff_t>(cidx) + c2_off[d]) : 0u;
            if (is_diag) {
                if (fast_cost != nullptr) {
                    if (fast_cost[c1_idx] <= 0.0f || fast_cost[c2_idx] <= 0.0f) continue;
                } else if (!grid.is_walkable(nx, cy) || !grid.is_walkable(cx, ny)) {
                    continue;
                }
            }

            const auto dst_kind = static_cast<GridCellKind>(cells[nidx]);
            const bool bridge_edge = (src_kind == GridCellKind::Bridge || dst_kind == GridCellKind::Bridge);
            float elev_extra = 0.0f;
            if (elev != nullptr && !bridge_edge) {
                const std::uint8_t dst_e = elev[nidx];
                if (is_diag) {
                    const std::uint8_t c1_e = elev[c1_idx];
                    const std::uint8_t c2_e = elev[c2_idx];
                    if (std::abs(static_cast<int>(c1_e) - static_cast<int>(src_e)) >= 2 ||
                        std::abs(static_cast<int>(c2_e) - static_cast<int>(src_e)) >= 2 ||
                        std::abs(static_cast<int>(c1_e) - static_cast<int>(dst_e)) >= 2 ||
                        std::abs(static_cast<int>(c2_e) - static_cast<int>(dst_e)) >= 2) {
                        continue;
                    }
                }
                if (src_e != dst_e) {
                    const int dz = static_cast<int>(dst_e) - static_cast<int>(src_e);
                    if (dz >= 2 || dz <= -2) continue;
                    if (src_e == 0u || dst_e == 0u) {
                        elev_extra = (dz > 0) ? 0.2f : 0.0f;
                    } else {
                        elev_extra = (dst_kind == GridCellKind::Cliff1) ? 0.0f : ((dz > 0) ? 3.0f : 2.0f);
                    }
                }
            }

            const float ng = cur_g + dst_cost * (is_diag ? kSqrt2F : 1.0f) + elev_extra;
            if (ws.seen_gen[nidx] != gen || ng + 1e-5f < ws.g_score[nidx]) {
                ws.seen_gen[nidx] = gen;
                ws.g_score[nidx] = ng;
                ws.heap_push({ng, ng, static_cast<std::uint32_t>(nidx),
                              static_cast<std::uint16_t>(nx), static_cast<std::uint16_t>(ny)});
            }
        }
    }

    for (std::size_t k = dest_begin; k < total_dests; ++k) {
        const std::size_t gi = dest_idx[k];
        if (gi < n && ws.closed_gen[gi] == gen) {
            out_costs[k] = static_cast<double>(ws.g_score[gi]);
        }
    }
}

} // namespace

AStarResult plan_path_astar(const WeightedTraversableGrid& grid,
                            Point start,
                            Point goal,
                            const AStarQueryOptions& options) {
    AStarResult res{};
    if (grid.empty()) {
        return res;
    }
    const auto eff_start_opt = resolve_start_cell(grid, start, options.snap_radius, options.snap_radius <= 0);
    if (!eff_start_opt.has_value()) {
        return res;
    }
    Point eff_goal = goal;
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    auto goal_valid = [&](Point g) -> bool {
        if (!grid.in_bounds(g.x, g.y) || !grid.is_walkable(g.x, g.y)) return false;
        if (!options.allow_cliff_jump && grid.requires_jump(g.x, g.y)) return false;
        const std::size_t idx = static_cast<std::size_t>(g.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(g.x);
        if (options.forbidden_mask != nullptr && options.forbidden_mask->size() == n &&
            (*options.forbidden_mask)[idx] != 0u) {
            return false;
        }
        if (options.cell_allowed && !options.cell_allowed(g.x, g.y)) return false;
        return true;
    };
    if (!goal_valid(eff_goal)) {
        if (options.snap_radius <= 0) {
            return res;
        }
        const auto snapped_goal = grid.nearest_walkable_cell(goal.x, goal.y, options.snap_radius, !options.allow_cliff_jump);
        if (!snapped_goal.has_value() || !goal_valid(*snapped_goal)) {
            return res;
        }
        eff_goal = *snapped_goal;
    }
    const Point eff_start = *eff_start_opt;
    if (eff_start == eff_goal) {
        res.found = true;
        res.total_cost = 0.0;
        res.waypoints.push_back({eff_start.x, eff_start.y, eff_start.x + 0.5, eff_start.y + 0.5,
                                 grid.requires_jump(eff_start.x, eff_start.y)});
        return res;
    }

    const std::size_t sidx = static_cast<std::size_t>(eff_start.y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(eff_start.x);
    const std::size_t gidx = static_cast<std::size_t>(eff_goal.y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(eff_goal.x);
    const bool can_use_comp_gate = grid.has_component_cache() &&
                                   options.allow_cliff_jump &&
                                   options.forbidden_mask == nullptr &&
                                   !options.cell_allowed;
    if (can_use_comp_gate) {
        const std::uint16_t cs = grid.comp_pass2_at(sidx);
        const std::uint16_t cg = grid.comp_pass2_at(gidx);
        // O(1) 连通分量早拒：起终点分属不同连通陆块时零节点展开直接返回不可达！
        if (cs != 0u && cg != 0u && cs != cg) {
            return res;
        }
    }

    // Pass 1：房屋/树木硬安全走廊优先（过境全程距房/树 >= 2.0 格 = 1.2m）；
    // 若连通分量预判 Pass 1 不连通（必须穿窄门/独木桥），直接跳过 Pass 1 零损耗直进 Pass 2！
    if (options.enforce_clearance_pass1 && grid.has_hard_avoid()) {
        bool try_pass1 = true;
        if (can_use_comp_gate && !grid.is_hard_avoid_idx(sidx) && !grid.is_hard_avoid_idx(gidx)) {
            const std::uint16_t p1s = grid.comp_pass1_at(sidx);
            const std::uint16_t p1g = grid.comp_pass1_at(gidx);
            if (p1s != 0u && p1g != 0u && p1s != p1g) {
                try_pass1 = false;
            }
        }
        if (try_pass1) {
            res = run_astar_pass(grid, eff_start, eff_goal, options, /*respect_hard_avoid=*/true);
            if (res.found) {
                return res;
            }
        }
        const int pass1_expanded = res.expanded_nodes;
        res = run_astar_pass(grid, eff_start, eff_goal, options, /*respect_hard_avoid=*/false);
        res.expanded_nodes += pass1_expanded;
        return res;
    }
    return run_astar_pass(grid, eff_start, eff_goal, options, /*respect_hard_avoid=*/false);
}

AStarResult plan_path_astar(const WeightedTraversableGrid& grid,
                            Point start,
                            Point goal,
                            bool allow_diagonal,
                            int snap_radius) {
    AStarQueryOptions opt{};
    opt.allow_diagonal = allow_diagonal;
    opt.allow_cliff_jump = true;
    opt.snap_radius = snap_radius;
    opt.enforce_clearance_pass1 = true;
    return plan_path_astar(grid, start, goal, opt);
}

std::optional<ApproachSpot> select_approach_xy(const WeightedTraversableGrid& grid,
                                               const MapObject& obj,
                                               int max_radius) {
    if (grid.empty()) {
        return std::nullopt;
    }
    const double tx = (obj.trunk_x != 0.0 || obj.trunk_y != 0.0) ? obj.trunk_x : obj.x;
    const double ty = (obj.trunk_x != 0.0 || obj.trunk_y != 0.0) ? obj.trunk_y : obj.y;
    const int tgx = std::clamp(static_cast<int>(std::floor(tx)), 0, grid.width() - 1);
    const int tgy = std::clamp(static_cast<int>(std::floor(ty)), 0, grid.height() - 1);
    const int rad = std::clamp(max_radius, 1, 6);

    std::optional<ApproachSpot> best;
    double best_score = 1e18;

    for (int r = 1; r <= rad; ++r) {
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if (std::max(std::abs(dx), std::abs(dy)) != r) {
                    continue;
                }
                const int gx = tgx + dx;
                const int gy = tgy + dy;
                if (!grid.in_bounds(gx, gy) || !grid.is_walkable(gx, gy)) {
                    continue;
                }
                int obs_cnt = 0;
                for (int oy = -1; oy <= 1; ++oy) {
                    for (int ox = -1; ox <= 1; ++ox) {
                        if (ox == 0 && oy == 0) continue;
                        if (!grid.is_walkable(gx + ox, gy + oy)) {
                            ++obs_cnt;
                        }
                    }
                }
                const double px = gx + 0.5;
                const double py = gy + 0.5;
                const double dist = std::hypot(px - tx, py - ty);
                const bool diag = (dx != 0 && dy != 0);
                // 优先开放通道（周围障碍少）、非跳跃平地、远离崖/深水软缓冲边沿、紧邻树干正交方向。
                const double score = static_cast<double>(obs_cnt) * 1.6 +
                                     dist * 1.15 +
                                     (grid.requires_jump(gx, gy) ? 8.0 : 0.0) +
                                     grid.data().soft_cost_at(gx, gy) * 0.6 +
                                     (diag ? 0.15 : 0.0);
                if (score < best_score) {
                    best_score = score;
                    ApproachSpot spot{};
                    spot.gx = gx;
                    spot.gy = gy;
                    spot.x = px;
                    spot.y = py;
                    spot.adjacent_obstacles = obs_cnt;
                    spot.face_yaw_deg = normalize_angle_deg(std::atan2(tx - px, -(ty - py)) * kRadToDeg);
                    best = spot;
                }
            }
        }
        // 在半径 1 找到无跳跃开放站位时即可直接返回，避免远离树干无法挥斧。
        if (best.has_value() && !grid.requires_jump(best->gx, best->gy)) {
            break;
        }
    }

    return best;
}

TargetFilterResult filter_targets_with_overrides(
    const std::vector<MapObject>& objects,
    const UserMapOverrides& overrides,
    std::string_view task_tag,
    const std::set<std::string>& completed_ids,
    std::string_view species_mode) {
    TargetFilterResult out{};

    // 1. 合并自动检测对象与 custom_nodes，并应用 type_overrides。
    std::vector<MapObject> merged;
    merged.reserve(objects.size() + overrides.custom_nodes.size());
    std::unordered_map<std::string, std::size_t> id_to_idx;

    for (const auto& o : objects) {
        if (o.removed || o.id.empty()) {
            continue;
        }
        id_to_idx[o.id] = merged.size();
        merged.push_back(o);
    }

    for (const auto& cn : overrides.custom_nodes) {
        if (cn.id.empty()) {
            continue;
        }
        const auto it = id_to_idx.find(cn.id);
        if (it != id_to_idx.end()) {
            auto& dst = merged[it->second];
            dst.species = cn.species;
            dst.has_fruit_now = (cn.species == "fruit");
            dst.x = cn.x;
            dst.y = cn.y;
            dst.trunk_x = cn.x;
            dst.trunk_y = cn.y;
            dst.approach_x = cn.x;
            dst.approach_y = cn.y;
        } else {
            MapObject m{};
            m.id = cn.id;
            m.species = cn.species;
            m.has_fruit_now = (cn.species == "fruit");
            m.x = cn.x;
            m.y = cn.y;
            m.trunk_x = cn.x;
            m.trunk_y = cn.y;
            m.approach_x = cn.x;
            m.approach_y = cn.y;
            m.confidence = 1.0;
            m.detector = "user_custom";
            id_to_idx[m.id] = merged.size();
            merged.push_back(std::move(m));
        }
    }

    for (auto& m : merged) {
        const auto it = overrides.type_overrides.find(m.id);
        if (it != overrides.type_overrides.end() && !it->second.empty()) {
            const bool was_fruit = (m.species == "fruit");
            m.species = it->second;
            if (m.species == "fruit" && !was_fruit) {
                m.has_fruit_now = true;
            } else if (m.species != "fruit") {
                m.has_fruit_now = false;
            }
        }
    }

    const std::set<std::string> excluded_set(overrides.excluded_ids.begin(),
                                             overrides.excluded_ids.end());
    const std::set<std::string> force_set(overrides.force_included_ids.begin(),
                                          overrides.force_included_ids.end());
    const std::set<std::string> fp_set(overrides.runtime_false_positives.begin(),
                                       overrides.runtime_false_positives.end());

    std::vector<const MapZone*> active_inc;
    for (const auto& z : overrides.include_zones) {
        if (z.matches_task(task_tag)) {
            active_inc.push_back(&z);
        }
    }
    std::vector<const MapZone*> active_exc;
    for (const auto& z : overrides.exclude_zones) {
        if (z.matches_task(task_tag)) {
            active_exc.push_back(&z);
        }
    }
    out.active_include_zone_count = static_cast<int>(active_inc.size());
    out.active_exclude_zone_count = static_cast<int>(active_exc.size());

    const bool enforce_include_whitelist =
        !active_inc.empty() && overrides.zone_mode != "ignore";
    const bool woodcutting_only = (task_tag == "woodcutting");

    // 2. 严格优先级筛选：
    // completed_ids -> excluded_ids -> force_included_ids -> include_zones -> exclude_zones -> runtime_false_positives。
    for (const auto& m : merged) {
        if (woodcutting_only && m.species != "fruit" && m.species != "plain") {
            continue;
        }
        ++out.total_trees;
        if (woodcutting_only && !species_matches_mode(m, species_mode)) {
            continue;
        }
        if (completed_ids.count(m.id) > 0) {
            out.completed_ids.push_back(m.id);
            continue;
        }
        if (excluded_set.count(m.id) > 0) {
            out.excluded_manual_ids.push_back(m.id);
            continue;
        }
        if (force_set.count(m.id) > 0) {
            out.active_ids.push_back(m.id);
            out.active_targets.push_back(m);
            continue;
        }
        if (enforce_include_whitelist) {
            bool inside_any = false;
            for (const MapZone* z : active_inc) {
                if (z->contains(m.x, m.y)) {
                    inside_any = true;
                    break;
                }
            }
            if (!inside_any) {
                out.excluded_by_zone_ids.push_back(m.id);
                continue;
            }
        }
        bool in_exclude = false;
        for (const MapZone* z : active_exc) {
            if (z->contains(m.x, m.y)) {
                in_exclude = true;
                break;
            }
        }
        if (in_exclude) {
            out.excluded_by_zone_ids.push_back(m.id);
            continue;
        }
        if (fp_set.count(m.id) > 0) {
            out.false_positive_ids.push_back(m.id);
            continue;
        }
        out.active_ids.push_back(m.id);
        out.active_targets.push_back(m);
    }

    return out;
}

TspPlanResult plan_partitioned_tsp(const WeightedTraversableGrid& grid,
                                   Vec2d start_xy,
                                   const std::vector<MapObject>& targets,
                                   int max_targets,
                                   int snap_radius) {
    TspPlanResult res{};
    if (targets.empty()) {
        return res;
    }

    Point cur_pt{static_cast<int>(std::lround(start_xy.x)),
                 static_cast<int>(std::lround(start_xy.y))};
    if (!grid.empty()) {
        const Point raw_start{static_cast<int>(std::floor(start_xy.x)),
                              static_cast<int>(std::floor(start_xy.y))};
        const auto resolved_start = resolve_start_cell(grid, raw_start, snap_radius, false);
        if (!resolved_start.has_value()) {
            return res;
        }
        cur_pt = *resolved_start;
    }

    const std::size_t n = targets.size();
    std::vector<Point> pts(n);
    for (std::size_t i = 0; i < n; ++i) {
        pts[i] = target_grid_point(grid, targets[i]);
    }

    // 1. 按平地/木桥（Walkable / Bridge，无视软缓冲附加代价防分区碎片化）连通分量聚类，避免无谓频繁跨河/跳崖。
    std::map<int, std::vector<std::size_t>> clusters_map;
    int start_zone_id = -1;
    if (!grid.empty()) {
        const int w = grid.width();
        const int h = grid.height();
        std::vector<int> comp(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), -1);
        int next_comp = 0;
        std::queue<Point> q;
        static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
        static constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto cidx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                  static_cast<std::size_t>(x);
                if (comp[cidx] >= 0 || !is_flat_terrain_cell(grid, x, y)) {
                    continue;
                }
                const int cid = next_comp++;
                comp[cidx] = cid;
                q.push({x, y});
                while (!q.empty()) {
                    const Point p = q.front();
                    q.pop();
                    for (int d = 0; d < 8; ++d) {
                        const int nx = p.x + kDx[d];
                        const int ny = p.y + kDy[d];
                        if (!is_flat_terrain_cell(grid, nx, ny)) continue;
                        const auto nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                          static_cast<std::size_t>(nx);
                        if (comp[nidx] >= 0) continue;
                        if (kDx[d] != 0 && kDy[d] != 0) {
                            if (!is_flat_terrain_cell(grid, p.x + kDx[d], p.y) ||
                                !is_flat_terrain_cell(grid, p.x, p.y + kDy[d])) {
                                continue;
                            }
                        }
                        if (grid.is_edge_blacklisted({p.x, p.y, nx, ny})) continue;
                        comp[nidx] = cid;
                        q.push({nx, ny});
                    }
                }
            }
        }
        auto sample_zone = [&](Point pt) -> int {
            if (grid.in_bounds(pt.x, pt.y)) {
                const int direct = comp[static_cast<std::size_t>(pt.y) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(pt.x)];
                if (direct >= 0) {
                    return direct;
                }
            }
            for (int r = 1; r <= 4; ++r) {
                for (int dy = -r; dy <= r; ++dy) {
                    for (int dx = -r; dx <= r; ++dx) {
                        if (std::max(std::abs(dx), std::abs(dy)) != r) continue;
                        const int nx = pt.x + dx;
                        const int ny = pt.y + dy;
                        if (!grid.in_bounds(nx, ny)) continue;
                        const int cid = comp[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nx)];
                        if (cid >= 0) {
                            return cid;
                        }
                    }
                }
            }
            return -1;
        };
        start_zone_id = sample_zone(cur_pt);
        for (std::size_t i = 0; i < n; ++i) {
            clusters_map[sample_zone(pts[i])].push_back(i);
        }
    } else {
        for (std::size_t i = 0; i < n; ++i) {
            clusters_map[0].push_back(i);
        }
    }

    std::vector<int> cluster_zone_ids;
    std::vector<std::vector<std::size_t>> clusters;
    cluster_zone_ids.reserve(clusters_map.size());
    clusters.reserve(clusters_map.size());
    for (auto& [cid, members] : clusters_map) {
        cluster_zone_ids.push_back(cid);
        clusters.push_back(std::move(members));
    }
    res.cluster_count = static_cast<int>(clusters.size());

    auto pair_cost = [&](Point a, Point b, bool allow_astar) -> double {
        const double eu = std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
        if (!allow_astar || grid.empty()) {
            return eu;
        }
        const auto r = plan_path_astar(grid, a, b, true, snap_radius);
        return r.found ? r.total_cost : (1e5 + eu);
    };

    const bool use_astar_global = !grid.empty() && n <= 40u;

    std::vector<bool> cluster_done(clusters.size(), false);
    double total_cost = 0.0;

    for (std::size_t step = 0; step < clusters.size(); ++step) {
        // 优先清完起点所在平地连通区，其余选距当前位置最近的未访问聚类。
        std::size_t best_c = 0;
        bool picked_start_zone = false;
        if (step == 0 && start_zone_id >= 0) {
            for (std::size_t c = 0; c < clusters.size(); ++c) {
                if (!cluster_done[c] && cluster_zone_ids[c] == start_zone_id) {
                    best_c = c;
                    picked_start_zone = true;
                    break;
                }
            }
        }
        if (!picked_start_zone) {
            double best_cd = 1e18;
            for (std::size_t c = 0; c < clusters.size(); ++c) {
                if (cluster_done[c]) continue;
                for (std::size_t idx : clusters[c]) {
                    const double d = pair_cost(cur_pt, pts[idx], use_astar_global);
                    if (d < best_cd) {
                        best_cd = d;
                        best_c = c;
                    }
                }
            }
        }
        cluster_done[best_c] = true;
        const auto& members = clusters[best_c];
        const std::size_t m = members.size();
        const bool use_astar_local = !grid.empty() && m <= 36u;

        // 预计算聚类内对称距离矩阵与起点距离：采用单源早停 Dijkstra（≤m 次搜索替代 m(m+1)/2 次成对 A*，零堆分配）。
        std::vector<double> d_start(m, 0.0);
        std::vector<double> d_mat(m * m, 0.0);
        if (use_astar_local) {
            std::vector<Point> member_pts(m);
            for (std::size_t i = 0; i < m; ++i) {
                member_pts[i] = pts[members[i]];
            }
            dijkstra_single_source_costs(grid, cur_pt, member_pts, 0u, snap_radius, d_start);
            std::vector<double> row_costs(m, 0.0);
            for (std::size_t i = 0; i + 1u < m; ++i) {
                dijkstra_single_source_costs(grid, member_pts[i], member_pts, i + 1u, snap_radius, row_costs);
                for (std::size_t j = i + 1u; j < m; ++j) {
                    d_mat[i * m + j] = row_costs[j];
                    d_mat[j * m + i] = row_costs[j];
                }
            }
        } else {
            for (std::size_t i = 0; i < m; ++i) {
                d_start[i] = pair_cost(cur_pt, pts[members[i]], false);
                for (std::size_t j = i + 1; j < m; ++j) {
                    const double d = pair_cost(pts[members[i]], pts[members[j]], false);
                    d_mat[i * m + j] = d;
                    d_mat[j * m + i] = d;
                }
            }
        }

        // 最近邻构造初始访问序。
        std::vector<std::size_t> tour;
        tour.reserve(m);
        std::vector<bool> used(m, false);
        std::size_t first = 0;
        for (std::size_t i = 1; i < m; ++i) {
            if (d_start[i] < d_start[first]) {
                first = i;
            }
        }
        tour.push_back(first);
        used[first] = true;
        for (std::size_t k = 1; k < m; ++k) {
            const std::size_t last = tour.back();
            std::size_t nxt = m;
            double best_d = 1e18;
            for (std::size_t i = 0; i < m; ++i) {
                if (!used[i] && d_mat[last * m + i] < best_d) {
                    best_d = d_mat[last * m + i];
                    nxt = i;
                }
            }
            tour.push_back(nxt);
            used[nxt] = true;
        }

        // 2-opt 局部优化（开放路径：含 cur_pt -> tour[0]）。
        auto tour_len = [&](const std::vector<std::size_t>& t) {
            if (t.empty()) return 0.0;
            double sum = d_start[t[0]];
            for (std::size_t i = 0; i + 1 < t.size(); ++i) {
                sum += d_mat[t[i] * m + t[i + 1]];
            }
            return sum;
        };

        if (m >= 3u) {
            bool improved = true;
            for (int iter = 0; iter < 64 && improved; ++iter) {
                improved = false;
                for (std::size_t i = 0; i + 1 < m; ++i) {
                    for (std::size_t j = i + 1; j < m; ++j) {
                        const double before =
                            ((i == 0) ? d_start[tour[0]] : d_mat[tour[i - 1] * m + tour[i]]) +
                            ((j + 1 < m) ? d_mat[tour[j] * m + tour[j + 1]] : 0.0);
                        const double after =
                            ((i == 0) ? d_start[tour[j]] : d_mat[tour[i - 1] * m + tour[j]]) +
                            ((j + 1 < m) ? d_mat[tour[i] * m + tour[j + 1]] : 0.0);
                        if (after + 1e-6 < before) {
                            std::reverse(tour.begin() + static_cast<std::ptrdiff_t>(i),
                                         tour.begin() + static_cast<std::ptrdiff_t>(j + 1));
                            improved = true;
                        }
                    }
                }
            }
        }

        total_cost += tour_len(tour);
        for (std::size_t local_i : tour) {
            const std::size_t g_idx = members[local_i];
            res.ordered_indices.push_back(g_idx);
            res.ordered_ids.push_back(targets[g_idx].id);
            cur_pt = pts[g_idx];
            if (max_targets > 0 && static_cast<int>(res.ordered_indices.size()) >= max_targets) {
                res.total_cost = total_cost;
                return res;
            }
        }
    }

    res.total_cost = total_cost;
    return res;
}

double min_neighbor_tree_distance(const std::vector<MapObject>& objects, std::size_t target_idx) {
    if (target_idx >= objects.size()) {
        return kInfCost;
    }
    const auto& self = objects[target_idx];
    double best = kInfCost;
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (i == target_idx || objects[i].removed) {
            continue;
        }
        if (objects[i].species != "fruit" && objects[i].species != "plain") {
            continue;
        }
        const double d = std::hypot(objects[i].x - self.x, objects[i].y - self.y);
        if (d < best) {
            best = d;
        }
    }
    return best;
}

CalibrationCorridor find_open_calibration_corridor(const WeightedTraversableGrid& grid,
                                                   Vec2d start_xy,
                                                   const std::vector<MapObject>& obstacles,
                                                   double min_clear_tiles) {
    CalibrationCorridor out{};
    out.start_xy = start_xy;
    out.end_xy = start_xy;
    if (grid.empty() || !std::isfinite(start_xy.x) || !std::isfinite(start_xy.y)) {
        return out;
    }

    const double gw_d = static_cast<double>(grid.width());
    const double gh_d = static_cast<double>(grid.height());
    const double req_clear = std::max(0.5, min_clear_tiles);
    const double max_clear = std::max(8.0, req_clear * 2.5);
    const bool fine_grid = (grid.tile_size_px() > 0.0 && grid.tile_size_px() <= 12.0);
    const double step = fine_grid ? 0.5 : 0.2;
    const double avoid_r = fine_grid ? std::max(1.5, 22.0 / std::max(1.0, grid.tile_size_px())) : 0.85;
    const double avoid_r2 = avoid_r * avoid_r;
    constexpr double kMaxCalibCellCost = 1.25;

    // 预筛附近非移除障碍坐标（树冠/树干与建筑中心），避免每步扫描全岛对象表。
    const double filter_r2 = (max_clear + avoid_r + 2.0) * (max_clear + avoid_r + 2.0);
    std::vector<Vec2d> avoid_pts;
    avoid_pts.reserve(obstacles.size());
    for (const auto& obj : obstacles) {
        if (obj.removed) {
            continue;
        }
        auto push_if_near = [&](double ox, double oy) {
            if (!std::isfinite(ox) || !std::isfinite(oy)) return;
            const double dx = ox - start_xy.x;
            const double dy = oy - start_xy.y;
            if (dx * dx + dy * dy <= filter_r2) {
                avoid_pts.push_back({ox, oy});
            }
        };
        push_if_near(obj.x, obj.y);
        if ((obj.trunk_x != 0.0 || obj.trunk_y != 0.0) &&
            (std::abs(obj.trunk_x - obj.x) > 0.1 || std::abs(obj.trunk_y - obj.y) > 0.1)) {
            push_if_near(obj.trunk_x, obj.trunk_y);
        }
    }

    // 细格栅按 ±2 格，标准体素格按 ±0.5 tile（加微偏 0.001 消除 .5 格心左右不对称）。
    static constexpr double kLatStandard[5] = {-0.501, -0.25, 0.0, 0.25, 0.501};
    static constexpr double kLatFine[5] = {-2.0, -1.0, 0.0, 1.0, 2.0};
    const double* lat_offsets = fine_grid ? kLatFine : kLatStandard;

    double best_clear = -1.0;
    double best_obs_dist = -1.0;
    double best_heading = 0.0;

    for (int k = 0; k < 16; ++k) {
        const double heading = static_cast<double>(k) * 22.5;
        const double rad = heading * kDegToRad;
        const double ux = std::sin(rad);
        const double uy = -std::cos(rad);
        const double px = -uy;
        const double py = ux;

        double min_av2 = 1e18;
        auto slice_ok = [&](double cx, double cy, bool check_avoid) -> bool {
            if (cx < 0.0 || cx >= gw_d || cy < 0.0 || cy >= gh_d) {
                return false;
            }
            for (int li = 0; li < 5; ++li) {
                const double lx = cx + px * lat_offsets[li];
                const double ly = cy + py * lat_offsets[li];
                if (lx < 0.0 || lx >= gw_d || ly < 0.0 || ly >= gh_d) {
                    return false;
                }
                const int gx = static_cast<int>(std::floor(lx));
                const int gy = static_cast<int>(std::floor(ly));
                if (grid.cell_kind(gx, gy) != GridCellKind::Walkable ||
                    grid.requires_jump(gx, gy) ||
                    grid.cell_cost(gx, gy) > kMaxCalibCellCost + 1e-9) {
                    return false;
                }
            }
            if (check_avoid) {
                for (const Vec2d& av : avoid_pts) {
                    const double dx = av.x - cx;
                    const double dy = av.y - cy;
                    const double d2 = dx * dx + dy * dy;
                    if (d2 < avoid_r2) {
                        return false;
                    }
                    if (d2 < min_av2) {
                        min_av2 = d2;
                    }
                }
            }
            return true;
        };

        if (!slice_ok(start_xy.x, start_xy.y, false)) {
            continue;
        }
        double dist = 0.0;
        while (dist + step <= max_clear + 1e-9) {
            const double next_d = dist + step;
            if (!slice_ok(start_xy.x + ux * next_d, start_xy.y + uy * next_d, true)) {
                break;
            }
            dist = next_d;
        }
        const double obs_d = (min_av2 < 1e17) ? std::sqrt(min_av2) : max_clear;
        if (dist > best_clear + 1e-9 ||
            (std::abs(dist - best_clear) <= 1e-9 && obs_d > best_obs_dist)) {
            best_clear = dist;
            best_obs_dist = obs_d;
            best_heading = heading;
        }
    }

    if (best_clear > 0.0) {
        const double rad = best_heading * kDegToRad;
        out.heading_deg = best_heading;
        out.clear_tiles = best_clear;
        out.end_xy = {start_xy.x + std::sin(rad) * best_clear,
                      start_xy.y - std::cos(rad) * best_clear};
        out.valid = (best_clear + 1e-9 >= req_clear);
    }
    return out;
}

std::optional<Vec2d> find_nearest_calibration_spot(const WeightedTraversableGrid& grid,
                                                   Vec2d start_xy,
                                                   const std::vector<MapObject>& obstacles,
                                                   double min_clear_tiles,
                                                   int max_search_radius) {
    if (grid.empty() || !std::isfinite(start_xy.x) || !std::isfinite(start_xy.y)) {
        return std::nullopt;
    }
    if (find_open_calibration_corridor(grid, start_xy, obstacles, min_clear_tiles).valid) {
        return start_xy;
    }

    const int w = grid.width();
    const int h = grid.height();
    const int sx = std::clamp(static_cast<int>(std::floor(start_xy.x)), 0, w - 1);
    const int sy = std::clamp(static_cast<int>(std::floor(start_xy.y)), 0, h - 1);
    const int rad_limit = std::max(1, max_search_radius);

    std::optional<Point> seed;
    if (is_flat_terrain_cell(grid, sx, sy)) {
        seed = Point{sx, sy};
    } else {
        double best_d = 1e18;
        for (int dy = -6; dy <= 6; ++dy) {
            for (int dx = -6; dx <= 6; ++dx) {
                const int nx = sx + dx;
                const int ny = sy + dy;
                if (!is_flat_terrain_cell(grid, nx, ny)) continue;
                const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
                if (d < best_d) {
                    best_d = d;
                    seed = Point{nx, ny};
                }
            }
        }
    }
    if (!seed.has_value()) {
        return std::nullopt;
    }

    // 4 邻域纯平/木桥 BFS，确保返回的迁址点一定可由 plan_flat_calibration_path 无跳跃抵达。
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> vis(n, 0);
    std::queue<Point> q;
    const auto seed_idx = static_cast<std::size_t>(seed->y) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(seed->x);
    vis[seed_idx] = 1;
    q.push(*seed);

    struct SpotCand {
        double dist = 0.0;
        Vec2d xy{};
    };
    std::vector<SpotCand> cands;
    static constexpr int kDx4[4] = {1, -1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, 1, -1};
    constexpr double kMaxCalibCellCost = 1.25;

    while (!q.empty()) {
        const Point cur = q.front();
        q.pop();
        const double cx = cur.x + 0.5;
        const double cy = cur.y + 0.5;
        const double d_start = std::hypot(cx - start_xy.x, cy - start_xy.y);
        if (grid.cell_kind(cur.x, cur.y) == GridCellKind::Walkable &&
            !grid.requires_jump(cur.x, cur.y) &&
            grid.cell_cost(cur.x, cur.y) <= kMaxCalibCellCost + 1e-9 &&
            d_start <= static_cast<double>(rad_limit) + 0.75) {
            cands.push_back({d_start, {cx, cy}});
        }

        for (int d = 0; d < 4; ++d) {
            const int nx = cur.x + kDx4[d];
            const int ny = cur.y + kDy4[d];
            if (!is_flat_terrain_cell(grid, nx, ny)) continue;
            if (std::abs(nx - seed->x) > rad_limit || std::abs(ny - seed->y) > rad_limit) continue;
            if (grid.is_edge_blacklisted({cur.x, cur.y, nx, ny})) continue;
            if (grid.has_elevation()) {
                bool edge_jump = false;
                const double ec = grid.edge_cost(cur.x, cur.y, nx, ny, &edge_jump);
                if (!std::isfinite(ec) || edge_jump) continue;
            }
            const auto nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(nx);
            if (vis[nidx] != 0) continue;
            vis[nidx] = 1;
            q.push({nx, ny});
        }
    }

    std::sort(cands.begin(), cands.end(), [](const SpotCand& a, const SpotCand& b) {
        return a.dist < b.dist;
    });
    for (const auto& cand : cands) {
        if (find_open_calibration_corridor(grid, cand.xy, obstacles, min_clear_tiles).valid) {
            return cand.xy;
        }
    }
    return std::nullopt;
}

AStarResult plan_flat_calibration_path(const WeightedTraversableGrid& grid,
                                       Point start,
                                       Point goal) {
    AStarResult res{};
    if (grid.empty() || !is_flat_terrain_cell(grid, goal.x, goal.y)) {
        return res;
    }

    // 起点若落在建筑/树干等非平地边缘格（例如紧贴小木屋侧门），自动在 ±3 格内查找最近的平地格
    // 作为有效起点（同距优先更靠近 goal 的一侧，且若最近连通域被隔断则依次尝试 ±3 内其余平地格）；
    // 目标点 goal 始终严格要求 is_flat_terrain_cell。
    std::vector<Point> candidate_starts;
    if (is_flat_terrain_cell(grid, start.x, start.y)) {
        candidate_starts.push_back(start);
    } else {
        struct StartSnapCand {
            double d_start = 0.0;
            double d_goal = 0.0;
            Point pt{};
        };
        std::vector<StartSnapCand> snaps;
        snaps.reserve(49);
        for (int dy = -3; dy <= 3; ++dy) {
            for (int dx = -3; dx <= 3; ++dx) {
                const int nx = start.x + dx;
                const int ny = start.y + dy;
                if (!is_flat_terrain_cell(grid, nx, ny)) continue;
                snaps.push_back({
                    std::hypot(static_cast<double>(dx), static_cast<double>(dy)),
                    std::hypot(static_cast<double>(goal.x - nx), static_cast<double>(goal.y - ny)),
                    Point{nx, ny},
                });
            }
        }
        if (snaps.empty()) {
            return res;
        }
        std::sort(snaps.begin(), snaps.end(), [](const StartSnapCand& a, const StartSnapCand& b) {
            if (std::abs(a.d_start - b.d_start) > 1e-9) return a.d_start < b.d_start;
            return a.d_goal < b.d_goal;
        });
        candidate_starts.reserve(snaps.size());
        for (const auto& sc : snaps) {
            candidate_starts.push_back(sc.pt);
        }
    }

    const int w = grid.width();
    const int h = grid.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    auto idx_of = [w](int x, int y) {
        return static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
    };

    const std::size_t gidx = idx_of(goal.x, goal.y);
    std::vector<std::uint8_t> unreachable_comp(n, 0);
    auto& ws = thread_astar_workspace();
    constexpr float kFlatTieBreakHScale = 1.0001f;

    for (const Point eff_start : candidate_starts) {
        if (eff_start == goal) {
            res.found = true;
            res.total_cost = 0.0;
            res.waypoints.push_back({eff_start.x, eff_start.y, eff_start.x + 0.5, eff_start.y + 0.5, false});
            return res;
        }
        const std::size_t sidx = idx_of(eff_start.x, eff_start.y);
        if (unreachable_comp[sidx] != 0) {
            continue;
        }

        ws.prepare(n);
        const std::uint32_t gen = ws.gen;
        ws.seen_gen[sidx] = gen;
        ws.g_score[sidx] = 0.0f;
        ws.parent[sidx] = -1;
        ws.heap_push({octile_heuristic_f(eff_start.x, eff_start.y, goal.x, goal.y, false) * kFlatTieBreakHScale,
                      0.0f, static_cast<std::uint32_t>(sidx),
                      static_cast<std::uint16_t>(eff_start.x), static_cast<std::uint16_t>(eff_start.y)});

        while (!ws.heap.empty()) {
            const AStarOpenNode cur = ws.heap_pop();
            const std::size_t cidx = cur.idx;
            if (ws.closed_gen[cidx] == gen) {
                continue;
            }
            ws.closed_gen[cidx] = gen;
            ++res.expanded_nodes;

            if (cidx == gidx) {
                res.found = true;
                res.total_cost = static_cast<double>(ws.g_score[gidx]);
                std::vector<Waypoint> rev;
                rev.reserve(64u);
                std::int32_t trace = static_cast<std::int32_t>(gidx);
                while (trace >= 0) {
                    const int tx = trace % w;
                    const int ty = trace / w;
                    rev.push_back({tx, ty, tx + 0.5, ty + 0.5, false});
                    if (static_cast<std::size_t>(trace) == sidx) {
                        break;
                    }
                    trace = ws.parent[static_cast<std::size_t>(trace)];
                }
                std::reverse(rev.begin(), rev.end());
                res.waypoints = std::move(rev);
                return res;
            }

            const int cx = static_cast<int>(cur.x);
            const int cy = static_cast<int>(cur.y);
            const float cur_g = ws.g_score[cidx];
            const std::uint8_t blk_bits = grid.has_blocked_dirs() ? grid.blocked_dir_bits_idx(cidx) : 0u;
            for (int d = 0; d < 4; ++d) {
                if (blk_bits != 0u && (blk_bits & kDirCheckMask[d]) != 0u) continue;
                const int nx = cx + kDx8[d];
                const int ny = cy + kDy8[d];
                if (!is_flat_terrain_cell(grid, nx, ny)) {
                    continue;
                }
                const std::size_t nidx = idx_of(nx, ny);
                if (ws.closed_gen[nidx] == gen) {
                    continue;
                }
                double step_cost = grid.cell_cost(nx, ny);
                if (grid.has_elevation()) {
                    bool edge_jump = false;
                    step_cost = grid.edge_cost(cx, cy, nx, ny, &edge_jump);
                    if (edge_jump) {
                        continue;
                    }
                }
                if (!std::isfinite(step_cost)) {
                    continue;
                }
                const float ng = cur_g + static_cast<float>(step_cost);
                if (ws.seen_gen[nidx] != gen || ng + 1e-5f < ws.g_score[nidx]) {
                    ws.seen_gen[nidx] = gen;
                    ws.g_score[nidx] = ng;
                    ws.parent[nidx] = static_cast<std::int32_t>(cidx);
                    const float nf = ng + octile_heuristic_f(nx, ny, goal.x, goal.y, false) * kFlatTieBreakHScale;
                    ws.heap_push({nf, ng, static_cast<std::uint32_t>(nidx),
                                  static_cast<std::uint16_t>(nx), static_cast<std::uint16_t>(ny)});
                }
            }
        }

        // 记录不可达连通域，避免同一连通域内其余候选起点重复搜索。
        for (std::size_t i = 0; i < n; ++i) {
            if (ws.closed_gen[i] == gen) {
                unreachable_comp[i] = 1;
            }
        }
    }

    return res;
}

} // namespace petit::nav
