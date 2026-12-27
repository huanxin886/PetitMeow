#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include "petit/explore/coastal_shoal_planner.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/terrain_zones.hpp"

namespace nav = petit::nav;
namespace bpp = petit::nav::bpp;
namespace ex = petit::explore;

namespace {

bpp::NavGrid make_empty_nav(int w, int h) {
    bpp::NavGrid ng{};
    ng.width = w;
    ng.height = h;
    const std::size_t n = static_cast<std::size_t>(w * h);
    ng.heights.assign(n, std::numeric_limits<float>::quiet_NaN());
    ng.flags.assign(n, 0u);
    ng.coverage.assign(n, 0.0f);
    return ng;
}

bpp::LayerMasks make_empty_layers(int w, int h) {
    bpp::LayerMasks lm{};
    for (std::size_t i = 0; i < bpp::kLayerCount; ++i) {
        lm.masks[i] = bpp::LayerMask::filled(w, h, false);
        lm.present[i] = true;
    }
    return lm;
}

void set_nav_rect(bpp::NavGrid& ng, int x0, int y0, int x1, int y1, float y, float cov = 1.0f) {
    for (int r = y0; r <= y1; ++r) {
        for (int c = x0; c <= x1; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r * ng.width + c);
            ng.heights[idx] = y;
            ng.coverage[idx] = cov;
            ng.flags[idx] = 1u;
        }
    }
}

void set_mask_rect(bpp::LayerMask& m, int x0, int y0, int x1, int y1) {
    for (int r = y0; r <= y1; ++r) {
        for (int c = x0; c <= x1; ++c) m.set(c, r, true);
    }
}

double min_dist_to_mask(petit::Point p, const std::vector<std::uint8_t>& mask, int w, int h) {
    double best = 1e9;
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (mask[static_cast<std::size_t>(r * w + c)] == 0u) continue;
            best = std::min(best, std::hypot(static_cast<double>(p.x - c), static_cast<double>(p.y - r)));
        }
    }
    return best;
}

} // namespace

// 1) 小凹湾（~2 趟）与超大浅滩（~5-6 趟）PCA 弓字形扫滩：覆盖率 >= 93%，全部航点严格落于 S_safe 且满足深海安全内缩
PETIT_TEST(SerpentineSweepSmallCoveAndHugeShoalCoverageAndSafety) {
    constexpr int kW = 100;
    constexpr int kH = 85;
    bpp::NavGrid ng = make_empty_nav(kW, kH);
    bpp::LayerMasks lm = make_empty_layers(kW, kH);

    // 干沙滩底座（x=10..89, y=10..24）
    set_nav_rect(ng, 10, 10, 89, 24, 0.15f);
    set_mask_rect(lm.masks[static_cast<std::size_t>(bpp::Layer::Beach)], 10, 10, 89, 24);

    // 小凹湾真浅滩（12x9 = 108 格，深海在南 y>=34 -> 安全宽度 ~7 格，预期 2 趟）
    set_nav_rect(ng, 14, 25, 25, 33, -0.35f);
    set_mask_rect(lm.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 14, 25, 25, 33);

    // 超大真浅滩（44x28 = 1232 格，深海在南 y>=53 -> 安全宽度 ~26 格，按 5.5 间距预期 5-6 趟）
    set_nav_rect(ng, 40, 25, 83, 52, -0.38f);
    set_mask_rect(lm.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 40, 25, 83, 52);

    nav::ShoalExtractConfig ext_cfg{};
    const nav::ShoalExtractionResult ext = nav::extract_true_shoals(ng, lm, ext_cfg);
    EXPECT_EQ(ext.regions.size(), std::size_t{2});

    const nav::ShoalRegion* small_cove = nullptr;
    const nav::ShoalRegion* huge_shoal = nullptr;
    for (const auto& reg : ext.regions) {
        if (reg.area_cells < 200) small_cove = &reg;
        else huge_shoal = &reg;
    }
    EXPECT_TRUE(small_cove != nullptr);
    EXPECT_TRUE(huge_shoal != nullptr);

    ex::ShoalSweepPlanConfig sweep_cfg{};
    sweep_cfg.lane_spacing_cells = 5.5;
    sweep_cfg.vis_radius_cells = 4.0;

    const auto cove_plan =
        ex::plan_shoal_serpentine_sweep(*small_cove, ext, sweep_cfg, nav::Vec2d{16.5, 24.5});
    EXPECT_FALSE(cove_plan.empty());
    EXPECT_TRUE(cove_plan.lane_count >= 2 && cove_plan.lane_count <= 3);
    EXPECT_TRUE(cove_plan.estimated_coverage_ratio >= 0.93);
    for (const auto& wp : cove_plan.waypoints) {
        EXPECT_TRUE(ext.is_safe_wade(wp.cell.x, wp.cell.y));
        EXPECT_TRUE(min_dist_to_mask(wp.cell, ext.deep_sea_ext_mask, kW, kH) >=
                    static_cast<double>(ext_cfg.deep_sea_inset_cells) - 1e-3);
    }

    const auto huge_plan =
        ex::plan_shoal_serpentine_sweep(*huge_shoal, ext, sweep_cfg, nav::Vec2d{42.5, 24.5});
    EXPECT_FALSE(huge_plan.empty());
    EXPECT_TRUE(huge_plan.lane_count >= 5 && huge_plan.lane_count <= 6);
    EXPECT_TRUE(huge_plan.estimated_coverage_ratio >= 0.93);
    for (const auto& wp : huge_plan.waypoints) {
        EXPECT_TRUE(ext.is_safe_wade(wp.cell.x, wp.cell.y));
        EXPECT_TRUE(min_dist_to_mask(wp.cell, ext.deep_sea_ext_mask, kW, kH) >=
                    static_cast<double>(ext_cfg.deep_sea_inset_cells) - 1e-3);
    }
}

