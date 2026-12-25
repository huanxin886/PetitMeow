#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "petit/coastal/large_dock_escape.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/dock_departure.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/session_obstacle_overlay.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct DockTempDir {
    fs::path path;
    explicit DockTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_bpp_dock_" + tag + "_" + std::to_string(stamp) + "_" +
                std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        fs::create_directories(path);
    }
    ~DockTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// 构造含海湾与南侧码头（3 格宽桥面 x=18..20, y=27..29，海滩 y=4..26）的确定性离线岛屿栅格，
// 参考 CoastFixture.LoadAsync 几何。
nav::GridData make_coast_with_pier_grid(int w = 39, int h = 32) {
    nav::GridData g{};
    g.width = w;
    g.height = h;
    g.tile_size_px = 32.0;
    g.cells.assign(static_cast<std::size_t>(w * h),
                   static_cast<std::uint8_t>(nav::GridCellKind::WaterDeep));
    for (int y = 4; y <= 26; ++y) {
        for (int x = 4; x <= 34; ++x) {
            g.set(x, y, nav::GridCellKind::Walkable);
        }
    }
    // 3 格宽南侧木码头：x=18..20, y=27..29，三面环外海，北侧 y=26 为干沙滩出口。
    for (int y = 27; y <= 29; ++y) {
        for (int x = 18; x <= 20; ++x) {
            g.set(x, y, nav::GridCellKind::Bridge);
        }
    }
    return g;
}

class DockFakeClock final : public petit::IClock {
public:
    double t = 200.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class DockDummyTouch final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class DockDummyFrames final : public petit::IFrameSource {
public:
    petit::Image img{64, 64, 3};
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(img.clone());
    }
};

} // namespace

// 1) 桥面中心线 Dijkstra 精确验证：
//    - 3 格宽码头：从西贴边 (18, 29) 起步也主动并回中心线 (19, 28) -> (19, 27) -> (19, 26)，避开贴栏杆重罚 (+0.80) 与低净空 (+0.45)；
//    - 校验精确步代价公式与临时豁免集合（仅 path 上码头格豁免，其余码头格仍禁行）。
PETIT_TEST(DockDepartureCenterlineDijkstraPrefersOpenCenterAndTemporarilyExemptsPath) {
    const nav::GridData grid = make_coast_with_pier_grid();
    nav::DockDepartureGridInput in{};
    in.grid = &grid;
    in.meters_per_cell = 0.6;

    // 从中心南端 (19, 29) 出发：沿中心线 (19,29) -> (19,28) -> (19,27) -> (19,26) 离港。
    const auto dep = nav::find_dock_departure(in, {19, 29});
    EXPECT_TRUE(dep.started_on_dock);
    EXPECT_TRUE(dep.found);
    EXPECT_EQ(dep.snapped_origin, (petit::Point{19, 29}));
    EXPECT_EQ(dep.exit_cell, (petit::Point{19, 26}));
    EXPECT_EQ(dep.path.size(), std::size_t{4});
    EXPECT_EQ(dep.path[0], (petit::Point{19, 29}));
    EXPECT_EQ(dep.path[1], (petit::Point{19, 28}));
    EXPECT_EQ(dep.path[2], (petit::Point{19, 27}));
    EXPECT_EQ(dep.path[3], (petit::Point{19, 26}));

    // 代价精确验算：
    // (19,28): flank=min(1,1)=1 -> 1.0 - 0.02 = 0.98，clearance=0.90m >= 0.50m (+0.0)
    // (19,27): flank=min(1,1)=1 -> 1.0 - 0.02 = 0.98，clearance=0.90m >= 0.50m (+0.0)
    // (19,26): 干燥海滩出口（非码头）-> 基础步代价 1.0
    // 总计 2.96。
    EXPECT_NEAR(dep.total_cost, 2.96, 1e-6);

    // 临时豁免集合仅包含路径经过的 3 个码头格，绝不豁免西/东贴栏杆格 (18,28)/(20,28)。
    EXPECT_TRUE(dep.is_exempt_for_departure(19, 29));
    EXPECT_TRUE(dep.is_exempt_for_departure(19, 28));
    EXPECT_TRUE(dep.is_exempt_for_departure(19, 27));
    EXPECT_FALSE(dep.is_exempt_for_departure(18, 28));
    EXPECT_FALSE(dep.is_exempt_for_departure(20, 28));

    // 从贴西栏杆格 (18, 29) 起步：沿西栏杆直出 (18,28)+(18,27)+(18,26) 代价 = 2*(1+0.80+0.45)+1 = 5.50；
    // 横切并入中心线 (19,29)->(19,28)->(19,27)->(19,26) 代价 = 2.25 + 0.98 + 0.98 + 1.00 = 5.21 < 5.50，
    // Dijkstra 必然离开栏杆并入桥面中心线！
    const auto dep_edge = nav::find_dock_departure(in, {18, 29});
    EXPECT_TRUE(dep_edge.found);
    EXPECT_NEAR(dep_edge.total_cost, 5.21, 1e-6);
    EXPECT_TRUE(dep_edge.total_cost < 5.50);
    EXPECT_EQ(dep_edge.exit_cell, (petit::Point{19, 26}));
    bool entered_centerline = false;
    for (const auto& pt : dep_edge.path) {
        if (pt.x == 19) entered_centerline = true;
    }
    EXPECT_TRUE(entered_centerline);

    // 验证 apply_dock_apron_policy 的临时豁免 vs 常规巡航全禁码头。
    nav::WeightedTraversableGrid g_depart(grid);
    nav::apply_dock_apron_policy(g_depart, dep, /*forbid_dock_cells=*/true, /*exempt_departure_path=*/true);
    EXPECT_TRUE(g_depart.is_walkable(19, 28));
    EXPECT_FALSE(g_depart.is_walkable(18, 28));
    EXPECT_FALSE(g_depart.is_walkable(20, 28));

    nav::WeightedTraversableGrid g_patrol(grid);
    nav::apply_dock_apron_policy(g_patrol, dep, /*forbid_dock_cells=*/true, /*exempt_departure_path=*/false);
    EXPECT_FALSE(g_patrol.is_walkable(19, 28));
    EXPECT_TRUE(g_patrol.is_walkable(19, 26)); // 出口干滩格保持可通行防卡死，但带围裙路由加罚 >= 5.0
    EXPECT_TRUE(g_patrol.total_soft_cost_at(19, 26) >= 5.0 - 1e-6);
}

