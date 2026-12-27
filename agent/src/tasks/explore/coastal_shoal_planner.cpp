#include "petit/explore/coastal_shoal_planner.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <queue>
#include <set>
#include <utility>
#include <vector>

#include "petit/nav/spot_tour_planner.hpp"

namespace petit::explore {

using nav::Vec2d;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEdtInf = 1e12;
constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};

double point_to_segment_dist2(double px, double py, double ax, double ay, double bx, double by) {
    const double abx = bx - ax;
    const double aby = by - ay;
    const double len2 = abx * abx + aby * aby;
    if (len2 <= 1e-12) {
        const double dx = px - ax;
        const double dy = py - ay;
        return dx * dx + dy * dy;
    }
    const double t = std::clamp(((px - ax) * abx + (py - ay) * aby) / len2, 0.0, 1.0);
    const double qx = ax + t * abx;
    const double qy = ay + t * aby;
    const double dx = px - qx;
    const double dy = py - qy;
    return dx * dx + dy * dy;
}

double cell_dist(Point a, Point b) {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
}

double vec_to_cell_dist(Vec2d pos, Point cell) {
    return std::hypot(pos.x - (static_cast<double>(cell.x) + 0.5),
                      pos.y - (static_cast<double>(cell.y) + 0.5));
}

// 精确 O(N) 一维平方欧氏距离变换，用于计算沙滩距海/距内陆以及草地距海岸距离场。
void edt1d_sq(const double* f,
              int n,
              double* d,
              std::vector<int>& v,
              std::vector<double>& z) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (f[q] >= kEdtInf * 0.5) continue;
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -std::numeric_limits<double>::infinity();
            z[1] = std::numeric_limits<double>::infinity();
            continue;
        }
        double s = 0.0;
        while (true) {
            const int vk = v[static_cast<std::size_t>(k)];
            s = ((f[q] + static_cast<double>(q) * static_cast<double>(q)) -
                 (f[vk] + static_cast<double>(vk) * static_cast<double>(vk))) /
                (2.0 * static_cast<double>(q - vk));
            if (s > z[static_cast<std::size_t>(k)]) break;
            --k;
            if (k < 0) break;
        }
        ++k;
        v[static_cast<std::size_t>(k)] = q;
        z[static_cast<std::size_t>(k)] =
            (k == 0) ? -std::numeric_limits<double>::infinity() : s;
        z[static_cast<std::size_t>(k + 1)] = std::numeric_limits<double>::infinity();
    }
    if (k < 0) {
        for (int q = 0; q < n; ++q) d[q] = kEdtInf;
        return;
    }
    int idx = 0;
    for (int q = 0; q < n; ++q) {
        while (z[static_cast<std::size_t>(idx + 1)] < static_cast<double>(q)) {
            ++idx;
        }
        const int vi = v[static_cast<std::size_t>(idx)];
        const double dx = static_cast<double>(q - vi);
        d[q] = dx * dx + f[vi];
    }
}

std::vector<double> compute_edt2(const std::vector<std::uint8_t>& source_mask, int w, int h) {
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> grid(total, kEdtInf);
    if (w <= 0 || h <= 0 || source_mask.size() != total) return grid;

    for (std::size_t i = 0; i < total; ++i) {
        if (source_mask[i] != 0u) grid[i] = 0.0;
    }

    const int max_dim = std::max(w, h);
    std::vector<double> f(static_cast<std::size_t>(max_dim), kEdtInf);
    std::vector<double> d(static_cast<std::size_t>(max_dim), kEdtInf);
    std::vector<int> v(static_cast<std::size_t>(max_dim), 0);
    std::vector<double> z(static_cast<std::size_t>(max_dim + 1), 0.0);

    for (int c = 0; c < w; ++c) {
        for (int r = 0; r < h; ++r) {
            f[static_cast<std::size_t>(r)] =
                grid[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                     static_cast<std::size_t>(c)];
        }
        edt1d_sq(f.data(), h, d.data(), v, z);
        for (int r = 0; r < h; ++r) {
            grid[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                 static_cast<std::size_t>(c)] = d[static_cast<std::size_t>(r)];
        }
    }
    for (int r = 0; r < h; ++r) {
        double* row_ptr = grid.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(w);
        edt1d_sq(row_ptr, w, d.data(), v, z);
        for (int c = 0; c < w; ++c) {
            row_ptr[c] = d[static_cast<std::size_t>(c)];
        }
    }
    return grid;
}

// 提取真浅滩 safe_cells 的主连通分量（当存在 bridge_grid 时允许经非深海可通行干沙滩桥接同滩小分离口袋）。
std::vector<Point> filter_reachable_safe_cells(const nav::ShoalRegion& region,
                                               const nav::ShoalExtractionResult& extraction,
                                               const nav::WeightedTraversableGrid* bridge_grid) {
    if (region.safe_cells.empty() || extraction.empty()) return {};
    const int w = extraction.width;
    const int h = extraction.height;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    std::vector<std::uint8_t> in_region_safe(total, 0u);
    std::vector<Point> valid_safe;
    valid_safe.reserve(region.safe_cells.size());
    for (const Point& p : region.safe_cells) {
        if (!extraction.is_safe_wade(p.x, p.y)) continue;
        if (bridge_grid != nullptr && !bridge_grid->empty() &&
            (!bridge_grid->in_bounds(p.x, p.y) || !bridge_grid->is_walkable(p.x, p.y))) {
            continue;
        }
        const std::size_t idx =
            static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
            static_cast<std::size_t>(p.x);
        if (in_region_safe[idx] == 0u) {
            in_region_safe[idx] = 1u;
            valid_safe.push_back(p);
        }
    }
    if (valid_safe.empty()) return {};

    // 在 S_safe 内部找最大 8-连通分支作为主干种子。
    std::vector<std::uint8_t> vis(total, 0u);
    std::vector<Point> best_comp;
    std::vector<Point> stack;
    for (const Point& seed : valid_safe) {
        const std::size_t sidx =
            static_cast<std::size_t>(seed.y) * static_cast<std::size_t>(w) +
            static_cast<std::size_t>(seed.x);
        if (vis[sidx] != 0u) continue;
        vis[sidx] = 1u;
        stack.clear();
        stack.push_back(seed);
        std::vector<Point> comp;
        while (!stack.empty()) {
            const Point cur = stack.back();
            stack.pop_back();
            comp.push_back(cur);
            for (int d = 0; d < 8; ++d) {
                const int nx = cur.x + kDx8[d];
                const int ny = cur.y + kDy8[d];
                if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                const std::size_t nidx =
                    static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(nx);
                if (in_region_safe[nidx] == 0u || vis[nidx] != 0u) continue;
                vis[nidx] = 1u;
                stack.push_back(Point{nx, ny});
            }
        }
        if (comp.size() > best_comp.size()) {
            best_comp = std::move(comp);
        }
    }

    if (best_comp.size() == valid_safe.size() || bridge_grid == nullptr || bridge_grid->empty()) {
        return best_comp;
    }

    // 若存在外部规划网格，允许从主干经非深海 Walkable 格（如凸起礁石旁的干沙滩）连通同滩其余安全格。
    std::vector<std::uint8_t> reachable(total, 0u);
    std::deque<Point> q;
    for (const Point& p : best_comp) {
        reachable[static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
                  static_cast<std::size_t>(p.x)] = 1u;
        q.push_back(p);
    }
    const int min_x = std::max(0, region.bbox.x - 6);
    const int min_y = std::max(0, region.bbox.y - 6);
    const int max_x = std::min(w - 1, region.bbox.x + region.bbox.w + 5);
    const int max_y = std::min(h - 1, region.bbox.y + region.bbox.h + 5);
    while (!q.empty()) {
        const Point cur = q.front();
        q.pop_front();
        for (int d = 0; d < 8; ++d) {
            const int nx = cur.x + kDx8[d];
            const int ny = cur.y + kDy8[d];
            if (nx < min_x || ny < min_y || nx > max_x || ny > max_y) continue;
            const std::size_t nidx =
                static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(nx);
            if (reachable[nidx] != 0u) continue;
            if (extraction.is_deep_sea_ext(nx, ny)) continue;
            const bool ok = extraction.is_safe_wade(nx, ny) ||
                            (bridge_grid->in_bounds(nx, ny) && bridge_grid->is_walkable(nx, ny));
            if (!ok) continue;
            reachable[nidx] = 1u;
            q.push_back(Point{nx, ny});
        }
    }

    std::vector<Point> out;
    out.reserve(valid_safe.size());
    for (const Point& p : valid_safe) {
        if (reachable[static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
                      static_cast<std::size_t>(p.x)] != 0u) {
            out.push_back(p);
        }
    }
    return out;
}

