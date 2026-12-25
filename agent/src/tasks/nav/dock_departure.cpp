#include "petit/nav/dock_departure.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>

namespace petit::nav {

namespace {

constexpr int kDx4[4] = {0, 1, 0, -1};
constexpr int kDy4[4] = {-1, 0, 1, 0};
constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};

inline std::size_t cell_idx(int gx, int gy, int w) noexcept {
    return static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
           static_cast<std::size_t>(gx);
}

bool is_flat_walkable_cell(const GridData& grid,
                           int gx,
                           int gy,
                           const ObstacleSnapshot* obstacles) noexcept {
    if (!grid.in_bounds(gx, gy)) {
        return false;
    }
    if (obstacles != nullptr && obstacles->is_blocked(gx, gy)) {
        return false;
    }
    const GridCellKind kind = grid.get(gx, gy);
    return cell_is_walkable(kind) && !cell_requires_jump(kind);
}

// 计算外海 WaterDeep 掩膜（先腐蚀掐断内陆窄河口，再从外缘泛洪后外扩还原真实外海海岸线）。
std::vector<std::uint8_t> compute_outer_ocean_for_dock(const GridData& grid) {
    const int w = grid.width;
    const int h = grid.height;
    const std::size_t n = static_cast<std::size_t>(std::max(0, w * h));
    std::vector<std::uint8_t> outer(n, 0u);
    if (grid.empty()) {
        return outer;
    }

    auto is_ocean_or_oob = [&](int gx, int gy) noexcept {
        if (gx < 0 || gy < 0 || gx >= w || gy >= h) {
            return true;
        }
        const GridCellKind k = grid.get(gx, gy);
        return k == GridCellKind::WaterDeep || k == GridCellKind::Blocked;
    };

    auto build_with_radius = [&](int radius) -> bool {
        std::vector<std::uint8_t> core(n, 0u);
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (grid.get(gx, gy) != GridCellKind::WaterDeep) {
                    continue;
                }
                bool all_open = true;
                for (int dy = -radius; dy <= radius && all_open; ++dy) {
                    for (int dx = -radius; dx <= radius; ++dx) {
                        if (!is_ocean_or_oob(gx + dx, gy + dy)) {
                            all_open = false;
                            break;
                        }
                    }
                }
                if (all_open) {
                    core[cell_idx(gx, gy, w)] = 1u;
                }
            }
        }
        std::vector<std::uint8_t> core_outer(n, 0u);
        std::queue<Point> q;
        auto push_core = [&](int gx, int gy) {
            if (!grid.in_bounds(gx, gy)) return;
            const std::size_t idx = cell_idx(gx, gy, w);
            if (core_outer[idx] == 0u && core[idx] != 0u) {
                core_outer[idx] = 1u;
                q.push(Point{gx, gy});
            }
        };
        const int margin = std::min(3, std::max(1, std::min(w, h) / 6));
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (gx < margin || gx >= w - margin || gy < margin || gy >= h - margin) {
                    push_core(gx, gy);
                }
            }
        }
        while (!q.empty()) {
            const Point cur = q.front();
            q.pop();
            for (int d = 0; d < 4; ++d) {
                push_core(cur.x + kDx4[d], cur.y + kDy4[d]);
            }
        }
        std::vector<std::uint8_t> cur = core_outer;
        for (int step = 0; step < radius; ++step) {
            std::vector<std::uint8_t> nxt = cur;
            for (int gy = 0; gy < h; ++gy) {
                for (int gx = 0; gx < w; ++gx) {
                    const std::size_t idx = cell_idx(gx, gy, w);
                    if (cur[idx] != 0u || grid.get(gx, gy) != GridCellKind::WaterDeep) {
                        continue;
                    }
                    for (int d = 0; d < 8; ++d) {
                        const int nx = gx + kDx8[d];
                        const int ny = gy + kDy8[d];
                        if (grid.in_bounds(nx, ny) && cur[cell_idx(nx, ny, w)] != 0u) {
                            nxt[idx] = 1u;
                            break;
                        }
                    }
                }
            }
            cur = std::move(nxt);
        }
        bool any = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (cur[i] != 0u) {
                outer[i] = 1u;
                any = true;
            }
        }
        return any;
    };

    bool any = false;
    if (w >= 32 && h >= 24) {
        any = build_with_radius(2);
    }
    if (!any) {
        any = build_with_radius(1);
    }
    if (!any) {
        std::queue<Point> q;
        auto push_water = [&](int gx, int gy) {
            if (!grid.in_bounds(gx, gy)) return;
            const std::size_t idx = cell_idx(gx, gy, w);
            if (outer[idx] == 0u && grid.get(gx, gy) == GridCellKind::WaterDeep) {
                outer[idx] = 1u;
                q.push(Point{gx, gy});
            }
        };
        for (int gx = 0; gx < w; ++gx) {
            push_water(gx, 0);
            push_water(gx, h - 1);
        }
        for (int gy = 0; gy < h; ++gy) {
            push_water(0, gy);
            push_water(w - 1, gy);
        }
        while (!q.empty()) {
            const Point cur = q.front();
            q.pop();
            for (int d = 0; d < 4; ++d) {
                push_water(cur.x + kDx4[d], cur.y + kDy4[d]);
            }
        }
    }
    return outer;
}

} // namespace