// 2) 宽大码头内部摊位避让 + 不可行走起点同层吸附 + 动态障碍叠加避让。
PETIT_TEST(DockDepartureAvoidsInternalStallsAndSnapsUnwalkableStart) {
    // 构造 24x20 地图：北侧 y=0..6 为干沙滩，南侧 y=7..16、x=5..17 为宽阔大码头（13 格宽），其余为外海。
    nav::GridData grid{};
    grid.width = 24;
    grid.height = 20;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::WaterDeep));
    grid.elevation.assign(static_cast<std::size_t>(grid.width * grid.height), 0u);
    std::vector<std::uint8_t> dock_mask(static_cast<std::size_t>(grid.width * grid.height), 0u);
    std::vector<std::uint8_t> beach_mask(static_cast<std::size_t>(grid.width * grid.height), 0u);

    for (int y = 2; y <= 6; ++y) {
        for (int x = 2; x <= 21; ++x) {
            grid.set(x, y, nav::GridCellKind::Walkable);
            beach_mask[static_cast<std::size_t>(y * grid.width + x)] = 1u;
        }
    }
    for (int y = 7; y <= 15; ++y) {
        for (int x = 5; x <= 17; ++x) {
            grid.set(x, y, nav::GridCellKind::Bridge);
            dock_mask[static_cast<std::size_t>(y * grid.width + x)] = 1u;
        }
    }
    // 在大码头内部正中放置一排摊位障碍（x=9..13, y=10..12），右侧通道 x=14..17 较宽（4 格），左侧 x=5..8 同样宽，
    // 再用动态障碍封堵左侧过道 (7, 11) 及其两侧，迫使求解器绕行宽敞无摊位的右侧开阔通道。
    for (int y = 10; y <= 12; ++y) {
        for (int x = 9; x <= 13; ++x) {
            grid.set(x, y, nav::GridCellKind::Building);
        }
    }
    nav::ObstacleSnapshot obs{};
    obs.blocked_cells.insert({5, 11});
    obs.blocked_cells.insert({6, 11});
    obs.blocked_cells.insert({7, 11});
    obs.blocked_cells.insert({8, 11});

    nav::DockDepartureGridInput in{};
    in.grid = &grid;
    in.dock_mask = dock_mask;
    in.beach_mask = beach_mask;
    in.meters_per_cell = 0.6;

    // 起点故意设在摊位内部不可行走码头格 (11, 12)：必须在同层半径 <=5 内吸附至最近可行走桥面格！
    const auto dep = nav::find_dock_departure(in, {11, 12}, &obs);
    EXPECT_TRUE(dep.started_on_dock);
    EXPECT_TRUE(dep.found);
    EXPECT_FALSE(dep.snapped_origin == (petit::Point{11, 12}));
    EXPECT_TRUE(nav::cell_is_walkable(grid.get(dep.snapped_origin.x, dep.snapped_origin.y)));
    EXPECT_EQ(dep.exit_cell.y, 6); // 到达干沙滩出口行

    // 路径全程绝不穿越摊位 Building 格、绝不穿越动态障碍，且在绕过摊位段 (y=10..12) 避开紧贴外海护栏格 x=17！
    for (const auto& pt : dep.path) {
        EXPECT_TRUE(grid.get(pt.x, pt.y) != nav::GridCellKind::Building);
        EXPECT_FALSE(obs.is_blocked(pt.x, pt.y));
        if (pt.y >= 10 && pt.y <= 12) {
            EXPECT_TRUE(pt.x >= 14 && pt.x <= 16); // 右侧开阔通道中心线，绝不贴 x=17 外海护栏
        }
    }
}