// 计算 2D 点集 PCA 主轴（长轴）与次轴（短轴）；退化近似圆时稳定取 X 轴为主轴。
void compute_pca_axes(const std::vector<Point>& cells,
                      Vec2d& out_mean,
                      Vec2d& out_major,
                      Vec2d& out_minor) {
    out_mean = Vec2d{0.0, 0.0};
    out_major = Vec2d{1.0, 0.0};
    out_minor = Vec2d{0.0, 1.0};
    if (cells.empty()) return;

    double mx = 0.0;
    double my = 0.0;
    for (const Point& p : cells) {
        mx += static_cast<double>(p.x) + 0.5;
        my += static_cast<double>(p.y) + 0.5;
    }
    const double inv = 1.0 / static_cast<double>(cells.size());
    mx *= inv;
    my *= inv;
    out_mean = Vec2d{mx, my};

    double sxx = 0.0;
    double syy = 0.0;
    double sxy = 0.0;
    for (const Point& p : cells) {
        const double dx = (static_cast<double>(p.x) + 0.5) - mx;
        const double dy = (static_cast<double>(p.y) + 0.5) - my;
        sxx += dx * dx;
        syy += dy * dy;
        sxy += dx * dy;
    }
    const double diff = sxx - syy;
    if (std::hypot(diff, 2.0 * sxy) <= 1e-9) {
        return;
    }
    const double theta = 0.5 * std::atan2(2.0 * sxy, diff);
    out_major = Vec2d{std::cos(theta), std::sin(theta)};
    // 归一化符号方向，使相同几何形状在浮点扰动下产出确定性轴向。
    if (out_major.x < -1e-6 || (std::abs(out_major.x) <= 1e-6 && out_major.y < 0.0)) {
        out_major.x = -out_major.x;
        out_major.y = -out_major.y;
    }
    out_minor = Vec2d{-out_major.y, out_major.x};
}

double simulate_polyline_coverage(const std::vector<Point>& safe_cells,
                                  const std::vector<ShoalSweepWaypoint>& waypoints,
                                  double vis_radius,
                                  std::vector<std::uint8_t>* out_covered = nullptr) {
    if (safe_cells.empty()) return 1.0;
    std::vector<std::uint8_t> covered(safe_cells.size(), 0u);
    const double r2 = vis_radius * vis_radius;
    int hit = 0;

    if (waypoints.size() == 1u) {
        const double wx = static_cast<double>(waypoints[0].cell.x) + 0.5;
        const double wy = static_cast<double>(waypoints[0].cell.y) + 0.5;
        for (std::size_t i = 0; i < safe_cells.size(); ++i) {
            const double dx = (static_cast<double>(safe_cells[i].x) + 0.5) - wx;
            const double dy = (static_cast<double>(safe_cells[i].y) + 0.5) - wy;
            if (dx * dx + dy * dy <= r2) {
                covered[i] = 1u;
                ++hit;
            }
        }
    } else if (waypoints.size() >= 2u) {
        for (std::size_t s = 0; s + 1u < waypoints.size(); ++s) {
            const double ax = static_cast<double>(waypoints[s].cell.x) + 0.5;
            const double ay = static_cast<double>(waypoints[s].cell.y) + 0.5;
            const double bx = static_cast<double>(waypoints[s + 1u].cell.x) + 0.5;
            const double by = static_cast<double>(waypoints[s + 1u].cell.y) + 0.5;
            for (std::size_t i = 0; i < safe_cells.size(); ++i) {
                if (covered[i] != 0u) continue;
                const double px = static_cast<double>(safe_cells[i].x) + 0.5;
                const double py = static_cast<double>(safe_cells[i].y) + 0.5;
                if (point_to_segment_dist2(px, py, ax, ay, bx, by) <= r2) {
                    covered[i] = 1u;
                    ++hit;
                }
            }
        }
    }

    if (out_covered != nullptr) *out_covered = std::move(covered);
    return static_cast<double>(hit) / static_cast<double>(safe_cells.size());
}

// 在给定网格上运行单源 8-邻域 Dijkstra，返回从 start 到每个格的最低转移代价。
std::vector<double> run_grid_dijkstra(const nav::WeightedTraversableGrid& grid,
                                      Point start,
                                      bool allow_cliff_jump,
                                      std::vector<int>* out_parent = nullptr) {
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> dist(total, nav::kInfCost);
    if (out_parent != nullptr) out_parent->assign(total, -1);
    if (grid.empty() || !grid.in_bounds(start.x, start.y) || !grid.is_walkable(start.x, start.y)) {
        return dist;
    }

    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    const int start_idx = start.y * w + start.x;
    dist[static_cast<std::size_t>(start_idx)] = 0.0;
    pq.push({0.0, start_idx});

    while (!pq.empty()) {
        const auto [cur_d, cur_idx] = pq.top();
        pq.pop();
        if (cur_d > dist[static_cast<std::size_t>(cur_idx)] + 1e-9) continue;
        const int cx = cur_idx % w;
        const int cy = cur_idx / w;
        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx8[d];
            const int ny = cy + kDy8[d];
            if (!grid.in_bounds(nx, ny)) continue;
            bool need_jump = false;
            const double ec = grid.edge_cost(cx, cy, nx, ny, &need_jump);
            if (!std::isfinite(ec)) continue;
            if (need_jump && !allow_cliff_jump) continue;
            const double nd = cur_d + ec;
            const int nidx = ny * w + nx;
            if (nd + 1e-9 < dist[static_cast<std::size_t>(nidx)]) {
                dist[static_cast<std::size_t>(nidx)] = nd;
                if (out_parent != nullptr) (*out_parent)[static_cast<std::size_t>(nidx)] = cur_idx;
                pq.push({nd, nidx});
            }
        }
    }
    return dist;
}

// 8-邻域八分距（Octile）启发函数：网格底边代价值严格 >= 1.0（直走）或 sqrt(2)（斜走）且 soft_cost >= 0，
// 因此八分距严格可采纳（admissible），确保 A* 首次弹出 goal 即为全局最低加权代价路径。
double octile_heuristic(int ax, int ay, int bx, int by) noexcept {
    constexpr double kDiagMinusTwo = 1.4142135623730951 - 2.0;
    const int dx = std::abs(ax - bx);
    const int dy = std::abs(ay - by);
    return static_cast<double>(dx + dy) + kDiagMinusTwo * static_cast<double>(std::min(dx, dy));
}

// 单对点 8-邻域 A*（弹出 goal 立即早停，避免 9Hz 巡航每拍扫遍整张 208×192 岛屿网格）。
std::vector<double> run_grid_astar_to_goal(const nav::WeightedTraversableGrid& grid,
                                           Point start,
                                           Point goal,
                                           bool allow_cliff_jump,
                                           std::vector<int>* out_parent) {
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> g_score(total, nav::kInfCost);
    if (out_parent != nullptr) out_parent->assign(total, -1);
    if (grid.empty() || !grid.in_bounds(start.x, start.y) || !grid.is_walkable(start.x, start.y) ||
        !grid.in_bounds(goal.x, goal.y) || !grid.is_walkable(goal.x, goal.y)) {
        return g_score;
    }

    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    const int start_idx = start.y * w + start.x;
    const int goal_idx = goal.y * w + goal.x;
    g_score[static_cast<std::size_t>(start_idx)] = 0.0;
    pq.push({octile_heuristic(start.x, start.y, goal.x, goal.y), start_idx});

    while (!pq.empty()) {
        const auto [cur_f, cur_idx] = pq.top();
        pq.pop();
        const double cur_g = g_score[static_cast<std::size_t>(cur_idx)];
        const int cx = cur_idx % w;
        const int cy = cur_idx / w;
        if (cur_f > cur_g + octile_heuristic(cx, cy, goal.x, goal.y) + 1e-9) continue;
        if (cur_idx == goal_idx) break;

        for (int d = 0; d < 8; ++d) {
            const int nx = cx + kDx8[d];
            const int ny = cy + kDy8[d];
            if (!grid.in_bounds(nx, ny)) continue;
            bool need_jump = false;
            const double ec = grid.edge_cost(cx, cy, nx, ny, &need_jump);
            if (!std::isfinite(ec)) continue;
            if (need_jump && !allow_cliff_jump) continue;
            const double ng = cur_g + ec;
            const int nidx = ny * w + nx;
            if (ng + 1e-9 < g_score[static_cast<std::size_t>(nidx)]) {
                g_score[static_cast<std::size_t>(nidx)] = ng;
                if (out_parent != nullptr) (*out_parent)[static_cast<std::size_t>(nidx)] = cur_idx;
                pq.push({ng + octile_heuristic(nx, ny, goal.x, goal.y), nidx});
            }
        }
    }
    return g_score;
}