std::vector<double> compute_grid_clearance_m(const GridData& grid,
                                             double meters_per_cell,
                                             const ObstacleSnapshot* obstacles) {
    if (grid.empty()) {
        return {};
    }
    const double scale = (std::isfinite(meters_per_cell) && meters_per_cell > 1e-6)
                             ? meters_per_cell
                             : 0.6;
    const int w = grid.width;
    const int h = grid.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> clearance(n, 0.0);
    std::queue<Point> frontier;
    const bool has_elev = grid.has_elevation();

    for (int gy = 0; gy < h; ++gy) {
        for (int gx = 0; gx < w; ++gx) {
            if (!is_flat_walkable_cell(grid, gx, gy, obstacles)) {
                continue;
            }
            const std::uint8_t elev = has_elev ? grid.elevation_at(gx, gy) : 0u;
            bool all_neighbors_ok = true;
            for (int d = 0; d < 8; ++d) {
                const int nx = gx + kDx8[d];
                const int ny = gy + kDy8[d];
                if (!is_flat_walkable_cell(grid, nx, ny, obstacles) ||
                    (has_elev && grid.elevation_at(nx, ny) != elev)) {
                    all_neighbors_ok = false;
                    break;
                }
            }
            if (!all_neighbors_ok) {
                clearance[cell_idx(gx, gy, w)] = scale * 0.5;
                frontier.push(Point{gx, gy});
            }
        }
    }

    while (!frontier.empty()) {
        const Point cur = frontier.front();
        frontier.pop();
        const double cur_c = clearance[cell_idx(cur.x, cur.y, w)];
        const std::uint8_t elev = has_elev ? grid.elevation_at(cur.x, cur.y) : 0u;
        for (int d = 0; d < 8; ++d) {
            const int nx = cur.x + kDx8[d];
            const int ny = cur.y + kDy8[d];
            if (!is_flat_walkable_cell(grid, nx, ny, obstacles)) {
                continue;
            }
            if (has_elev && grid.elevation_at(nx, ny) != elev) {
                continue;
            }
            const std::size_t nidx = cell_idx(nx, ny, w);
            if (clearance[nidx] > 0.0) {
                continue;
            }
            clearance[nidx] = cur_c + scale;
            frontier.push(Point{nx, ny});
        }
    }
    return clearance;
}

