#include "petit/nav/session_obstacle_overlay.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "petit/nav/island_cache.hpp"

namespace petit::nav {

namespace {

void add_box_3x3(const GridData& grid,
                 int cx,
                 int cy,
                 std::set<std::pair<int, int>>& out) {
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int nx = cx + dx;
            const int ny = cy + dy;
            if (grid.in_bounds(nx, ny)) {
                out.insert({nx, ny});
            }
        }
    }
}

bool is_walkable_cell(const GridData& grid, int gx, int gy) noexcept {
    return grid.in_bounds(gx, gy) && cell_is_walkable(grid.get(gx, gy));
}

bool is_narrow_corridor_interior(const GridData& grid, int gx, int gy) noexcept {
    if (!is_walkable_cell(grid, gx, gy)) {
        return false;
    }
    const bool l_walk = is_walkable_cell(grid, gx - 1, gy);
    const bool r_walk = is_walkable_cell(grid, gx + 1, gy);
    const bool u_walk = is_walkable_cell(grid, gx, gy - 1);
    const bool d_walk = is_walkable_cell(grid, gx, gy + 1);
    // 水平 1 格窄道（上下双侧封死、左右畅通）或垂直 1 格窄道（左右双侧封死、上下畅通）。
    const bool horiz_choke = l_walk && r_walk && !u_walk && !d_walk;
    const bool vert_choke = u_walk && d_walk && !l_walk && !r_walk;
    return horiz_choke || vert_choke;
}

bool is_adjacent_step_valid(const GridData& grid, const DirectedGridStep& step) noexcept {
    if (!grid.in_bounds(step.from_gx, step.from_gy) ||
        !grid.in_bounds(step.to_gx, step.to_gy)) {
        return false;
    }
    const int dx = std::abs(step.to_gx - step.from_gx);
    const int dy = std::abs(step.to_gy - step.from_gy);
    return (dx <= 1 && dy <= 1) && (dx != 0 || dy != 0);
}

} // namespace

std::set<std::pair<int, int>> compute_protected_obstacle_cells(
    const GridData& grid,
    const SessionObstacleOverlayConfig& cfg) {
    std::set<std::pair<int, int>> prot;
    if (grid.empty()) {
        return prot;
    }
    const int w = grid.width;
    const int h = grid.height;

    for (const auto& pt : cfg.retreat_cells) {
        if (grid.in_bounds(pt.x, pt.y)) {
            prot.insert({pt.x, pt.y});
        }
    }
    for (const auto& pt : cfg.stair_endpoints) {
        if (grid.in_bounds(pt.x, pt.y)) {
            add_box_3x3(grid, pt.x, pt.y, prot);
        }
    }

    constexpr int kDx4[4] = {1, -1, 0, 0};
    constexpr int kDy4[4] = {0, 0, 1, -1};

    // 1. 保护桥梁本体及桥头出入口 3x3，与跳跃/台阶/高程楼梯两端 3x3。
    const bool has_elev = grid.has_elevation();
    for (int gy = 0; gy < h; ++gy) {
        for (int gx = 0; gx < w; ++gx) {
            const GridCellKind kind = grid.get(gx, gy);
            if (cfg.protect_bridge_entrances && kind == GridCellKind::Bridge) {
                prot.insert({gx, gy});
                for (int d = 0; d < 4; ++d) {
                    const int nx = gx + kDx4[d];
                    const int ny = gy + kDy4[d];
                    if (grid.in_bounds(nx, ny) &&
                        grid.get(nx, ny) == GridCellKind::Walkable) {
                        add_box_3x3(grid, gx, gy, prot);
                        add_box_3x3(grid, nx, ny, prot);
                    }
                }
            }
            if (cfg.protect_elevation_stairs) {
                if (kind == GridCellKind::Cliff1 || kind == GridCellKind::NarrowRiver) {
                    add_box_3x3(grid, gx, gy, prot);
                }
                if (has_elev && cell_is_walkable(kind)) {
                    const std::uint8_t e0 = grid.elevation_at(gx, gy);
                    for (int d = 0; d < 4; ++d) {
                        const int nx = gx + kDx4[d];
                        const int ny = gy + kDy4[d];
                        if (!is_walkable_cell(grid, nx, ny)) {
                            continue;
                        }
                        const std::uint8_t e1 = grid.elevation_at(nx, ny);
                        const int diff = std::abs(static_cast<int>(e1) - static_cast<int>(e0));
                        // 1 层台地台阶/楼梯跃迁（高程 >= 2 与相邻层差 1）两端均加 3x3 保护。
                        if (diff == 1 && std::max(e0, e1) >= 2u) {
                            add_box_3x3(grid, gx, gy, prot);
                            add_box_3x3(grid, nx, ny, prot);
                        }
                    }
                }
            }
        }
    }

    // 2. 保护 1 格窄通道本体及两端出入口 3x3，防止单格堵死整条咽喉通道。
    if (cfg.protect_narrow_channels) {
        std::vector<std::uint8_t> choke(
            static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0u);
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (is_narrow_corridor_interior(grid, gx, gy)) {
                    choke[static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(gx)] = 1u;
                }
            }
        }
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (choke[static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(gx)] == 0u) {
                    continue;
                }
                prot.insert({gx, gy});
                for (int d = 0; d < 4; ++d) {
                    const int nx = gx + kDx4[d];
                    const int ny = gy + kDy4[d];
                    if (!is_walkable_cell(grid, nx, ny)) {
                        continue;
                    }
                    const bool neighbor_is_choke =
                        choke[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                              static_cast<std::size_t>(nx)] != 0u;
                    if (!neighbor_is_choke) {
                        // 窄通道与开阔区衔接处为通道出入口：两端 3x3 全部纳入豁免保护。
                        add_box_3x3(grid, gx, gy, prot);
                        add_box_3x3(grid, nx, ny, prot);
                    }
                }
            }
        }
    }

    return prot;
}