double heading_deg_from_delta(double dx, double dy) {
    if (std::hypot(dx, dy) <= 1e-9) return 0.0;
    // 0° = 正北 (-y)，+90° = 正东 (+x)
    double deg = std::atan2(dx, -dy) * (180.0 / kPi);
    while (deg < 0.0) deg += 360.0;
    while (deg >= 360.0) deg -= 360.0;
    return deg;
}

} // namespace

ShoalSerpentinePlan plan_shoal_serpentine_sweep(
    const nav::ShoalRegion& region,
    const nav::ShoalExtractionResult& extraction,
    const ShoalSweepPlanConfig& cfg,
    std::optional<Vec2d> entry_xy,
    const nav::WeightedTraversableGrid* bridge_grid) {
    ShoalSerpentinePlan plan{};
    plan.shoal_id = region.id;
    plan.reachable_safe_cells = filter_reachable_safe_cells(region, extraction, bridge_grid);
    if (plan.reachable_safe_cells.empty()) {
        return plan;
    }

    Vec2d mean{};
    compute_pca_axes(plan.reachable_safe_cells, mean, plan.pca_major_axis, plan.pca_minor_axis);

    struct ProjCell {
        Point cell{};
        double u = 0.0;
        double v = 0.0;
    };
    std::vector<ProjCell> proj;
    proj.reserve(plan.reachable_safe_cells.size());
    double v_min = std::numeric_limits<double>::infinity();
    double v_max = -std::numeric_limits<double>::infinity();
    for (const Point& p : plan.reachable_safe_cells) {
        const double dx = (static_cast<double>(p.x) + 0.5) - mean.x;
        const double dy = (static_cast<double>(p.y) + 0.5) - mean.y;
        const double u = dx * plan.pca_major_axis.x + dy * plan.pca_major_axis.y;
        const double v = dx * plan.pca_minor_axis.x + dy * plan.pca_minor_axis.y;
        proj.push_back(ProjCell{p, u, v});
        v_min = std::min(v_min, v);
        v_max = std::max(v_max, v);
    }

    const double spacing = std::max(1.5, cfg.lane_spacing_cells);
    const double step = std::max(1.5, cfg.waypoint_step_cells);
    const double vis_r = std::max(1.5, cfg.vis_radius_cells);
    const double v_span = std::max(0.0, v_max - v_min);

    const double edge_pad = std::min(1.5, v_span * 0.25);
    const double inner_span = std::max(0.0, v_span - 2.0 * edge_pad);
    int num_lanes = 1;
    if (v_span > 3.0) {
        num_lanes = std::max(2, static_cast<int>(std::ceil(inner_span / spacing)) + 1);
    }

    std::vector<double> lane_vs;
    lane_vs.reserve(static_cast<std::size_t>(num_lanes));
    if (num_lanes == 1) {
        lane_vs.push_back(0.5 * (v_min + v_max));
    } else {
        const double actual_step = inner_span / static_cast<double>(num_lanes - 1);
        for (int i = 0; i < num_lanes; ++i) {
            lane_vs.push_back(v_min + edge_pad + actual_step * static_cast<double>(i));
        }
    }

    // 根据 entry_xy 选择从近端条带开始（翻转条带顺序并择优首趟扫行方向）。
    if (entry_xy.has_value() && lane_vs.size() >= 2u) {
        const double ev = (entry_xy->x - mean.x) * plan.pca_minor_axis.x +
                          (entry_xy->y - mean.y) * plan.pca_minor_axis.y;
        if (std::abs(ev - lane_vs.back()) < std::abs(ev - lane_vs.front())) {
            std::reverse(lane_vs.begin(), lane_vs.end());
        }
    }

    const double actual_spacing =
        (lane_vs.size() >= 2u) ? std::abs(lane_vs[1] - lane_vs[0]) : spacing;
    const double half_band = std::max(1.25, 0.55 * actual_spacing);

    // 将每个安全格归属到最近条带（且不超过 half_band），逐条带按 u 方向采样往返航点。
    bool first_lane_reverse = false;
    std::vector<std::vector<ProjCell>> lane_buckets(lane_vs.size());
    for (const ProjCell& pc : proj) {
        std::size_t best_lane = 0;
        double best_dv = std::numeric_limits<double>::infinity();
        for (std::size_t li = 0; li < lane_vs.size(); ++li) {
            const double dv = std::abs(pc.v - lane_vs[li]);
            if (dv < best_dv) {
                best_dv = dv;
                best_lane = li;
            }
        }
        if (best_dv <= half_band + 0.75) {
            lane_buckets[best_lane].push_back(pc);
        }
    }

    // 决定首趟顺/逆主轴方向：让第一个航点尽量靠近 entry_xy。
    if (entry_xy.has_value()) {
        const double eu = (entry_xy->x - mean.x) * plan.pca_major_axis.x +
                          (entry_xy->y - mean.y) * plan.pca_major_axis.y;
        for (const auto& bucket : lane_buckets) {
            if (bucket.empty()) continue;
            double u_lo = bucket.front().u;
            double u_hi = bucket.front().u;
            for (const auto& pc : bucket) {
                u_lo = std::min(u_lo, pc.u);
                u_hi = std::max(u_hi, pc.u);
            }
            if (std::abs(eu - u_hi) < std::abs(eu - u_lo)) {
                first_lane_reverse = true;
            }
            break;
        }
    }

    int emitted_lanes = 0;
    for (std::size_t li = 0; li < lane_buckets.size(); ++li) {
        auto& bucket = lane_buckets[li];
        if (bucket.empty()) continue;
        const bool reverse_dir = ((emitted_lanes % 2) == 1) != first_lane_reverse;
        const double lane_v = lane_vs[li];

        std::sort(bucket.begin(), bucket.end(), [&](const ProjCell& a, const ProjCell& b) {
            if (std::abs(a.u - b.u) > 1e-4) {
                return reverse_dir ? (a.u > b.u) : (a.u < b.u);
            }
            return std::abs(a.v - lane_v) < std::abs(b.v - lane_v);
        });

        // 沿主轴按约 1.5 格小窗折叠出紧贴条带中心线 v_k 的脊线序列，再按 step 采样航点（每点必在 S_safe 内）。
        std::vector<ProjCell> spine;
        std::size_t cursor = 0;
        while (cursor < bucket.size()) {
            const double u_anchor = bucket[cursor].u;
            std::size_t best_idx = cursor;
            double best_dv = std::abs(bucket[cursor].v - lane_v);
            std::size_t next_c = cursor + 1u;
            while (next_c < bucket.size() && std::abs(bucket[next_c].u - u_anchor) <= 1.25) {
                const double dv = std::abs(bucket[next_c].v - lane_v);
                if (dv < best_dv) {
                    best_dv = dv;
                    best_idx = next_c;
                }
                ++next_c;
            }
            spine.push_back(bucket[best_idx]);
            cursor = next_c;
        }
        if (spine.empty()) continue;

        auto push_wp = [&](Point cell) {
            if (!plan.waypoints.empty() && plan.waypoints.back().cell == cell) return;
            plan.waypoints.push_back(ShoalSweepWaypoint{cell, emitted_lanes, false});
        };

        push_wp(spine.front().cell);
        Point last_emitted = spine.front().cell;
        for (std::size_t si = 1u; si + 1u < spine.size(); ++si) {
            const double gap_u = std::abs(spine[si].u - spine[si - 1u].u);
            if (gap_u > 4.0) {
                // 凹形浅滩中途断档时先收尾前段、再起手后段，防止遗漏凹湾两侧端点。
                push_wp(spine[si - 1u].cell);
                push_wp(spine[si].cell);
                last_emitted = spine[si].cell;
                continue;
            }
            if (cell_dist(last_emitted, spine[si].cell) >= step) {
                push_wp(spine[si].cell);
                last_emitted = spine[si].cell;
            }
        }
        push_wp(spine.back().cell);
        ++emitted_lanes;
    }

    plan.lane_count = emitted_lanes;

    // 视野覆盖率自检与局部角落补点（保证 L/C 型异形浅滩仍稳定 >= 93% 覆盖，且全部补点均在 S_safe 内）。
    std::vector<std::uint8_t> covered;
    plan.estimated_coverage_ratio =
        simulate_polyline_coverage(plan.reachable_safe_cells, plan.waypoints, vis_r, &covered);
    for (int detour = 0;
         detour < cfg.max_detour_waypoints &&
         plan.estimated_coverage_ratio + 1e-6 < cfg.target_coverage_ratio;
         ++detour) {
        std::optional<Point> best_pt;
        int best_gain = 0;
        double best_dist = std::numeric_limits<double>::infinity();
        const Point tail = plan.waypoints.empty() ? plan.reachable_safe_cells.front()
                                                  : plan.waypoints.back().cell;
        const double r2 = vis_r * vis_r;
        for (std::size_t i = 0; i < plan.reachable_safe_cells.size(); ++i) {
            if (covered[i] != 0u) continue;
            const Point cand = plan.reachable_safe_cells[i];
            int gain = 0;
            for (std::size_t j = 0; j < plan.reachable_safe_cells.size(); ++j) {
                if (covered[j] != 0u) continue;
                const double dx = static_cast<double>(plan.reachable_safe_cells[j].x - cand.x);
                const double dy = static_cast<double>(plan.reachable_safe_cells[j].y - cand.y);
                if (dx * dx + dy * dy <= r2) ++gain;
            }
            const double d_tail = cell_dist(tail, cand);
            if (gain > best_gain || (gain == best_gain && d_tail < best_dist)) {
                best_gain = gain;
                best_dist = d_tail;
                best_pt = cand;
            }
        }
        if (!best_pt.has_value() || best_gain <= 0) break;
        plan.waypoints.push_back(ShoalSweepWaypoint{*best_pt, emitted_lanes, true});
        plan.estimated_coverage_ratio =
            simulate_polyline_coverage(plan.reachable_safe_cells, plan.waypoints, vis_r, &covered);
    }

    return plan;
}