// 2) 捕捉偏移 10 格后断点续扫：不回头重扫已覆盖区域，直接就近续扫未扫条带直至覆盖率达标
PETIT_TEST(SweepTrackerResumesNearestLaneAfter10CellCaptureDisplacement) {
    constexpr int kW = 70;
    constexpr int kH = 60;
    bpp::NavGrid ng = make_empty_nav(kW, kH);
    bpp::LayerMasks lm = make_empty_layers(kW, kH);
    set_nav_rect(ng, 10, 10, 58, 18, 0.12f);
    set_mask_rect(lm.masks[static_cast<std::size_t>(bpp::Layer::Beach)], 10, 10, 58, 18);
    set_nav_rect(ng, 15, 19, 52, 40, -0.35f);
    set_mask_rect(lm.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)], 15, 19, 52, 40);

    const auto ext = nav::extract_true_shoals(ng, lm);
    EXPECT_EQ(ext.regions.size(), std::size_t{1});

    const auto plan =
        ex::plan_shoal_serpentine_sweep(ext.regions[0], ext, {}, nav::Vec2d{16.5, 18.5});
    EXPECT_TRUE(plan.lane_count >= 4);

    ex::ShoalSweepTracker tracker(plan, /*vis_radius=*/4.0, /*resume_jump=*/6.5);
    const auto first_idx = tracker.select_next_waypoint_index(nav::Vec2d{16.5, 19.5});
    EXPECT_TRUE(first_idx.has_value());
    const int first_lane = plan.waypoints[*first_idx].lane_index;

    // 模拟在第 0 趟前进若干航点，标为已覆盖
    nav::Vec2d pos{
        static_cast<double>(plan.waypoints[*first_idx].cell.x) + 0.5,
        static_cast<double>(plan.waypoints[*first_idx].cell.y) + 0.5,
    };
    for (int step = 0; step < 3; ++step) {
        auto next_i = tracker.select_next_waypoint_index(pos);
        EXPECT_TRUE(next_i.has_value());
        const nav::Vec2d dst{
            static_cast<double>(plan.waypoints[*next_i].cell.x) + 0.5,
            static_cast<double>(plan.waypoints[*next_i].cell.y) + 0.5,
        };
        tracker.mark_segment_visited(pos, dst);
        tracker.mark_waypoint_reached(*next_i);
        pos = dst;
    }

    // 模拟追捕龙虾向南偏移 10 格（落入更南条带附近）
    const nav::Vec2d displaced{pos.x, pos.y + 10.0};
    tracker.mark_visited(displaced);
    const auto resume_idx = tracker.select_next_waypoint_index(displaced);
    EXPECT_TRUE(resume_idx.has_value());
    const auto& resume_wp = plan.waypoints[*resume_idx];

    // 续扫航点必须比已扫过的第 0 趟更靠近 displaced，且不能跳回第 0 趟已走起点
    EXPECT_TRUE(resume_wp.lane_index != first_lane);
    const double d_resume = std::hypot(
        displaced.x - (static_cast<double>(resume_wp.cell.x) + 0.5),
        displaced.y - (static_cast<double>(resume_wp.cell.y) + 0.5));
    EXPECT_TRUE(d_resume < 6.5);

    // 继续按续扫序列走完，应达到 >= 92% 覆盖率完成退出
    nav::Vec2d walk_pos = displaced;
    int guard_steps = 0;
    while (!tracker.is_complete(0.92) && guard_steps < 200) {
        auto ni = tracker.select_next_waypoint_index(walk_pos);
        if (!ni.has_value()) break;
        const nav::Vec2d dst{
            static_cast<double>(plan.waypoints[*ni].cell.x) + 0.5,
            static_cast<double>(plan.waypoints[*ni].cell.y) + 0.5,
        };
        tracker.mark_segment_visited(walk_pos, dst);
        tracker.mark_waypoint_reached(*ni);
        walk_pos = dst;
        ++guard_steps;
    }
    EXPECT_TRUE(tracker.is_complete(0.92));
    EXPECT_TRUE(tracker.coverage_ratio() >= 0.92);
}

