#include "petit/blueprint/blueprint_plan_compiler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace petit::blueprint {

namespace {

struct CellHash {
    std::size_t operator()(const WorldCell& c) const noexcept {
        const std::uint64_t x = static_cast<std::uint32_t>(c.gx);
        const std::uint64_t z = static_cast<std::uint32_t>(c.gz);
        const std::uint64_t k = (x << 32u) ^ z;
        return std::hash<std::uint64_t>{}(k);
    }
};

struct GroupKey {
    int build_level = 1;
    std::size_t material_rank = 0;
    std::string material_id;
    std::string color_id;
    std::string stamp_id;

    bool operator<(const GroupKey& rhs) const noexcept {
        return std::tie(build_level, material_rank, material_id, color_id, stamp_id) <
               std::tie(rhs.build_level, rhs.material_rank, rhs.material_id, rhs.color_id, rhs.stamp_id);
    }
};

std::optional<std::uint8_t> resolve_ublk_field8_id(
    std::string_view material_id,
    const std::map<std::string, std::uint8_t>& overrides) {
    if (const auto it = overrides.find(std::string(material_id)); it != overrides.end()) {
        return it->second;
    }
    return ublk_known_field8_id_for_material(material_id);
}

// 9 种策略择优打包同色 3x3 笔刷：8 种轴向扫描序 + 1 种局部冲突最少优先序，返回最优中心集合。
std::vector<WorldCell> pack_optimal_3x3_centers(
    const std::unordered_set<WorldCell, CellHash>& available) {
    std::vector<WorldCell> candidates;
    candidates.reserve(available.size());
    for (const WorldCell& c : available) {
        bool full_3x3 = true;
        for (int dz = -1; dz <= 1 && full_3x3; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (available.find(WorldCell{c.gx + dx, c.gz + dz}) == available.end()) {
                    full_3x3 = false;
                    break;
                }
            }
        }
        if (full_3x3) {
            candidates.push_back(c);
        }
    }
    if (candidates.empty()) {
        return {};
    }

    int min_gx = candidates.front().gx;
    int max_gx = candidates.front().gx;
    int min_gz = candidates.front().gz;
    int max_gz = candidates.front().gz;
    for (const WorldCell& c : candidates) {
        min_gx = std::min(min_gx, c.gx);
        max_gx = std::max(max_gx, c.gx);
        min_gz = std::min(min_gz, c.gz);
        max_gz = std::max(max_gz, c.gz);
    }
    const std::int64_t span_x = static_cast<std::int64_t>(max_gx - min_gx) + 2;
    const std::int64_t span_z = static_cast<std::int64_t>(max_gz - min_gz) + 2;

    std::vector<std::vector<WorldCell>> orders;
    orders.reserve(9u);
    for (const bool swap_axes : {false, true}) {
        for (const int sx : {1, -1}) {
            for (const int sz : {1, -1}) {
                std::vector<WorldCell> ord = candidates;
                std::sort(ord.begin(), ord.end(), [&](const WorldCell& a, const WorldCell& b) {
                    const std::int64_t ax = static_cast<std::int64_t>(a.gx - min_gx) * sx;
                    const std::int64_t az = static_cast<std::int64_t>(a.gz - min_gz) * sz;
                    const std::int64_t bx = static_cast<std::int64_t>(b.gx - min_gx) * sx;
                    const std::int64_t bz = static_cast<std::int64_t>(b.gz - min_gz) * sz;
                    const std::int64_t sa = swap_axes ? (ax * span_z + az) : (az * span_x + ax);
                    const std::int64_t sb = swap_axes ? (bx * span_z + bz) : (bz * span_x + bx);
                    if (sa != sb) return sa < sb;
                    return (a.gx != b.gx) ? (a.gx < b.gx) : (a.gz < b.gz);
                });
                orders.push_back(std::move(ord));
            }
        }
    }