ShoalSweepTracker::ShoalSweepTracker(ShoalSerpentinePlan plan,
                                     double vis_radius_cells,
                                     double resume_jump_threshold_cells)
    : plan_(std::move(plan)),
      vis_radius_cells_(std::max(1.0, vis_radius_cells)),
      resume_jump_threshold_cells_(std::max(2.0, resume_jump_threshold_cells)),
      covered_(plan_.reachable_safe_cells.size(), 0u),
      wp_reached_(plan_.waypoints.size(), 0u) {}

void ShoalSweepTracker::mark_visited(Vec2d pos_xy, double vis_radius_override) {
    const double r = (vis_radius_override > 0.0) ? vis_radius_override : vis_radius_cells_;
    const double r2 = r * r;
    for (std::size_t i = 0; i < plan_.reachable_safe_cells.size(); ++i) {
        if (covered_[i] != 0u) continue;
        const double dx = (static_cast<double>(plan_.reachable_safe_cells[i].x) + 0.5) - pos_xy.x;
        const double dy = (static_cast<double>(plan_.reachable_safe_cells[i].y) + 0.5) - pos_xy.y;
        if (dx * dx + dy * dy <= r2) {
            covered_[i] = 1u;
            ++covered_count_;
        }
    }
}

void ShoalSweepTracker::mark_segment_visited(Vec2d from_xy,
                                             Vec2d to_xy,
                                             double vis_radius_override) {
    const double r = (vis_radius_override > 0.0) ? vis_radius_override : vis_radius_cells_;
    const double r2 = r * r;
    for (std::size_t i = 0; i < plan_.reachable_safe_cells.size(); ++i) {
        if (covered_[i] != 0u) continue;
        const double px = static_cast<double>(plan_.reachable_safe_cells[i].x) + 0.5;
        const double py = static_cast<double>(plan_.reachable_safe_cells[i].y) + 0.5;
        if (point_to_segment_dist2(px, py, from_xy.x, from_xy.y, to_xy.x, to_xy.y) <= r2) {
            covered_[i] = 1u;
            ++covered_count_;
        }
    }
}

void ShoalSweepTracker::mark_waypoint_reached(std::size_t wp_index) {
    if (wp_index >= wp_reached_.size()) return;
    wp_reached_[wp_index] = 1u;
    const Point c = plan_.waypoints[wp_index].cell;
    mark_visited(Vec2d{static_cast<double>(c.x) + 0.5, static_cast<double>(c.y) + 0.5});
    if (active_wp_index_.has_value() && *active_wp_index_ == wp_index) {
        active_wp_index_.reset();
    }
}

double ShoalSweepTracker::coverage_ratio() const noexcept {
    if (plan_.reachable_safe_cells.empty()) return 1.0;
    return static_cast<double>(covered_count_) /
           static_cast<double>(plan_.reachable_safe_cells.size());
}

bool ShoalSweepTracker::is_complete(double min_coverage) const noexcept {
    if (plan_.reachable_safe_cells.empty() || plan_.waypoints.empty()) return true;
    if (coverage_ratio() >= min_coverage - 1e-6) return true;
    for (std::size_t i = 0; i < plan_.waypoints.size(); ++i) {
        if (is_waypoint_still_needed(i)) return false;
    }
    return true;
}

bool ShoalSweepTracker::is_waypoint_still_needed(std::size_t idx) const noexcept {
    if (idx >= plan_.waypoints.size() || wp_reached_[idx] != 0u) return false;
    const Point wp = plan_.waypoints[idx].cell;
    const double probe_r = std::max(1.5, vis_radius_cells_ * 0.78);
    const double probe_r2 = probe_r * probe_r;
    for (std::size_t i = 0; i < plan_.reachable_safe_cells.size(); ++i) {
        if (covered_[i] != 0u) continue;
        const double dx = static_cast<double>(plan_.reachable_safe_cells[i].x - wp.x);
        const double dy = static_cast<double>(plan_.reachable_safe_cells[i].y - wp.y);
        if (dx * dx + dy * dy <= probe_r2) {
            return true;
        }
    }
    return false;
}

