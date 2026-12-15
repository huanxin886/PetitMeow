#include "test_framework.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"

namespace {

namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        static std::atomic<int> counter{1};
        path = fs::temp_directory_path() /
               ("petit_p16_test_" + tag + "_" + std::to_string(counter.fetch_add(1)));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

PETIT_TEST(ElevationTransferFromTerrainModelAndDiskRoundTrip) {
    namespace bpp = petit::nav::bpp;
    bpp::TerrainModel model{};
    model.cols = 6;
    model.rows = 4;
    model.cell_px = 32;
    const std::size_t n = static_cast<std::size_t>(model.cols * model.rows);
    model.terrain.assign(n, static_cast<int>(bpp::TerrainClass::Grass));
    model.elevation.assign(n, 1);
    model.cliff_mask.assign(n, 0);
    model.walkable.assign(n, 1);

    // 沙滩(0)、1层草(1)、2层台地(2)、3层高台(3)、可走1层崖(Cliff1)与高崖墙(CliffHigh)
    model.terrain[0] = static_cast<int>(bpp::TerrainClass::Sand);
    model.elevation[0] = 0;
    model.elevation[2] = 2;
    model.elevation[3] = 3;
    model.terrain[4] = static_cast<int>(bpp::TerrainClass::CliffWall);
    model.cliff_mask[4] = 1;
    model.elevation[4] = 2;
    model.walkable[4] = 1; // 低台可走崖边 -> Cliff1
    model.terrain[5] = static_cast<int>(bpp::TerrainClass::CliffWall);
    model.cliff_mask[5] = 1;
    model.elevation[5] = 3;
    model.walkable[5] = 0; // 不可走高崖墙 -> CliffHigh

    const petit::nav::GridData grid = bpp::terrain_model_to_grid_data(model);
    EXPECT_TRUE(grid.has_elevation());
    EXPECT_EQ(grid.elevation_at(0, 0), std::uint8_t{0});
    EXPECT_EQ(grid.elevation_at(1, 0), std::uint8_t{1});
    EXPECT_EQ(grid.elevation_at(2, 0), std::uint8_t{2});
    EXPECT_EQ(grid.elevation_at(3, 0), std::uint8_t{3});
    EXPECT_EQ(grid.get(4, 0), petit::nav::GridCellKind::Cliff1);
    EXPECT_EQ(grid.elevation_at(4, 0), std::uint8_t{2});
    EXPECT_EQ(grid.get(5, 0), petit::nav::GridCellKind::CliffHigh);
    EXPECT_EQ(grid.elevation_at(5, 0), std::uint8_t{3});

    // elevation.bin 压缩/非压缩往返与异常头拦截
    auto zbuf = petit::nav::encode_grid_elevation_bin(grid, true);
    EXPECT_TRUE(zbuf.ok());
    auto zdec = petit::nav::decode_grid_elevation_bin(zbuf.value.data(), zbuf.value.size(), 6, 4);
    EXPECT_TRUE(zdec.ok());
    EXPECT_EQ(zdec.value, grid.elevation);

    auto rbuf = petit::nav::encode_grid_elevation_bin(grid, false);
    EXPECT_TRUE(rbuf.ok());
    auto rdec = petit::nav::decode_grid_elevation_bin(rbuf.value.data(), rbuf.value.size(), 6, 4);
    EXPECT_TRUE(rdec.ok());
    EXPECT_EQ(rdec.value, grid.elevation);

    // 尺寸不匹配与损坏 magic 拒绝
    EXPECT_FALSE(petit::nav::decode_grid_elevation_bin(rbuf.value.data(), rbuf.value.size(), 5, 4).ok());
    rbuf.value[0] = 'X';
    EXPECT_FALSE(petit::nav::decode_grid_elevation_bin(rbuf.value.data(), rbuf.value.size(), 6, 4).ok());

    // save_terrain_only_island 同步持久化 elevation.bin
    TempDir tmp("elev_disk");
    bpp::CacheFusion fusion{};
    fusion.snapshot.uid = "uid_elev";
    fusion.snapshot.navmesh_path = "/tmp/navmesh_2_10000031_1.nav";
    fusion.model = model;
    auto saved = bpp::save_terrain_only_island(tmp.path / "island_e", fusion, "island_e", "测试岛", "h", "test");
    EXPECT_TRUE(saved.ok());
    EXPECT_TRUE(fs::is_regular_file(tmp.path / "island_e" / "elevation.bin"));
    auto reloaded = petit::nav::load_grid_elevation_bin(tmp.path / "island_e" / "elevation.bin", 6, 4);
    EXPECT_TRUE(reloaded.ok());
    EXPECT_EQ(reloaded.value, grid.elevation);
}

PETIT_TEST(ElevationJumpAndDetourRouteDecisions) {
    namespace nav = petit::nav;

    // 1. Cliff1 基础权重已调优至 4.0（NarrowRiver 维持 3.5 兼容既有单测）：
    //    2 格平路短绕行 (cost=3.0) 优于直接起跳 Cliff1 (cost=4.0)；远绕行时仍允许起跳 Cliff1。
    EXPECT_NEAR(nav::cell_base_cost(nav::GridCellKind::Cliff1), 4.0, 1e-9);
    EXPECT_NEAR(nav::cell_base_cost(nav::GridCellKind::NarrowRiver), 3.5, 1e-9);

    {
        nav::GridData gd{};
        gd.width = 7;
        gd.height = 5;
        gd.cells.assign(35, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        // x=3 放 Cliff1 矮崖，但在 (3,1) 留平路缺口（仅绕 1 格 => 额外代价 +2 < +3 跳跃附加）
        for (int y = 0; y < 5; ++y) {
            gd.set(3, y, nav::GridCellKind::Cliff1);
        }
        gd.set(3, 1, nav::GridCellKind::Walkable);
        nav::WeightedTraversableGrid wg(gd);
        const auto p = nav::plan_path_astar(wg, {2, 2}, {4, 2}, /*allow_diagonal=*/false);
        EXPECT_TRUE(p.found);
        bool jumped = false;
        for (const auto& wp : p.waypoints) {
            if (wp.jump) jumped = true;
        }
        EXPECT_FALSE(jumped); // 应从 (3,1) 平路缺口绕行而非翻越 (3,2) Cliff1
    }

    // 2. 高程差 1->2 上爬：有近处缓坡/同层绕行时绕行，无近坡时标 jump=true 上爬；
    //    高程差 1->3（|dz|>=2）彻底阻断，必须经由中间层 2 或木桥 Bridge 通行！
    {
        nav::GridData gd{};
        gd.width = 7;
        gd.height = 6;
        gd.cells.assign(42, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        gd.elevation.assign(42, 1u);
        // 右半边 x>=3 为高台 elevation=3（相对 x=2 的 elev=1 为 +2 层不可直越）
        for (int y = 0; y < 6; ++y) {
            for (int x = 3; x < 7; ++x) {
                gd.set_elevation(x, y, 3u);
            }
        }
        // 在 y=4 设中间缓冲台阶 (3,4) 为 elev=2（1 -> 2 -> 3 逐级上爬）
        gd.set_elevation(3, 4, 2u);
        nav::WeightedTraversableGrid wg(gd);

        // 直越 (2,1)->(3,1) (1->3) 必须为 +INF
        EXPECT_FALSE(std::isfinite(wg.edge_cost(2, 1, 3, 1)));

        const auto climb = nav::plan_path_astar(wg, {2, 1}, {4, 1}, /*allow_diagonal=*/false);
        EXPECT_TRUE(climb.found);
        bool passed_step2 = false;
        int jump_steps = 0;
        for (const auto& wp : climb.waypoints) {
            if (wp.gx == 3 && wp.gy == 4) passed_step2 = true;
            if (wp.jump) ++jump_steps;
        }
        EXPECT_TRUE(passed_step2);
        EXPECT_TRUE(jump_steps >= 2); // 1->2 与 2->3 均须标 jump=true

        // flat 标定路径绝不跨越 1->2 高程起跳
        const auto flat_blocked = nav::plan_flat_calibration_path(wg, {2, 4}, {3, 4});
        EXPECT_FALSE(flat_blocked.found);
    }

    // 3. 沙滩(0) <-> 低草(1) 缓坡过渡无需起跳；木桥跨越 elev=0 河床连通 elev=2 两岸
    {
        nav::GridData gd{};
        gd.width = 5;
        gd.height = 3;
        gd.cells.assign(15, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        gd.elevation.assign(15, 0u);
        gd.set_elevation(1, 0, 1u);
        // y=2: (0,2)=2 -> (1,2)=Bridge(0) -> (2,2)=2
        gd.set_elevation(0, 2, 2u);
        gd.set(1, 2, nav::GridCellKind::Bridge);
        gd.set_elevation(1, 2, 0u);
        gd.set_elevation(2, 2, 2u);

        nav::WeightedTraversableGrid wg(gd);
        bool beach_jump = true;
        const double bc = wg.edge_cost(0, 0, 1, 0, &beach_jump);
        EXPECT_TRUE(std::isfinite(bc));
        EXPECT_FALSE(beach_jump);

        bool bridge_jump = true;
        const double br1 = wg.edge_cost(0, 2, 1, 2, &bridge_jump);
        EXPECT_TRUE(std::isfinite(br1));
        EXPECT_FALSE(bridge_jump);
        const double br2 = wg.edge_cost(1, 2, 2, 2, &bridge_jump);
        EXPECT_TRUE(std::isfinite(br2));
        EXPECT_FALSE(bridge_jump);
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