std::vector<std::uint8_t> infer_coastal_dock_mask(const GridData& grid) {
    if (grid.empty()) {
        return {};
    }
    const int w = grid.width;
    const int h = grid.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> mask(n, 0u);
    const std::vector<std::uint8_t> outer = compute_outer_ocean_for_dock(grid);

    std::vector<std::uint8_t> visited(n, 0u);
    std::vector<Point> comp;
    std::queue<Point> q;
    for (int gy = 0; gy < h; ++gy) {
        for (int gx = 0; gx < w; ++gx) {
            const std::size_t sidx = cell_idx(gx, gy, w);
            if (visited[sidx] != 0u || grid.get(gx, gy) != GridCellKind::Bridge) {
                continue;
            }
            comp.clear();
            visited[sidx] = 1u;
            q.push(Point{gx, gy});
            bool touches_outer_ocean = false;
            while (!q.empty()) {
                const Point cur = q.front();
                q.pop();
                comp.push_back(cur);
                for (int d = 0; d < 8; ++d) {
                    const int nx = cur.x + kDx8[d];
                    const int ny = cur.y + kDy8[d];
                    if (!grid.in_bounds(nx, ny)) {
                        continue;
                    }
                    if (outer[cell_idx(nx, ny, w)] != 0u) {
                        touches_outer_ocean = true;
                    }
                }
                for (int d = 0; d < 4; ++d) {
                    const int nx = cur.x + kDx4[d];
                    const int ny = cur.y + kDy4[d];
                    if (!grid.in_bounds(nx, ny)) {
                        continue;
                    }
                    const std::size_t nidx = cell_idx(nx, ny, w);
                    if (visited[nidx] == 0u && grid.get(nx, ny) == GridCellKind::Bridge) {
                        visited[nidx] = 1u;
                        q.push(Point{nx, ny});
                    }
                }
            }
            if (touches_outer_ocean) {
                for (const Point& pt : comp) {
                    mask[cell_idx(pt.x, pt.y, w)] = 1u;
                }
            }
        }
    }
    return mask;
}

std::set<std::pair<int, int>> build_dock_safety_apron(
    const GridData& grid,
    const std::set<std::pair<int, int>>& forbidden_dock,
    int apron_radius) {
    std::set<std::pair<int, int>> apron;
    if (grid.empty() || forbidden_dock.empty() || apron_radius <= 0) {
        return apron;
    }
    const int rad = std::clamp(apron_radius, 1, 12);
    const bool has_elev = grid.has_elevation();
    for (const auto& [dx0, dy0] : forbidden_dock) {
        if (!grid.in_bounds(dx0, dy0)) {
            continue;
        }
        const std::uint8_t base_elev = has_elev ? grid.elevation_at(dx0, dy0) : 0u;
        for (int dy = -rad; dy <= rad; ++dy) {
            for (int dx = -rad; dx <= rad; ++dx) {
                const int nx = dx0 + dx;
                const int ny = dy0 + dy;
                if (!grid.in_bounds(nx, ny)) {
                    continue;
                }
                const std::pair<int, int> key{nx, ny};
                if (forbidden_dock.find(key) != forbidden_dock.end()) {
                    continue;
                }
                if (has_elev && grid.elevation_at(nx, ny) != base_elev &&
                    grid.elevation_at(nx, ny) > 1u) {
                    continue;
                }
                apron.insert(key);
            }
        }
    }
    return apron;
}