std::optional<std::size_t> ShoalSweepTracker::select_next_waypoint_index(Vec2d current_pos_xy) {
    if (plan_.waypoints.empty()) return std::nullopt;

    // 1. 当前航点仍需清扫且玩家未因追逐大幅偏移时保持顺向推进，避免频繁切条带。
    if (active_wp_index_.has_value() && is_waypoint_still_needed(*active_wp_index_)) {
        const double d_active = vec_to_cell_dist(current_pos_xy, plan_.waypoints[*active_wp_index_].cell);
        if (d_active <= resume_jump_threshold_cells_) {
            return active_wp_index_;
        }
    }

    // 2. 查找顺向下一个仍未覆盖航点；若仍在近邻范围内则顺延推进，否则就近断点续扫未扫条带。
    std::optional<std::size_t> seq_candidate;
    const std::size_t start_search = active_wp_index_.has_value() ? *active_wp_index_ : 0u;
    for (std::size_t i = start_search; i < plan_.waypoints.size(); ++i) {
        if (is_waypoint_still_needed(i)) {
            seq_candidate = i;
            break;
        }
    }
    if (seq_candidate.has_value()) {
        const double d_seq = vec_to_cell_dist(current_pos_xy, plan_.waypoints[*seq_candidate].cell);
        if (d_seq <= resume_jump_threshold_cells_) {
            active_wp_index_ = seq_candidate;
            return active_wp_index_;
        }
    }

    // 3. 追逐中断偏移较大或原条带尾部已完：按距离挑选最近未扫航点（等距优先同条带起止端减少回绕）。
    std::optional<std::size_t> best_idx;
    double best_score = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < plan_.waypoints.size(); ++i) {
        if (!is_waypoint_still_needed(i)) continue;
        const double d = vec_to_cell_dist(current_pos_xy, plan_.waypoints[i].cell);
        const bool is_lane_end =
            (i == 0u || i + 1u == plan_.waypoints.size() ||
             plan_.waypoints[i - 1u].lane_index != plan_.waypoints[i].lane_index ||
             plan_.waypoints[i + 1u].lane_index != plan_.waypoints[i].lane_index);
        const double score = d - (is_lane_end ? 0.35 : 0.0);
        if (score < best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    active_wp_index_ = best_idx;
    return active_wp_index_;
}

std::optional<ShoalSweepWaypoint> ShoalSweepTracker::select_next_waypoint(Vec2d current_pos_xy) {
    const auto idx = select_next_waypoint_index(current_pos_xy);
    if (!idx.has_value()) return std::nullopt;
    return plan_.waypoints[*idx];
}

std::vector<Point> ShoalSweepTracker::uncovered_safe_cells() const {
    std::vector<Point> out;
    for (std::size_t i = 0; i < plan_.reachable_safe_cells.size(); ++i) {
        if (covered_[i] == 0u) out.push_back(plan_.reachable_safe_cells[i]);
    }
    return out;
}

nav::WeightedTraversableGrid build_coastal_beach_weighted_grid(
    const nav::WeightedTraversableGrid& base_grid,
    const nav::TerrainZonesData& zones,
    const CoastalBeachWeightConfig& cfg,
    const nav::DockDepartureResult* dock) {
    // 基于内存临时副本施加赶海车道软代价，绝不回写磁盘 soft_cost.bin。
    nav::WeightedTraversableGrid out = base_grid;
    if (out.empty() || zones.empty() || out.width() != zones.width || out.height() != zones.height) {
        return out;
    }

    const int w = out.width();
    const int h = out.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    std::vector<std::uint8_t> sea_sources(total, 0u);
    std::vector<std::uint8_t> inland_sources(total, 0u);
    std::vector<std::uint8_t> coast_sources(total, 0u);

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx =
                static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(c);
            const std::uint8_t b = zones.bits[idx];
            const bool is_deep = (b & nav::TerrainZoneBits::DeepSeaExt) != 0u;
            const bool is_shoal = (b & nav::TerrainZoneBits::TrueShoal) != 0u;
            const bool is_beach = (b & nav::TerrainZoneBits::Beach) != 0u;
            const bool is_inland =
                (b & (nav::TerrainZoneBits::Grass | nav::TerrainZoneBits::Cliff |
                      nav::TerrainZoneBits::RiverBank)) != 0u;
            if (is_deep || is_shoal) sea_sources[idx] = 1u;
            if (is_inland) inland_sources[idx] = 1u;
            if (is_beach || is_shoal) coast_sources[idx] = 1u;
        }
    }

    const std::vector<double> dist2_sea = compute_edt2(sea_sources, w, h);
    const std::vector<double> dist2_inland = compute_edt2(inland_sources, w, h);
    const std::vector<double> dist2_coast = compute_edt2(coast_sources, w, h);
    const double near_r2 = cfg.grass_near_dist_cells * cfg.grass_near_dist_cells;

    const double grass_near = cfg.shell_coral_pickup_enabled
                                  ? cfg.grass_near_penalty_with_pickup
                                  : cfg.grass_near_penalty_no_pickup;
    const double grass_deep = cfg.shell_coral_pickup_enabled
                                  ? cfg.grass_deep_penalty_with_pickup
                                  : cfg.grass_deep_penalty_no_pickup;

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (!out.is_walkable(c, r)) continue;
            const std::size_t idx =
                static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(c);
            const std::uint8_t b = zones.bits[idx];
            if ((b & nav::TerrainZoneBits::Beach) != 0u) {
                const double ds2 = dist2_sea[idx];
                const double di2 = dist2_inland[idx];
                if (ds2 < kEdtInf * 0.5 && di2 < kEdtInf * 0.5) {
                    const double ds = std::sqrt(ds2);
                    const double di = std::sqrt(di2);
                    const double half_span = std::max(1.0, 0.5 * (ds + di));
                    if (cfg.shell_coral_pickup_enabled) {
                        // 启用捡贝壳/珊瑚枝：靠内陆车道 (di <= 2.2) 最低代价 0.0，
                        // 向沙滩中线平滑微升（<= 0.25），靠海半侧统一加罚 +0.6。
                        if (ds + 1e-6 < di) {
                            out.raise_soft_cost(c, r, cfg.beach_non_preferred_half_penalty);
                        } else if (di > 2.2) {
                            const double t = std::clamp((di - 2.0) / std::max(1.0, half_span - 2.0), 0.0, 1.0);
                            out.raise_soft_cost(c, r, std::max(cfg.beach_midline_tiebreak_penalty, 0.25 * t));
                        }
                    } else {
                        // 禁捡贝壳/珊瑚枝：靠海安全车道 (ds <= 2.2) 最低代价 0.0，
                        // 向沙滩中线平滑微升（<= 0.25），靠内陆半侧统一加罚 +0.6。
                        if (di + 1e-6 < ds) {
                            out.raise_soft_cost(c, r, cfg.beach_non_preferred_half_penalty);
                        } else if (ds > 2.2) {
                            const double t = std::clamp((ds - 2.0) / std::max(1.0, half_span - 2.0), 0.0, 1.0);
                            out.raise_soft_cost(c, r, std::max(cfg.beach_midline_tiebreak_penalty, 0.25 * t));
                        }
                    }
                }
            } else if ((b & nav::TerrainZoneBits::Grass) != 0u) {
                // 草地仅施加软惩罚而非硬封禁，沿海遇建筑/障碍封死时仍可短程绕行不死锁。
                const double pen = (dist2_coast[idx] <= near_r2 + 1e-6) ? grass_near : grass_deep;
                out.raise_soft_cost(c, r, pen);
            }
        }
    }

    // 码头核心与 4 格安全围裙施加软惩罚（默认 +4.0），避免巡滩路径无故穿行大码头摊位区。
    if (cfg.dock_apron_penalty > 0.0) {
        if (dock != nullptr) {
            for (const auto& [gx, gy] : dock->forbidden_dock) {
                if (out.in_bounds(gx, gy)) out.raise_soft_cost(gx, gy, cfg.dock_apron_penalty);
            }
            for (const auto& [gx, gy] : dock->safety_apron) {
                if (out.in_bounds(gx, gy)) out.raise_soft_cost(gx, gy, cfg.dock_apron_penalty);
            }
        } else {
            const std::vector<std::uint8_t> dock_mask = nav::infer_coastal_dock_mask(out.data());
            std::set<std::pair<int, int>> dock_cells;
            for (int r = 0; r < h; ++r) {
                for (int c = 0; c < w; ++c) {
                    if (dock_mask[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                  static_cast<std::size_t>(c)] != 0u) {
                        dock_cells.insert({c, r});
                        out.raise_soft_cost(c, r, cfg.dock_apron_penalty);
                    }
                }
            }
            if (!dock_cells.empty()) {
                const auto apron = nav::build_dock_safety_apron(out.data(), dock_cells);
                for (const auto& [gx, gy] : apron) {
                    if (out.in_bounds(gx, gy)) out.raise_soft_cost(gx, gy, cfg.dock_apron_penalty);
                }
            }
        }
    }

    return out;
}

nav::AStarResult plan_coastal_path(const nav::WeightedTraversableGrid& coastal_grid,
                                   Point start,
                                   Point goal,
                                   bool allow_cliff_jump,
                                   int snap_radius) {
    nav::AStarResult res{};
    if (coastal_grid.empty()) return res;

    const auto eff_start_opt =
        coastal_grid.nearest_walkable_cell(start.x, start.y, std::max(0, snap_radius), false);
    const auto eff_goal_opt =
        coastal_grid.nearest_walkable_cell(goal.x, goal.y, std::max(0, snap_radius), false);
    if (!eff_start_opt.has_value() || !eff_goal_opt.has_value()) return res;

    const Point s = *eff_start_opt;
    const Point g = *eff_goal_opt;
    if (s == g) {
        res.found = true;
        res.total_cost = 0.0;
        res.waypoints.push_back(nav::Waypoint{
            s.x, s.y, static_cast<double>(s.x) + 0.5, static_cast<double>(s.y) + 0.5,
            coastal_grid.requires_jump(s.x, s.y)});
        return res;
    }

    const int w = coastal_grid.width();
    std::vector<int> parent;
    const std::vector<double> dist = run_grid_astar_to_goal(coastal_grid, s, g, allow_cliff_jump, &parent);
    const int gidx = g.y * w + g.x;
    if (!std::isfinite(dist[static_cast<std::size_t>(gidx)])) return res;

    res.found = true;
    res.total_cost = dist[static_cast<std::size_t>(gidx)];

    std::vector<nav::Waypoint> raw;
    std::vector<double> prefix_cost;
    int cur = gidx;
    while (cur >= 0) {
        const int cx = cur % w;
        const int cy = cur / w;
        raw.push_back(nav::Waypoint{
            cx, cy, static_cast<double>(cx) + 0.5, static_cast<double>(cy) + 0.5,
            coastal_grid.requires_jump(cx, cy)});
        prefix_cost.push_back(dist[static_cast<std::size_t>(cur)]);
        if (cur == s.y * w + s.x) break;
        cur = parent[static_cast<std::size_t>(cur)];
    }
    std::reverse(raw.begin(), raw.end());
    std::reverse(prefix_cost.begin(), prefix_cost.end());

    // 代价守恒视线拉直：仅当直线段逐格可行且累计加权代价 <= 原最优子段代价 + 0.10 时才拉直。
    auto line_cost_if_valid = [&](Point a, Point b, double max_allowed_cost) -> bool {
        if (coastal_grid.requires_jump(a.x, a.y) || coastal_grid.requires_jump(b.x, b.y)) return false;
        const bool has_e = coastal_grid.has_elevation();
        const std::uint8_t base_e = has_e ? coastal_grid.elevation_at(a.x, a.y) : 0u;
        if (has_e && coastal_grid.elevation_at(b.x, b.y) != base_e) return false;

        int x0 = a.x;
        int y0 = a.y;
        const int x1 = b.x;
        const int y1 = b.y;
        const int dx = std::abs(x1 - x0);
        const int dy = std::abs(y1 - y0);
        const int sx = (x0 < x1) ? 1 : -1;
        const int sy = (y0 < y1) ? 1 : -1;
        int err = dx - dy;
        double acc = 0.0;

        while (x0 != x1 || y0 != y1) {
            const int px = x0;
            const int py = y0;
            const int e2 = 2 * err;
            if (e2 > -dy) {
                err -= dy;
                x0 += sx;
            }
            if (e2 < dx) {
                err += dx;
                y0 += sy;
            }
            if (coastal_grid.cell_kind(x0, y0) == nav::GridCellKind::Bridge) return false;
            if (has_e && coastal_grid.elevation_at(x0, y0) != base_e) return false;
            bool need_jump = false;
            const double ec = coastal_grid.edge_cost(px, py, x0, y0, &need_jump);
            if (!std::isfinite(ec) || need_jump) return false;
            acc += ec;
            if (acc > max_allowed_cost + 1e-6) return false;
        }
        return true;
    };

    if (raw.size() < 3u) {
        res.waypoints = std::move(raw);
        return res;
    }

    std::vector<nav::Waypoint> smoothed;
    smoothed.reserve(raw.size());
    smoothed.push_back(raw[0]);
    std::size_t i = 0;
    while (i + 1u < raw.size()) {
        std::size_t far = i + 1u;
        if (!raw[i + 1u].jump &&
            coastal_grid.cell_kind(raw[i].gx, raw[i].gy) != nav::GridCellKind::Bridge) {
            for (std::size_t j = raw.size() - 1u; j > i + 1u; --j) {
                const double sub_cost = prefix_cost[j] - prefix_cost[i];
                if (line_cost_if_valid(
                        Point{raw[i].gx, raw[i].gy}, Point{raw[j].gx, raw[j].gy}, sub_cost + 0.10)) {
                    far = j;
                    break;
                }
            }
        }
        smoothed.push_back(raw[far]);
        i = far;
    }
    res.waypoints = std::move(smoothed);
    return res;
}

