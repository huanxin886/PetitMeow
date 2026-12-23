#include "orchard_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/woodcutting_tuning_profile.hpp"

namespace petit::nav {

// ---------------------------------------------------------------------------
// OrchardRoute
// ---------------------------------------------------------------------------

double OrchardRoute::estimate_spacing(const std::vector<OrchardPoint>& pts) {
    if (pts.size() < 2) return kOrchardDefaultSpacing;
    std::vector<double> nearest;
    nearest.reserve(pts.size());
    for (std::size_t i = 0; i < pts.size(); ++i) {
        double best = 1e9;
        for (std::size_t j = 0; j < pts.size(); ++j) {
            if (i == j) continue;
            best = std::min(best, pts[i].dist(pts[j]));
        }
        if (best >= kOrchardMinTreeDist && best <= 120.0) {
            nearest.push_back(best);
        }
    }
    if (nearest.empty()) return kOrchardDefaultSpacing;
    const auto& ocfg = active_orchard_profile();
    return std::clamp(common::median_small(nearest), ocfg.spacing_clamp_min, ocfg.spacing_clamp_max);
}

OrchardRoute OrchardRoute::from_selection(const OrchardSelection& sel,
                                          int heading_dir,
                                          const std::vector<OrchardPoint>& unselected_obstacles) {
    OrchardRoute r;
    r.heading = (heading_dir < 0) ? kOrchardHeadingSouth : kOrchardHeadingNorth;
    r.spacing = estimate_spacing(sel.trees);
    r.trees.reserve(sel.trees.size());
    for (std::size_t i = 0; i < sel.trees.size(); ++i) {
        OrchardTree t;
        t.index = static_cast<int>(i);
        t.center = sel.trees[i];
        t.side = 1;
        r.trees.push_back(t);
    }
    r.obstacle_trees.reserve(unselected_obstacles.size());
    for (std::size_t i = 0; i < unselected_obstacles.size(); ++i) {
        OrchardTree obs;
        obs.index = -1 - static_cast<int>(i);
        obs.center = unselected_obstacles[i];
        obs.side = 1;
        r.obstacle_trees.push_back(obs);
    }
    return r;
}

std::vector<OrchardTree> OrchardRoute::all_trees_with_obstacles() const {
    std::vector<OrchardTree> all = trees;
    all.insert(all.end(), obstacle_trees.begin(), obstacle_trees.end());
    return all;
}

bool OrchardRoute::near_target(const OrchardPoint& pos, const OrchardTree& target) const noexcept {
    const auto& ocfg = active_orchard_profile();
    const auto all = all_trees_with_obstacles();
    return pos.dist(target.stand(spacing)) <= ocfg.near_target_dist &&
           OrchardTerrain::aligned_to_tree(pos, target, spacing, all);
}

bool OrchardRoute::correctable(const OrchardPoint& pos,
                               const OrchardTree& target,
                               const OrchardTerrain& terrain) const noexcept {
    const auto& ocfg = active_orchard_profile();
    const OrchardPoint stand = target.stand(spacing);
    return pos.dist(stand) <= ocfg.correctable_dist && terrain.clear_segment(pos, stand, false);
}

bool OrchardRoute::correctable_landing(const OrchardPoint& start,
                                       const OrchardPoint& goal,
                                       const OrchardPoint& landed,
                                       const OrchardTerrain& terrain) const noexcept {
    if (!terrain.clear_segment(start, landed, false) ||
        !terrain.clear_segment(landed, goal, false)) {
        return false;
    }
    const double px = goal.x - start.x;
    const double py = goal.y - start.y;
    const double p2 = px * px + py * py;
    const double mx = landed.x - start.x;
    const double my = landed.y - start.y;
    const double m_len = std::hypot(mx, my);
    if (p2 < 1e-6 || m_len < 2.0) {
        return false;
    }
    // complex division (mx + i*my) / (px + i*py)
    const double ratio_re = (mx * px + my * py) / p2;
    const double ratio_im = (my * px - mx * py) / p2;
    if (landed.dist(goal) > 24.0) {
        const double p_len = std::sqrt(p2);
        if (m_len < 4.0 || p_len > 46.0 || ratio_re >= 1.0) {
            return false;
        }
    }
    return (ratio_re >= 0.05 && ratio_re <= 1.9 &&
            std::abs(ratio_im) <= std::min(0.2, ratio_re * 0.3));
}

std::optional<OrchardLaneStep> OrchardRoute::plan_fast_lane_step(int current_idx,
                                                                 int next_idx,
                                                                 const OrchardPoint& at,
                                                                 const OrchardTerrain& terrain,
                                                                 bool wood_received) const {
    if (!wood_received) return std::nullopt;
    if (current_idx < 0 || next_idx < 0 ||
        static_cast<std::size_t>(current_idx) >= trees.size() ||
        static_cast<std::size_t>(next_idx) >= trees.size() ||
        current_idx == next_idx) {
        return std::nullopt;
    }
    const OrchardTree& cur = trees[static_cast<std::size_t>(current_idx)];
    const OrchardTree& nxt = trees[static_cast<std::size_t>(next_idx)];
    if (cur.side != nxt.side) return std::nullopt;

    const auto& ocfg = active_orchard_profile();
    const double dx = nxt.center.x - cur.center.x;
    const double dy = nxt.center.y - cur.center.y;
    if (std::abs(dx) > ocfg.same_col_dx_max ||
        std::abs(dy) < ocfg.same_col_dy_min ||
        std::abs(dy) > ocfg.same_col_dy_max) {
        return std::nullopt;
    }
    const OrchardPoint goal = nxt.stand(std::max(spacing, kOrchardDefaultSpacing));
    if (!terrain.clear_segment(at, goal, false)) {
        return std::nullopt;
    }
    const auto all = all_trees_with_obstacles();
    if (!OrchardTerrain::clear_of_neighbours(goal, nxt, all)) {
        return std::nullopt;
    }
    // 单段快速直走上限默认 1100ms（PR #957），随后必须开地图核对实测落点。
    const double dist_px = std::abs(goal.y - at.y);
    const double speed_px_per_s = ocfg.fast_lane_speed_px_per_s;
    const int dur_ms = std::clamp(
        static_cast<int>(std::lround((dist_px / speed_px_per_s) * 1000.0)),
        ocfg.fast_lane_min_ms,
        ocfg.fast_lane_max_ms);
    OrchardLaneStep step;
    step.target_index = next_idx;
    step.goal = goal;
    step.direction = (dy < 0.0) ? kOrchardHeadingNorth : kOrchardHeadingSouth;
    step.duration_ms = dur_ms;
    return step;
}

std::optional<int> OrchardRoute::select_successor(int current_idx,
                                                  const std::vector<bool>& done,
                                                  const OrchardTerrain& terrain) const {
    if (current_idx < 0 || static_cast<std::size_t>(current_idx) >= trees.size()) {
        return std::nullopt;
    }
    const OrchardTree& cur = trees[static_cast<std::size_t>(current_idx)];
    const OrchardPoint cur_stand = cur.stand(spacing);

    // 优先级 1：同列相邻（dx <= 9, 24 <= |dy| <= 46, 路径步数 <= 15），优先沿 heading 方向
    int best_same_col = -1;
    double best_same_score = 1e9;
    // 优先级 2：跨列相邻（|dy| <= 13, 28 <= |dx| <= 50, 路径步数 <= 15）
    int best_across = -1;
    double best_across_score = 1e9;
    // 优先级 3：全局最近未完成树（按 Dijkstra 路径代价）
    int best_global = -1;
    double best_global_cost = 1e9;

    const auto& ocfg = active_orchard_profile();
    const auto all_trees = all_trees_with_obstacles();
    for (std::size_t i = 0; i < trees.size(); ++i) {
        if (i == static_cast<std::size_t>(current_idx)) continue;
        if (i < done.size() && done[i]) continue;
        const OrchardTree& cand = trees[i];
        const auto plan = terrain.next_stop(cur_stand, cand, all_trees, spacing, false);
        if (!plan.reachable) continue;

        const double dx = cand.center.x - cur.center.x;
        const double dy = cand.center.y - cur.center.y;
        const double adx = std::abs(dx);
        const double ady = std::abs(dy);
        const bool short_path = (plan.path.size() <= 15);

        if (short_path && adx <= ocfg.same_col_dx_max &&
            ady >= ocfg.same_col_dy_min && ady <= ocfg.same_col_dy_max) {
            // heading == +1 (north -> 地图 y 减小)，heading == -1 (south -> 地图 y 增大)
            const bool along_heading = (heading > 0) ? (dy < 0.0) : (dy > 0.0);
            const double score = plan.cost + (along_heading ? 0.0 : 20.0);
            if (score < best_same_score) {
                best_same_score = score;
                best_same_col = static_cast<int>(i);
            }
        } else if (short_path && ady <= ocfg.across_dy_max &&
                   adx >= ocfg.across_dx_min && adx <= ocfg.across_dx_max) {
            if (plan.cost < best_across_score) {
                best_across_score = plan.cost;
                best_across = static_cast<int>(i);
            }
        }

        if (plan.cost < best_global_cost) {
            best_global_cost = plan.cost;
            best_global = static_cast<int>(i);
        }
    }

    if (best_same_col >= 0) return best_same_col;
    if (best_across >= 0) return best_across;
    if (best_global >= 0) return best_global;
    return std::nullopt;
}

OrchardStepDirective OrchardRoute::plan_step(const OrchardPoint& pos,
                                             const OrchardTree& target,
                                             const OrchardTerrain& terrain,
                                             bool stalled,
                                             const std::optional<OrchardPoint>& last_stand) const {
    OrchardStepDirective dir;
    if (near_target(pos, target)) {
        dir.kind = OrchardStepDirective::Kind::Arrived;
        dir.facing_steps = (target.side > 0) ? 1 : -1;
        return dir;
    }

    // 若当前陷入非可行区或卡顿，优先尝试局部单步绕行或经 isolated_tint 撤回 last_stand
    if (stalled) {
        if (last_stand.has_value() && pos.dist(*last_stand) > 4.0) {
            if (terrain.clear_segment(pos, *last_stand, true)) {
                dir.kind = OrchardStepDirective::Kind::Depart;
                dir.delta = {last_stand->x - pos.x, last_stand->y - pos.y};
                return dir;
            }
        }
        const OrchardPoint stand = target.stand(spacing);
        const double vx = stand.x - pos.x;
        const double vy = stand.y - pos.y;
        const double vlen = std::hypot(vx, vy);
        if (vlen > 1e-3) {
            const double px = -vy / vlen * 18.0;
            const double py = vx / vlen * 18.0;
            const OrchardPoint left_detour{pos.x + px, pos.y + py};
            const OrchardPoint right_detour{pos.x - px, pos.y - py};
            if (terrain.is_walkable(left_detour, false)) {
                dir.kind = OrchardStepDirective::Kind::Detour;
                dir.delta = {px, py};
                return dir;
            }
            if (terrain.is_walkable(right_detour, false)) {
                dir.kind = OrchardStepDirective::Kind::Detour;
                dir.delta = {-px, -py};
                return dir;
            }
        }
    }

    // 近距离微调与刹车
    const auto& ocfg = active_orchard_profile();
    const OrchardPoint stand = target.stand(spacing);
    const double d_stand = pos.dist(stand);
    if (d_stand <= ocfg.realign_dist && terrain.clear_segment(pos, stand, false)) {
        dir.kind = (d_stand <= ocfg.brake_dist) ? OrchardStepDirective::Kind::Brake
                                                : OrchardStepDirective::Kind::Realign;
        const double scale = (dir.kind == OrchardStepDirective::Kind::Brake) ? ocfg.brake_scale : 1.0;
        dir.delta = {(stand.x - pos.x) * scale, (stand.y - pos.y) * scale};
        dir.facing_steps = (target.side > 0) ? 1 : -1;
        return dir;
    }

    const auto all_trees = all_trees_with_obstacles();
    const auto plan = terrain.next_stop(pos, target, all_trees, spacing, false);
    if (!plan.reachable || plan.path.empty()) {
        dir.kind = OrchardStepDirective::Kind::Blocked;
        return dir;
    }

    // 从当前点沿 Dijkstra 路径取最远直线无阻航点（单段上限默认 48px）
    const double max_wp = ocfg.max_waypoint_px;
    OrchardPoint waypoint = plan.goal;
    for (std::size_t i = plan.path.size(); i > 1; --i) {
        const OrchardPoint& cand = plan.path[i - 1];
        if (pos.dist(cand) <= max_wp && terrain.clear_segment(pos, cand, false)) {
            waypoint = cand;
            break;
        }
    }
    if (pos.dist(waypoint) > max_wp) {
        const double d = pos.dist(waypoint);
        waypoint = {pos.x + (waypoint.x - pos.x) * (max_wp / d),
                    pos.y + (waypoint.y - pos.y) * (max_wp / d)};
    }
    dir.kind = OrchardStepDirective::Kind::Approach;
    dir.delta = {waypoint.x - pos.x, waypoint.y - pos.y};
    return dir;
}

OrchardStepDirective OrchardRoute::plan_front_pickup(const OrchardPoint& pos,
                                                     const OrchardTree& target) const noexcept {
    OrchardStepDirective dir;
    dir.kind = OrchardStepDirective::Kind::FrontPickup;
    const OrchardPoint front{target.foot().x - static_cast<double>(target.side) * 4.0,
                             target.foot().y};
    dir.delta = {front.x - pos.x, front.y - pos.y};
    return dir;
}

} // namespace petit::nav
