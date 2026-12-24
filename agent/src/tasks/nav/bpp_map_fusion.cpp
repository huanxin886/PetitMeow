// BPP 缓存融合与寻路网格映射：由快照/游戏缓存构建 CacheFusion、未烘焙矩形模板识别、
// TerrainModel 转 GridData、视觉障碍叠加与 NVDB+BTID 1:1 精确融合（接入热更调参 POD）。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/nav/bpp_map_tuning_profile.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;
using namespace detail;

} // namespace

Result<CacheFusion> build_fusion_from_snapshot(const CacheSnapshot& snapshot,
                                               const MapKey& key,
                                               const WorldGrid& grid,
                                               int cell_px) {
    CacheFusion out{};
    out.snapshot = snapshot;
    auto bytes = read_file_bytes(snapshot.navmesh_path);
    if (!bytes.ok()) return Result<CacheFusion>::failure(bytes.error);
    auto polys = parse_nvdb(std::span<const std::uint8_t>(bytes.value.data(),
                                                          bytes.value.size()),
                            0, &key);
    if (!polys.ok()) return Result<CacheFusion>::failure(polys.error);
    out.polygons = std::move(polys.value);
    if (out.polygons.empty()) {
        return Result<CacheFusion>::failure("Navmesh surface 为空: " +
                                            snapshot.navmesh_path.string());
    }
    const bool is_default_grid =
        (grid.gx_min == kWorldGridGxMin && grid.gz_min == kWorldGridGzMin &&
         grid.width == kWorldGridWidth && grid.height == kWorldGridHeight);
    out.grid = is_default_grid
                   ? expand_world_grid_to_fit_cache(snapshot, key, out.polygons, grid)
                   : grid;
    auto masks = load_btid_masks(snapshot, key, out.grid);
    if (!masks.ok()) return Result<CacheFusion>::failure(masks.error);
    out.layers = std::move(masks.value);
    auto nav = rasterize_navmesh(out.polygons, out.grid);
    if (!nav.ok()) return Result<CacheFusion>::failure(nav.error);
    out.nav = std::move(nav.value);
    auto fused = fuse_to_terrain_model(out.nav, out.layers, cell_px);
    if (!fused.ok()) return Result<CacheFusion>::failure(fused.error);
    out.model = std::move(fused.value);
    return Result<CacheFusion>::success(std::move(out));
}

Result<CacheFusion> build_fusion_from_game_cache(const fs::path& snapshot_root,
                                                 const MapKey& key,
                                                 const fs::path& game_path,
                                                 std::string_view android_package,
                                                 int cell_px,
                                                 std::string_view preferred_uid) {
    auto snap = sync_read_only_snapshot(snapshot_root, key, game_path, android_package, preferred_uid);
    if (!snap.ok()) return Result<CacheFusion>::failure(snap.error);
    return build_fusion_from_snapshot(snap.value, key, WorldGrid{}, cell_px);
}

bool is_unbaked_template_fusion(const CacheFusion& fusion) noexcept {
    if (fusion.nav.empty() || fusion.grid.width <= 0 || fusion.grid.height <= 0) return true;
    const int gw = fusion.grid.width;
    const int gh = fusion.grid.height;
    const int total = gw * gh;
    int dry_btid = 0;
    int beach_btid = 0;
    int nav_cov_cells = 0;
    const auto& beach = fusion.layers.get(Layer::Beach);
    const auto& open_area = fusion.layers.get(Layer::OpenArea);
    const auto& cliff = fusion.layers.get(Layer::Cliff);
    const auto& river_bank = fusion.layers.get(Layer::RiverBank);
    const auto& farmland = fusion.layers.get(Layer::Farmland);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const bool is_b = beach.at(c, r);
            if (is_b) ++beach_btid;
            if (is_b || open_area.at(c, r) || cliff.at(c, r) || river_bank.at(c, r) || farmland.at(c, r)) {
                ++dry_btid;
            }
            if (fusion.nav.coverage_at(c, r) >= 0.15f && std::isfinite(fusion.nav.height_at(c, r))) {
                ++nav_cov_cells;
            }
        }
    }
    // 2_10000032 等未烘焙模板特征：Beach 铺满近整张矩形 (26403/29952)，但实际烘焙 Navmesh 仅占 ~13%。
    if (dry_btid > 4000 && nav_cov_cells < static_cast<int>(0.22 * static_cast<double>(dry_btid))) {
        return true;
    }
    if (beach_btid > static_cast<int>(0.70 * static_cast<double>(total)) &&
        nav_cov_cells < static_cast<int>(0.32 * static_cast<double>(beach_btid))) {
        return true;
    }
    return false;
}