    // 第 9 序：5x5 邻域内冲突候选最少优先（避免中心候选吃掉 4 个角落独立 3x3）。
    std::unordered_set<WorldCell, CellHash> cand_set(candidates.begin(), candidates.end());
    std::unordered_map<WorldCell, int, CellHash> conflicts;
    conflicts.reserve(candidates.size());
    for (const WorldCell& c : candidates) {
        int cnt = 0;
        for (int dz = -2; dz <= 2; ++dz) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (cand_set.find(WorldCell{c.gx + dx, c.gz + dz}) != cand_set.end()) {
                    ++cnt;
                }
            }
        }
        conflicts[c] = cnt;
    }
    {
        std::vector<WorldCell> least_conf = candidates;
        std::sort(least_conf.begin(), least_conf.end(), [&](const WorldCell& a, const WorldCell& b) {
            const int ca = conflicts[a];
            const int cb = conflicts[b];
            if (ca != cb) return ca < cb;
            return (a.gx != b.gx) ? (a.gx < b.gx) : (a.gz < b.gz);
        });
        orders.push_back(std::move(least_conf));
    }

    std::vector<WorldCell> best_picks;
    for (const auto& ord : orders) {
        std::unordered_set<WorldCell, CellHash> used;
        used.reserve(available.size());
        std::vector<WorldCell> picks;
        for (const WorldCell& c : ord) {
            bool overlaps = false;
            for (int dz = -1; dz <= 1 && !overlaps; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    if (used.find(WorldCell{c.gx + dx, c.gz + dz}) != used.end()) {
                        overlaps = true;
                        break;
                    }
                }
            }
            if (overlaps) continue;
            picks.push_back(c);
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    used.insert(WorldCell{c.gx + dx, c.gz + dz});
                }
            }
        }
        if (picks.size() > best_picks.size()) {
            best_picks = std::move(picks);
        }
    }
    return best_picks;
}

// 行优先蛇形排序（按北向 gz 从高到低逐行，偶数行左→右、奇数行右→左，贴合游戏上帝视角行进习惯）。
void sort_stamps_snake(std::vector<RoadBrushStamp>& stamps) {
    if (stamps.size() <= 1u) return;
    std::map<int, std::vector<RoadBrushStamp>, std::greater<int>> by_gz;
    for (auto& s : stamps) {
        by_gz[s.center.gz].push_back(std::move(s));
    }
    stamps.clear();
    std::size_t row_idx = 0;
    for (auto& [gz, row_vec] : by_gz) {
        (void)gz;
        const bool reverse = (row_idx % 2u) == 1u;
        std::sort(row_vec.begin(), row_vec.end(), [&](const RoadBrushStamp& a, const RoadBrushStamp& b) {
            return reverse ? (a.center.gx > b.center.gx) : (a.center.gx < b.center.gx);
        });
        for (auto& s : row_vec) {
            stamps.push_back(std::move(s));
        }
        ++row_idx;
    }
}

void merge_collinear_runs(const std::vector<RoadBrushStamp>& ordered,
                          std::vector<RoadBuildRun>& out_runs) {
    if (ordered.empty()) return;
    auto flush = [&](std::vector<RoadBrushStamp>& cur, int dx, int dz) {
        if (cur.empty()) return;
        RoadBuildRun run{};
        run.run_index = static_cast<int>(out_runs.size()) + 1;
        run.build_level = cur.front().build_level;
        run.material_id = cur.front().material_id;
        run.color_id = cur.front().color_id;
        run.stamp_id = cur.front().stamp_id;
        run.brush_size = cur.front().brush_size;
        if (cur.size() == 1u || (dx == 0 && dz == 0)) {
            run.axis = RoadBuildRunAxis::Single;
        } else if (dz == 0) {
            run.axis = RoadBuildRunAxis::Horizontal;
        } else {
            run.axis = RoadBuildRunAxis::Vertical;
        }
        run.stamps = std::move(cur);
        out_runs.push_back(std::move(run));
        cur.clear();
    };

    std::vector<RoadBrushStamp> cur;
    cur.push_back(ordered.front());
    int cur_dx = 0;
    int cur_dz = 0;
    for (std::size_t i = 1u; i < ordered.size(); ++i) {
        const auto& prev = cur.back();
        const auto& nxt = ordered[i];
        const int sz = prev.brush_size;
        const int dx = nxt.center.gx - prev.center.gx;
        const int dz = nxt.center.gz - prev.center.gz;
        const bool collinear_step =
            (std::abs(dx) == sz && dz == 0) || (dx == 0 && std::abs(dz) == sz);
        const bool same_dir = (cur_dx == 0 && cur_dz == 0) || (dx == cur_dx && dz == cur_dz);
        if (collinear_step && same_dir) {
            cur_dx = dx;
            cur_dz = dz;
            cur.push_back(nxt);
        } else {
            flush(cur, cur_dx, cur_dz);
            cur.push_back(nxt);
            cur_dx = 0;
            cur_dz = 0;
        }
    }
    flush(cur, cur_dx, cur_dz);
}

} // namespace