DockDepartureResult find_dock_departure(const DockDepartureGridInput& input,
                                        Point start,
                                        const ObstacleSnapshot* obstacles) {
    DockDepartureResult out{};
    out.requested_start = start;
    out.snapped_origin = start;
    out.exit_cell = start;

    if (input.grid == nullptr || input.grid->empty()) {
        out.failure_reason = "EmptyGrid";
        return out;
    }
    const GridData& grid = *input.grid;
    const int w = grid.width;
    const int h = grid.height;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    std::vector<std::uint8_t> dock_mask =
        (input.dock_mask.size() == n) ? input.dock_mask : infer_coastal_dock_mask(grid);
    for (int gy = 0; gy < h; ++gy) {
        for (int gx = 0; gx < w; ++gx) {
            if (dock_mask[cell_idx(gx, gy, w)] != 0u) {
                out.forbidden_dock.insert({gx, gy});
            }
        }
    }
    out.safety_apron = build_dock_safety_apron(grid, out.forbidden_dock, input.apron_radius_cells);

    auto in_dock = [&](int gx, int gy) noexcept -> bool {
        return grid.in_bounds(gx, gy) && dock_mask[cell_idx(gx, gy, w)] != 0u;
    };

    if (!in_dock(start.x, start.y)) {
        out.started_on_dock = false;
        out.found = true;
        return out;
    }
    out.started_on_dock = true;

    const bool has_elev = grid.has_elevation();
    const std::uint8_t start_elev = has_elev ? grid.elevation_at(start.x, start.y) : 0u;

    auto walkable_dock = [&](int gx, int gy) noexcept -> bool {
        return in_dock(gx, gy) && is_flat_walkable_cell(grid, gx, gy, obstacles);
    };

    // 起点若落在不可行走码头格（如摊位/灯柱/栏杆），在同高程层 snap_radius 内吸附到最近可行走桥面格。
    Point origin = start;
    if (!walkable_dock(origin.x, origin.y)) {
        const double max_snap = static_cast<double>(std::max(1, input.snap_radius_cells));
        double best_dist = kInfCost;
        bool snapped = false;
        for (const auto& [gx, gy] : out.forbidden_dock) {
            if (!walkable_dock(gx, gy)) {
                continue;
            }
            if (has_elev && grid.elevation_at(gx, gy) != start_elev) {
                continue;
            }
            const double d = std::hypot(static_cast<double>(gx - start.x),
                                        static_cast<double>(gy - start.y));
            if (d <= max_snap + 1e-9 && d + 1e-9 < best_dist) {
                best_dist = d;
                origin = Point{gx, gy};
                snapped = true;
            }
        }
        if (!snapped) {
            out.found = false;
            out.failure_reason = "DockStartIsolated";
            return out;
        }
    }
    out.snapped_origin = origin;

    const std::vector<double> clearance =
        (input.clearance_m.size() == n)
            ? input.clearance_m
            : compute_grid_clearance_m(grid, input.meters_per_cell, obstacles);
    const bool has_beach_mask = (input.beach_mask.size() == n);

    auto is_dry_beach_exit = [&](int gx, int gy) noexcept -> bool {
        if (!grid.in_bounds(gx, gy) || in_dock(gx, gy)) {
            return false;
        }
        if (obstacles != nullptr && obstacles->is_blocked(gx, gy)) {
            return false;
        }
        if (grid.get(gx, gy) != GridCellKind::Walkable) {
            return false;
        }
        if (has_beach_mask) {
            return input.beach_mask[cell_idx(gx, gy, w)] != 0u;
        }
        return !has_elev || grid.elevation_at(gx, gy) <= 1u;
    };

    auto span = [&](int gx, int gy, int sdx, int sdy) noexcept -> int {
        const std::uint8_t base_e = has_elev ? grid.elevation_at(gx, gy) : 0u;
        int count = 0;
        while (count < kDockFlankProbeLimit) {
            const int px = gx + (count + 1) * sdx;
            const int py = gy + (count + 1) * sdy;
            if (!walkable_dock(px, py)) {
                break;
            }
            if (has_elev && grid.elevation_at(px, py) != base_e) {
                break;
            }
            ++count;
        }
        return count;
    };

    std::vector<double> costs(n, kInfCost);
    std::vector<int> parent(n, -1);

    struct QueueItem {
        double cost = 0.0;
        int idx = 0;
        bool operator>(const QueueItem& rhs) const noexcept {
            return cost > rhs.cost;
        }
    };
    std::priority_queue<QueueItem, std::vector<QueueItem>, std::greater<QueueItem>> pq;
    const std::size_t origin_idx = cell_idx(origin.x, origin.y, w);
    costs[origin_idx] = 0.0;
    pq.push(QueueItem{0.0, static_cast<int>(origin_idx)});

    int best_exit_idx = -1;
    double best_exit_cost = kInfCost;

    while (!pq.empty()) {
        const QueueItem cur = pq.top();
        pq.pop();
        const auto cidx = static_cast<std::size_t>(cur.idx);
        if (cur.cost > costs[cidx] + 1e-6) {
            continue;
        }
        if (cur.cost >= best_exit_cost - 1e-6) {
            break;
        }
        const int cx = cur.idx % w;
        const int cy = cur.idx / w;
        const std::uint8_t cur_e = has_elev ? grid.elevation_at(cx, cy) : 0u;

        for (int d = 0; d < 4; ++d) {
            const int dx = kDx4[d];
            const int dy = kDy4[d];
            const int nx = cx + dx;
            const int ny = cy + dy;
            if (!grid.in_bounds(nx, ny)) {
                continue;
            }
            if (obstacles != nullptr &&
                (obstacles->is_blocked(nx, ny) || obstacles->is_step_blocked(cx, cy, nx, ny))) {
                continue;
            }
            const bool next_is_dock = in_dock(nx, ny);
            if (next_is_dock) {
                if (!walkable_dock(nx, ny)) {
                    continue;
                }
                if (has_elev) {
                    const double elev_c = elevation_step_extra_cost(cur_e, grid.elevation_at(nx, ny));
                    if (!std::isfinite(elev_c)) {
                        continue;
                    }
                }
            } else {
                if (!is_dry_beach_exit(nx, ny)) {
                    continue;
                }
                if (has_elev) {
                    const double elev_c = elevation_step_extra_cost(cur_e, grid.elevation_at(nx, ny));
                    if (!std::isfinite(elev_c)) {
                        continue;
                    }
                }
            }

            const std::size_t nidx = cell_idx(nx, ny, w);
            double step_cost = kDockStepBaseCost;
            if (next_is_dock) {
                // 强烈偏向桥面/甲板中心线，重罚贴栏杆/贴摊位边格 (flank==0) 与低净空 (<0.50m) 格。
                const int flank = std::min(span(nx, ny, dy, -dx), span(nx, ny, -dy, dx));
                if (flank == 0) {
                    step_cost += kDockZeroFlankPenalty;
                } else {
                    step_cost -= static_cast<double>(std::min(flank, kDockOpenFlankBonusCap)) *
                                 kDockOpenFlankBonusPerCell;
                }
                if (clearance[nidx] < kDockLowClearanceThreshM) {
                    step_cost += kDockLowClearancePenalty;
                }
            }

            const double next_cost = cur.cost + step_cost;
            if (next_cost >= costs[nidx] - 1e-6) {
                continue;
            }
            costs[nidx] = next_cost;
            parent[nidx] = cur.idx;
            if (next_is_dock) {
                pq.push(QueueItem{next_cost, static_cast<int>(nidx)});
            } else if (next_cost < best_exit_cost) {
                best_exit_cost = next_cost;
                best_exit_idx = static_cast<int>(nidx);
            }
        }
    }

    if (best_exit_idx < 0) {
        out.found = false;
        out.failure_reason = "DockExitMissing";
        return out;
    }

    out.found = true;
    out.total_cost = best_exit_cost;
    out.exit_cell = Point{best_exit_idx % w, best_exit_idx / w};
    std::vector<Point> rev;
    int trace = best_exit_idx;
    while (trace >= 0) {
        const Point pt{trace % w, trace / w};
        rev.push_back(pt);
        if (in_dock(pt.x, pt.y)) {
            out.departure_exempt.insert({pt.x, pt.y});
        }
        if (static_cast<std::size_t>(trace) == origin_idx) {
            break;
        }
        trace = parent[static_cast<std::size_t>(trace)];
    }
    std::reverse(rev.begin(), rev.end());
    out.path = std::move(rev);
    return out;
}

void apply_dock_apron_policy(WeightedTraversableGrid& grid,
                             const DockDepartureResult& dep,
                             bool forbid_dock_cells,
                             bool exempt_departure_path,
                             double apron_penalty) {
    if (grid.empty()) {
        return;
    }
    if (forbid_dock_cells) {
        for (const auto& [gx, gy] : dep.forbidden_dock) {
            if (!grid.in_bounds(gx, gy)) {
                continue;
            }
            if (exempt_departure_path && dep.is_exempt_for_departure(gx, gy)) {
                continue;
            }
            grid.set_cell_kind(gx, gy, GridCellKind::Blocked);
        }
    }
    if (std::isfinite(apron_penalty) && apron_penalty > 0.0) {
        for (const auto& [gx, gy] : dep.safety_apron) {
            if (!grid.in_bounds(gx, gy) || !grid.is_walkable(gx, gy)) {
                continue;
            }
            grid.raise_soft_cost(gx, gy, apron_penalty);
        }
    }
}

} // namespace petit::nav