// 3) 4 格安全围裙验证 + 内陆河桥不被误判为码头 + NavSession 巡海禁停与路由加罚避让。
PETIT_TEST(DockSafetyApronBlocksCoastalStopsPenalizesRoutingAndIgnoresInlandRiverBridge) {
    DockTempDir tmp("apron_nav");
    const std::string island_id = "synth_dock_apron_01";
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
    fs::create_directories(idir);

    nav::GridData grid = make_coast_with_pier_grid(39, 32);
    // 再在岛屿内陆中央加一条内陆河 + 1 格宽内陆木桥（远离外海）：必须不被 infer_coastal_dock_mask 误标为码头！
    for (int y = 10; y <= 16; ++y) {
        grid.set(19, y, nav::GridCellKind::WaterDeep);
    }
    grid.set(19, 13, nav::GridCellKind::Bridge);

    const auto inferred_dock = nav::infer_coastal_dock_mask(grid);
    // 南侧外海码头 (19, 28) 被识别；内陆河桥 (19, 13) 绝不被误判为码头！
    EXPECT_EQ(inferred_dock[static_cast<std::size_t>(28 * grid.width + 19)], 1u);
    EXPECT_EQ(inferred_dock[static_cast<std::size_t>(13 * grid.width + 19)], 0u);

    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "DockApron";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = grid.width * 32;
    meta.pano_h = grid.height * 32;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", nav::CalibrationData{}).ok());
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());

    DockFakeClock clk;
    DockDummyTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DockDummyFrames frames;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp.path;

    nav::NavSession ns;
    nav::NavSessionOptions opt{};
    opt.pi_root = tmp.path;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(ns.try_attach(ctx, "coastal_fishing", opt));

    // (a) 4 格安全围裙覆盖边界精确校验：码头为 x=18..20, y=27..29 -> 围裙应覆盖 x=14..24, y=23..31（不含码头本体）。
    EXPECT_TRUE(ns.is_in_dock_safety_apron(14, 26));
    EXPECT_TRUE(ns.is_in_dock_safety_apron(24, 26));
    EXPECT_TRUE(ns.is_in_dock_safety_apron(19, 23));
    EXPECT_FALSE(ns.is_in_dock_safety_apron(13, 26));
    EXPECT_FALSE(ns.is_in_dock_safety_apron(25, 26));
    EXPECT_FALSE(ns.is_in_dock_safety_apron(19, 22));

    // (b) 海岸巡海停靠点生成：所有生成的停靠点必须严格避开码头本体与整个 4 格安全围裙！
    const auto wps = ns.build_patrol_waypoints("coastal_fishing", 2, 64);
    EXPECT_TRUE(wps.size() >= std::size_t{8});
    for (const auto& wp : wps) {
        EXPECT_FALSE(ns.is_on_dock_area(petit::Point{wp.gx, wp.gy}));
        EXPECT_FALSE(ns.is_in_dock_safety_apron(wp.gx, wp.gy));
    }

    // (c) 从南滩西侧 (12, 25) 寻路到南滩东侧 (26, 25)：因 4 格安全围裙加罚 +5.0，
    //     路线必须北绕（y <= 22）避开码头围裙，绝不贴着码头口 (18..20, 26) 穿行或游回码头！
    ns.pose_estimator_mut().reset(12.5, 25.5, 90.0, 0.2, 3.0, true, true);
    const auto path = ns.plan_path_to({26, 25}, /*allow_cliff_jump=*/false);
    EXPECT_TRUE(path.size() >= std::size_t{3});
    for (const auto& step : path) {
        EXPECT_FALSE(ns.is_on_dock_area(petit::Point{step.gx, step.gy}));
        // 路径中段（x=15..23）必须绕出 4 格围裙（y <= 22）
        if (step.gx >= 15 && step.gx <= 23) {
            EXPECT_TRUE(step.gy <= 22);
        }
    }

    // (d) 从码头正北侧陆地 (19, 21) 查找最近海岸目标：优先避开正南 4 格围裙内的岸格，选到围裙外安全沙滩！
    const auto shore = ns.find_nearest_shore_tile(19.5f, 21.5f, "coastal_fishing");
    EXPECT_TRUE(shore.has_value());
    EXPECT_FALSE(ns.is_on_dock_area(petit::Point{shore->gx, shore->gy}));
    EXPECT_FALSE(ns.is_in_dock_safety_apron(shore->gx, shore->gy));
}