std::string_view to_string(RoadBuildRunAxis axis) noexcept {
    switch (axis) {
    case RoadBuildRunAxis::Single: return "single";
    case RoadBuildRunAxis::Horizontal: return "horizontal";
    case RoadBuildRunAxis::Vertical: return "vertical";
    }
    return "single";
}

std::size_t RoadBuildRun::cell_count() const noexcept {
    std::size_t sum = 0;
    for (const auto& s : stamps) {
        sum += s.covered_cells.size();
    }
    return sum;
}

RoadBuildPlan compile_road_build_plan(const std::vector<RoadCellPlanItem>& items,
                                      const RoadBuildCompileOptions& options) {
    RoadBuildPlan plan{};
    plan.input_cell_count = items.size();

    std::unordered_map<std::string, std::size_t> mat_rank;
    for (std::size_t i = 0; i < options.material_order.size(); ++i) {
        mat_rank.emplace(options.material_order[i], i);
    }
    const std::size_t default_rank = options.material_order.size();

    // 同世界格去重（后写入覆写前者），并记录各材质原始统计。
    std::unordered_map<WorldCell, RoadCellPlanItem, CellHash> dedup;
    dedup.reserve(items.size());
    for (const auto& it : items) {
        if (it.material_id.empty()) continue;
        dedup[it.cell] = it;
    }

    std::map<std::string, RoadMaterialUsage> usage_by_mat;
    std::map<GroupKey, std::unordered_map<WorldCell, RoadCellPlanItem, CellHash>> groups;

    for (const auto& [cell, item] : dedup) {
        auto& u = usage_by_mat[item.material_id];
        u.material_id = item.material_id;
        ++u.total_cells;

        if (options.protected_cells.find(cell) != options.protected_cells.end()) {
            ++u.skipped_protected_cells;
            ++plan.skipped_protected_count;
            continue;
        }

        // UBLK 同材质精确匹配跳过（fail-closed：仅当 UBLK 有效、目标材质有明确 Field 8 ID、且格值完全相等才跳过）。
        if (options.fresh_ublk != nullptr && options.fresh_ublk->valid() && item.stamp_id.empty()) {
            const auto expected_f8 = resolve_ublk_field8_id(item.material_id, options.material_to_ublk_id);
            if (expected_f8.has_value() && *expected_f8 != 0u) {
                const auto actual_f8 = options.fresh_ublk->road_at_world_xy(cell.gx, cell.gz);
                if (actual_f8.has_value() && *actual_f8 == *expected_f8) {
                    ++u.skipped_ublk_cells;
                    ++plan.skipped_ublk_matched_count;
                    continue;
                }
            }
        }

        const auto rank_it = mat_rank.find(item.material_id);
        GroupKey gk{};
        gk.build_level = item.build_level;
        gk.material_rank = (rank_it != mat_rank.end()) ? rank_it->second : default_rank;
        gk.material_id = item.material_id;
        gk.color_id = item.color_id;
        gk.stamp_id = item.stamp_id;
        groups[gk].emplace(cell, item);
    }

    std::string prev_material_id;
    int next_step_index = 1;

    for (const auto& [gk, cell_map] : groups) {
        if (cell_map.empty()) continue;
        if (!prev_material_id.empty() && prev_material_id != gk.material_id) {
            ++plan.material_switch_count;
        }
        prev_material_id = gk.material_id;

        std::unordered_set<WorldCell, CellHash> avail;
        avail.reserve(cell_map.size());
        for (const auto& [cell, _] : cell_map) {
            avail.insert(cell);
        }

        // 有印花 stamp_id 的格必须用 1x1，禁止 3x3 合并以免串朝向。
        const bool can_pack_3x3 = options.allow_3x3_packing && gk.stamp_id.empty() && avail.size() >= 9u;
        const std::vector<WorldCell> big_centers =
            can_pack_3x3 ? pack_optimal_3x3_centers(avail) : std::vector<WorldCell>{};

        std::unordered_set<WorldCell, CellHash> covered_by_3x3;
        covered_by_3x3.reserve(big_centers.size() * 9u);

        std::vector<RoadBrushStamp> stamps_3x3;
        stamps_3x3.reserve(big_centers.size());
        for (const WorldCell& center : big_centers) {
            RoadBrushStamp st{};
            st.build_level = gk.build_level;
            st.material_id = gk.material_id;
            st.color_id = gk.color_id;
            st.stamp_id = gk.stamp_id;
            st.brush_size = 3;
            st.center = center;
            st.covered_cells.reserve(9u);
            std::set<std::string> tids;
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const WorldCell wc{center.gx + dx, center.gz + dz};
                    covered_by_3x3.insert(wc);
                    st.covered_cells.push_back(wc);
                    const auto it = cell_map.find(wc);
                    if (it != cell_map.end() && !it->second.target_id.empty()) {
                        tids.insert(it->second.target_id);
                    }
                }
            }
            st.source_target_ids.assign(tids.begin(), tids.end());
            stamps_3x3.push_back(std::move(st));
        }

        std::vector<RoadBrushStamp> stamps_1x1;
        for (const auto& [cell, item] : cell_map) {
            if (covered_by_3x3.find(cell) != covered_by_3x3.end()) continue;
            RoadBrushStamp st{};
            st.build_level = gk.build_level;
            st.material_id = gk.material_id;
            st.color_id = gk.color_id;
            st.stamp_id = gk.stamp_id;
            st.brush_size = 1;
            st.center = cell;
            st.covered_cells.push_back(cell);
            if (!item.target_id.empty()) {
                st.source_target_ids.push_back(item.target_id);
            }
            stamps_1x1.push_back(std::move(st));
        }

        sort_stamps_snake(stamps_3x3);
        sort_stamps_snake(stamps_1x1);

        auto& u = usage_by_mat[gk.material_id];
        const std::size_t runs_before = plan.runs.size();

        for (auto& st : stamps_3x3) {
            st.step_index = next_step_index++;
            u.planned_cells += st.covered_cells.size();
            ++u.brush_3x3_count;
            plan.planned_cell_count += st.covered_cells.size();
            ++plan.stamp_3x3_count;
        }
        merge_collinear_runs(stamps_3x3, plan.runs);
        for (auto& st : stamps_3x3) {
            plan.stamps.push_back(std::move(st));
        }

        for (auto& st : stamps_1x1) {
            st.step_index = next_step_index++;
            u.planned_cells += st.covered_cells.size();
            ++u.brush_1x1_count;
            plan.planned_cell_count += st.covered_cells.size();
            ++plan.stamp_1x1_count;
        }
        merge_collinear_runs(stamps_1x1, plan.runs);
        for (auto& st : stamps_1x1) {
            plan.stamps.push_back(std::move(st));
        }

        u.run_count += (plan.runs.size() - runs_before);
    }

    plan.material_summary.reserve(usage_by_mat.size());
    for (auto& [_, u] : usage_by_mat) {
        plan.material_summary.push_back(std::move(u));
    }
    return plan;
}