GridData terrain_model_to_grid_data(const TerrainModel& model) {
    GridData out{};
    out.width = model.cols;
    out.height = model.rows;
    out.tile_size_px = static_cast<double>(model.cell_px);
    const std::size_t total =
        static_cast<std::size_t>(std::max(0, model.cols)) *
        static_cast<std::size_t>(std::max(0, model.rows));
    out.cells.assign(total, 0);
    if (model.empty()) return out;
    const bool has_model_elev = (model.elevation.size() == total);
    if (has_model_elev) {
        out.elevation.assign(total, 0u);
    }
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols) +
                                    static_cast<std::size_t>(c);
            const int cls = model.at(c, r);
            const int walk = model.walkable_at(c, r);
            const int cliff = model.cliff_at(c, r);
            const int elev = has_model_elev ? std::clamp(model.elevation[idx], 0, 255) : 0;
            if (has_model_elev) {
                out.elevation[idx] = static_cast<std::uint8_t>(elev);
            }
            GridCellKind kind = GridCellKind::Walkable;
            if (cliff != 0 || cls == static_cast<int>(TerrainClass::CliffWall)) {
                // 可通行低台崖边（elev<=2 且 walk!=0）映射为 Cliff1；其余不可通行崖墙保持 CliffHigh。
                kind = (walk != 0 && elev <= 2) ? GridCellKind::Cliff1 : GridCellKind::CliffHigh;
            } else if (cls == static_cast<int>(TerrainClass::Obstacle)) {
                kind = GridCellKind::Building;
            } else if (cls == static_cast<int>(TerrainClass::DeepOcean)) {
                kind = GridCellKind::WaterDeep;
            } else if (cls == static_cast<int>(TerrainClass::ShallowWater)) {
                kind = GridCellKind::NarrowRiver;
            } else if (cls == static_cast<int>(TerrainClass::Unknown) || walk == 0) {
                kind = GridCellKind::Blocked;
            }
            out.cells[idx] = static_cast<std::uint8_t>(kind);
        }
    }
    return out;
}

void overlay_visual_obstacles(GridData& base, const GridData& visual) {
    if (base.empty() || visual.empty() || base.width != visual.width ||
        base.height != visual.height) {
        return;
    }
    for (int r = 0; r < base.height; ++r) {
        for (int c = 0; c < base.width; ++c) {
            const GridCellKind v = visual.get(c, r);
            if (v == GridCellKind::Trunk || v == GridCellKind::Building) {
                base.set(c, r, v);
            }
        }
    }
}