SessionObstacleOverlay::SessionObstacleOverlay(GridData grid, SessionObstacleOverlayConfig config)
    : grid_(std::move(grid)),
      config_(std::move(config)),
      confirmation_count_(std::max(1, config_.confirmation_count)) {
    protected_cells_ = compute_protected_obstacle_cells(grid_, config_);
    std::lock_guard<std::mutex> lock(mu_);
    load_persisted_locked();
}

Result<ObstacleSnapshot> SessionObstacleOverlay::record(
    const ObstacleContact& hit,
    const std::set<std::pair<int, int>>& confirmed_free,
    std::int64_t now_ms) {
    if (grid_.empty() || !grid_.in_bounds(hit.hit_gx, hit.hit_gy)) {
        return Result<ObstacleSnapshot>::failure("动态障碍中心格越界或栅格为空");
    }
    if (hit.radius < 0 || hit.radius > 1) {
        return Result<ObstacleSnapshot>::failure("动态障碍 radius 必须为 0 或 1");
    }
    if (hit.expires_at_ms <= now_ms) {
        return Result<ObstacleSnapshot>::failure("动态障碍 expires_at_ms 必须晚于当前时刻");
    }
    if (hit.evidence_id.empty()) {
        return Result<ObstacleSnapshot>::failure("动态障碍 evidence_id 不能为空");
    }
    if (hit.soft_seconds.has_value()) {
        const double s = *hit.soft_seconds;
        if (!std::isfinite(s) || s <= 0.0 || hit.scope != ObstacleBlockScope::Sweep) {
            return Result<ObstacleSnapshot>::failure("软障碍惩罚必须为正有限值且仅限 Sweep 作用域");
        }
    }

    std::lock_guard<std::mutex> lock(mu_);
    (void)expire_locked(now_ms);

    const std::pair<int, int> hit_key{hit.hit_gx, hit.hit_gy};
    std::vector<Point> cells;
    cells.reserve(static_cast<std::size_t>((2 * hit.radius + 1) * (2 * hit.radius + 1)));
    for (int dy = -hit.radius; dy <= hit.radius; ++dy) {
        for (int dx = -hit.radius; dx <= hit.radius; ++dx) {
            const int nx = hit.hit_gx + dx;
            const int ny = hit.hit_gy + dy;
            if (!grid_.in_bounds(nx, ny)) {
                continue;
            }
            const std::pair<int, int> key{nx, ny};
            if (confirmed_free.find(key) != confirmed_free.end()) {
                continue;
            }
            // 受保护 3x3 豁免区：禁止邻域外扩或软惩罚覆盖；且中心格即使命中也绝不落盘持久化。
            if (protected_cells_.find(key) != protected_cells_.end() &&
                (key != hit_key || hit.soft_seconds.has_value())) {
                continue;
            }
            cells.push_back(Point{nx, ny});
        }
    }

    if (!cells.empty() && confirmed_free.find(hit_key) == confirmed_free.end()) {
        entries_.push_back(Entry{hit, std::move(cells)});
        ++version_;
        if (!hit.soft_seconds.has_value() && hit.scope == ObstacleBlockScope::Session) {
            save_persisted_locked();
        }
    }
    return Result<ObstacleSnapshot>::success(snapshot_locked(now_ms));
}