namespace {

// 查询 UBLK 4 个角顶点一致的高程层（F6 + 1 = 游戏 UI 层数 1..4）；任一角缺失或处于崖壁过渡格返回 nullopt。
std::optional<int> ublk_uniform_cell_build_level(const UblkTerrainData* ublk, WorldCell cell) noexcept {
    if (ublk == nullptr || !ublk->valid()) return std::nullopt;
    std::optional<std::uint8_t> first;
    for (int dz = 0; dz <= 1; ++dz) {
        for (int dx = 0; dx <= 1; ++dx) {
            const auto e = ublk->elevation_at_vertex(cell.gx + dx, cell.gz + dz);
            if (!e.has_value()) return std::nullopt;
            if (!first.has_value()) {
                first = *e;
            } else if (*first != *e) {
                return std::nullopt;
            }
        }
    }
    if (!first.has_value()) return std::nullopt;
    return std::clamp(static_cast<int>(*first) + 1, kMinTerrainBuildLevel, kMaxTerrainBuildLevel);
}

// 查询 UBLK 4 个角顶点一致的内陆水体态（全为 1 -> true，全为 0 -> false，边界过渡返回 nullopt）。
std::optional<bool> ublk_uniform_cell_water(const UblkTerrainData* ublk, WorldCell cell) noexcept {
    if (ublk == nullptr || !ublk->valid()) return std::nullopt;
    bool any_water = false;
    bool all_water = true;
    for (int dz = 0; dz <= 1; ++dz) {
        for (int dx = 0; dx <= 1; ++dx) {
            const auto w = ublk->water_at_vertex(cell.gx + dx, cell.gz + dz);
            if (!w.has_value()) return std::nullopt;
            const bool is_w = (*w == kUblkWaterInland);
            any_water = any_water || is_w;
            all_water = all_water && is_w;
        }
    }
    if (all_water) return true;
    if (!any_water) return false;
    return std::nullopt;
}

template <typename StampT>
void sort_generic_stamps_snake(std::vector<StampT>& stamps) {
    if (stamps.size() <= 1u) return;
    std::map<int, std::vector<StampT>, std::greater<int>> by_gz;
    for (auto& s : stamps) {
        by_gz[s.center.gz].push_back(std::move(s));
    }
    stamps.clear();
    std::size_t row_idx = 0;
    for (auto& [gz, row_vec] : by_gz) {
        (void)gz;
        const bool reverse = (row_idx % 2u) == 1u;
        std::sort(row_vec.begin(), row_vec.end(), [&](const StampT& a, const StampT& b) {
            return reverse ? (a.center.gx > b.center.gx) : (a.center.gx < b.center.gx);
        });
        for (auto& s : row_vec) {
            stamps.push_back(std::move(s));
        }
        ++row_idx;
    }
}

void merge_collinear_water_runs(const std::vector<WaterBrushStamp>& ordered,
                                std::vector<WaterBuildRun>& out_runs) {
    if (ordered.empty()) return;
    auto flush = [&](std::vector<WaterBrushStamp>& cur, int dx, int dz) {
        if (cur.empty()) return;
        WaterBuildRun run{};
        run.run_index = static_cast<int>(out_runs.size()) + 1;
        run.build_level = cur.front().build_level;
        run.water_present = cur.front().water_present;
        run.brush_size = cur.front().brush_size;
        if (cur.size() == 1u || (dx == 0 && dz == 0)) {
            run.axis = RoadBuildRunAxis::Single;
        } else if (dz == 0) {
            run.axis = RoadBuildRunAxis::Horizontal;
        } else {
            run.axis = RoadBuildRunAxis::Vertical;
        }
        run.stamps = std::move(cur);
        out_runs.push_back(std::move(run));
        cur.clear();
    };

    std::vector<WaterBrushStamp> cur;
    cur.push_back(ordered.front());
    int cur_dx = 0;
    int cur_dz = 0;
    for (std::size_t i = 1u; i < ordered.size(); ++i) {
        const auto& prev = cur.back();
        const auto& nxt = ordered[i];
        const int sz = prev.brush_size;
        const int dx = nxt.center.gx - prev.center.gx;
        const int dz = nxt.center.gz - prev.center.gz;
        const bool collinear_step =
            (std::abs(dx) == sz && dz == 0) || (dx == 0 && std::abs(dz) == sz);
        const bool same_dir = (cur_dx == 0 && cur_dz == 0) || (dx == cur_dx && dz == cur_dz);
        if (collinear_step && same_dir) {
            cur_dx = dx;
            cur_dz = dz;
            cur.push_back(nxt);
        } else {
            flush(cur, cur_dx, cur_dz);
            cur.push_back(nxt);
            cur_dx = 0;
            cur_dz = 0;
        }
    }
    flush(cur, cur_dx, cur_dz);
}

} // namespace