void apply_exact_cache_nav_fusion(GridData& base,
                                  const CacheFusion& fusion,
                                  const GridData* visual) {
    const int gw = fusion.nav.width;
    const int gh = fusion.nav.height;
    if (base.empty() || fusion.nav.empty() || base.width != gw || base.height != gh) {
        if (visual != nullptr) overlay_visual_obstacles(base, *visual);
        return;
    }

    const std::size_t total = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    const auto& sea_m = fusion.layers.get(Layer::SeaCatchingArea);
    const auto& fish_m = fusion.layers.get(Layer::Fishing);
    const auto& cliff_m = fusion.layers.get(Layer::Cliff);
    const auto& open_m = fusion.layers.get(Layer::OpenArea);
    const auto& beach_m = fusion.layers.get(Layer::Beach);
    const auto& rb_m = fusion.layers.get(Layer::RiverBank);
    const auto& farm_m = fusion.layers.get(Layer::Farmland);

    std::vector<std::uint8_t> dry_land(total, 0);
    std::vector<std::uint8_t> solid_land(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool dry = open_m.at(c, r) || beach_m.at(c, r) || rb_m.at(c, r) ||
                             farm_m.at(c, r) || cliff_m.at(c, r);
            dry_land[idx] = dry ? 1u : 0u;
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            const bool solid = dry || (cov >= 0.22f && std::isfinite(hv) &&
                                       !sea_m.at(c, r) && !fish_m.at(c, r));
            solid_land[idx] = solid ? 1u : 0u;
        }
    }

    // 1. 从四边外海 flood-fill 区分外部连通海洋 ext_ocean 与内陆建筑/障碍孔洞 inland_mask。
    const int pw = gw + 2;
    const int ph = gh + 2;
    std::vector<std::uint8_t> pad(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                static_cast<std::size_t>(c + 1)] =
                solid_land[static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                           static_cast<std::size_t>(c)] ? 0u : 1u;
        }
    }
    std::vector<int> q;
    q.reserve(total / 2u);
    pad[0] = 2u;
    q.push_back(0);
    while (!q.empty()) {
        const int cur = q.back();
        q.pop_back();
        const int cr = cur / pw;
        const int cc = cur % pw;
        constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto& d : kD4) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
            const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(pw) +
                                     static_cast<std::size_t>(nc);
            if (pad[nidx] != 1u) continue;
            pad[nidx] = 2u;
            q.push_back(static_cast<int>(nidx));
        }
    }
    std::vector<std::uint8_t> ext_ocean(total, 0);
    std::vector<std::uint8_t> raw_unwalk(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool ext = (pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                                  static_cast<std::size_t>(c + 1)] == 2u);
            ext_ocean[idx] = ext ? 1u : 0u;
            raw_unwalk[idx] = (!solid_land[idx] && !ext) ? 1u : 0u;
        }
    }

    // 2. 紧邻 RiverBank (3x3 膨胀) 且面积 >= 22 格的内陆无网格连通域识别为无桥宽河道 river_like。
    std::vector<std::uint8_t> rb_near(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            if (!rb_m.at(c, r)) continue;
            for (int dr = -1; dr <= 1; ++dr) {
                const int nr = r + dr;
                if (nr < 0 || nr >= gh) continue;
                for (int dc = -1; dc <= 1; ++dc) {
                    const int nc = c + dc;
                    if (nc >= 0 && nc < gw) {
                        rb_near[static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                static_cast<std::size_t>(nc)] = 1u;
                    }
                }
            }
        }
    }
    std::vector<std::uint8_t> river_like(total, 0);
    std::vector<std::uint8_t> vis_cc(total, 0);
    std::vector<int> comp;
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                     static_cast<std::size_t>(c);
            if (!raw_unwalk[sidx] || vis_cc[sidx]) continue;
            vis_cc[sidx] = 1u;
            comp.clear();
            q.clear();
            q.push_back(static_cast<int>(sidx));
            bool touches_rb = false;
            while (!q.empty()) {
                const int cur = q.back();
                q.pop_back();
                comp.push_back(cur);
                if (rb_near[static_cast<std::size_t>(cur)]) touches_rb = true;
                const int cr = cur / gw;
                const int cc = cur % gw;
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = cr + dr;
                    if (nr < 0 || nr >= gh) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = cc + dc;
                        if (nc < 0 || nc >= gw) continue;
                        const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                                 static_cast<std::size_t>(nc);
                        if (!raw_unwalk[nidx] || vis_cc[nidx]) continue;
                        vis_cc[nidx] = 1u;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
            }
            if (comp.size() >= 22u && touches_rb) {
                for (const int idx : comp) river_like[static_cast<std::size_t>(idx)] = 1u;
            }
        }
    }

    // 2b. 普适水下河床多边形封堵：部分岛屿环岛河道在游戏 Navmesh 中仍保留了 y≈0.00..0.05m 的平坦河底多边形
    //     （cov>=0.75 且未落入 Fishing 钓点格），原逻辑会把环河河床误标为 elev=1 Walkable 导致寻路直冲不可达死岸。
    //     以 Fishing 钓点与已有 river_like 孔洞为种子，在距 RiverBank <= 3 格且位于水位面 |hv|<=0.15m、
    //     非 OpenArea / 非 Beach / 非 SeaCatchingArea / 非 Cliff / 非 Farmland / 非视觉桥的连续河槽内 4 邻域泛洪标为 WaterDeep。
    const bool has_vis = (visual != nullptr && !visual->empty() &&
                          visual->width == gw && visual->height == gh);
    std::vector<std::uint8_t> rb_near3(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            if (!rb_m.at(c, r)) continue;
            for (int dr = -3; dr <= 3; ++dr) {
                const int nr = r + dr;
                if (nr < 0 || nr >= gh) continue;
                for (int dc = -3; dc <= 3; ++dc) {
                    const int nc = c + dc;
                    if (nc >= 0 && nc < gw) {
                        rb_near3[static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                 static_cast<std::size_t>(nc)] = 1u;
                    }
                }
            }
        }
    }
    std::vector<std::uint8_t> submerged_river(total, 0);
    q.clear();
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            if (fish_m.at(c, r) || river_like[idx] != 0) {
                submerged_river[idx] = 1u;
                q.push_back(static_cast<int>(idx));
            }
        }
    }
    while (!q.empty()) {
        const int cur = q.back();
        q.pop_back();
        const int cr = cur / gw;
        const int cc = cur % gw;
        constexpr int kD4r[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto& d : kD4r) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nr >= gh || nc < 0 || nc >= gw) continue;
            const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                     static_cast<std::size_t>(nc);
            if (submerged_river[nidx] != 0 || rb_near3[nidx] == 0) continue;
            if (open_m.at(nc, nr) || beach_m.at(nc, nr) || sea_m.at(nc, nr) ||
                cliff_m.at(nc, nr) || farm_m.at(nc, nr)) {
                continue;
            }
            if (has_vis && visual->get(nc, nr) == GridCellKind::Bridge) continue;
            const float nhv = fusion.nav.height_at(nc, nr);
            if (!std::isfinite(nhv) || nhv < -0.15f || nhv > 0.15f) continue;
            submerged_river[nidx] = 1u;
            q.push_back(static_cast<int>(nidx));
        }
    }

    std::vector<std::uint8_t> water_body(total, 0);
    std::vector<std::uint8_t> inland_mask(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool wb = (ext_ocean[idx] != 0) || fish_m.at(c, r) || (river_like[idx] != 0) ||
                            (submerged_river[idx] != 0) || (sea_m.at(c, r) && !dry_land[idx]);
            water_body[idx] = wb ? 1u : 0u;
            inland_mask[idx] = !wb ? 1u : 0u;
        }
    }

    const BppMapTuningProfile tuning = active_bpp_map_tuning_profile();
    const auto& fc = tuning.fusion_costs;
    const auto& ih = tuning.inland_hole_fill;

    // 3. 逐格应用 NVDB + BTID 硬可行域与浅滩涉水放行，并同步传递 BPP 高程层。
    if (fusion.model.elevation.size() == total) {
        base.elevation.resize(total);
        for (std::size_t i = 0; i < total; ++i) {
            base.elevation[i] = static_cast<std::uint8_t>(std::clamp(fusion.model.elevation[i], 0, 255));
        }
    }
    base.soft_cost.assign(total, 0.0f);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            const bool is_vis_bridge = has_vis && (visual->get(c, r) == GridCellKind::Bridge);
            const bool is_fish = fish_m.at(c, r);
            const bool is_cliff = cliff_m.at(c, r);

            if (is_vis_bridge && cov >= fc.bridge_cov_min && std::isfinite(hv)) {
                base.set(c, r, GridCellKind::Bridge);
                continue;
            }
            if (submerged_river[idx] != 0) {
                base.set(c, r, GridCellKind::WaterDeep);
                if (base.elevation.size() == total) {
                    base.elevation[idx] = 0u;
                }
                continue;
            }
            if (cov >= fc.walkable_cov_min && std::isfinite(hv) && hv >= fc.walkable_hv_min && !is_fish) {
                if (is_cliff) {
                    base.set(c, r, (cov >= fc.cliff_cov_min) ? GridCellKind::Cliff1 : GridCellKind::Walkable);
                    if (cov < fc.cliff_cov_min) base.soft_cost[idx] = fc.cliff_soft_cost;
                } else {
                    base.set(c, r, GridCellKind::Walkable);
                    // 赶海涉水浅滩赋予温和附加代价（默认 0.25，与 PC cost=1.25 对齐）：砍树微倾向干地，巡海/定点直达浅滩最外沿。
                    if ((sea_m.at(c, r) && !dry_land[idx]) || (!dry_land[idx] && hv < -0.05f)) {
                        base.soft_cost[idx] = fc.shallow_soft_cost;
                    } else if (cov < fc.low_cov_thr) {
                        base.soft_cost[idx] = fc.low_cov_soft_cost;
                    }
                }
            } else {
                if (is_cliff) {
                    base.set(c, r, GridCellKind::CliffHigh);
                } else if (water_body[idx]) {
                    base.set(c, r, GridCellKind::WaterDeep);
                } else if (inland_mask[idx]) {
                    base.set(c, r, GridCellKind::Building);
                } else {
                    base.set(c, r, GridCellKind::Blocked);
                }
            }
        }
    }

    if (!has_vis) return;

    // 4. 叠加视觉树干 Trunk，并用 NVDB 内陆碰撞孔洞过滤 2D 误检假建筑（木码头、海面夕阳阴影、白广场色块）。
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            if (visual->get(c, r) == GridCellKind::Trunk) {
                base.set(c, r, GridCellKind::Trunk);
            }
        }
    }
    std::fill(vis_cc.begin(), vis_cc.end(), 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                     static_cast<std::size_t>(c);
            if (vis_cc[sidx] || visual->get(c, r) != GridCellKind::Building) continue;
            vis_cc[sidx] = 1u;
            comp.clear();
            q.clear();
            q.push_back(static_cast<int>(sidx));
            int c0 = c, c1 = c + 1, r0 = r, r1 = r + 1;
            int inland_cnt = 0;
            int inland_holes = 0;
            while (!q.empty()) {
                const int cur = q.back();
                q.pop_back();
                comp.push_back(cur);
                const int cr = cur / gw;
                const int cc = cur % gw;
                c0 = std::min(c0, cc);
                c1 = std::max(c1, cc + 1);
                r0 = std::min(r0, cr);
                r1 = std::max(r1, cr + 1);
                const auto uidx = static_cast<std::size_t>(cur);
                if (inland_mask[uidx] && !water_body[uidx]) {
                    ++inland_cnt;
                    if (fusion.nav.coverage_at(cc, cr) < ih.hole_cov_thr) ++inland_holes;
                }
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = cr + dr;
                    if (nr < 0 || nr >= gh) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = cc + dc;
                        if (nc < 0 || nc >= gw) continue;
                        const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                                 static_cast<std::size_t>(nc);
                        if (vis_cc[nidx] || visual->get(nc, nr) != GridCellKind::Building) continue;
                        vis_cc[nidx] = 1u;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
            }
            const int tot_fg = std::max(1, static_cast<int>(comp.size()));
            if (inland_cnt < ih.inland_cnt_min ||
                static_cast<double>(inland_cnt) / static_cast<double>(tot_fg) < ih.inland_ratio_min) {
                continue;
            }
            int dry_ring = 0, ring_tot = 0;
            for (int rr = std::max(0, r0 - 1); rr < std::min(gh, r1 + 1); ++rr) {
                for (int cc = std::max(0, c0 - 1); cc < std::min(gw, c1 + 1); ++cc) {
                    ++ring_tot;
                    if (dry_land[static_cast<std::size_t>(rr) * static_cast<std::size_t>(gw) +
                                 static_cast<std::size_t>(cc)]) {
                        ++dry_ring;
                    }
                }
            }
            if (ring_tot > 0 &&
                static_cast<double>(dry_ring) / static_cast<double>(ring_tot) < ih.dry_ring_ratio_min) {
                continue;
            }
            if (inland_holes >= ih.inland_holes_min &&
                static_cast<double>(inland_holes) / static_cast<double>(inland_cnt) >= ih.inland_hole_ratio_min) {
                for (const int idx : comp) {
                    const int cr = idx / gw;
                    const int cc = idx % gw;
                    if (inland_mask[static_cast<std::size_t>(idx)] &&
                        !water_body[static_cast<std::size_t>(idx)]) {
                        base.set(cc, cr, GridCellKind::Building);
                    }
                }
            }
        }
    }
}

} // namespace petit::nav::bpp