// 3) 沙滩车道软代价对比：禁捡贝壳贴靠海半侧 vs 启用捡贝壳贴靠内陆半侧；海岸封死时可短程草地绕行不死锁
PETIT_TEST(BeachLaneWeightsSeawardVsInlandAndBlockedCoastDetour) {
    constexpr int kW = 50;
    constexpr int kH = 30;
    nav::GridData base{};
    base.width = kW;
    base.height = kH;
    base.tile_size_px = 32.0;
    base.cells.assign(static_cast<std::size_t>(kW * kH),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));

    nav::TerrainZonesData zones{};
    zones.width = kW;
    zones.height = kH;
    zones.bits.assign(static_cast<std::size_t>(kW * kH), nav::TerrainZoneBits::None);
    zones.nav_y_mm.assign(static_cast<std::size_t>(kW * kH), 100);

    // y=0..9: 外海深水；y=10..17: 8 格宽干沙滩（靠海 y=10..13，靠内陆 y=14..17）；y=18..29: 内陆草地
    for (int r = 0; r < kH; ++r) {
        for (int c = 0; c < kW; ++c) {
            const std::size_t idx = zones.index(c, r);
            if (r <= 9) {
                base.set(c, r, nav::GridCellKind::WaterDeep);
                zones.bits[idx] = nav::TerrainZoneBits::DeepSeaExt;
                zones.nav_y_mm[idx] = nav::kNavYMissingMm;
            } else if (r <= 17) {
                zones.bits[idx] = nav::TerrainZoneBits::Beach | nav::TerrainZoneBits::NavWalkable;
                zones.nav_y_mm[idx] = 80;
            } else {
                zones.bits[idx] = nav::TerrainZoneBits::Grass | nav::TerrainZoneBits::NavWalkable;
                zones.nav_y_mm[idx] = 600;
            }
        }
    }

    const nav::WeightedTraversableGrid base_w(base);
    ex::CoastalBeachWeightConfig cfg_no_pickup{};
    cfg_no_pickup.shell_coral_pickup_enabled = false;
    const auto grid_seaward = ex::build_coastal_beach_weighted_grid(base_w, zones, cfg_no_pickup);

    ex::CoastalBeachWeightConfig cfg_with_pickup{};
    cfg_with_pickup.shell_coral_pickup_enabled = true;
    const auto grid_inland = ex::build_coastal_beach_weighted_grid(base_w, zones, cfg_with_pickup);

    // 确认未修改 base_w（内存临时副本）
    EXPECT_NEAR(base_w.total_soft_cost_at(25, 12), 0.0, 1e-6);
    EXPECT_NEAR(base_w.total_soft_cost_at(25, 16), 0.0, 1e-6);

    // 赶海寻路从 (5, 14) 走到 (44, 14)：禁捡贝壳时贴靠海车道（平均 y 更小），启用捡贝壳时贴靠内陆车道（平均 y 更大）
    const auto p_sea = ex::plan_coastal_path(grid_seaward, petit::Point{5, 14}, petit::Point{44, 14});
    const auto p_in = ex::plan_coastal_path(grid_inland, petit::Point{5, 14}, petit::Point{44, 14});
    EXPECT_TRUE(p_sea.found);
    EXPECT_TRUE(p_in.found);

    auto mean_y = [](const nav::AStarResult& r) {
        if (r.waypoints.size() < 2u) {
            return r.waypoints.empty() ? 0.0 : static_cast<double>(r.waypoints[0].gy);
        }
        double weighted = 0.0;
        double total_len = 0.0;
        for (std::size_t i = 0; i + 1u < r.waypoints.size(); ++i) {
            const double len = std::hypot(
                static_cast<double>(r.waypoints[i + 1u].gx - r.waypoints[i].gx),
                static_cast<double>(r.waypoints[i + 1u].gy - r.waypoints[i].gy));
            const double mid_y =
                0.5 * static_cast<double>(r.waypoints[i].gy + r.waypoints[i + 1u].gy);
            weighted += mid_y * len;
            total_len += len;
        }
        return (total_len > 1e-9) ? (weighted / total_len) : 0.0;
    };
    const double my_sea = mean_y(p_sea);
    const double my_in = mean_y(p_in);
    EXPECT_TRUE(my_sea < 12.0);
    EXPECT_TRUE(my_in > 15.5);
    EXPECT_TRUE(my_in - my_sea > 3.5);

    // 在 x=24..26 用建筑彻底封死全部沙滩（y=10..17），验证草地仅软惩罚不硬锁死，仍可经 y=18 短程绕行
    nav::GridData blocked_coast = base;
    for (int r = 10; r <= 17; ++r) {
        for (int c = 24; c <= 26; ++c) {
            blocked_coast.set(c, r, nav::GridCellKind::Building);
        }
    }
    const auto grid_detour = ex::build_coastal_beach_weighted_grid(
        nav::WeightedTraversableGrid(blocked_coast), zones, cfg_with_pickup);
    const auto p_detour =
        ex::plan_coastal_path(grid_detour, petit::Point{10, 14}, petit::Point{40, 14});
    EXPECT_TRUE(p_detour.found);
    bool stepped_on_grass = false;
    for (const auto& wp : p_detour.waypoints) {
        if (zones.is_grass(wp.gx, wp.gy)) stepped_on_grass = true;
    }
    EXPECT_TRUE(stepped_on_grass);
}