Result<bool> SessionObstacleOverlay::block_directed_step(const DirectedGridStep& step) {
    if (grid_.empty() || !is_adjacent_step_valid(grid_, step)) {
        return Result<bool>::failure("有向步进边越界或非相邻格");
    }
    std::lock_guard<std::mutex> lock(mu_);
    unblocked_steps_.erase(step);
    if (!blocked_steps_.insert(step).second) {
        return Result<bool>::success(false);
    }
    ++version_;
    if (!config_.persistence_path.empty()) {
        save_persisted_locked();
    }
    return Result<bool>::success(true);
}

bool SessionObstacleOverlay::unblock_directed_step(const DirectedGridStep& step) {
    std::lock_guard<std::mutex> lock(mu_);
    if (blocked_steps_.erase(step) == 0u) {
        return false;
    }
    unblocked_steps_.insert(step);
    ++version_;
    if (!config_.persistence_path.empty()) {
        save_persisted_locked();
    }
    return true;
}

ObstacleSnapshot SessionObstacleOverlay::snapshot(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    return snapshot_locked(now_ms);
}

int SessionObstacleOverlay::decay_expired(std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    return expire_locked(now_ms);
}

void SessionObstacleOverlay::end_sweep() {
    std::lock_guard<std::mutex> lock(mu_);
    const auto prev = entries_.size();
    std::erase_if(entries_, [](const Entry& e) {
        return e.contact.scope == ObstacleBlockScope::Sweep;
    });
    if (entries_.size() != prev) {
        ++version_;
    }
}

void SessionObstacleOverlay::reset_session(bool keep_persisted) {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.clear();
    blocked_steps_.clear();
    unblocked_steps_.clear();
    if (keep_persisted) {
        load_persisted_locked();
    }
    ++version_;
}

bool SessionObstacleOverlay::is_protected(int gx, int gy) const noexcept {
    return protected_cells_.find({gx, gy}) != protected_cells_.end();
}

std::size_t SessionObstacleOverlay::protected_cell_count() const noexcept {
    return protected_cells_.size();
}

std::int64_t SessionObstacleOverlay::version() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return version_;
}

int SessionObstacleOverlay::session_hit_count(int gx, int gy, std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    (void)expire_locked(now_ms);
    int hits = 0;
    for (const auto& entry : entries_) {
        if (entry.contact.soft_seconds.has_value() ||
            entry.contact.scope != ObstacleBlockScope::Session) {
            continue;
        }
        if (entry.contact.evidence_id == kPersistedEvidenceId) {
            for (const auto& c : entry.cells) {
                if (c.x == gx && c.y == gy) {
                    return confirmation_count_;
                }
            }
            continue;
        }
        if (entry.contact.hit_gx == gx && entry.contact.hit_gy == gy) {
            ++hits;
        }
    }
    return hits;
}

int SessionObstacleOverlay::expire_locked(std::int64_t now_ms) {
    const auto prev = entries_.size();
    std::erase_if(entries_, [now_ms](const Entry& e) {
        return e.contact.expires_at_ms <= now_ms;
    });
    const int removed = static_cast<int>(prev - entries_.size());
    if (removed > 0) {
        ++version_;
    }
    return removed;
}

ObstacleSnapshot SessionObstacleOverlay::snapshot_locked(std::int64_t now_ms) {
    (void)expire_locked(now_ms);
    ObstacleSnapshot snap{};
    snap.island_id = config_.island_id;
    snap.map_revision = config_.map_revision;
    snap.version = version_;
    snap.blocked_steps = blocked_steps_;
    for (const auto& entry : entries_) {
        for (const auto& cell : entry.cells) {
            const std::pair<int, int> key{cell.x, cell.y};
            if (entry.contact.soft_seconds.has_value()) {
                auto& cur = snap.soft_seconds[key];
                cur = std::max(cur, *entry.contact.soft_seconds);
            } else {
                snap.blocked_cells.insert(key);
            }
        }
    }
    return snap;
}