HybridShoalTourResult plan_hybrid_shoal_tour(
    const nav::WeightedTraversableGrid& coastal_grid,
    const nav::TerrainZonesData& zones,
    Vec2d start_xy,
    const std::vector<nav::ShoalRegion>& regions,
    const HybridShoalTourConfig& cfg) {
    HybridShoalTourResult out{};
    if (coastal_grid.empty() || regions.empty()) return out;

    const int w = coastal_grid.width();
    const int h = coastal_grid.height();
    std::vector<HybridShoalTourStop> candidates;
    candidates.reserve(regions.size());

    // 为每片真浅滩挑选最靠近干沙滩/陆侧（且在 coastal_grid 上可通行）的入口锚点。
    for (std::size_t ri = 0; ri < regions.size(); ++ri) {
        const auto& reg = regions[ri];
        if (reg.safe_cells.empty()) continue;

        std::optional<Point> best_entry;
        double best_score = std::numeric_limits<double>::infinity();
        for (const Point& p : reg.safe_cells) {
            if (!coastal_grid.in_bounds(p.x, p.y) || !coastal_grid.is_walkable(p.x, p.y)) continue;
            bool touches_beach = false;
            if (!zones.empty() && zones.width == w && zones.height == h) {
                for (int d = 0; d < 8; ++d) {
                    if (zones.is_beach(p.x + kDx8[d], p.y + kDy8[d])) {
                        touches_beach = true;
                        break;
                    }
                }
            }
            const double d_cent = vec_to_cell_dist(reg.centroid, p);
            const double score = (touches_beach ? 0.0 : 100.0) + d_cent;
            if (score < best_score) {
                best_score = score;
                best_entry = p;
            }
        }
        if (!best_entry.has_value()) continue;
        candidates.push_back(HybridShoalTourStop{ri, reg.id, *best_entry});
    }

    if (candidates.empty()) return out;
    if (candidates.size() == 1u) {
        out.stops = std::move(candidates);
        return out;
    }

    const std::size_t n = candidates.size();
    const double cell_to_sec =
        cfg.meters_per_cell / std::max(0.25, cfg.walk_mps);
    nav::DirectedTourRequest req{};
    req.node_count = n;
    req.cost_matrix.assign(n * n, nav::kInfCost);
    req.entry_costs.assign(n, nav::kInfCost);
    req.closed_cycle = cfg.closed_cycle;

    const auto snapped_start = coastal_grid.nearest_walkable_cell(
        static_cast<int>(std::floor(start_xy.x)),
        static_cast<int>(std::floor(start_xy.y)),
        14);
    if (snapped_start.has_value()) {
        const std::vector<double> d_start =
            run_grid_dijkstra(coastal_grid, *snapped_start, /*allow_cliff_jump=*/true);
        for (std::size_t i = 0; i < n; ++i) {
            const Point e = candidates[i].entry_cell;
            const double c = d_start[static_cast<std::size_t>(e.y * w + e.x)];
            req.entry_costs[i] = std::isfinite(c) ? (c * cell_to_sec) : nav::kInfCost;
        }
    }

    for (std::size_t a = 0; a < n; ++a) {
        req.cost_matrix[a * n + a] = 0.0;
        const std::vector<double> d_a =
            run_grid_dijkstra(coastal_grid, candidates[a].entry_cell, /*allow_cliff_jump=*/true);
        for (std::size_t b = 0; b < n; ++b) {
            if (a == b) continue;
            const Point eb = candidates[b].entry_cell;
            const double c = d_a[static_cast<std::size_t>(eb.y * w + eb.x)];
            req.cost_matrix[a * n + b] = std::isfinite(c) ? (c * cell_to_sec) : nav::kInfCost;
        }
    }

    const nav::DirectedTourResult solved = nav::optimize_directed_tour(req);
    out.stops.reserve(solved.order.size());
    for (std::size_t idx : solved.order) {
        if (idx < candidates.size()) out.stops.push_back(candidates[idx]);
    }
    out.unreachable_gaps = solved.loop1_cost.gaps;
    out.estimated_loop_seconds = solved.loop1_cost.seconds;
    return out;
}

bool is_map_grass_interior(const nav::TerrainZonesData& zones,
                           Vec2d pos_xy,
                           double min_dist_from_coast_cells) {
    if (zones.empty()) return false;
    const int gx = static_cast<int>(std::floor(pos_xy.x));
    const int gy = static_cast<int>(std::floor(pos_xy.y));
    if (!zones.in_bounds(gx, gy) || !zones.is_grass(gx, gy)) return false;

    const double thresh = std::max(0.0, min_dist_from_coast_cells);
    const int r_scan = static_cast<int>(std::ceil(thresh)) + 1;
    const double thresh2 = thresh * thresh;
    for (int dy = -r_scan; dy <= r_scan; ++dy) {
        for (int dx = -r_scan; dx <= r_scan; ++dx) {
            const int nx = gx + dx;
            const int ny = gy + dy;
            if (!zones.in_bounds(nx, ny)) continue;
            if (!zones.is_beach(nx, ny) && !zones.is_true_shoal(nx, ny)) continue;
            const double dist2 = static_cast<double>(dx * dx + dy * dy);
            if (dist2 <= thresh2 + 1e-6) {
                return false;
            }
        }
    }
    return true;
}