// 4) 草地 Dijkstra 回岸绕障（绕开河道与悬崖直达最近沙滩）+ 环岛真浅滩混合访问序
PETIT_TEST(GrassReturnAvoidsRiverAndCliffAndHybridTourOrdersShoals) {
    constexpr int kW = 48;
    constexpr int kH = 36;
    nav::GridData base{};
    base.width = kW;
    base.height = kH;
    base.tile_size_px = 32.0;
    base.cells.assign(static_cast<std::size_t>(kW * kH),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));

    nav::TerrainZonesData zones{};
    zones.width = kW;
    zones.height = kH;
    zones.bits.assign(static_cast<std::size_t>(kW * kH), nav::TerrainZoneBits::None);
    zones.nav_y_mm.assign(static_cast<std::size_t>(kW * kH), 100);

    // y=0..6: 外海深水；y=7..11: 干沙滩；y=12..35: 内陆草地
    for (int r = 0; r < kH; ++r) {
        for (int c = 0; c < kW; ++c) {
            const std::size_t idx = zones.index(c, r);
            if (r <= 6) {
                base.set(c, r, nav::GridCellKind::WaterDeep);
                zones.bits[idx] = nav::TerrainZoneBits::DeepSeaExt;
                zones.nav_y_mm[idx] = nav::kNavYMissingMm;
            } else if (r <= 11) {
                zones.bits[idx] = nav::TerrainZoneBits::Beach | nav::TerrainZoneBits::NavWalkable;
            } else {
                zones.bits[idx] = nav::TerrainZoneBits::Grass | nav::TerrainZoneBits::NavWalkable;
            }
        }
    }

    // 在角色 (24, 22) 正北放一道横向河道 + 高崖墙（y=15, x=14..32），仅在 x=33 留平地豁口
    for (int c = 14; c <= 23; ++c) {
        base.set(c, 15, nav::GridCellKind::WaterDeep);
        zones.bits[zones.index(c, 15)] = nav::TerrainZoneBits::Fishing;
    }
    for (int c = 24; c <= 32; ++c) {
        base.set(c, 15, nav::GridCellKind::CliffHigh);
        zones.bits[zones.index(c, 15)] = nav::TerrainZoneBits::Cliff;
    }

    EXPECT_TRUE(ex::is_map_grass_interior(zones, nav::Vec2d{24.5, 22.5}, 1.5));
    EXPECT_FALSE(ex::is_map_grass_interior(zones, nav::Vec2d{24.5, 12.5}, 1.5)); // 距沙滩仅 1 格

    const auto coastal = ex::build_coastal_beach_weighted_grid(
        nav::WeightedTraversableGrid(base), zones, {});
    const auto ret = ex::plan_grass_return_target(coastal, zones, nav::Vec2d{24.5, 22.5});
    EXPECT_TRUE(ret.found);
    EXPECT_TRUE(zones.is_beach(ret.target_cell.x, ret.target_cell.y));
    EXPECT_FALSE(ret.path.empty());
    // 路径严禁穿过河道或高崖，且应向东绕过 x=32 豁口（lookahead 偏东，yaw in (10°, 170°)）
    for (const auto& p : ret.path) {
        EXPECT_TRUE(base.get(p.x, p.y) != nav::GridCellKind::WaterDeep);
        EXPECT_TRUE(base.get(p.x, p.y) != nav::GridCellKind::CliffHigh);
    }
    EXPECT_TRUE(ret.target_yaw_deg > 10.0 && ret.target_yaw_deg < 170.0);

    // 环岛真浅滩排序：沿沙滩放 3 片真浅滩（西 x=8、中 x=24、东 x=40），从西侧 (6, 9) 起步必按 西 -> 中 -> 东 排序
    std::vector<nav::ShoalRegion> regions(3);
    regions[0].id = 1;
    regions[0].safe_cells = {petit::Point{40, 8}};
    regions[0].centroid = nav::Vec2d{40.5, 8.5};
    regions[1].id = 2;
    regions[1].safe_cells = {petit::Point{8, 8}};
    regions[1].centroid = nav::Vec2d{8.5, 8.5};
    regions[2].id = 3;
    regions[2].safe_cells = {petit::Point{24, 8}};
    regions[2].centroid = nav::Vec2d{24.5, 8.5};

    ex::HybridShoalTourConfig tour_cfg{};
    tour_cfg.closed_cycle = false;
    const auto tour = ex::plan_hybrid_shoal_tour(coastal, zones, nav::Vec2d{6.5, 9.5}, regions, tour_cfg);
    EXPECT_EQ(tour.stops.size(), std::size_t{3});
    EXPECT_EQ(tour.unreachable_gaps, 0);
    EXPECT_EQ(tour.stops[0].shoal_id, 2); // 西 (x=8)
    EXPECT_EQ(tour.stops[1].shoal_id, 3); // 中 (x=24)
    EXPECT_EQ(tour.stops[2].shoal_id, 1); // 东 (x=40)
}