std::size_t TerrainStepPass::cell_count() const noexcept {
    std::size_t sum = 0;
    for (const auto& s : stamps) {
        sum += s.covered_cells.size();
    }
    return sum;
}

std::size_t WaterBuildRun::cell_count() const noexcept {
    std::size_t sum = 0;
    for (const auto& s : stamps) {
        sum += s.covered_cells.size();
    }
    return sum;
}

ElevationBuildPlan compile_elevation_build_plan(const std::vector<TerrainCellPlanItem>& items,
                                                const ElevationBuildCompileOptions& options) {
    ElevationBuildPlan plan{};
    plan.default_baseline_level =
        std::clamp(options.default_baseline_level, kMinTerrainBuildLevel, kMaxTerrainBuildLevel);
    plan.input_cell_count = items.size();

    std::unordered_map<WorldCell, TerrainCellPlanItem, CellHash> dedup;
    dedup.reserve(items.size());
    for (const auto& it : items) {
        dedup[it.cell] = it;
    }

    // 拆分为逐级单步桶：(step_delta < 0 降低优先按 from_level 降序；step_delta > 0 升高随后按 from_level 升序)
    struct PassOrderKey {
        int phase_group = 0; // 0 = 降低(-1), 1 = 升高(+1)
        int sort_level = 0;  // 降低时取 -from_level（先 3->2 再 2->1 再 1->0）；升高时取 +from_level（先 1->2 再 2->3 再 3->4）
        int from_level = 0;
        int to_level = 0;
        int step_delta = 0;

        bool operator<(const PassOrderKey& rhs) const noexcept {
            return std::tie(phase_group, sort_level, from_level, to_level) <
                   std::tie(rhs.phase_group, rhs.sort_level, rhs.from_level, rhs.to_level);
        }
    };

    std::map<PassOrderKey, std::unordered_map<WorldCell, std::string, CellHash>> pass_buckets;

    for (const auto& [cell, item] : dedup) {
        if (options.protected_cells.find(cell) != options.protected_cells.end()) {
            ++plan.skipped_protected_count;
            continue;
        }
        const int target_lvl = std::clamp(item.target_build_level, kMinTerrainBuildLevel, kMaxTerrainBuildLevel);
        int base_lvl = plan.default_baseline_level;
        if (item.baseline_build_level.has_value()) {
            base_lvl = std::clamp(*item.baseline_build_level, kMinTerrainBuildLevel, kMaxTerrainBuildLevel);
        } else if (const auto ublk_lvl = ublk_uniform_cell_build_level(options.fresh_ublk, cell);
                   ublk_lvl.has_value()) {
            base_lvl = *ublk_lvl;
        }

        if (target_lvl == base_lvl) {
            ++plan.skipped_already_matched_count;
            continue;
        }
        if (target_lvl < base_lvl) {
            for (int lvl = base_lvl; lvl > target_lvl; --lvl) {
                const PassOrderKey pk{0, -lvl, lvl, lvl - 1, -1};
                pass_buckets[pk].emplace(cell, item.target_id);
            }
        } else {
            for (int lvl = base_lvl; lvl < target_lvl; ++lvl) {
                const PassOrderKey pk{1, lvl, lvl, lvl + 1, +1};
                pass_buckets[pk].emplace(cell, item.target_id);
            }
        }
    }

    int next_step_index = 1;
    int next_pass_index = 1;
    for (const auto& [pk, cell_tids] : pass_buckets) {
        if (cell_tids.empty()) continue;

        std::unordered_set<WorldCell, CellHash> avail;
        avail.reserve(cell_tids.size());
        for (const auto& [cell, _] : cell_tids) {
            avail.insert(cell);
        }

        const bool can_3x3 = options.allow_3x3_packing && avail.size() >= 9u;
        const std::vector<WorldCell> big_centers =
            can_3x3 ? pack_optimal_3x3_centers(avail) : std::vector<WorldCell>{};

        std::unordered_set<WorldCell, CellHash> covered_3x3;
        covered_3x3.reserve(big_centers.size() * 9u);

        std::vector<TerrainBrushStamp> stamps_3x3;
        stamps_3x3.reserve(big_centers.size());
        for (const WorldCell& center : big_centers) {
            TerrainBrushStamp st{};
            st.from_level = pk.from_level;
            st.to_level = pk.to_level;
            st.step_delta = pk.step_delta;
            st.brush_size = 3;
            st.center = center;
            st.covered_cells.reserve(9u);
            std::set<std::string> tids;
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const WorldCell wc{center.gx + dx, center.gz + dz};
                    covered_3x3.insert(wc);
                    st.covered_cells.push_back(wc);
                    if (const auto it = cell_tids.find(wc); it != cell_tids.end() && !it->second.empty()) {
                        tids.insert(it->second);
                    }
                }
            }
            st.source_target_ids.assign(tids.begin(), tids.end());
            stamps_3x3.push_back(std::move(st));
        }

        std::vector<TerrainBrushStamp> stamps_1x1;
        for (const auto& [cell, tid] : cell_tids) {
            if (covered_3x3.find(cell) != covered_3x3.end()) continue;
            TerrainBrushStamp st{};
            st.from_level = pk.from_level;
            st.to_level = pk.to_level;
            st.step_delta = pk.step_delta;
            st.brush_size = 1;
            st.center = cell;
            st.covered_cells.push_back(cell);
            if (!tid.empty()) {
                st.source_target_ids.push_back(tid);
            }
            stamps_1x1.push_back(std::move(st));
        }

        sort_generic_stamps_snake(stamps_3x3);
        sort_generic_stamps_snake(stamps_1x1);

        TerrainStepPass pass{};
        pass.pass_index = next_pass_index++;
        pass.from_level = pk.from_level;
        pass.to_level = pk.to_level;
        pass.step_delta = pk.step_delta;
        pass.stamps.reserve(stamps_3x3.size() + stamps_1x1.size());
        for (auto& st : stamps_3x3) {
            st.step_index = next_step_index++;
            plan.planned_cell_steps += st.covered_cells.size();
            ++plan.stamp_3x3_count;
            pass.stamps.push_back(std::move(st));
        }
        for (auto& st : stamps_1x1) {
            st.step_index = next_step_index++;
            plan.planned_cell_steps += st.covered_cells.size();
            ++plan.stamp_1x1_count;
            pass.stamps.push_back(std::move(st));
        }
        plan.passes.push_back(std::move(pass));
    }
    return plan;
}