GrassReturnResult plan_grass_return_target(
    const nav::WeightedTraversableGrid& coastal_grid,
    const nav::TerrainZonesData& zones,
    Vec2d current_pos_xy,
    const std::vector<Point>* pending_shoal_cells,
    const GrassReturnConfig& cfg) {
    GrassReturnResult out{};
    if (coastal_grid.empty() || zones.empty() ||
        coastal_grid.width() != zones.width || coastal_grid.height() != zones.height) {
        return out;
    }

    const int w = coastal_grid.width();
    const int h = coastal_grid.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    const auto snapped = coastal_grid.nearest_walkable_cell(
        static_cast<int>(std::floor(current_pos_xy.x)),
        static_cast<int>(std::floor(current_pos_xy.y)),
        10,
        /*prefer_no_jump=*/!cfg.allow_cliff_jump);
    if (!snapped.has_value()) return out;
    out.start_cell = *snapped;

    std::vector<std::uint8_t> pending_mask(total, 0u);
    if (pending_shoal_cells != nullptr) {
        for (const Point& p : *pending_shoal_cells) {
            if (coastal_grid.in_bounds(p.x, p.y)) {
                pending_mask[static_cast<std::size_t>(p.y * w + p.x)] = 1u;
            }
        }
    }

    // 优先禁止翻崖跨河平地归岸；若草地台地无平路下岸则允许跳下 1 级低崖兜底脱困。
    // 带严格最优早停的多目标 Dijkstra：弹出代价 cur_d 单调不降，一旦 cur_d > best_score + max_bonus，
    // 后续任意节点扣除奖励后都不可能优于当前 best_score，可安全终止而不扫全岛。
    const double max_bonus = (pending_shoal_cells != nullptr && !pending_shoal_cells->empty())
                                 ? std::max(0.0, cfg.pending_shoal_bonus)
                                 : 0.0;
    auto search_best_coast_target = [&](bool allow_jump,
                                        std::vector<double>& out_dist,
                                        std::vector<int>& out_parent) -> int {
        out_dist.assign(total, nav::kInfCost);
        out_parent.assign(total, -1);
        using Node = std::pair<double, int>;
        std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
        const int start_idx = snapped->y * w + snapped->x;
        out_dist[static_cast<std::size_t>(start_idx)] = 0.0;
        pq.push({0.0, start_idx});

        int best_idx = -1;
        double best_score = nav::kInfCost;
        while (!pq.empty()) {
            const auto [cur_d, cur_idx] = pq.top();
            pq.pop();
            if (cur_d > out_dist[static_cast<std::size_t>(cur_idx)] + 1e-9) continue;
            if (best_idx >= 0 && cur_d > best_score + max_bonus + 1e-9) break;

            const int cx = cur_idx % w;
            const int cy = cur_idx / w;
            if (!zones.is_deep_sea_ext(cx, cy) && !zones.is_fishing(cx, cy) && !zones.is_grass(cx, cy)) {
                const bool is_beach = zones.is_beach(cx, cy);
                const bool is_shoal = zones.is_true_shoal(cx, cy);
                const bool is_pending = (pending_mask[static_cast<std::size_t>(cur_idx)] != 0u);
                if (is_beach || is_shoal || is_pending) {
                    const double score = cur_d - (is_pending ? max_bonus : 0.0);
                    if (score + 1e-9 < best_score) {
                        best_score = score;
                        best_idx = cur_idx;
                    }
                }
            }

            for (int d = 0; d < 8; ++d) {
                const int nx = cx + kDx8[d];
                const int ny = cy + kDy8[d];
                if (!coastal_grid.in_bounds(nx, ny)) continue;
                bool need_jump = false;
                const double ec = coastal_grid.edge_cost(cx, cy, nx, ny, &need_jump);
                if (!std::isfinite(ec)) continue;
                if (need_jump && !allow_jump) continue;
                const double nd = cur_d + ec;
                const int nidx = ny * w + nx;
                if (nd + 1e-9 < out_dist[static_cast<std::size_t>(nidx)]) {
                    out_dist[static_cast<std::size_t>(nidx)] = nd;
                    out_parent[static_cast<std::size_t>(nidx)] = cur_idx;
                    pq.push({nd, nidx});
                }
            }
        }
        return best_idx;
    };

    std::vector<double> dist;
    std::vector<int> parent;
    int best_idx = search_best_coast_target(cfg.allow_cliff_jump, dist, parent);
    if (best_idx < 0 && !cfg.allow_cliff_jump) {
        best_idx = search_best_coast_target(/*allow_jump=*/true, dist, parent);
    }
    if (best_idx < 0) return out;

    out.found = true;
    out.target_cell = Point{best_idx % w, best_idx / w};
    out.total_cost = dist[static_cast<std::size_t>(best_idx)];

    // 回溯 Dijkstra 完整归岸路径。
    std::vector<Point> rev_path;
    int cur = best_idx;
    while (cur >= 0) {
        rev_path.push_back(Point{cur % w, cur / w});
        if (cur == snapped->y * w + snapped->x) break;
        cur = parent[static_cast<std::size_t>(cur)];
    }
    std::reverse(rev_path.begin(), rev_path.end());
    out.path = std::move(rev_path);

    // 沿路径前瞻 lookahead_cells 格计算平滑对准点与偏航角（自动顺绕河道/建筑拐角）。
    out.lookahead_xy = Vec2d{
        static_cast<double>(out.target_cell.x) + 0.5,
        static_cast<double>(out.target_cell.y) + 0.5,
    };
    const double look_d = std::max(1.0, cfg.lookahead_cells);
    double accum = 0.0;
    for (std::size_t i = 1u; i < out.path.size(); ++i) {
        accum += cell_dist(out.path[i - 1u], out.path[i]);
        if (accum >= look_d) {
            out.lookahead_xy = Vec2d{
                static_cast<double>(out.path[i].x) + 0.5,
                static_cast<double>(out.path[i].y) + 0.5,
            };
            break;
        }
    }
    out.target_yaw_deg = heading_deg_from_delta(
        out.lookahead_xy.x - current_pos_xy.x,
        out.lookahead_xy.y - current_pos_xy.y);
    return out;
}

Point select_coastal_lookahead_cell(const std::vector<nav::Waypoint>& waypoints,
                                    nav::Vec2d cur_pos,
                                    Point fallback_goal,
                                    double min_lookahead_cells) noexcept {
    if (waypoints.empty()) {
        return fallback_goal;
    }
    const double min_d = std::max(1.0, min_lookahead_cells);
    const std::size_t start_idx = (waypoints.size() > 1u) ? 1u : 0u;
    for (std::size_t i = start_idx; i < waypoints.size(); ++i) {
        const double wx = static_cast<double>(waypoints[i].gx) + 0.5;
        const double wy = static_cast<double>(waypoints[i].gy) + 0.5;
        if (std::hypot(wx - cur_pos.x, wy - cur_pos.y) >= min_d) {
            return Point{waypoints[i].gx, waypoints[i].gy};
        }
    }
    const auto& tail = waypoints.back();
    const double tail_d = std::hypot((static_cast<double>(tail.gx) + 0.5) - cur_pos.x,
                                     (static_cast<double>(tail.gy) + 0.5) - cur_pos.y);
    if (tail_d >= 0.75) {
        return Point{tail.gx, tail.gy};
    }
    return fallback_goal;
}

std::optional<double> infer_camera_yaw_from_coast_side(const nav::TerrainZonesData& zones,
                                                       nav::Vec2d cur_pos,
                                                       OceanSide ocean_side,
                                                       int search_radius_cells) noexcept {
    if (zones.empty() || (ocean_side != OceanSide::Left && ocean_side != OceanSide::Right)) {
        return std::nullopt;
    }
    const int rad = std::clamp(search_radius_cells, 4, 28);
    const int cx = static_cast<int>(std::floor(cur_pos.x));
    const int cy = static_cast<int>(std::floor(cur_pos.y));
    const int x0 = std::max(0, cx - rad);
    const int x1 = std::min(zones.width - 1, cx + rad);
    const int y0 = std::max(0, cy - rad);
    const int y1 = std::min(zones.height - 1, cy + rad);

    double sum_vx = 0.0;
    double sum_vy = 0.0;
    double sum_w = 0.0;
    int sea_cnt = 0;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            if (!zones.is_deep_sea_ext(x, y)) continue;
            const double dx = (static_cast<double>(x) + 0.5) - cur_pos.x;
            const double dy = (static_cast<double>(y) + 0.5) - cur_pos.y;
            const double d = std::hypot(dx, dy);
            if (d < 0.8 || d > static_cast<double>(rad)) continue;
            // 反距离平方加权：近岸外海方向占主导，避开岛屿对岸深海干扰。
            const double w = 1.0 / (d * d);
            sum_vx += (dx / d) * w;
            sum_vy += (dy / d) * w;
            sum_w += w;
            ++sea_cnt;
        }
    }
    if (sea_cnt < 6 || sum_w <= 1e-9) {
        return std::nullopt;
    }
    const double mean_mag = std::hypot(sum_vx, sum_vy) / sum_w;
    // 主向量一致性 < 0.35（例如四面环海的孤立礁石尖端）时放弃强解，避免角度失真。
    if (mean_mag < 0.35) {
        return std::nullopt;
    }
    const double ocean_bearing_deg = heading_deg_from_delta(sum_vx, sum_vy);
    const double offset_deg = (ocean_side == OceanSide::Left) ? 90.0 : -90.0;
    return nav::normalize_angle_deg(ocean_bearing_deg + offset_deg);
}