// 4) 前瞻格选取防原地转圈回归：A* 路径首格为脚下 cur_cell 时，必须严格跳过并前瞻 >=2.2 格远端航点
PETIT_TEST(SelectCoastalLookaheadCellNeverChasesCurrentCell) {
    const std::vector<nav::Waypoint> wps = {
        nav::Waypoint{6, 71},
        nav::Waypoint{6, 70},
        nav::Waypoint{6, 69},
        nav::Waypoint{6, 68},
        nav::Waypoint{7, 67},
    };
    const nav::Vec2d cur_pos{6.69, 71.19};
    const petit::Point look = ex::select_coastal_lookahead_cell(wps, cur_pos, petit::Point{7, 67}, 2.2);
    EXPECT_TRUE(!(look.x == 6 && look.y == 71));
    EXPECT_EQ(look.x, 6);
    EXPECT_EQ(look.y, 68);
}

// 5) 零开图几何镜头航向解算：验证东西南北四向海岸在海在左/右侧时的精确镜头真航向
PETIT_TEST(InferCameraYawFromCoastSideMatchesAllFourCoasts) {
    nav::TerrainZonesData z{};
    z.width = 40;
    z.height = 40;
    z.bits.assign(40u * 40u, nav::TerrainZoneBits::Beach);
    z.nav_y_mm.assign(40u * 40u, 100);
    // 外圈 6 格设为外海深水（西 x<=5，东 x>=34，北 y<=5，南 y>=34）
    for (int y = 0; y < 40; ++y) {
        for (int x = 0; x < 40; ++x) {
            if (x <= 5 || x >= 34 || y <= 5 || y >= 34) {
                z.bits[z.index(x, y)] = nav::TerrainZoneBits::DeepSeaExt;
            }
        }
    }
    // 西岸 (8,20)：海在西 (-90°)，海在左 -> 朝北 (0°)，海在右 -> 朝南 (±180°)
    const auto w_left = ex::infer_camera_yaw_from_coast_side(z, nav::Vec2d{8.5, 20.5}, petit::OceanSide::Left);
    const auto w_right = ex::infer_camera_yaw_from_coast_side(z, nav::Vec2d{8.5, 20.5}, petit::OceanSide::Right);
    EXPECT_TRUE(w_left.has_value() && w_right.has_value());
    EXPECT_NEAR(*w_left, 0.0, 12.0);
    EXPECT_TRUE(std::abs(*w_right) > 168.0);

    // 南岸 (20,31)：海在南 (180°)，海在左 -> 朝西 (-90°)，海在右 -> 朝东 (+90°)
    const auto s_left = ex::infer_camera_yaw_from_coast_side(z, nav::Vec2d{20.5, 31.5}, petit::OceanSide::Left);
    const auto s_right = ex::infer_camera_yaw_from_coast_side(z, nav::Vec2d{20.5, 31.5}, petit::OceanSide::Right);
    EXPECT_TRUE(s_left.has_value() && s_right.has_value());
    EXPECT_NEAR(*s_left, -90.0, 12.0);
    EXPECT_NEAR(*s_right, 90.0, 12.0);

    // 岛内中心 (20,20) 14格内无深海 -> 返回 nullopt，不乱估航向
    const auto inland = ex::infer_camera_yaw_from_coast_side(z, nav::Vec2d{20.5, 20.5}, petit::OceanSide::Left, 10);
    EXPECT_FALSE(inland.has_value());
}