WaterBuildPlan compile_water_build_plan(const std::vector<WaterCellPlanItem>& items,
                                        const WaterBuildCompileOptions& options) {
    WaterBuildPlan plan{};
    plan.input_cell_count = items.size();

    std::unordered_map<WorldCell, WaterCellPlanItem, CellHash> dedup;
    dedup.reserve(items.size());
    for (const auto& it : items) {
        dedup[it.cell] = it;
    }

    // 按 (build_level 升序, fill 在前 / dig 在后) 分组，确保同组共享精确 3D 视差高度与同一「河流」工具按钮。
    struct WaterGroupKey {
        int build_level = 2;
        bool water_present = true;

        bool operator<(const WaterGroupKey& rhs) const noexcept {
            return std::tie(build_level, water_present) < std::tie(rhs.build_level, rhs.water_present);
        }
    };

    std::map<WaterGroupKey, std::unordered_map<WorldCell, WaterCellPlanItem, CellHash>> groups;
    for (const auto& [cell, item] : dedup) {
        if (options.protected_cells.find(cell) != options.protected_cells.end()) {
            ++plan.skipped_protected_count;
            continue;
        }
        if (const auto actual_w = ublk_uniform_cell_water(options.fresh_ublk, cell);
            actual_w.has_value() && *actual_w == item.water_present) {
            ++plan.skipped_ublk_matched_count;
            continue;
        }
        const int lvl = std::clamp(item.build_level, kMinTerrainBuildLevel, kMaxTerrainBuildLevel);
        groups[WaterGroupKey{lvl, item.water_present}].emplace(cell, item);
    }

    int next_step_index = 1;
    for (const auto& [gk, cell_map] : groups) {
        if (cell_map.empty()) continue;

        std::unordered_set<WorldCell, CellHash> avail;
        avail.reserve(cell_map.size());
        for (const auto& [cell, _] : cell_map) {
            avail.insert(cell);
        }

        const bool can_3x3 = options.allow_3x3_packing && avail.size() >= 9u;
        const std::vector<WorldCell> big_centers =
            can_3x3 ? pack_optimal_3x3_centers(avail) : std::vector<WorldCell>{};

        std::unordered_set<WorldCell, CellHash> covered_3x3;
        covered_3x3.reserve(big_centers.size() * 9u);

        std::vector<WaterBrushStamp> stamps_3x3;
        stamps_3x3.reserve(big_centers.size());
        for (const WorldCell& center : big_centers) {
            WaterBrushStamp st{};
            st.build_level = gk.build_level;
            st.water_present = gk.water_present;
            st.brush_size = 3;
            st.center = center;
            st.covered_cells.reserve(9u);
            std::set<std::string> tids;
            for (int dz = -1; dz <= 1; ++dz) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const WorldCell wc{center.gx + dx, center.gz + dz};
                    covered_3x3.insert(wc);
                    st.covered_cells.push_back(wc);
                    if (const auto it = cell_map.find(wc); it != cell_map.end() && !it->second.target_id.empty()) {
                        tids.insert(it->second.target_id);
                    }
                }
            }
            st.source_target_ids.assign(tids.begin(), tids.end());
            stamps_3x3.push_back(std::move(st));
        }

        std::vector<WaterBrushStamp> stamps_1x1;
        for (const auto& [cell, item] : cell_map) {
            if (covered_3x3.find(cell) != covered_3x3.end()) continue;
            WaterBrushStamp st{};
            st.build_level = gk.build_level;
            st.water_present = gk.water_present;
            st.brush_size = 1;
            st.center = cell;
            st.covered_cells.push_back(cell);
            if (!item.target_id.empty()) {
                st.source_target_ids.push_back(item.target_id);
            }
            stamps_1x1.push_back(std::move(st));
        }

        sort_generic_stamps_snake(stamps_3x3);
        sort_generic_stamps_snake(stamps_1x1);

        for (auto& st : stamps_3x3) {
            st.step_index = next_step_index++;
            plan.planned_cell_count += st.covered_cells.size();
            if (st.water_present) plan.dig_cell_count += st.covered_cells.size();
            else plan.fill_cell_count += st.covered_cells.size();
            ++plan.stamp_3x3_count;
        }
        merge_collinear_water_runs(stamps_3x3, plan.runs);
        for (auto& st : stamps_3x3) {
            plan.stamps.push_back(std::move(st));
        }

        for (auto& st : stamps_1x1) {
            st.step_index = next_step_index++;
            plan.planned_cell_count += st.covered_cells.size();
            if (st.water_present) plan.dig_cell_count += st.covered_cells.size();
            else plan.fill_cell_count += st.covered_cells.size();
            ++plan.stamp_1x1_count;
        }
        merge_collinear_water_runs(stamps_1x1, plan.runs);
        for (auto& st : stamps_1x1) {
            plan.stamps.push_back(std::move(st));
        }
    }
    return plan;
}

} // namespace petit::blueprint