void SessionObstacleOverlay::load_persisted_locked() {
    if (config_.persistence_path.empty()) {
        return;
    }
    auto loaded_res = load_learned_obstacles(config_.persistence_path);
    if (!loaded_res.ok()) {
        return;
    }
    const LearnedObstaclesData& saved = loaded_res.value;
    // 严格校验岛屿与地图代次：地图重建或换岛后绝不沿用过期障碍。
    if (!config_.island_id.empty() && saved.island_id != config_.island_id) {
        return;
    }
    if (saved.map_revision != config_.map_revision) {
        return;
    }

    std::vector<Point> valid_cells;
    valid_cells.reserve(saved.cells.size());
    std::set<std::pair<int, int>> dedup_cells;
    for (const auto& pt : saved.cells) {
        if (!grid_.in_bounds(pt.x, pt.y)) {
            continue;
        }
        const std::pair<int, int> key{pt.x, pt.y};
        if (protected_cells_.find(key) != protected_cells_.end()) {
            continue;
        }
        if (dedup_cells.insert(key).second) {
            valid_cells.push_back(pt);
        }
    }
    for (const auto& step : saved.blocked_steps) {
        if (is_adjacent_step_valid(grid_, step)) {
            blocked_steps_.insert(step);
        }
    }
    if (!valid_cells.empty()) {
        ObstacleContact persisted_contact{};
        persisted_contact.hit_gx = valid_cells.front().x;
        persisted_contact.hit_gy = valid_cells.front().y;
        persisted_contact.radius = 0;
        persisted_contact.scope = ObstacleBlockScope::Session;
        persisted_contact.expires_at_ms = std::numeric_limits<std::int64_t>::max();
        persisted_contact.evidence_id = std::string(kPersistedEvidenceId);
        entries_.push_back(Entry{std::move(persisted_contact), std::move(valid_cells)});
    }
    if (!dedup_cells.empty() || !blocked_steps_.empty()) {
        ++version_;
    }
}

void SessionObstacleOverlay::save_persisted_locked() {
    if (config_.persistence_path.empty()) {
        return;
    }
    // 仅持久化确认次数 >= confirmation_count 的单格中心（以及已加载的旧持久格），
    // 彻底杜绝单次亮沙滩光流误检把 3x3 写死成不可恢复的屏障；同时剔除所有 3x3 豁免保护格。
    std::set<std::pair<int, int>> persisted;
    std::map<std::pair<int, int>, int> hit_counts;
    for (const auto& entry : entries_) {
        if (entry.contact.soft_seconds.has_value() ||
            entry.contact.scope != ObstacleBlockScope::Session) {
            continue;
        }
        if (entry.contact.evidence_id == kPersistedEvidenceId) {
            for (const auto& pt : entry.cells) {
                persisted.insert({pt.x, pt.y});
            }
        } else {
            const std::pair<int, int> center{entry.contact.hit_gx, entry.contact.hit_gy};
            const int cnt = ++hit_counts[center];
            if (cnt >= confirmation_count_) {
                persisted.insert(center);
            }
        }
    }
    for (auto it = persisted.begin(); it != persisted.end();) {
        if (protected_cells_.find(*it) != protected_cells_.end()) {
            it = persisted.erase(it);
        } else {
            ++it;
        }
    }
    if (persisted.empty() && blocked_steps_.empty() && unblocked_steps_.empty()) {
        return;
    }

    // 与磁盘上同岛屿同代次的既有学习记录做并集合并，防止短会话丢失历史学习障碍；
    // 已显式解除的有向步进边不再从磁盘回灌。
    std::set<DirectedGridStep> merged_steps = blocked_steps_;
    if (auto prev = load_learned_obstacles(config_.persistence_path);
        prev.ok() &&
        (config_.island_id.empty() || prev.value.island_id == config_.island_id) &&
        prev.value.map_revision == config_.map_revision) {
        for (const auto& pt : prev.value.cells) {
            const std::pair<int, int> key{pt.x, pt.y};
            if (grid_.in_bounds(pt.x, pt.y) &&
                protected_cells_.find(key) == protected_cells_.end()) {
                persisted.insert(key);
            }
        }
        for (const auto& step : prev.value.blocked_steps) {
            if (is_adjacent_step_valid(grid_, step) &&
                unblocked_steps_.find(step) == unblocked_steps_.end()) {
                merged_steps.insert(step);
            }
        }
    }

    LearnedObstaclesData payload{};
    payload.schema_version = 1;
    payload.island_id = config_.island_id;
    payload.map_revision = config_.map_revision;
    payload.cells.reserve(persisted.size());
    for (const auto& [gx, gy] : persisted) {
        payload.cells.push_back(Point{gx, gy});
    }
    payload.blocked_steps.assign(merged_steps.begin(), merged_steps.end());
    (void)save_learned_obstacles(config_.persistence_path, payload);
}

} // namespace petit::nav