// 6) 可采纳 A* 与回岸早停 Dijkstra 等价最优性回归：
//    验证大网格绕障路径无损最优，且早停界限 cur_d > best_score + pending_bonus 不会漏掉更优的待扫真浅滩。
PETIT_TEST(CoastalAStarAndGrassReturnEarlyExitExactOptimality) {
    nav::GridData base{};
    base.width = 100;
    base.height = 100;
    base.tile_size_px = 32.0;
    base.cells.assign(100u * 100u, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    nav::TerrainZonesData zones{};
    zones.width = 100;
    zones.height = 100;
    zones.bits.assign(100u * 100u, nav::TerrainZoneBits::Grass);
    zones.nav_y_mm.assign(100u * 100u, 100);
    // 北岸 y=10..12 为干沙滩，东侧 (58, 9) 为待扫真浅滩；在 y=20 放一段河道阻挡，仅 x=48 与 x=60 留豁口
    for (int x = 10; x < 90; ++x) {
        for (int y = 0; y < 8; ++y) {
            base.set(x, y, nav::GridCellKind::WaterDeep);
            zones.bits[zones.index(x, y)] = nav::TerrainZoneBits::DeepSeaExt;
        }
        for (int y = 10; y <= 12; ++y) {
            zones.bits[zones.index(x, y)] = nav::TerrainZoneBits::Beach;
        }
        if (x != 48 && x != 60) {
            base.set(x, 20, nav::GridCellKind::WaterDeep);
        }
    }
    zones.bits[zones.index(58, 9)] = nav::TerrainZoneBits::TrueShoal;
    zones.bits[zones.index(59, 9)] = nav::TerrainZoneBits::TrueShoal;

    const auto coastal = ex::build_coastal_beach_weighted_grid(
        nav::WeightedTraversableGrid(base), zones, {});

    // 6a) A* 绕过河道豁口抵达目标，无穿水且总代价有限且合理
    const auto astar = ex::plan_coastal_path(coastal, petit::Point{48, 28}, petit::Point{58, 9}, false, 4);
    EXPECT_TRUE(astar.found);
    EXPECT_FALSE(astar.waypoints.empty());
    EXPECT_TRUE(astar.total_cost > 18.0 && astar.total_cost < 120.0);

    // 6b) 玩家位于 (50, 26)：最近干沙滩在 (48, 12)，待扫真浅滩在 (58, 9) 稍远但在 pending_shoal_bonus=15.0 内，
    //     早停 Dijkstra 必须仍选中待扫真浅滩 (58, 9) 而非被干沙滩过早截断！
    const std::vector<petit::Point> pending = {petit::Point{58, 9}, petit::Point{59, 9}};
    ex::GrassReturnConfig gr_cfg{};
    gr_cfg.pending_shoal_bonus = 15.0;
    const auto ret = ex::plan_grass_return_target(coastal, zones, nav::Vec2d{50.5, 26.5}, &pending, gr_cfg);
    EXPECT_TRUE(ret.found);
    EXPECT_TRUE(zones.is_true_shoal(ret.target_cell.x, ret.target_cell.y));
}

// 7) 纯视觉宽浅滩真折返像素换算：验证交替正反方向且覆盖约 160°（取代旧版仅 ±47° 抖动）
PETIT_TEST(VisualShoalUturnComputesAlternatingSerpentineTurn) {
    const double dx0 = ex::compute_visual_shoal_uturn_dx_720(/*leg_idx=*/0, /*deg_per_camera_px_720=*/0.24, 160.0);
    const double dx1 = ex::compute_visual_shoal_uturn_dx_720(/*leg_idx=*/1, /*deg_per_camera_px_720=*/0.24, 160.0);
    EXPECT_TRUE(dx0 > 600.0 && dx0 < 720.0);
    EXPECT_NEAR(dx0, -dx1, 1e-6);
    // 极端灵敏度下自动安全钳位在 [320, 960] px 内
    const double dx_hi = ex::compute_visual_shoal_uturn_dx_720(0, 0.90, 160.0);
    const double dx_lo = ex::compute_visual_shoal_uturn_dx_720(0, 0.05, 160.0);
    EXPECT_TRUE(dx_hi >= 320.0 && dx_hi <= 400.0);
    EXPECT_NEAR(dx_lo, 960.0, 1e-6);

    // 视觉扫滩退出后海面侧同步：优先实时检出侧；未检出且奇数趟退出时翻转旧侧，偶数趟保持旧侧
    EXPECT_EQ(static_cast<int>(ex::resolve_ocean_side_after_visual_shoal(
                  petit::OceanSide::Left, petit::OceanSide::Right, 2)),
              static_cast<int>(petit::OceanSide::Right));
    EXPECT_EQ(static_cast<int>(ex::resolve_ocean_side_after_visual_shoal(
                  petit::OceanSide::Left, petit::OceanSide::None, 1)),
              static_cast<int>(petit::OceanSide::Right));
    EXPECT_EQ(static_cast<int>(ex::resolve_ocean_side_after_visual_shoal(
                  petit::OceanSide::Left, petit::OceanSide::None, 2)),
              static_cast<int>(petit::OceanSide::Left));
}

// 8) 失海几何三段恢复：刚失海轻弯向海、连续失海原地无盲走 3×90° 环扫、360° 全无海背离原墙直线突围
PETIT_TEST(LostCoastRecoveryCurvesThenScansInPlaceThenBreaksOutStraight) {
    // 刚失海第 1 拍直行容抖，第 2..6 拍向左海面侧缓弯
    const auto s1 = ex::plan_lost_coast_recovery_step(1, petit::OceanSide::Left, true, 0, 0.215);
    EXPECT_EQ(static_cast<int>(s1.kind), static_cast<int>(ex::LostCoastActionKind::CurveTowardOcean));
    EXPECT_NEAR(s1.yaw_dx_px_720, 0.0, 1e-6);

    const auto s3 = ex::plan_lost_coast_recovery_step(3, petit::OceanSide::Left, true, 0, 0.215);
    EXPECT_EQ(static_cast<int>(s3.kind), static_cast<int>(ex::LostCoastActionKind::CurveTowardOcean));
    EXPECT_TRUE(s3.walk_forward);
    EXPECT_TRUE(s3.yaw_dx_px_720 < -30.0);

    // 连续失海第 7 拍切入原地无盲走 3×90° 环扫（覆盖 90°/180°/270°，向海面侧优先）
    const auto scan0 = ex::plan_lost_coast_recovery_step(7, petit::OceanSide::Left, true, 0, 0.215);
    EXPECT_EQ(static_cast<int>(scan0.kind), static_cast<int>(ex::LostCoastActionKind::ScanInPlace));
    EXPECT_FALSE(scan0.walk_forward);
    EXPECT_TRUE(scan0.yaw_dx_px_720 < -250.0);
    EXPECT_TRUE(scan0.count_as_turnaround);

    const auto scan2 = ex::plan_lost_coast_recovery_step(7, petit::OceanSide::Left, true, 2, 0.215);
    EXPECT_EQ(static_cast<int>(scan2.kind), static_cast<int>(ex::LostCoastActionKind::ScanInPlace));
    EXPECT_FALSE(scan2.walk_forward);
    EXPECT_FALSE(scan2.count_as_turnaround);

    // 3 次原地扫完 90°/180°/270° 全无海 -> 第 4 步先回拨 -90° 对准 180° 背离悬崖再直线推进 2.2s
    const auto brk0 = ex::plan_lost_coast_recovery_step(7, petit::OceanSide::None, true, 3, 0.215);
    EXPECT_EQ(static_cast<int>(brk0.kind), static_cast<int>(ex::LostCoastActionKind::BreakoutWalk));
    EXPECT_TRUE(brk0.walk_forward);
    EXPECT_TRUE(brk0.yaw_dx_px_720 < -250.0);
    EXPECT_TRUE(brk0.walk_duration_s >= 2.0);
    EXPECT_TRUE(brk0.reset_lost_streak);

    // 下一周期突围换向 (+50°) 防重复原路
    const auto brk1 = ex::plan_lost_coast_recovery_step(7, petit::OceanSide::None, true, 7, 0.215);
    EXPECT_EQ(static_cast<int>(brk1.kind), static_cast<int>(ex::LostCoastActionKind::BreakoutWalk));
    EXPECT_TRUE(brk1.yaw_dx_px_720 > 150.0);
}

// 9) 海岸推进看门狗：精准检出顶崖摆头、原地画圈、低海窄浪沫死角、顶码头桥墩与长窗静态卡角，正常巡航零误报
PETIT_TEST(CoastalProgressWatchdogDetectsCliffYawThrashSpinAndMoatTrap) {
    ex::CoastalProgressWatchdog wd{};
    wd.reset(0.0);
    // 1. 正常沿海直行带微调与动态背景（anchor_mad=18.0）：20 拍均不得误报
    for (int i = 1; i <= 20; ++i) {
        const double yaw = (i % 2 == 0) ? 4.0 : -3.5;
        EXPECT_EQ(static_cast<int>(wd.update(i * 0.5, 0.5, yaw, 0.22, 0.05, 0.0, false, false, 18.0, 4.0)),
                  static_cast<int>(ex::CoastalStuckReason::None));
    }

    // 2. 顶崖来回摆头震荡（每拍 ±35°，累计 >=240° 但净转角 <=35°）-> 立即报 YawOscillation
    wd.reset(100.0);
    ex::CoastalStuckReason osc_res = ex::CoastalStuckReason::None;
    for (int i = 1; i <= 10 && osc_res == ex::CoastalStuckReason::None; ++i) {
        const double yaw = (i % 2 == 0) ? 35.0 : -35.0;
        osc_res = wd.update(100.0 + i * 0.5, 0.5, yaw, 0.12, 0.0, 0.0, false, false, 18.0, 4.0);
    }
    EXPECT_EQ(static_cast<int>(osc_res), static_cast<int>(ex::CoastalStuckReason::YawOscillation));

    // 3. 单向原地画圈（每拍 +45°，累计 >400°）-> 立即报 SpinInPlace
    wd.reset(200.0);
    ex::CoastalStuckReason spin_res = ex::CoastalStuckReason::None;
    for (int i = 1; i <= 12 && spin_res == ex::CoastalStuckReason::None; ++i) {
        spin_res = wd.update(200.0 + i * 0.5, 0.5, 45.0, 0.15, 0.0, 0.0, false, false, 18.0, 4.0);
    }
    EXPECT_EQ(static_cast<int>(spin_res), static_cast<int>(ex::CoastalStuckReason::SpinInPlace));

    // 4. 码头底窄浪沫/护城河死角（ocean=0.71%, tidal=14%, on_tidal_flat=true 非宽浅滩）超 11s -> 仍报 SustainedLowOcean
    wd.reset(300.0);
    ex::CoastalStuckReason moat_res = ex::CoastalStuckReason::None;
    for (int i = 1; i <= 26 && moat_res == ex::CoastalStuckReason::None; ++i) {
        moat_res = wd.update(300.0 + i * 0.5, 0.5, 2.0, 0.0071, 0.14, 0.02, true, false, 18.0, 4.0);
    }
    EXPECT_EQ(static_cast<int>(moat_res), static_cast<int>(ex::CoastalStuckReason::SustainedLowOcean));

    // 4b. 地图引导 GrassReturn 返滩期（suppress_low_ocean=true）不误报 SustainedLowOcean
    wd.reset(350.0);
    for (int i = 1; i <= 26; ++i) {
        EXPECT_EQ(static_cast<int>(wd.update(350.0 + i * 0.5, 0.5, 2.0, 0.0, 0.0, 0.0, false, false, 18.0, 4.0,
                                             nullptr, ex::CoastalProgressWatchdogConfig{}, /*suppress_low_ocean=*/true)),
                  static_cast<int>(ex::CoastalStuckReason::None));
    }

    // 5. 顶入木码头/斜坡引桥（pier_ahead_ratio=0.11 持续 >=5s）-> 立即报 PierBlocked
    wd.reset(400.0);
    ex::CoastalStuckReason pier_res = ex::CoastalStuckReason::None;
    for (int i = 1; i <= 14 && pier_res == ex::CoastalStuckReason::None; ++i) {
        pier_res = wd.update(400.0 + i * 0.5, 0.5, 3.0, 0.10, 0.05, 0.11, false, false, 18.0, 4.0);
    }
    EXPECT_EQ(static_cast<int>(pier_res), static_cast<int>(ex::CoastalStuckReason::PierBlocked));

    // 6. 长窗静态卡角（连续 2 个 4.5s 窗口 anchor_mad=3.2, shift=0.8，即便有浪花和真海面）-> 报 VisualAnchorStall
    wd.reset(500.0);
    bool refresh = false;
    EXPECT_EQ(static_cast<int>(wd.update(504.6, 0.5, 2.0, 0.12, 0.05, 0.0, false, false, 3.2, 0.8, &refresh)),
              static_cast<int>(ex::CoastalStuckReason::None));
    EXPECT_TRUE(refresh);
    EXPECT_EQ(static_cast<int>(wd.update(509.2, 0.5, 2.0, 0.12, 0.05, 0.0, false, false, 3.1, 0.7, &refresh)),
              static_cast<int>(ex::CoastalStuckReason::VisualAnchorStall));

    // 7. 慢摆顶礁无纵向推进（连续 8s 纵向流 0.12 < 0.35 且伴随持续 6°/拍水平转镜拉扯）-> 报 NoForwardFlow
    wd.reset(600.0);
    ex::CoastalStuckReason flow_res = ex::CoastalStuckReason::None;
    for (int i = 1; i <= 20 && flow_res == ex::CoastalStuckReason::None; ++i) {
        flow_res = wd.update(600.0 + i * 0.5, 0.5, (i % 2 == 0) ? 6.0 : -4.0, 0.38, 0.10, 0.0, false, false,
                             15.0, 3.5, nullptr, ex::CoastalProgressWatchdogConfig{}, false, 0.12);
    }
    EXPECT_EQ(static_cast<int>(flow_res), static_cast<int>(ex::CoastalStuckReason::NoForwardFlow));

    // 7b. 平坦直沙滩（纵向流虽低 0.12 但几乎无转向拉扯 yaw=1.0°）-> 严禁误报 NoForwardFlow！
    wd.reset(700.0);
    for (int i = 1; i <= 20; ++i) {
        EXPECT_EQ(static_cast<int>(wd.update(700.0 + i * 0.5, 0.5, 1.0, 0.25, 0.0, 0.0, false, false,
                                             15.0, 3.5, nullptr, ex::CoastalProgressWatchdogConfig{}, false, 0.12)),
                  static_cast<int>(ex::CoastalStuckReason::None));
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