// 4) 纯视觉大码头脱困中心线偏转与 LargeDockEscapeStatus 契约完整性回归验证。
PETIT_TEST(PureVisionLargeDockCenterlineBiasAndStatusContract) {
    // 两侧对称或在死区内不偏转。
    EXPECT_NEAR(petit::coastal::compute_large_dock_centerline_bias_rad(0.10, 0.10), 0.0, 1e-9);
    EXPECT_NEAR(petit::coastal::compute_large_dock_centerline_bias_rad(0.10, 0.14), 0.0, 1e-9);

    // 左侧贴海/贴栏杆（left > right）-> 向右（正角度）回到中心线；右侧贴海 -> 向左（负角度）对称回正。
    const double bias_left_sea = petit::coastal::compute_large_dock_centerline_bias_rad(0.45, 0.05);
    const double bias_right_sea = petit::coastal::compute_large_dock_centerline_bias_rad(0.05, 0.45);
    EXPECT_TRUE(bias_left_sea > 0.10 && bias_left_sea <= 0.32 + 1e-9);
    EXPECT_NEAR(bias_left_sea, -bias_right_sea, 1e-9);

    // 极端不对称也严格钳位在 max_bias_rad 内，避免原地打转。
    EXPECT_NEAR(petit::coastal::compute_large_dock_centerline_bias_rad(1.0, 0.0, 0.28), 0.28, 1e-9);
    EXPECT_NEAR(petit::coastal::compute_large_dock_centerline_bias_rad(0.0, 1.0, 0.28), -0.28, 1e-9);

    // 完整保留 LargeDockEscapeStatus 四态契约（Escaped / Failed / BudgetExhausted / Stopped）。
    EXPECT_TRUE(petit::coastal::LargeDockEscapeStatus::Escaped !=
                petit::coastal::LargeDockEscapeStatus::Failed);
    EXPECT_TRUE(petit::coastal::LargeDockEscapeStatus::BudgetExhausted !=
                petit::coastal::LargeDockEscapeStatus::Stopped);
    EXPECT_TRUE(petit::coastal::LargeDockEscapeStatus::BudgetExhausted !=
                petit::coastal::LargeDockEscapeStatus::Failed);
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