double compute_visual_shoal_uturn_dx_720(int leg_idx,
                                         double deg_per_camera_px_720,
                                         double target_turn_deg) noexcept {
    const double dpp = std::clamp(deg_per_camera_px_720, 0.10, 0.60);
    const double turn_deg = std::clamp(target_turn_deg, 110.0, 180.0);
    const double mag_px = std::clamp(turn_deg / dpp, 320.0, 960.0);
    const double sign = ((leg_idx % 2) == 0) ? 1.0 : -1.0;
    return sign * mag_px;
}

OceanSide resolve_ocean_side_after_visual_shoal(OceanSide prev_side,
                                                OceanSide detected_side,
                                                int completed_legs) noexcept {
    if (detected_side != OceanSide::None) {
        return detected_side;
    }
    if (prev_side != OceanSide::None && (completed_legs % 2) != 0) {
        return (prev_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;
    }
    return prev_side;
}

LostCoastRecoveryStep plan_lost_coast_recovery_step(int lost_streak,
                                                    OceanSide last_known_side,
                                                    bool ever_saw_coast,
                                                    int scan_steps_done,
                                                    double deg_per_camera_px_720) noexcept {
    LostCoastRecoveryStep out{};
    const double dpp = std::clamp(deg_per_camera_px_720, 0.10, 0.60);
    const int scan_trigger_streak = ever_saw_coast ? 7 : 3;

    // 1. 刚失海且尚未进入环扫阶段：第 1 拍容忍单帧抖动直行，第 2..6 拍向已知海面侧平滑缓弯贴回海岸。
    if (scan_steps_done <= 0 && lost_streak < scan_trigger_streak) {
        out.kind = LostCoastActionKind::CurveTowardOcean;
        out.walk_forward = true;
        if (lost_streak >= 2 && last_known_side != OceanSide::None) {
            out.yaw_dx_px_720 = (last_known_side == OceanSide::Left) ? -54.0 : 54.0;
        } else {
            out.yaw_dx_px_720 = 0.0;
        }
        return out;
    }

    // 2. 已进入环扫或连续失海达标：每 4 步为 1 周期（0° 已在进扫前检查；前 3 步原地 90° 覆盖 90°/180°/270°，第 4 步背离原墙直线突围）。
    const int safe_steps = std::max(0, scan_steps_done);
    const int phase = safe_steps % 4;
    const int cycle_idx = safe_steps / 4;
    const double turn_90_px = std::clamp(90.0 / dpp, 260.0, 440.0);
    if (phase < 3) {
        out.kind = LostCoastActionKind::ScanInPlace;
        out.walk_forward = false;
        // 首拍优先朝上次海面侧扫视，其余保持同一旋转方向覆盖完整 360° 地平线。
        const double scan_sign = (last_known_side == OceanSide::Left) ? -1.0 : 1.0;
        out.yaw_dx_px_720 = scan_sign * turn_90_px;
        out.clear_ocean_side = (phase >= 1);
        out.reset_lost_streak = false;
        out.count_as_turnaround = (phase == 0);
        return out;
    }

    // 3. 360° 均未见海（深陷内陆/护城河死角）：
    //    偶数周期从 270° 回拨 -90° 对准 180°（直接背离初始悬崖方向），奇数周期偏转 +50° 换向，随后直线推进 2.2s 破出！
    out.kind = LostCoastActionKind::BreakoutWalk;
    out.walk_forward = true;
    out.walk_duration_s = 2.2;
    const double breakout_deg = ((cycle_idx % 2) == 0) ? -90.0 : 50.0;
    out.yaw_dx_px_720 = std::clamp(breakout_deg / dpp, -440.0, 440.0);
    out.clear_ocean_side = true;
    out.reset_lost_streak = true;
    out.count_as_turnaround = false;
    return out;
}

CoastalStuckReason CoastalProgressWatchdog::update(double now_s,
                                                   double dt_s,
                                                   double applied_yaw_deg,
                                                   double ocean_ratio,
                                                   double tidal_ratio,
                                                   double pier_ahead_ratio,
                                                   bool on_tidal_flat,
                                                   bool harvesting_or_sweeping,
                                                   double anchor_mad,
                                                   double anchor_shift,
                                                   bool* out_refresh_anchor,
                                                   const CoastalProgressWatchdogConfig& cfg,
                                                   bool suppress_low_ocean,
                                                   double step_abs_shift_y) noexcept {
    if (out_refresh_anchor != nullptr) {
        *out_refresh_anchor = false;
    }
    if (harvesting_or_sweeping) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) {
            *out_refresh_anchor = true;
        }
        return CoastalStuckReason::None;
    }
    if (window_start_s < -1e8) {
        window_start_s = now_s;
    }
    if (anchor_set_s < -1e8) {
        anchor_set_s = now_s;
        if (out_refresh_anchor != nullptr) {
            *out_refresh_anchor = true;
        }
    }
    const double safe_dt = std::clamp(dt_s, 0.0, 2.0);
    cum_abs_yaw_deg += std::abs(applied_yaw_deg);
    net_yaw_deg += applied_yaw_deg;

    // 仅真宽浅滩（tidal_ratio >= 0.25）或有地图引导的 GrassReturn 返滩豁免低海计时；码头底窄浪沫/内陆护城河不得豁免。
    const bool in_true_wide_shoal = (on_tidal_flat && tidal_ratio >= cfg.wide_shoal_exempt_tidal);
    if (!suppress_low_ocean && ocean_ratio < cfg.low_ocean_threshold && !in_true_wide_shoal) {
        low_ocean_elapsed_s += safe_dt;
    } else {
        low_ocean_elapsed_s = std::max(0.0, low_ocean_elapsed_s - safe_dt * 1.5);
    }

    if (pier_ahead_ratio >= cfg.pier_block_threshold) {
        pier_blocked_elapsed_s += safe_dt;
    } else if (pier_ahead_ratio < cfg.pier_block_threshold * 0.65) {
        pier_blocked_elapsed_s = std::max(0.0, pier_blocked_elapsed_s - safe_dt * 1.5);
    }

    // 纵向前行地面流监控：水平转镜不产生纵向平移；仅当同时存在转向拉扯且纵向流长期近零才触发，杜绝平坦直沙滩误报。
    if (step_abs_shift_y < cfg.no_forward_flow_min_shift_y) {
        no_forward_flow_elapsed_s += safe_dt;
    } else {
        no_forward_flow_elapsed_s = std::max(0.0, no_forward_flow_elapsed_s - safe_dt * 2.0);
    }

    if (pier_blocked_elapsed_s >= cfg.pier_block_max_s) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
        return CoastalStuckReason::PierBlocked;
    }
    if (low_ocean_elapsed_s >= cfg.low_ocean_max_s) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
        return CoastalStuckReason::SustainedLowOcean;
    }
    if (std::abs(net_yaw_deg) >= cfg.spin_net_deg) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
        return CoastalStuckReason::SpinInPlace;
    }
    if (cum_abs_yaw_deg >= cfg.yaw_osc_cum_deg && std::abs(net_yaw_deg) <= cfg.yaw_osc_max_net_deg) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
        return CoastalStuckReason::YawOscillation;
    }
    if (no_forward_flow_elapsed_s >= cfg.no_forward_flow_max_s &&
        cum_abs_yaw_deg >= cfg.no_forward_flow_min_cum_yaw_deg) {
        reset(now_s);
        if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
        return CoastalStuckReason::NoForwardFlow;
    }

    if ((now_s - anchor_set_s) >= std::max(2.0, cfg.visual_anchor_interval_s)) {
        if (anchor_mad <= cfg.visual_anchor_max_mad && anchor_shift <= cfg.visual_anchor_max_shift) {
            ++static_anchor_windows;
            if (static_anchor_windows >= std::max(1, cfg.visual_anchor_confirm_windows)) {
                reset(now_s);
                if (out_refresh_anchor != nullptr) *out_refresh_anchor = true;
                return CoastalStuckReason::VisualAnchorStall;
            }
        } else {
            static_anchor_windows = 0;
        }
        anchor_set_s = now_s;
        if (out_refresh_anchor != nullptr) {
            *out_refresh_anchor = true;
        }
    }

    if ((now_s - window_start_s) >= std::max(4.0, cfg.window_s)) {
        // 滑动衰减一半，保留近期历史同时防止正常长距离匀速弯道无限累积。
        window_start_s = now_s - cfg.window_s * 0.5;
        cum_abs_yaw_deg *= 0.5;
        net_yaw_deg *= 0.5;
    }
    return CoastalStuckReason::None;
}

} // namespace petit::explore
