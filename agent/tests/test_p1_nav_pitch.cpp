#include "test_framework.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/pitch_control.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/task_recovery.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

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

namespace {

class SimpleClock final : public petit::IClock {
public:
    double t = 10.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class SimpleTouch final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class SolidFrameSource final : public petit::IFrameSource {
public:
    petit::Image img;
    explicit SolidFrameSource(petit::Image im) : img(std::move(im)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(img.clone());
    }
};

} // namespace

PETIT_TEST(Nav04AtomicGenerationCommitVerifyAndBackwardCompat) {
    namespace nav = petit::nav;
    namespace bpp = petit::nav::bpp;
    TempDir tmp("nav04");

    // 1. 构造合法视觉岛屿缓存并原子提交 generation.json
    const std::string island_id = "island_gen_a";
    auto dir_res = nav::island_dir_path(tmp.path, island_id);
    EXPECT_TRUE(dir_res.ok());
    const fs::path idir = dir_res.value;

    petit::Image pano(160, 120, petit::PixelFormat::BGR24, 0);
    pano.fill_bgr(70, 150, 80);
    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "gen_test";
    meta.tile_size_px = 32.0;
    meta.grid_w = 5;
    meta.grid_h = 4;
    meta.pano_w = 160;
    meta.pano_h = 120;
    meta.rebuild_tier = "A";
    meta.terrain_only = false;

    nav::GridData gd{};
    gd.width = 5;
    gd.height = 4;
    gd.tile_size_px = 32.0;
    gd.cells.assign(20, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    std::vector<nav::MapObject> objs;
    nav::MapObject t{};
    t.id = "tree_1";
    t.species = "plain";
    t.x = t.trunk_x = t.approach_x = 2.5;
    t.y = t.trunk_y = t.approach_y = 2.5;
    objs.push_back(t);

    auto p_png = nav::encode_png_bytes(pano.view());
    auto g_bin = nav::encode_grid_bin(gd, true);
    EXPECT_TRUE(p_png.ok() && g_bin.ok());
    auto to_vec = [](std::string_view s) { return std::vector<std::uint8_t>(s.begin(), s.end()); };
    std::vector<nav::StagedIslandFile> gen1 = {
        {"pano_rect.png", p_png.value, true},
        {"pano_meta.json", to_vec(nav::encode_island_meta_json(meta)), true},
        {"grid.bin", g_bin.value, true},
        {"objects.json", to_vec(nav::encode_map_objects_json(objs)), true},
    };
    auto committed1 = nav::commit_island_generation(idir, island_id, "A", false, gen1);
    EXPECT_TRUE(committed1.ok());
    EXPECT_TRUE(fs::is_regular_file(idir / "generation.json"));

    nav::IslandGenerationManifest loaded_gen{};
    EXPECT_TRUE(nav::verify_island_generation(idir, &loaded_gen).ok());
    EXPECT_EQ(loaded_gen.generation_id, committed1.value.generation_id);
    EXPECT_EQ(loaded_gen.files.size(), std::size_t{4});

    // 无效批次（非法文件名）必须在写任何正式文件前失败，保留上一代完好无损
    std::vector<nav::StagedIslandFile> bad_gen = gen1;
    bad_gen.push_back({"../escape.json", to_vec("{}"), true});
    EXPECT_FALSE(nav::commit_island_generation(idir, island_id, "A", false, bad_gen).ok());
    nav::IslandGenerationManifest after_bad{};
    EXPECT_TRUE(nav::verify_island_generation(idir, &after_bad).ok());
    EXPECT_EQ(after_bad.generation_id, committed1.value.generation_id);

    // NavSession::try_attach 正常挂载完整代次
    SimpleClock clk;
    SimpleTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    SolidFrameSource frames(pano.clone());
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::NavSessionOptions nopt{};
    nopt.pi_root = tmp.path.string();
    nopt.island_id = island_id;
    nopt.allow_initial_map_open = false;

    nav::NavSession sess_ok;
    EXPECT_TRUE(sess_ok.try_attach(ctx, "woodcutting", nopt));

    // 2. 模拟跨代混读/半写入：篡改 grid.bin 但未更新 generation.json -> 校验与挂载必须拒绝！
    gd.set(1, 1, nav::GridCellKind::Blocked);
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_FALSE(nav::verify_island_generation(idir).ok());
    nav::NavSession sess_torn;
    EXPECT_FALSE(sess_torn.try_attach(ctx, "woodcutting", nopt));

    // 3. 缺失必需文件（删除 objects.json）-> 校验与挂载必须拒绝！
    EXPECT_TRUE(nav::commit_island_generation(idir, island_id, "A", false, gen1).ok());
    fs::remove(idir / "objects.json");
    EXPECT_FALSE(nav::verify_island_generation(idir).ok());
    nav::NavSession sess_missing;
    EXPECT_FALSE(sess_missing.try_attach(ctx, "woodcutting", nopt));

    // 4. 向后兼容：移除 generation.json 的旧缓存目录仍可平滑降级挂载！
    EXPECT_TRUE(nav::commit_island_generation(idir, island_id, "A", false, gen1).ok());
    fs::remove(idir / "generation.json");
    EXPECT_TRUE(nav::verify_island_generation(idir).ok());
    nav::NavSession sess_legacy;
    EXPECT_TRUE(sess_legacy.try_attach(ctx, "woodcutting", nopt));

    // 5. BPP 源快照 manifest 摘要校验：同长度篡改内容会被拒绝，V1 三列旧 manifest 保持兼容
    const fs::path snap_root = tmp.path / "bpp_snap";
    const fs::path src_root = tmp.path / "bpp_src";
    const fs::path nav_dir = src_root / "Navmesh" / "Uid_99";
    const fs::path btid_dir = src_root / "BlockTerrainInfo" / "Uid_99";
    fs::create_directories(nav_dir);
    fs::create_directories(btid_dir);
    auto write_str = [](const fs::path& p, const std::string& s) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(s.data(), static_cast<std::streamsize>(s.size()));
    };
    write_str(nav_dir / "navmesh_2_10000031_1.nav", "NVDB_PAYLOAD_A");
    for (const auto ly : bpp::kRequiredLayers) {
        write_str(btid_dir / ("2_10000031_" + std::string(ly) + ".bin"), "BTID_PAYLOAD_A");
    }
    bpp::MapKey key{};
    auto synced = bpp::sync_read_only_snapshot(snap_root, key, src_root, "com.miHoYo.Planet", "99");
    EXPECT_TRUE(synced.ok());
    auto loaded_snap = bpp::load_synced_snapshot(snap_root, key, "99");
    EXPECT_TRUE(loaded_snap.ok());

    // 同字节数篡改已同步的 navmesh 文件：带摘要的 manifest 必须直接拒绝读取该受损快照，
    // 重新从 src_root 同步时必须识别摘要差异并修复该文件（不按相同 size+mtime 误判未变化）！
    write_str(synced.value.navmesh_path, "NVDB_TAMPERED!");
    EXPECT_FALSE(bpp::load_synced_snapshot(snap_root, key, "99").ok());
    auto resynced = bpp::sync_read_only_snapshot(snap_root, key, src_root, "com.miHoYo.Planet", "99");
    EXPECT_TRUE(resynced.ok());
    EXPECT_TRUE(bpp::load_synced_snapshot(snap_root, key, "99").ok());
    auto repaired_bytes = bpp::read_file_bytes(resynced.value.navmesh_path);
    EXPECT_TRUE(repaired_bytes.ok());
    EXPECT_EQ(std::string(repaired_bytes.value.begin(), repaired_bytes.value.end()),
              std::string("NVDB_PAYLOAD_A"));

    // 6. NavSession::poll_overrides 热重载必须先校 generation.json 并同步重读 elevation.bin：
    //    既不丢失高程与陡崖禁行，也能拦住损坏/半写磁盘重载。
    {
        TempDir ov_tmp("nav_poll_overrides_elev");
        const std::string ov_id = "island_poll_elev";
        const fs::path ov_dir = ov_tmp.path / "cache" / "islands" / ov_id;
        fs::create_directories(ov_dir);

        nav::IslandMeta ometa{};
        ometa.island_id = ov_id;
        ometa.display_name = "elev_override_test";
        ometa.tile_size_px = 32.0;
        ometa.grid_w = 9;
        ometa.grid_h = 7;
        ometa.pano_w = 288;
        ometa.pano_h = 224;
        ometa.rebuild_tier = "B";
        ometa.terrain_only = true;

        nav::GridData ogd{};
        ogd.width = 9;
        ogd.height = 7;
        ogd.tile_size_px = 32.0;
        ogd.cells.assign(63, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        ogd.elevation.assign(63, 0u);
        // x=4 整列筑成高程 2 的陡崖墙（|dz|=2 禁行），仅 (4, 1) 留平路缺口（高程 0）。
        for (int y = 0; y < 7; ++y) {
            if (y != 1) ogd.set_elevation(4, y, 2u);
        }

        auto og_bin = nav::encode_grid_bin(ogd, true);
        auto oe_bin = nav::encode_grid_elevation_bin(ogd);
        EXPECT_TRUE(og_bin.ok() && oe_bin.ok());
        std::vector<nav::StagedIslandFile> ogen = {
            {"pano_meta.json", to_vec(nav::encode_island_meta_json(ometa)), true},
            {"grid.bin", og_bin.value, true},
            {"elevation.bin", oe_bin.value, true},
        };
        EXPECT_TRUE(nav::commit_island_generation(ov_dir, ov_id, "B", true, ogen).ok());

        nav::NavSessionOptions ov_opt{};
        ov_opt.pi_root = ov_tmp.path.string();
        ov_opt.island_id = ov_id;
        ov_opt.allow_initial_map_open = false;

        nav::NavSession sess_ov;
        EXPECT_TRUE(sess_ov.try_attach(ctx, "woodcutting", ov_opt));
        EXPECT_TRUE(sess_ov.grid().has_elevation());
        EXPECT_EQ(static_cast<int>(sess_ov.grid().elevation_at(4, 3)), 2);

        auto route_avoids_cliff = [](const nav::WeightedTraversableGrid& g) {
            const auto res = nav::plan_path_astar(g, {1, 3}, {7, 3}, /*allow_diagonal=*/false);
            if (!res.found) return false;
            bool passed_gap = false;
            for (const auto& t : res.waypoints) {
                if (t.gx == 4 && t.gy != 1) return false; // 绝不能穿越 |dz|=2 陡崖
                if (t.gx == 4 && t.gy == 1) passed_gap = true;
            }
            return passed_gap;
        };
        EXPECT_TRUE(route_avoids_cliff(sess_ov.grid()));

        // 触发第一次 user_overrides.json 热重载（revision=1）
        nav::UserMapOverrides ov{};
        ov.island_id = ov_id;
        ov.revision = 1;
        ov.cell_overrides.push_back(nav::CellOverride{1, 6, "blocked"});
        EXPECT_TRUE(nav::save_user_overrides(ov_dir / "user_overrides.json", ov).ok());
        EXPECT_TRUE(sess_ov.poll_overrides());
        EXPECT_EQ(sess_ov.grid().cell_kind(1, 6), nav::GridCellKind::Blocked);
        EXPECT_TRUE(sess_ov.grid().has_elevation());
        EXPECT_EQ(static_cast<int>(sess_ov.grid().elevation_at(4, 3)), 2);
        EXPECT_TRUE(route_avoids_cliff(sess_ov.grid()));

        // 篡改磁盘 elevation.bin（破坏 generation.json 摘要）并触发第二次热重载（revision=2）：
        // verify_island_generation 必须拦截损坏重载，保留原完好 base_grid_ 高程并继续生效新覆写！
        nav::GridData flat_gd = ogd;
        flat_gd.elevation.assign(63, 0u);
        auto flat_eb = nav::encode_grid_elevation_bin(flat_gd);
        EXPECT_TRUE(flat_eb.ok());
        {
            std::ofstream ofs(ov_dir / "elevation.bin", std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(flat_eb.value.data()),
                      static_cast<std::streamsize>(flat_eb.value.size()));
        }
        EXPECT_FALSE(nav::verify_island_generation(ov_dir).ok());
        ov.revision = 2;
        ov.cell_overrides.push_back(nav::CellOverride{2, 6, "blocked"});
        EXPECT_TRUE(nav::save_user_overrides(ov_dir / "user_overrides.json", ov).ok());
        EXPECT_TRUE(sess_ov.poll_overrides());
        EXPECT_EQ(sess_ov.grid().cell_kind(2, 6), nav::GridCellKind::Blocked);
        EXPECT_TRUE(sess_ov.grid().has_elevation());
        EXPECT_EQ(static_cast<int>(sess_ov.grid().elevation_at(4, 3)), 2);
        EXPECT_TRUE(route_avoids_cliff(sess_ov.grid()));
    }
}

PETIT_TEST(Nav08RevokesEmptyPanoAndSameSizeZeroShiftShortcuts) {
    namespace nav = petit::nav;

    auto make_world_tex = [](int w, int h) {
        petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < h; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < w; ++x) {
                const double fx = static_cast<double>(x);
                const double fy = static_cast<double>(y);
                const double wave = 128.0 + 38.0 * std::sin(fx * 0.051 + fy * 0.037) +
                                    30.0 * std::cos(fx * 0.093 - fy * 0.071);
                const std::uint32_t cell =
                    static_cast<std::uint32_t>((x / 19) * 73856093u ^ (y / 19) * 19349663u);
                const double blk = static_cast<double>(cell % 41u) - 20.0;
                const int r = static_cast<int>(std::clamp(wave - blk * 0.4 - 12.0, 28.0, 200.0));
                const int g = static_cast<int>(std::clamp(wave + blk + 14.0, 44.0, 226.0));
                const int b = static_cast<int>(std::clamp(wave - blk * 0.5 - 4.0, 32.0, 210.0));
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::max(g, r + 12));
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
        return img;
    };

    const petit::Image world = make_world_tex(480, 360);
    const petit::Image pano = world.crop({0, 0, 320, 240});
    nav::IslandMeta meta{};
    meta.island_id = "nav08_test";
    meta.tile_size_px = 32.0;
    meta.grid_w = 10;
    meta.grid_h = 8;
    meta.pano_w = 320;
    meta.pano_h = 240;
    meta.use_spherical_unwarp = false;
    meta.terrain_only = false;

    nav::PlayerArrowHit hit{};
    hit.foot_px = {140.0, 110.0};
    hit.centroid_px = {140.0, 106.0};
    hit.apex_px = {140.0, 96.0};
    hit.bbox_px = {130, 95, 20, 20};
    hit.confidence = 0.9;

    // 1. 缺 pano_bgr（即使 terrain_only=false）：必须拒绝投影，绝不假返 NCC=1.0！
    double ncc_empty = -1.0;
    const auto proj_empty = nav::project_map_hit_to_pano_px(
        pano.view(), hit, petit::ImageView{}, meta, std::nullopt, &ncc_empty);
    EXPECT_FALSE(proj_empty.has_value());
    EXPECT_NEAR(ncc_empty, 0.0, 1e-9);

    // 2. 同尺寸但无纹理/不相关帧：必须拒绝，绝不短路返回 NCC=1.0！
    petit::Image blank(320, 240, petit::PixelFormat::BGR24, 0);
    blank.fill_bgr(120, 140, 120);
    double ncc_blank = -1.0;
    EXPECT_FALSE(nav::project_map_hit_to_pano_px(
                     blank.view(), hit, pano.view(), meta, std::nullopt, &ncc_blank)
                     .has_value());

    // 3. 同尺寸平移帧（strip 相对 pano 平移 (+36, +24)）：必须检出真实偏移，而非直接返零偏移！
    const petit::Image shifted = world.crop({36, 24, 320, 240});
    double ncc_shift = -1.0;
    const auto proj_shift = nav::project_map_hit_to_pano_px(
        shifted.view(), hit, pano.view(), meta, std::nullopt, &ncc_shift);
    EXPECT_TRUE(proj_shift.has_value());
    EXPECT_TRUE(ncc_shift >= 0.50);
    EXPECT_NEAR(proj_shift->foot_px.x, 140.0 + 36.0, 2.0);
    EXPECT_NEAR(proj_shift->foot_px.y, 110.0 + 24.0, 2.0);

    // 4. 同尺寸真实同画布帧：真实配准通过且偏移近似 (0, 0)
    double ncc_same = -1.0;
    const auto proj_same = nav::project_map_hit_to_pano_px(
        pano.view(), hit, pano.view(), meta, std::nullopt, &ncc_same);
    EXPECT_TRUE(proj_same.has_value());
    EXPECT_TRUE(ncc_same >= 0.75);
    EXPECT_NEAR(proj_same->foot_px.x, 140.0, 1.5);
    EXPECT_NEAR(proj_same->foot_px.y, 110.0, 1.5);
}

PETIT_TEST(Nav12TurnAccountingSlowWalkAndOriginReset) {
    namespace nav = petit::nav;

    struct FakeClock final : public petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };

    // 1. turn_camera_for_calib 低灵敏度 (0.08°/px) 可走完 180°，触控失败时严格按实际成功次数记账
    {
        struct FailAfterTouch final : public petit::ITouchBackend {
            int max_camera_drags = 1000;
            int camera_drags = 0;
            bool touch_down(int c, int, int, int) override {
                if (c == petit::VirtualJoystick::kCameraContact) {
                    if (camera_drags >= max_camera_drags) return false;
                    ++camera_drags;
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return false; }
        };

        FakeClock clk;
        petit::CoordMapper mapper(1280, 720);

        FailAfterTouch tb_full;
        petit::TouchGuard guard_full(tb_full, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick joy_full(guard_full, mapper, clk);
        petit::TaskContext ctx_full{};
        ctx_full.touch = &guard_full;
        ctx_full.clock = &clk;
        ctx_full.mapper = &mapper;

        const auto full_turn = nav::detail::turn_camera_for_calib(ctx_full, joy_full, 180.0, 0.08);
        EXPECT_TRUE(full_turn.completed);
        EXPECT_TRUE(full_turn.drags_succeeded >= 12);
        EXPECT_NEAR(std::abs(full_turn.applied_deg), 180.0, 3.0);
        EXPECT_TRUE(std::abs(full_turn.remaining_deg) < 3.0);

        FailAfterTouch tb_partial;
        tb_partial.max_camera_drags = 2;
        petit::TouchGuard guard_partial(tb_partial, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick joy_partial(guard_partial, mapper, clk);
        petit::TaskContext ctx_partial{};
        ctx_partial.touch = &guard_partial;
        ctx_partial.clock = &clk;
        ctx_partial.mapper = &mapper;

        const auto partial_turn = nav::detail::turn_camera_for_calib(ctx_partial, joy_partial, 170.0, 0.08);
        EXPECT_FALSE(partial_turn.completed);
        EXPECT_EQ(partial_turn.drags_succeeded, 2);
        EXPECT_NEAR(partial_turn.applied_deg, 2.0 * 180.0 * 0.08, 1e-3);
        EXPECT_NEAR(partial_turn.remaining_deg, 170.0 - partial_turn.applied_deg, 1e-3);
    }

    // 2. PoseEstimator2D::predict_and_fuse 在非冲刺半推 (mag=0.45) 消费 v_slow_walk，满推 (mag=1.0) 保持 v_walk
    {
        nav::CalibrationData c1{};
        c1.v_walk = 3.0;
        c1.v_sprint = 4.5;
        c1.v_slow_walk = 0.9;
        nav::CalibrationData c2 = c1;
        c2.v_slow_walk = 1.8;

        nav::PoseEstimator2D e1, e2;
        e1.reset(10.0, 10.0, 0.0, 0.0, 0.0, true, true);
        e2.reset(10.0, 10.0, 0.0, 0.0, 0.0, true, true);

        nav::MotionCommand slow_cmd{};
        slow_cmd.dt_s = 1.0;
        slow_cmd.moving = true;
        slow_cmd.sprinting = false;
        slow_cmd.move_rel_deg = 0.0;
        slow_cmd.move_magnitude = 0.45;
        const auto p1 = e1.predict_and_fuse(slow_cmd, nullptr, c1);
        const auto p2 = e2.predict_and_fuse(slow_cmd, nullptr, c2);
        EXPECT_NEAR(10.0 - p1.y, 0.9, 1e-6);
        EXPECT_NEAR(10.0 - p2.y, 1.8, 1e-6);

        nav::MotionCommand full_cmd = slow_cmd;
        full_cmd.move_magnitude = 1.0;
        const auto p1_full = e1.predict_and_fuse(full_cmd, nullptr, c1);
        const auto p2_full = e2.predict_and_fuse(full_cmd, nullptr, c2);
        EXPECT_NEAR(p1.y - p1_full.y, 3.0, 1e-6);
        EXPECT_NEAR(p2.y - p2_full.y, 3.0, 1e-6);
    }

    // 3. run_multi_speed_flat_calibration：冲刺段漏测后慢走段必须先重测新鲜起点且绝不置 speed_calibrated=true；
    //    三段全测通时才置 speed_calibrated=true 且实测值吻合。
    {
        auto make_map_canvas = [](int w, int h) {
            petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
            for (int y = 0; y < h; ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = 0; x < w; ++x) {
                    const double fx = static_cast<double>(x);
                    const double fy = static_cast<double>(y);
                    const double wave = 196.0 + 20.0 * std::sin(fx * 0.043 + fy * 0.031) +
                                        16.0 * std::cos(fx * 0.079 - fy * 0.057);
                    const std::uint32_t cell =
                        static_cast<std::uint32_t>((x / 23) * 73856093u ^ (y / 23) * 19349663u);
                    const double blk = static_cast<double>(cell % 29u) - 14.0;
                    const int b = static_cast<int>(std::clamp(wave + blk * 0.6 + 8.0, 165.0, 245.0));
                    const int g = static_cast<int>(std::clamp(wave + blk * 0.8 + 12.0, 170.0, 248.0));
                    const int r = static_cast<int>(std::clamp(wave - blk * 0.4 - 6.0, 158.0, 232.0));
                    row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                    row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                    row[x * 3 + 2] = static_cast<std::uint8_t>(r);
                }
            }
            return img;
        };

        auto draw_arrow = [](petit::Image& img, double cx, double cy, double yaw_deg) {
            constexpr double kTip = 16.0;
            constexpr double kBack = 8.0;
            constexpr double kHalfBase = 8.0;
            const double rad = yaw_deg * nav::kDegToRad;
            const double ux = std::sin(rad);
            const double uy = -std::cos(rad);
            const double px = -uy;
            const double py = ux;
            const nav::Vec2d v0{cx + ux * kTip, cy + uy * kTip};
            const nav::Vec2d v1{cx - ux * kBack + px * kHalfBase, cy - uy * kBack + py * kHalfBase};
            const nav::Vec2d v2{cx - ux * kBack - px * kHalfBase, cy - uy * kBack - py * kHalfBase};
            auto cross = [](nav::Vec2d a, nav::Vec2d c, nav::Vec2d p) {
                return (c.x - a.x) * (p.y - a.y) - (c.y - a.y) * (p.x - a.x);
            };
            const int x0 = std::max(0, static_cast<int>(std::floor(std::min({v0.x, v1.x, v2.x}))));
            const int x1 = std::min(img.width() - 1, static_cast<int>(std::ceil(std::max({v0.x, v1.x, v2.x}))));
            const int y0 = std::max(0, static_cast<int>(std::floor(std::min({v0.y, v1.y, v2.y}))));
            const int y1 = std::min(img.height() - 1, static_cast<int>(std::ceil(std::max({v0.y, v1.y, v2.y}))));
            for (int y = y0; y <= y1; ++y) {
                for (int x = x0; x <= x1; ++x) {
                    const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
                    const double c1 = cross(v0, v1, p);
                    const double c2 = cross(v1, v2, p);
                    const double c3 = cross(v2, v0, p);
                    if (!((c1 < 0.0 || c2 < 0.0 || c3 < 0.0) && (c1 > 0.0 || c2 > 0.0 || c3 > 0.0))) {
                        img.set_bgr(x, y, 15, 128, 255);
                    }
                }
            }
        };

        const petit::Image pano = make_map_canvas(1280, 720);
        nav::GridData gd{};
        gd.width = 40;
        gd.height = 22;
        gd.cells.assign(40 * 22, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        nav::WeightedTraversableGrid wgrid(gd);
        nav::IslandMeta meta{};
        meta.island_id = "nav12_calib";
        meta.tile_size_px = 32.0;
        meta.grid_w = 40;
        meta.grid_h = 22;
        meta.pano_w = 1280;
        meta.pano_h = 720;
        meta.use_spherical_unwarp = false;
        meta.flat_max_zoom = false;

        auto run_calib_scenario = [&](bool miss_sprint_probe,
                                      bool stall_first_turn_leg = false,
                                      double true_dpp = 0.20,
                                      int* out_map_opens = nullptr) -> nav::CalibrationData {
            FakeClock clk;
            petit::CoordMapper mapper(1280, 720);

            double sim_x = 20.0;
            double sim_y = 11.0;
            double sim_yaw = 0.0;
            bool phone_open = false;
            bool map_open = false;
            int map_open_seq = 0;
            int cam_drag_count = 0;

            struct SimTouch final : public petit::ITouchBackend {
                FakeClock* clk = nullptr;
                double* sim_x = nullptr;
                double* sim_y = nullptr;
                double* sim_yaw = nullptr;
                bool* phone_open = nullptr;
                bool* map_open = nullptr;
                int* map_open_seq = nullptr;
                int* cam_drag_count = nullptr;
                bool stall_first_turn_leg = false;
                double true_dpp = 0.20;
                bool move_down = false;
                double move_start_t = 0.0;
                int joy_x0 = 0;
                int joy_y0 = 0;
                double move_mag = 0.0;
                bool sprint_down = false;
                bool cam_down = false;
                int cam_x0 = 0;
                int cam_x1 = 0;

                static bool near_pt(int x, int y, int tx, int ty, int tol = 45) {
                    return std::abs(x - tx) <= tol && std::abs(y - ty) <= tol;
                }

                bool touch_down(int c, int x, int y, int) override {
                    if (*map_open || *phone_open) return true;
                    if (c == petit::VirtualJoystick::kMoveContact) {
                        move_down = true;
                        move_start_t = clk->now_s();
                        joy_x0 = x;
                        joy_y0 = y;
                        move_mag = 0.0;
                    } else if (c == petit::VirtualJoystick::kActionContact) {
                        sprint_down = true;
                    } else if (c == petit::VirtualJoystick::kCameraContact) {
                        cam_down = true;
                        cam_x0 = x;
                        cam_x1 = x;
                    }
                    return true;
                }
                bool touch_move(int c, int x, int y, int) override {
                    if (*map_open || *phone_open) return true;
                    if (c == petit::VirtualJoystick::kMoveContact && move_down) {
                        const double dist =
                            std::hypot(static_cast<double>(x - joy_x0), static_cast<double>(y - joy_y0));
                        move_mag = std::clamp(dist / petit::VirtualJoystick::kDefaultRadius720, 0.0, 1.0);
                    } else if (c == petit::VirtualJoystick::kCameraContact && cam_down) {
                        cam_x1 = x;
                    }
                    return true;
                }
                bool touch_up(int c) override {
                    if (*map_open || *phone_open) return true;
                    if (c == petit::VirtualJoystick::kMoveContact && move_down) {
                        const double dt = std::max(0.0, clk->now_s() - move_start_t);
                        const bool in_turn_phase = (*map_open_seq >= 3);
                        const double v = (stall_first_turn_leg && in_turn_phase)
                                             ? 0.05
                                             : (sprint_down ? 4.2 : (move_mag <= 0.65 ? 1.4 : 2.6));
                        const double rad = (*sim_yaw) * nav::kDegToRad;
                        *sim_x = std::clamp(*sim_x + v * dt * std::sin(rad), 2.5, 37.5);
                        *sim_y = std::clamp(*sim_y - v * dt * std::cos(rad), 2.5, 19.5);
                        move_down = false;
                        move_mag = 0.0;
                    } else if (c == petit::VirtualJoystick::kActionContact) {
                        sprint_down = false;
                    } else if (c == petit::VirtualJoystick::kCameraContact && cam_down) {
                        const double dx = static_cast<double>(cam_x1 - cam_x0);
                        *sim_yaw = nav::normalize_angle_deg(*sim_yaw + dx * true_dpp);
                        if (*map_open_seq >= 3 && std::abs(dx) >= 100.0) {
                            ++(*cam_drag_count);
                        }
                        cam_down = false;
                    }
                    return true;
                }
                bool click(int x, int y, int, int) override {
                    if (near_pt(x, y, 62, 34, 25)) {
                        *phone_open = true;
                        *map_open = false;
                    } else if (near_pt(x, y, 330, 361, 25)) {
                        *phone_open = false;
                        *map_open = true;
                        ++(*map_open_seq);
                    } else if (near_pt(x, y, 1212, 54, 30) || near_pt(x, y, 80, 69, 25)) {
                        *phone_open = false;
                        *map_open = false;
                    }
                    return true;
                }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
            };

            SimTouch tb;
            tb.clk = &clk;
            tb.sim_x = &sim_x;
            tb.sim_y = &sim_y;
            tb.sim_yaw = &sim_yaw;
            tb.phone_open = &phone_open;
            tb.map_open = &map_open;
            tb.map_open_seq = &map_open_seq;
            tb.cam_drag_count = &cam_drag_count;
            tb.stall_first_turn_leg = stall_first_turn_leg;
            tb.true_dpp = true_dpp;

            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));

            struct SimFrames final : public petit::IFrameSource {
                FakeClock* clk = nullptr;
                const petit::Image* pano = nullptr;
                const nav::IslandMeta* meta = nullptr;
                const double* sim_x = nullptr;
                const double* sim_y = nullptr;
                const double* sim_yaw = nullptr;
                const bool* map_open = nullptr;
                const int* map_open_seq = nullptr;
                const int* cam_drag_count = nullptr;
                double foot_offset_px = 18.0;
                bool miss_sprint_probe = false;
                bool stall_first_turn_leg = false;
                decltype(draw_arrow)* painter = nullptr;
                int world_tick = 0;

                petit::Result<petit::Image> capture() override {
                    if (*map_open) {
                        petit::Image f = pano->clone();
                        // 第 2 次开图是冲刺段终点探测；miss_sprint_probe=true 时故意省略箭头触发漏测。
                        if (miss_sprint_probe && *map_open_seq == 2) {
                            clk->sleep_s(4.0);
                        } else {
                            // 游戏中橙箭头位于角色落脚点正前方 arrow_foot_offset_px 处。
                            const nav::Vec2d foot = meta->tile_to_px(*sim_x, *sim_y);
                            const double rad = (*sim_yaw) * nav::kDegToRad;
                            const double cx = foot.x + std::sin(rad) * foot_offset_px;
                            const double cy = foot.y - std::cos(rad) * foot_offset_px;
                            (*painter)(f, cx, cy, *sim_yaw);
                        }
                        return petit::Result<petit::Image>::success(std::move(f));
                    }
                    // 主世界滚动纹理帧；stall_first_turn_leg 第 1 条转镜腿返回静止帧触发 st_t=true 早退！
                    petit::Image wf(1280, 720, petit::PixelFormat::BGR24, 0);
                    wf.fill_bgr(110, 155, 130);
                    const bool freeze = stall_first_turn_leg && (*cam_drag_count == 1);
                    const int shift = freeze ? 0 : ((world_tick++ * 37) % 160);
                    for (int x = shift; x < 1280; x += 160) {
                        wf.fill_rect_bgr({x, 120, 60, 480}, 75, 120, 95);
                    }
                    return petit::Result<petit::Image>::success(std::move(wf));
                }
            };

            SimFrames frames;
            frames.clk = &clk;
            frames.pano = &pano;
            frames.meta = &meta;
            frames.sim_x = &sim_x;
            frames.sim_y = &sim_y;
            frames.sim_yaw = &sim_yaw;
            frames.map_open = &map_open;
            frames.map_open_seq = &map_open_seq;
            frames.cam_drag_count = &cam_drag_count;
            frames.miss_sprint_probe = miss_sprint_probe;
            frames.stall_first_turn_leg = stall_first_turn_leg;
            frames.painter = &draw_arrow;

            struct MapOcr final : public petit::IOcrProvider {
                const bool* phone_open = nullptr;
                const bool* map_open = nullptr;
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (*phone_open && roi.x == 90 && roi.y == 140) {
                        return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {300, 395, 60, 28}, 0.98}};
                    }
                    if (!*phone_open && *map_open && roi.x >= 800 && roi.y <= 40) {
                        return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                    }
                    return {};
                }
            };
            MapOcr ocr;
            ocr.phone_open = &phone_open;
            ocr.map_open = &map_open;

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clk;
            ctx.mapper = &mapper;

            nav::CalibrationData calib{};
            calib.deg_per_camera_px = 0.20;
            calib.speed_calibrated = false;
            calib.yaw_calibrated = false;
            nav::sanitize_calibration(calib);
            frames.foot_offset_px = calib.arrow_foot_offset_px;

            nav::PlayerArrowHit before{};
            const nav::Vec2d start_foot = meta.tile_to_px(sim_x, sim_y);
            before.foot_px = start_foot;
            before.centroid_px = {start_foot.x, start_foot.y - calib.arrow_foot_offset_px};
            before.apex_px = {start_foot.x, start_foot.y - calib.arrow_foot_offset_px - 12.0};
            before.yaw_deg = 0.0;
            before.yaw_known = true;
            before.confidence = 0.95;

            nav::detail::run_multi_speed_flat_calibration(
                ctx, wgrid, meta, {}, before, calib, /*assume_min_zoom=*/true, /*grace_s=*/0.0, pano.view());
            if (out_map_opens != nullptr) *out_map_opens = map_open_seq;
            return calib;
        };

        const auto partial_calib = run_calib_scenario(/*miss_sprint_probe=*/true);
        // 冲刺段漏测后绝不置 speed_calibrated=true；慢走段通过新鲜起点重测仍能准确测得 ~1.4 tiles/s。
        EXPECT_FALSE(partial_calib.speed_calibrated);
        EXPECT_NEAR(partial_calib.v_walk, 2.6, 0.45);
        EXPECT_NEAR(partial_calib.v_slow_walk, 1.4, 0.35);

        const auto full_calib = run_calib_scenario(/*miss_sprint_probe=*/false);
        EXPECT_TRUE(full_calib.speed_calibrated);
        EXPECT_NEAR(full_calib.v_walk, 2.6, 0.45);
        EXPECT_NEAR(full_calib.v_sprint, 4.2, 0.65);
        EXPECT_NEAR(full_calib.v_slow_walk, 1.4, 0.35);

        // 3. 第 1 转镜腿 (+140px) 转镜后卡阻早退：必须立即作废转镜前旧 ref_yaw 并清零 ref_origin_valid，
        //    反向腿重探取得转后真实朝向后仍精确标定真实斜率 true_dpp=0.30（绝不拿旧 0° 算出 0° 或污染）。
        int turn_stall_opens = 0;
        const auto turn_stall_calib = run_calib_scenario(
            /*miss_sprint_probe=*/false, /*stall_first_turn_leg=*/true, /*true_dpp=*/0.30, &turn_stall_opens);
        EXPECT_TRUE(turn_stall_calib.yaw_calibrated);
        EXPECT_NEAR(turn_stall_calib.deg_per_camera_px, 0.30, 0.04);
        EXPECT_TRUE(turn_stall_opens >= 5);

        // 4. NavSession::record_motion 与 PoseEstimator2D 共享分段线性慢走速度，且半推慢走绝不污染 calib_.v_walk！
        {
            TempDir slow_tmp("nav12_slow_walk_record_motion");
            const std::string sid = "island_slow_sync";
            const fs::path sdir = slow_tmp.path / "cache" / "islands" / sid;
            fs::create_directories(sdir);

            nav::IslandMeta smeta = meta;
            smeta.island_id = sid;
            smeta.display_name = "slow_sync";
            smeta.terrain_only = false;

            nav::CalibrationData init_cal{};
            init_cal.v_walk = 2.0;
            init_cal.v_sprint = 3.0;
            init_cal.v_slow_walk = 1.6;
            init_cal.deg_per_camera_px = 0.25;
            init_cal.arrow_foot_offset_px = 18.0;
            init_cal.speed_calibrated = false;
            init_cal.yaw_calibrated = true;

            EXPECT_TRUE(nav::save_island_meta(sdir / "pano_meta.json", smeta).ok());
            EXPECT_TRUE(nav::save_grid_bin(sdir / "grid.bin", gd, true).ok());
            EXPECT_TRUE(nav::save_png_file(sdir / "pano_rect.png", pano.view()).ok());
            EXPECT_TRUE(nav::save_map_objects(sdir / "objects.json", {}).ok());
            EXPECT_TRUE(nav::save_calibration(sdir / "calibration.json", init_cal).ok());

            FakeClock sclk;
            petit::CoordMapper smapper(1280, 720);
            double sx = 20.0;
            double sy = 16.0;
            double syaw = 0.0;
            bool sphone_open = false;
            bool smap_open = false;

            struct ReprobeTouch final : public petit::ITouchBackend {
                bool* phone_open = nullptr;
                bool* map_open = nullptr;
                static bool near_pt(int x, int y, int tx, int ty, int tol = 45) {
                    return std::abs(x - tx) <= tol && std::abs(y - ty) <= tol;
                }
                bool touch_down(int, int, int, int) override { return true; }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
                bool click(int x, int y, int, int) override {
                    if (near_pt(x, y, 62, 34, 25)) {
                        *phone_open = true;
                        *map_open = false;
                    } else if (near_pt(x, y, 330, 361, 25)) {
                        *phone_open = false;
                        *map_open = true;
                    } else if (near_pt(x, y, 1212, 54, 30) || near_pt(x, y, 80, 69, 25)) {
                        *phone_open = false;
                        *map_open = false;
                    }
                    return true;
                }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
            };
            struct ReprobeFrames final : public petit::IFrameSource {
                const petit::Image* pano = nullptr;
                const nav::IslandMeta* meta = nullptr;
                const double* sx = nullptr;
                const double* sy = nullptr;
                const double* syaw = nullptr;
                double foot_offset_px = 18.0;
                decltype(draw_arrow)* painter = nullptr;
                petit::Result<petit::Image> capture() override {
                    petit::Image f = pano->clone();
                    const nav::Vec2d foot = meta->tile_to_px(*sx, *sy);
                    const double rad = (*syaw) * nav::kDegToRad;
                    (*painter)(f, foot.x + std::sin(rad) * foot_offset_px,
                               foot.y - std::cos(rad) * foot_offset_px, *syaw);
                    return petit::Result<petit::Image>::success(std::move(f));
                }
            };
            struct ReprobeOcr final : public petit::IOcrProvider {
                const bool* phone_open = nullptr;
                const bool* map_open = nullptr;
                std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                    if (*phone_open && roi.x == 90 && roi.y == 140) {
                        return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {300, 395, 60, 28}, 0.98}};
                    }
                    if (!*phone_open && *map_open && roi.x >= 800 && roi.y <= 40) {
                        return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                    }
                    return {};
                }
            };

            ReprobeTouch stb;
            stb.phone_open = &sphone_open;
            stb.map_open = &smap_open;
            petit::TouchGuard sguard(stb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            ReprobeFrames sframes;
            sframes.pano = &pano;
            sframes.meta = &smeta;
            sframes.sx = &sx;
            sframes.sy = &sy;
            sframes.syaw = &syaw;
            sframes.painter = &draw_arrow;
            ReprobeOcr socr;
            socr.phone_open = &sphone_open;
            socr.map_open = &smap_open;

            std::string last_metric_json;
            petit::TaskContext sctx{};
            sctx.frames = &sframes;
            sctx.touch = &sguard;
            sctx.ocr = &socr;
            sctx.clock = &sclk;
            sctx.mapper = &smapper;
            sctx.log = [&](std::string_view line) {
                constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
                if (line.rfind(kPrefix, 0) == 0) {
                    last_metric_json = std::string(line.substr(kPrefix.size()));
                }
            };

            nav::NavSessionOptions sopt{};
            sopt.pi_root = slow_tmp.path.string();
            sopt.island_id = sid;
            sopt.allow_initial_map_open = true;
            sopt.assume_min_zoom = true;
            sopt.manual_zoom_grace_s = 0.0;
            sopt.min_reprobe_interval_s = 0.0;

            nav::NavSession sess;
            EXPECT_TRUE(sess.try_attach(sctx, "woodcutting", sopt));
            EXPECT_NEAR(sess.pose().y, 16.0, 0.35);

            // (a) 半推慢走（mag=0.45）持续 2.0s：有效移速为 v_slow_walk=1.6 tiles/s -> 预测位移 3.2 格！
            for (int i = 0; i < 4; ++i) {
                (void)sess.record_motion({}, {}, nav::MotionCommand{0.5, true, false, 0.0, 0.45, 0.0});
            }
            EXPECT_NEAR(sess.pose().y, 16.0 - 3.2, 0.35);
            sy = 16.0 - 3.2;
            last_metric_json.clear();
            EXPECT_TRUE(sess.maybe_reprobe(sctx, false, false, /*force=*/true));
            auto m1 = petit::parse_json(last_metric_json);
            EXPECT_TRUE(m1.ok() && m1.value.is_object());
            EXPECT_NEAR(m1.value.find("pred_dist")->as_double(0.0), 3.2, 0.05);
            EXPECT_NEAR(m1.value.find("speed_ratio")->as_double(0.0), 1.0, 0.12);
            // 半推慢走绝不污染 calib_.v_walk，也绝不置 speed_calibrated=true！
            EXPECT_NEAR(sess.calibration().v_walk, 2.0, 1e-6);
            EXPECT_FALSE(sess.calibration().speed_calibrated);

            // (b) 随后一段纯满推步行（mag=1.0）1.5s，真实位移 3.6 格（2.4 tiles/s）：正常触发在线 EMA 校准！
            for (int i = 0; i < 3; ++i) {
                (void)sess.record_motion({}, {}, nav::MotionCommand{0.5, true, false, 0.0, 1.0, 0.0});
            }
            sy = 16.0 - 3.2 - 3.6;
            EXPECT_TRUE(sess.maybe_reprobe(sctx, false, false, /*force=*/true));
            EXPECT_TRUE(sess.calibration().speed_calibrated);
            EXPECT_TRUE(sess.calibration().v_walk > 2.05);
            EXPECT_TRUE(sess.calibration().v_walk < 2.45);
        }
    }
}

PETIT_TEST(Nav14OfflineBOnlyMapUpdateProtectsVisualIslands) {
    namespace nav = petit::nav;
    namespace bpp = petit::nav::bpp;

    struct FakeClock final : public petit::IClock {
        double t = 50.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct ZeroTouch final : public petit::ITouchBackend {
        int ops = 0;
        bool touch_down(int, int, int, int) override { ++ops; return true; }
        bool touch_move(int, int, int, int) override { ++ops; return true; }
        bool touch_up(int) override { ++ops; return true; }
        bool click(int, int, int, int) override { ++ops; return true; }
        bool swipe(int, int, int, int, int, int, int) override { ++ops; return true; }
    };
    struct ZeroFrames final : public petit::IFrameSource {
        int calls = 0;
        petit::Result<petit::Image> capture() override {
            ++calls;
            return petit::Result<petit::Image>::failure("must not capture in offline b_only update");
        }
    };

    auto put_le16 = [](std::vector<std::uint8_t>& out, std::uint16_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    };
    auto put_le32 = [](std::vector<std::uint8_t>& out, std::uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
    };
    auto put_f32 = [&](std::vector<std::uint8_t>& out, float v) {
        std::uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        put_le32(out, u);
    };
    auto make_btid = [&](int scene, int map_id, const std::vector<std::pair<std::int16_t, std::int16_t>>& cells) {
        std::vector<std::uint8_t> out{'B', 'T', 'I', 'D'};
        put_le32(out, 2);
        put_le32(out, static_cast<std::uint32_t>(scene));
        put_le32(out, static_cast<std::uint32_t>(map_id));
        put_le32(out, 0);
        put_le32(out, 1);
        for (int i = 0; i < 20; ++i) out.push_back(0);
        put_le32(out, static_cast<std::uint32_t>(cells.size()));
        for (const auto& [gx, gz] : cells) {
            put_le16(out, static_cast<std::uint16_t>(gx));
            put_le16(out, static_cast<std::uint16_t>(gz));
        }
        return out;
    };
    auto make_nvdb = [&](int map_id, float y_height) {
        const std::array<std::array<float, 3>, 4> verts = {{
            {-6.0f, y_height, -6.0f},
            {6.0f, y_height, -6.0f},
            {6.0f, y_height, 6.0f},
            {-6.0f, y_height, 6.0f},
        }};
        const std::array<std::array<std::uint16_t, 3>, 2> polys = {{{0, 1, 2}, {0, 2, 3}}};
        std::vector<std::uint8_t> tile{'V', 'A', 'N', 'D'};
        put_le32(tile, 16);
        for (int i = 0; i < 12; ++i) tile.push_back(0);
        put_le32(tile, static_cast<std::uint32_t>(polys.size()));
        put_le32(tile, static_cast<std::uint32_t>(verts.size()));
        for (int i = 28; i < 72; ++i) tile.push_back(0);
        for (const auto& v : verts) {
            put_f32(tile, v[0]);
            put_f32(tile, v[1]);
            put_f32(tile, v[2]);
        }
        for (const auto& p : polys) {
            const std::size_t start = tile.size();
            for (std::uint16_t idx : p) put_le16(tile, idx);
            tile.resize(start + 24, 0);
            put_le16(tile, 1);
            tile.resize(start + 27, 0);
            tile.push_back(0);
            tile.push_back(static_cast<std::uint8_t>(p.size()));
            tile.resize(start + 32, 0);
        }
        std::vector<std::uint8_t> surface_tiles;
        put_le32(surface_tiles, 1);
        put_le32(surface_tiles, static_cast<std::uint32_t>(tile.size()));
        surface_tiles.insert(surface_tiles.end(), tile.begin(), tile.end());
        for (int i = 0; i < 16; ++i) surface_tiles.push_back(0);
        const std::string sname = "NavmeshSurface_0";
        std::vector<std::uint8_t> surface;
        put_le32(surface, static_cast<std::uint32_t>(4 + sname.size() + surface_tiles.size()));
        put_le32(surface, static_cast<std::uint32_t>(sname.size()));
        surface.insert(surface.end(), sname.begin(), sname.end());
        surface.insert(surface.end(), surface_tiles.begin(), surface_tiles.end());
        std::vector<std::uint8_t> out{'N', 'V', 'D', 'B'};
        put_le32(out, static_cast<std::uint32_t>(map_id));
        put_le32(out, 0x11223344u);
        put_le32(out, 0x55667788u);
        put_le32(out, 1);
        out.insert(out.end(), surface.begin(), surface.end());
        return out;
    };
    auto write_bytes = [](const fs::path& p, const std::vector<std::uint8_t>& b) {
        fs::create_directories(p.parent_path());
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
    };

    TempDir tmp("nav14_b_only");
    const fs::path pi_root = tmp.path / "pi";
    const fs::path game_root = tmp.path / "game_cache";
    const fs::path nav_dir = game_root / "Navmesh" / "Uid_7001";
    const fs::path btid_dir = game_root / "BlockTerrainInfo" / "Uid_7001";

    std::vector<std::pair<std::int16_t, std::int16_t>> open_cells;
    for (std::int16_t z = -4; z <= 4; ++z) {
        for (std::int16_t x = -4; x <= 4; ++x) open_cells.push_back({x, z});
    }
    write_bytes(nav_dir / "navmesh_2_10000031_99.nav", make_nvdb(10000031, 1.0f));
    for (const auto ly : bpp::kRequiredLayers) {
        const auto cells = (ly == "OpenArea")
                               ? open_cells
                               : std::vector<std::pair<std::int16_t, std::int16_t>>{{10, 10}};
        write_bytes(btid_dir / ("2_10000031_" + std::string(ly) + ".bin"), make_btid(2, 10000031, cells));
    }

    FakeClock clk;
    ZeroTouch tb;
    ZeroFrames frames;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    // 0. #1927 合规红线：未开启全局 AllowGameCacheRead 时，即使显式 terrain_source=b_only 也必须硬拒绝（0 触控 0 截帧）
    {
        nav::IslandMapInitConfig blocked_cfg =
            nav::IslandMapInitConfig::from_json(R"({"terrain_source":"b_only"})");
        blocked_cfg.pi_root = pi_root;
        blocked_cfg.game_cache_root = game_root;
        blocked_cfg.package = "com.miHoYo.Planet";
        EXPECT_FALSE(blocked_cfg.allow_game_cache_read);
        EXPECT_FALSE(blocked_cfg.effective_use_game_cache_terrain());
        EXPECT_FALSE(petit::run_island_map_init(ctx, blocked_cfg));
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(frames.calls, 0);
    }

    // 1. 先离线 Init 一份纯 B 岛屿，确认 0 触控 0 截帧并生成 generation.json + elevation.bin
    nav::IslandMapInitConfig icfg = nav::IslandMapInitConfig::from_json(
        R"({"allow_game_cache_read":true,"terrain_source":"b_only"})");
    icfg.pi_root = pi_root;
    icfg.game_cache_root = game_root;
    icfg.package = "com.miHoYo.Planet";
    EXPECT_TRUE(petit::run_island_map_init(ctx, icfg));
    EXPECT_EQ(tb.ops, 0);
    EXPECT_EQ(frames.calls, 0);

    // 找到生成的纯 B 目录
    const auto ids_after_init = nav::list_cached_island_ids(pi_root);
    EXPECT_EQ(static_cast<int>(ids_after_init.size()), 1);
    const std::string b_island_id = ids_after_init.front();
    auto b_dir_res = nav::island_dir_path(pi_root, b_island_id);
    EXPECT_TRUE(b_dir_res.ok());
    const fs::path b_island_dir = b_dir_res.value;
    nav::IslandGenerationManifest gen_before{};
    EXPECT_TRUE(nav::verify_island_generation(b_island_dir, &gen_before).ok());
    EXPECT_FALSE(gen_before.generation_id.empty());

    // 2. 同时在 pi_root 缓存下放一个已有视觉岛（terrain_only=false + pano_rect.png）验证绝不被 b_only 更新覆盖
    const std::string visual_id = "visual_island_guard";
    auto v_dir_res = nav::island_dir_path(pi_root, visual_id);
    EXPECT_TRUE(v_dir_res.ok());
    const fs::path visual_dir = v_dir_res.value;
    fs::create_directories(visual_dir);
    nav::IslandMeta vmeta{};
    vmeta.island_id = visual_id;
    vmeta.display_name = "视觉岛";
    vmeta.terrain_only = false;
    vmeta.bpp_uid = "7001";
    vmeta.bpp_navmesh = "navmesh_2_10000031_99.nav";
    vmeta.grid_w = 208;
    vmeta.grid_h = 144;
    EXPECT_TRUE(nav::save_island_meta(visual_dir / "pano_meta.json", vmeta).ok());
    write_bytes(visual_dir / "pano_rect.png", {0x89, 0x50, 0x4E, 0x47});

    // 3. 修改源 BPP 缓存（抬高高程并新增一个 Beach 格），调用 run_island_map_update(terrain_source="b_only")
    write_bytes(nav_dir / "navmesh_2_10000031_99.nav", make_nvdb(10000031, 4.2f));
    write_bytes(btid_dir / "2_10000031_Beach.bin", make_btid(2, 10000031, {{10, 10}, {11, 10}, {12, 10}}));

    {
        nav::IslandMapUpdateConfig blocked_ucfg =
            nav::IslandMapUpdateConfig::from_json(R"({"terrain_source":"b_only"})");
        blocked_ucfg.pi_root = pi_root;
        blocked_ucfg.game_cache_root = game_root;
        blocked_ucfg.package = "com.miHoYo.Planet";
        EXPECT_FALSE(blocked_ucfg.allow_game_cache_read);
        EXPECT_FALSE(blocked_ucfg.effective_use_game_cache_terrain());
        EXPECT_FALSE(petit::run_island_map_update(ctx, blocked_ucfg));
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(frames.calls, 0);
    }

    nav::IslandMapUpdateConfig ucfg = nav::IslandMapUpdateConfig::from_json(
        R"({"allow_game_cache_read":true,"terrain_source":"b_only"})");
    ucfg.pi_root = pi_root;
    ucfg.game_cache_root = game_root;
    ucfg.package = "com.miHoYo.Planet";
    EXPECT_TRUE(petit::run_island_map_update(ctx, ucfg));
    // 严格验证：零开图、零触控、零截帧！
    EXPECT_EQ(tb.ops, 0);
    EXPECT_EQ(frames.calls, 0);

    // 验证原子代次推进、elevation.bin 落盘且视觉岛完好无损
    nav::IslandGenerationManifest gen_after{};
    EXPECT_TRUE(nav::verify_island_generation(b_island_dir, &gen_after).ok());
    EXPECT_FALSE(gen_after.generation_id.empty());
    EXPECT_TRUE(gen_after.generation_id != gen_before.generation_id);
    EXPECT_TRUE(fs::is_regular_file(b_island_dir / "elevation.bin"));
    EXPECT_TRUE(fs::is_regular_file(visual_dir / "pano_rect.png"));

    // 4. 显式指定视觉岛 island_id 执行 b_only 更新：必须硬拒绝，绝不覆盖视觉岛！
    ucfg.island_id = visual_id;
    EXPECT_FALSE(petit::run_island_map_update(ctx, ucfg));
    EXPECT_EQ(tb.ops, 0);
    EXPECT_EQ(frames.calls, 0);
    auto vmeta_after = nav::load_island_meta(visual_dir / "pano_meta.json");
    EXPECT_TRUE(vmeta_after.ok());
    EXPECT_FALSE(vmeta_after.value.terrain_only);

    // 5. 未指定 island_id 且回退派生目录恰好含视觉产物时，落盘前终态护栏同样必须硬拒绝！
    ucfg.island_id.clear();
    write_bytes(b_island_dir / "pano_rect.png", {0x89, 0x50, 0x4E, 0x47});
    EXPECT_FALSE(petit::run_island_map_update(ctx, ucfg));
    EXPECT_EQ(tb.ops, 0);
    EXPECT_EQ(frames.calls, 0);
    EXPECT_TRUE(fs::is_regular_file(b_island_dir / "pano_rect.png"));
}

PETIT_TEST(Nav15DeadlinePropagationZoomCheckAndWideFovFirstOrder) {
    namespace nav = petit::nav;

    struct FakeClock final : public petit::IClock {
        double t = 200.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };

    auto make_map_canvas = [](int w, int h) {
        petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < h; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < w; ++x) {
                const double fx = static_cast<double>(x);
                const double fy = static_cast<double>(y);
                const double wave = 196.0 + 18.0 * std::sin(fx * 0.041 + fy * 0.033) +
                                    14.0 * std::cos(fx * 0.073 - fy * 0.059);
                const int b = static_cast<int>(std::clamp(wave + 10.0, 168.0, 244.0));
                const int g = static_cast<int>(std::clamp(wave + 12.0, 170.0, 246.0));
                const int r = static_cast<int>(std::clamp(wave - 8.0, 160.0, 230.0));
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
        return img;
    };

    auto draw_centered_arrow = [](petit::Image& img, double cx, double cy) {
        constexpr double kTip = 18.0;
        constexpr double kBack = 9.0;
        constexpr double kHalfBase = 9.0;
        const nav::Vec2d v0{cx, cy - kTip};
        const nav::Vec2d v1{cx + kHalfBase, cy + kBack};
        const nav::Vec2d v2{cx - kHalfBase, cy + kBack};
        auto cross = [](nav::Vec2d a, nav::Vec2d c, nav::Vec2d p) {
            return (c.x - a.x) * (p.y - a.y) - (c.y - a.y) * (p.x - a.x);
        };
        for (int y = static_cast<int>(cy - 22); y <= static_cast<int>(cy + 16); ++y) {
            for (int x = static_cast<int>(cx - 14); x <= static_cast<int>(cx + 14); ++x) {
                if (x < 0 || y < 0 || x >= img.width() || y >= img.height()) continue;
                const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
                const double c1 = cross(v0, v1, p);
                const double c2 = cross(v1, v2, p);
                const double c3 = cross(v2, v0, p);
                if (!((c1 < 0.0 || c2 < 0.0 || c3 < 0.0) && (c1 > 0.0 || c2 > 0.0 || c3 > 0.0))) {
                    img.set_bgr(x, y, 15, 128, 255);
                }
            }
        }
    };

    const petit::Image base_map = make_map_canvas(1280, 720);
    petit::Image map_with_arrow = base_map.clone();
    draw_centered_arrow(map_with_arrow, 640.0, 320.0);

    // 1. 严守 PR #54 红线 1：先宽视野定位再发 '+' 最大放大点击！
    {
        struct OrderTouch final : public petit::ITouchBackend {
            std::vector<std::string>* events = nullptr;
            int zoom_in_clicks = 0;
            bool fail_zoom_click = false;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (std::abs(x - 54) <= 25 && std::abs(y - 205) <= 25) {
                    if (events) events->push_back("zoom_in");
                    if (fail_zoom_click) return false;
                    ++zoom_in_clicks;
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        struct OrderFrames final : public petit::IFrameSource {
            const petit::Image* frame = nullptr;
            std::vector<std::string>* events = nullptr;
            petit::Result<petit::Image> capture() override {
                if (events) events->push_back("capture");
                return petit::Result<petit::Image>::success(frame->clone());
            }
        };

        FakeClock clk;
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> events;
        OrderTouch tb;
        tb.events = &events;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        OrderFrames frames;
        frames.frame = &map_with_arrow;
        frames.events = &events;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        const auto sum = nav::locate_player_on_map_closed_loop(
            ctx, "", 6, /*ensure_map_open=*/false, /*close_on_finish=*/false,
            /*enable_ocr=*/false, 0.10, /*zoom_max_after_found=*/true, "", clk.now_s() + 14.0);
        EXPECT_TRUE(sum.succeeded);
        EXPECT_EQ(tb.zoom_in_clicks, 8);
        // 严格次序校验：首帧宽视野 capture 必须先于第 1 次 '+' 放大点击，放大后还需二次复核 capture！
        EXPECT_FALSE(events.empty());
        EXPECT_EQ(events.front(), std::string("capture"));
        EXPECT_EQ(events.back(), std::string("capture"));

        // 2. ensure_max_map_zoom 失败（触控返回 false）时绝不假报最大倍率定位成功！
        events.clear();
        tb.zoom_in_clicks = 0;
        tb.fail_zoom_click = true;
        const auto fail_sum = nav::locate_player_on_map_closed_loop(
            ctx, "", 6, false, false, false, 0.10, true, "", clk.now_s() + 14.0);
        EXPECT_FALSE(fail_sum.succeeded);
        EXPECT_EQ(fail_sum.message, std::string("zoom_max_failed"));

        // 2b. 直接校验 locate_player_on_map_closed_loop 的单调 deadline_s 提前超时退出
        struct SlowBlankFrames final : public petit::IFrameSource {
            FakeClock* clk = nullptr;
            const petit::Image* blank = nullptr;
            petit::Result<petit::Image> capture() override {
                clk->sleep_s(1.2);
                return petit::Result<petit::Image>::success(blank->clone());
            }
        };
        SlowBlankFrames slow_frames;
        slow_frames.clk = &clk;
        slow_frames.blank = &base_map;
        petit::TaskContext ctx_to = ctx;
        ctx_to.frames = &slow_frames;
        tb.fail_zoom_click = false;
        const auto to_sum = nav::locate_player_on_map_closed_loop(
            ctx_to, "", 14, false, false, false, 0.24, true, "", clk.now_s() + 5.0);
        EXPECT_FALSE(to_sum.succeeded);
        EXPECT_EQ(to_sum.message, std::string("timeout"));
        EXPECT_TRUE(to_sum.elapsed_seconds < 7.0);
    }

    // 3. reprobe_player_on_map 统一 14s 单调 deadline 包住前置闭环搜索与缩放，超时不进兜底螺旋并洁净关图！
    {
        struct TimedTouch final : public petit::ITouchBackend {
            bool phone_open = false;
            bool map_open = false;
            int map_close_clicks = 0;
            int zoom_in_clicks = 0;
            int drag_ops = 0;
            bool touch_down(int, int, int, int) override { ++drag_ops; return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
                    phone_open = true;
                    map_open = false;
                } else if (std::abs(x - 330) <= 25 && std::abs(y - 361) <= 25) {
                    phone_open = false;
                    map_open = true;
                } else if (std::abs(x - 1212) <= 35 && std::abs(y - 54) <= 35) {
                    phone_open = false;
                    map_open = false;
                    ++map_close_clicks;
                } else if (std::abs(x - 80) <= 25 && std::abs(y - 69) <= 25) {
                    phone_open = false;
                    map_open = false;
                } else if (std::abs(x - 54) <= 25 && std::abs(y - 205) <= 25) {
                    ++zoom_in_clicks;
                }
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { ++drag_ops; return true; }
        };
        struct SlowNoArrowFrames final : public petit::IFrameSource {
            FakeClock* clk = nullptr;
            const petit::Image* blank_map = nullptr;
            const bool* map_open = nullptr;
            int map_captures = 0;
            petit::Result<petit::Image> capture() override {
                if (*map_open) {
                    ++map_captures;
                    // 模拟慢速截帧/OCR：每帧推进 1.5s，若未透传 14s deadline 会跑满 14 步闭环 (~50s+) 并进入兜底缩放与螺旋扫图。
                    if (map_captures >= 2) clk->sleep_s(1.5);
                    return petit::Result<petit::Image>::success(blank_map->clone());
                }
                petit::Image world(1280, 720, petit::PixelFormat::BGR24, 0);
                world.fill_bgr(90, 140, 110);
                return petit::Result<petit::Image>::success(std::move(world));
            }
        };
        struct MapAppOcr final : public petit::IOcrProvider {
            const bool* phone_open = nullptr;
            const bool* map_open = nullptr;
            petit::Rect phone_roi{};
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (*phone_open && roi == phone_roi) {
                    return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {300, 395, 60, 28}, 0.98}};
                }
                if (!*phone_open && *map_open && roi.x >= 800 && roi.y <= 40) {
                    return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
                }
                return {};
            }
        };

        FakeClock clk;
        petit::CoordMapper mapper(1280, 720);
        TimedTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SlowNoArrowFrames frames;
        frames.clk = &clk;
        frames.blank_map = &base_map;
        frames.map_open = &tb.map_open;
        MapAppOcr ocr;
        ocr.phone_open = &tb.phone_open;
        ocr.map_open = &tb.map_open;
        ocr.phone_roi = mapper.roi("phone_apps");

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::IslandMeta meta{};
        meta.island_id = "nav15_timeout";
        meta.tile_size_px = 32.0;
        meta.grid_w = 40;
        meta.grid_h = 22;
        meta.pano_w = 1280;
        meta.pano_h = 720;
        meta.flat_max_zoom = true;
        meta.use_spherical_unwarp = false;

        nav::CalibrationData calib{};
        nav::Pose2D pred{20.0, 11.0, 0.0};
        bool map_opened = false;
        const double t_start = clk.now_s();
        const auto hit = nav::reprobe_player_on_map(
            ctx, meta, pred, calib, true, 0.0, &map_opened, base_map.view());
        const double elapsed_s = clk.now_s() - t_start;

        EXPECT_TRUE(map_opened);
        EXPECT_FALSE(hit.has_value());
        // 必须在单调 14s 预算内及时退出（含开图 ~4s + 14s 预算 + 关图 ~3.5s <= 25s，绝不跑满 55s+ 且零兜底放大点击！）。
        EXPECT_TRUE(elapsed_s < 25.0);
        EXPECT_TRUE(frames.map_captures <= 16);
        EXPECT_EQ(tb.zoom_in_clicks, 0);
        EXPECT_FALSE(tb.map_open);
        EXPECT_TRUE(tb.map_close_clicks >= 1);
    }
}

PETIT_TEST(PitchOpticalFlowShiftMaskAndTextureGuard) {
    // 构造多频 2D 纹理全景（含清晰横/纵细节），支持任意偏移裁切并叠印静态 HUD 与中央角色列。
    auto make_panorama = [](int w, int h) {
        petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < h; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < w; ++x) {
                const double fx = static_cast<double>(x);
                const double fy = static_cast<double>(y);
                const double v1 = 128.0 + 46.0 * std::sin(fx * 0.067 + fy * 0.083) +
                                  34.0 * std::cos(fx * 0.113 - fy * 0.129);
                const std::uint32_t hcell =
                    static_cast<std::uint32_t>((x / 24) * 2654435761u ^ (y / 24) * 2246822519u);
                const double blk = static_cast<double>(hcell % 49u) - 24.0;
                const int b = static_cast<int>(std::clamp(v1 - blk * 0.5, 18.0, 238.0));
                const int g = static_cast<int>(std::clamp(v1 + blk * 0.8 + 8.0, 22.0, 245.0));
                const int r = static_cast<int>(std::clamp(v1 + blk * 0.3 - 6.0, 18.0, 238.0));
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
        return img;
    };

    auto stamp_static_hud_and_char = [](petit::Image& fr) {
        const int w = fr.width();
        const int h = fr.height();
        // 顶栏 HUD、底栏 HUD、右下按钮、中央静态角色立柱（必须被自动掩膜排除）。
        fr.fill_rect_bgr({0, 0, w, static_cast<int>(h * 0.12)}, 24, 28, 34);
        fr.fill_rect_bgr({0, static_cast<int>(h * 0.88), w, h - static_cast<int>(h * 0.88)}, 20, 24, 28);
        fr.fill_rect_bgr({static_cast<int>(w * 0.40), static_cast<int>(h * 0.32),
                          static_cast<int>(w * 0.20), static_cast<int>(h * 0.50)},
                         190, 210, 225);
    };

    // 1. 16:9 (1280x720)：+48px（背景向下移 -> 镜头仰视）、-36px（背景向上移 -> 镜头俯视）、0px（静止）
    {
        const petit::Image pano = make_panorama(1280, 1440);
        auto crop_at = [&](int y0) {
            petit::Image f = pano.crop({0, y0, 1280, 720});
            stamp_static_hud_and_char(f);
            return f;
        };
        const petit::Image f0 = crop_at(360);
        // 背景向下移 +48px => 视口向上移 48px (y0 = 360 - 48 = 312)
        const petit::Image f_up = crop_at(312);
        // 背景向上移 -36px => 视口向下移 36px (y0 = 360 + 36 = 396)
        const petit::Image f_dn = crop_at(396);

        const auto s_up = petit::measure_vertical_pitch_shift(f0.view(), f_up.view());
        EXPECT_TRUE(s_up.usable());
        EXPECT_EQ(s_up.method, std::string("patch_ncc"));
        EXPECT_NEAR(s_up.dy_720, 48.0, 3.0);

        const auto s_dn = petit::measure_vertical_pitch_shift(f0.view(), f_dn.view());
        EXPECT_TRUE(s_dn.usable());
        EXPECT_NEAR(s_dn.dy_720, -36.0, 3.0);

        const auto s_still = petit::measure_vertical_pitch_shift(f0.view(), f0.view());
        EXPECT_TRUE(s_still.usable());
        EXPECT_NEAR(s_still.dy_720, 0.0, 1.5);
    }

    // 2. 16:10 (1280x800)：归一化到 720p 尺度一致（原图下移 40px -> 720p 应为 40 * 720/800 = 36px）
    {
        const petit::Image pano = make_panorama(1280, 1600);
        petit::Image f0 = pano.crop({0, 400, 1280, 800});
        petit::Image f1 = pano.crop({0, 360, 1280, 800});
        stamp_static_hud_and_char(f0);
        stamp_static_hud_and_char(f1);
        const auto s1610 = petit::measure_vertical_pitch_shift(f0.view(), f1.view());
        EXPECT_TRUE(s1610.usable());
        EXPECT_NEAR(s1610.dy_720, 36.0, 3.5);
    }

    // 3. 纯色天空 / 纯竖条纹（缺垂直纹理）：必须识别为 low_texture，绝不乱报高置信位移
    {
        petit::Image sky(1280, 720, petit::PixelFormat::BGR24, 0);
        sky.fill_bgr(230, 195, 145);
        const auto s_sky = petit::measure_vertical_pitch_shift(sky.view(), sky.view());
        EXPECT_FALSE(s_sky.usable());
        EXPECT_EQ(s_sky.method, std::string("low_texture"));

        petit::Image vbars(1280, 720, petit::PixelFormat::BGR24, 0);
        vbars.fill_bgr(120, 175, 200);
        for (int x = 0; x < 1280; x += 120) {
            vbars.fill_rect_bgr({x, 0, 50, 720}, 85, 130, 155);
        }
        const auto s_bars = petit::measure_vertical_pitch_shift(vbars.view(), vbars.view());
        EXPECT_FALSE(s_bars.usable());
        EXPECT_EQ(s_bars.method, std::string("low_texture"));
    }
}

PETIT_TEST(PitchControllerCalibrateSetPitchPolarityCanopyAndLockFallback) {
    // 构建虚拟 3D 俯仰相机：u ∈ [0.0 (全俯视), 1.0 (全仰视)]，支持灵敏度、反相与树冠上视野反号视差。
    petit::Image world_pano(640, 1200, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < world_pano.height(); ++y) {
        std::uint8_t* row = world_pano.row(y);
        for (int x = 0; x < world_pano.width(); ++x) {
            const double fx = static_cast<double>(x);
            const double fy = static_cast<double>(y);
            const double v = 128.0 + 44.0 * std::sin(fx * 0.085 + fy * 0.095) +
                             32.0 * std::cos(fx * 0.141 - fy * 0.153);
            const std::uint32_t c =
                static_cast<std::uint32_t>((x / 16) * 73856093u ^ (y / 16) * 19349663u);
            const double blk = static_cast<double>(c % 45u) - 22.0;
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(v - blk * 0.4, 20.0, 236.0));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(v + blk * 0.7 + 6.0, 24.0, 244.0));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(v + blk * 0.2 - 4.0, 20.0, 236.0));
        }
    }

    struct VirtualPitchCam {
        const petit::Image* pano = nullptr;
        double u = 0.5;          // 当前真实归一化俯仰 [0, 1]
        double span_px_360 = 240.0; // 在 640x360 分辨率下全行程像素（对应 720p 下 480px）
        double gain_u_per_dy = 1.0 / 900.0; // +dy 压俯视 (u 减小) 时的灵敏度
        int device_down_sign = +1; // +1: +dy -> u↓; -1: 反转 Y 轴
        bool canopy_opposite_upper = false;
        double now = 10.0;
        bool stop_flag = false;

        bool send_dy(double dy) {
            if (stop_flag) return false;
            const double du = -static_cast<double>(device_down_sign) * dy * gain_u_per_dy;
            u = std::clamp(u + du, 0.0, 1.0);
            return true;
        }
        petit::Image capture() const {
            // u=0.0(全俯视) -> 视口位于全景下方 y_base + span；u=1.0(全仰视) -> 视口位于全景上方 y_base。
            // 从而当 u 增大时视口上移 -> 画面背景向下移 (dy_720 > 0)，严格吻合真实 3D 俯仰光流符号！
            const int y_ground = static_cast<int>(std::lround(420.0 + (1.0 - u) * span_px_360));
            petit::Image frame = pano->crop({0, y_ground, 640, 360});
            if (canopy_opposite_upper) {
                // 上半视野 (y < 48%) 模拟近景头顶树冠反向视差（与地面光流反号）。
                const int y_canopy = static_cast<int>(std::lround(420.0 + u * span_px_360));
                const int upper_h = static_cast<int>(360 * 0.48);
                for (int y = 0; y < upper_h; ++y) {
                    std::copy_n(pano->row(y_canopy + y), static_cast<std::size_t>(640 * 3), frame.row(y));
                }
            }
            return frame;
        }
        petit::PitchControlIO make_io() {
            petit::PitchControlIO io{};
            io.send_dy = [this](double dy) { return send_dy(dy); };
            io.capture = [this]() -> std::optional<petit::Image> { return capture(); };
            io.sleep_s = [this](double s) { if (s > 0.0) now += s; };
            io.now_s = [this]() { return now; };
            io.is_stopped = [this]() { return stop_flag; };
            return io;
        }
    };

    // 1. 正常极性 (+1) 全行程标定 + 多目标点定位（含 reanchor=true 与相对直跳 reanchor=false）
    {
        VirtualPitchCam cam{&world_pano, 0.55};
        petit::PitchControlConfig cfg{};
        cfg.step_dy = 90.0;
        cfg.down_drag_sign = +1;
        petit::PitchController ctrl(cam.make_io(), cfg);

        const auto cal = ctrl.calibrate();
        EXPECT_TRUE(cal.has_value());
        EXPECT_TRUE(cal->valid);
        EXPECT_EQ(cal->down_drag_sign, +1);
        EXPECT_TRUE(cal->full_flow_px > 350.0);

        const auto m1 = ctrl.set_pitch(0.35, /*reanchor=*/true);
        EXPECT_TRUE(m1.succeeded);
        EXPECT_NEAR(cam.u, 0.35, 0.08);

        const auto m2 = ctrl.set_pitch(0.75, /*reanchor=*/false);
        EXPECT_TRUE(m2.succeeded);
        EXPECT_NEAR(cam.u, 0.75, 0.08);

        const auto m3 = ctrl.set_pitch(0.0, /*reanchor=*/false);
        EXPECT_TRUE(m3.succeeded);
        EXPECT_NEAR(cam.u, 0.0, 0.02);

        const auto m4 = ctrl.set_pitch(1.0, /*reanchor=*/false);
        EXPECT_TRUE(m4.succeeded);
        EXPECT_NEAR(cam.u, 1.0, 0.02);
    }

    // 2. 高/低灵敏度跨设备自适应步幅均准确收敛至 u = 0.50
    for (double gain_mult : {2.4, 0.5}) {
        VirtualPitchCam cam{&world_pano, 0.40};
        cam.gain_u_per_dy = (1.0 / 900.0) * gain_mult;
        petit::PitchControlConfig cfg{};
        cfg.step_dy = 100.0;
        cfg.max_limit_steps = 40;
        cfg.max_elapsed_s = 12.0;
        petit::PitchController ctrl(cam.make_io(), cfg);

        const auto cal = ctrl.calibrate();
        EXPECT_TRUE(cal.has_value());
        const auto mv = ctrl.set_pitch(0.50, /*reanchor=*/true);
        EXPECT_TRUE(mv.succeeded);
        EXPECT_NEAR(cam.u, 0.50, 0.10);
    }

    // 3. 开启 auto_detect_polarity：反相 Y 轴准确检出 down_drag_sign=-1；密植树冠上视野反号绝不误翻！
    {
        VirtualPitchCam inv_cam{&world_pano, 0.5};
        inv_cam.device_down_sign = -1;
        petit::PitchControlConfig cfg{};
        cfg.step_dy = 90.0;
        cfg.auto_detect_polarity = true;
        petit::PitchController inv_ctrl(inv_cam.make_io(), cfg);
        const auto inv_cal = inv_ctrl.calibrate();
        EXPECT_TRUE(inv_cal.has_value());
        EXPECT_EQ(inv_cal->down_drag_sign, -1);
        const auto inv_mv = inv_ctrl.set_pitch(0.40, true);
        EXPECT_TRUE(inv_mv.succeeded);
        EXPECT_NEAR(inv_cam.u, 0.40, 0.10);

        VirtualPitchCam canopy_cam{&world_pano, 0.5};
        canopy_cam.device_down_sign = +1;
        canopy_cam.canopy_opposite_upper = true;
        petit::PitchController canopy_ctrl(canopy_cam.make_io(), cfg);
        const auto canopy_cal = canopy_ctrl.calibrate();
        EXPECT_TRUE(canopy_cal.has_value());
        // 下半区地面光流保护：密植树林头顶树冠反号视差绝不能误触发 Y 轴反转！
        EXPECT_EQ(canopy_cal->down_drag_sign, +1);
    }

    // 4. lock_top_down_pitch 集成验证：
    //    (a) 纹理场景下自动用光流驱动压底且全程严守移动端 +dy 极性；
    //    (b) 低纹理/空帧安全回退固定 passes 次 +120px 下压。
    {
        struct PitchClock final : public petit::IClock {
            double t = 0.0;
            double now_s() const override { return t; }
            void sleep_s(double s) override { if (s > 0.0) t += s; }
        };
        struct PitchTouch final : public petit::ITouchBackend {
            VirtualPitchCam* cam = nullptr;
            std::vector<double> dy_drags;
            int y0 = 0;
            int y1 = 0;
            bool down = false;
            bool touch_down(int c, int, int y, int) override {
                if (c == petit::VirtualJoystick::kCameraContact) {
                    down = true;
                    y0 = y;
                    y1 = y;
                }
                return true;
            }
            bool touch_move(int c, int, int y, int) override {
                if (c == petit::VirtualJoystick::kCameraContact && down) y1 = y;
                return true;
            }
            bool touch_up(int c) override {
                if (c == petit::VirtualJoystick::kCameraContact && down) {
                    const double dy = static_cast<double>(y1 - y0);
                    dy_drags.push_back(dy);
                    if (cam != nullptr) (void)cam->send_dy(dy);
                    down = false;
                }
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        struct PitchFrames final : public petit::IFrameSource {
            VirtualPitchCam* cam = nullptr;
            bool solid_mode = false;
            int captures = 0;
            petit::Result<petit::Image> capture() override {
                ++captures;
                if (solid_mode) {
                    petit::Image blank(640, 360, petit::PixelFormat::BGR24, 0);
                    blank.fill_bgr(140, 160, 150);
                    return petit::Result<petit::Image>::success(std::move(blank));
                }
                return petit::Result<petit::Image>::success(cam->capture());
            }
        };

        PitchClock clk;
        petit::CoordMapper mapper(1280, 720);

        // (a) 真实纹理场景（OpticalFlow 模式）：从 u=0.45 压至全俯视 u=0.0，所有拖拽严格为 +dy > 0 且自动饱和停步
        VirtualPitchCam cam{&world_pano, 0.45};
        cam.gain_u_per_dy = 1.0 / 700.0;
        PitchTouch tb;
        tb.cam = &cam;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);
        PitchFrames frames;
        frames.cam = &cam;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        {
            petit::ScopedPitchLockMode optical_scope(petit::PitchLockMode::OpticalFlow);
            EXPECT_TRUE(petit::lock_top_down_pitch(ctx, stick, 5));
            EXPECT_NEAR(cam.u, 0.0, 0.02);
            EXPECT_TRUE(frames.captures >= 3);
            EXPECT_TRUE(tb.dy_drags.size() >= std::size_t{3});
            for (double dy : tb.dy_drags) {
                EXPECT_TRUE(dy > 100.0);
            }

            // (b) 纯色低纹理场景（OpticalFlow 模式）：自动平滑回退至固定 5 次 +120px 下压
            tb.dy_drags.clear();
            tb.cam = nullptr;
            frames.solid_mode = true;
            EXPECT_TRUE(petit::lock_top_down_pitch(ctx, stick, 5));
            EXPECT_EQ(tb.dy_drags.size(), std::size_t{5});
            for (double dy : tb.dy_drags) {
                EXPECT_NEAR(dy, 120.0, 2.0);
            }
        }

        // (c) Auto 模式离线极简脚本测试上下文（无完整运行期依赖）：零抓帧平滑回退固定 passes，不偷吃脚本首帧
        tb.dy_drags.clear();
        frames.captures = 0;
        frames.solid_mode = false;
        EXPECT_TRUE(petit::lock_top_down_pitch(ctx, stick, 4));
        EXPECT_EQ(frames.captures, 0);
        EXPECT_EQ(tb.dy_drags.size(), std::size_t{4});

        // (d) Auto 模式真机完整运行期上下文（resolver + coastal_ai 均已装配）：自动启用 #414 光流压底！
        petit::ResourceResolver rr;
        petit::CoastalAiBundle cai;
        cam.u = 0.50;
        tb.cam = &cam;
        tb.dy_drags.clear();
        frames.captures = 0;
        ctx.resolver = &rr;
        ctx.coastal_ai = &cai;
        EXPECT_TRUE(petit::lock_top_down_pitch(ctx, stick, 5));
        EXPECT_NEAR(cam.u, 0.0, 0.02);
        EXPECT_TRUE(frames.captures >= 3);
        for (double dy : tb.dy_drags) {
            EXPECT_TRUE(dy > 100.0);
        }
    }
}

PETIT_TEST(PostHomeMovementStepsParseExecuteSprintClampAndStop) {
    // 1. 解析 #385 二元组、w/a/s/d、angle、wait、off、sprint 及包装对象
    {
        auto r1 = petit::parse_post_home_movement_steps(
            R"([["backward","2"],["right","0.7"],["off","bad"],["wait","0.01"],["w",1.25,true],["angle","1.5",45,true]])");
        EXPECT_TRUE(r1.ok());
        EXPECT_EQ(r1.value.size(), std::size_t{5});
        EXPECT_EQ(r1.value[0].kind, petit::PostHomeMoveKind::Backward);
        EXPECT_NEAR(r1.value[0].duration_s, 2.0, 1e-6);
        EXPECT_EQ(r1.value[1].kind, petit::PostHomeMoveKind::Right);
        EXPECT_NEAR(r1.value[1].duration_s, 0.7, 1e-6);
        EXPECT_EQ(r1.value[2].kind, petit::PostHomeMoveKind::Wait);
        EXPECT_NEAR(r1.value[2].duration_s, 0.01, 1e-6);
        EXPECT_EQ(r1.value[3].kind, petit::PostHomeMoveKind::Forward);
        EXPECT_NEAR(r1.value[3].duration_s, 1.25, 1e-6);
        EXPECT_TRUE(r1.value[3].sprint);
        EXPECT_EQ(r1.value[4].kind, petit::PostHomeMoveKind::Angle);
        EXPECT_NEAR(r1.value[4].angle_deg, 45.0, 1e-6);
        EXPECT_TRUE(r1.value[4].sprint);

        // 对象数组格式（含 a/s/d/w）
        auto r_obj = petit::parse_post_home_movement_steps(
            R"([{"dir":"a","duration_s":2.5,"sprint":false},{"dir":"angle","duration_s":3.0,"angle_deg":-90,"sprint":true},{"dir":"off","duration_s":"invalid"}])");
        EXPECT_TRUE(r_obj.ok());
        EXPECT_EQ(r_obj.value.size(), std::size_t{2});
        EXPECT_EQ(r_obj.value[0].kind, petit::PostHomeMoveKind::Left);
        EXPECT_EQ(r_obj.value[1].kind, petit::PostHomeMoveKind::Angle);
        EXPECT_NEAR(r_obj.value[1].angle_deg, -90.0, 1e-6);
        EXPECT_TRUE(r_obj.value[1].sprint);

        // custom_movement=false 时即使 movements 非法也平滑返回空步骤
        auto r_off = petit::parse_post_home_movement_steps(
            R"({"custom_movement":false,"movements":"not-json"})");
        EXPECT_TRUE(r_off.ok());
        EXPECT_TRUE(r_off.value.empty());

        // 包装对象含 JSON 字符串 movements
        auto r_wrap = petit::parse_post_home_movement_steps(
            R"({"custom_movement":true,"movements":"[[\"forward\",\"30\"],[\"d\",\"0.5\"]]"})");
        EXPECT_TRUE(r_wrap.ok());
        EXPECT_EQ(r_wrap.value.size(), std::size_t{2});
        EXPECT_NEAR(r_wrap.value[0].duration_s, 30.0, 1e-6);
        EXPECT_EQ(r_wrap.value[1].kind, petit::PostHomeMoveKind::Right);

        // 非法输入全拒绝：0 / 负数 / 3 位小数 / 超 30s / nan / inf / 未知方向 / 畸形 JSON / 非法开关
        for (const char* bad : {
                 R"([["forward","0"]])",
                 R"([["forward","-1"]])",
                 R"([["forward","0.001"]])",
                 R"([["forward","30.01"]])",
                 R"([["forward","nan"]])",
                 R"([["forward","inf"]])",
                 R"([["forward",true]])",
                 R"([["forward",null]])",
                 R"([["jump","1"]])",
                 R"([["angle","1"]])",
                 R"({"custom_movement":"false","movements":[]})",
                 R"([{}])",
                 R"({)",
             }) {
            EXPECT_FALSE(petit::parse_post_home_movement_steps(bad).ok());
        }
    }

    // 2. 执行器验证：空列表零触控、长按单次不抬指 + 疾跑触点 + 角度映射 + 时长上限限幅 + 中途停止即时松杆
    {
        struct StepClock final : public petit::IClock {
            double t = 0.0;
            std::atomic<bool>* stop_flag = nullptr;
            double stop_at_t = 1e9;
            double now_s() const override { return t; }
            void sleep_s(double s) override {
                if (s > 0.0) t += s;
                if (stop_flag != nullptr && t >= stop_at_t) {
                    stop_flag->store(true);
                }
            }
        };
        struct StepTouch final : public petit::ITouchBackend {
            int move_downs = 0;
            int move_ups = 0;
            int sprint_downs = 0;
            int sprint_ups = 0;
            int total_ops = 0;
            std::vector<petit::Point> move_targets;
            bool touch_down(int c, int, int, int) override {
                ++total_ops;
                if (c == petit::VirtualJoystick::kMoveContact) ++move_downs;
                if (c == petit::VirtualJoystick::kActionContact) ++sprint_downs;
                return true;
            }
            bool touch_move(int c, int x, int y, int) override {
                ++total_ops;
                if (c == petit::VirtualJoystick::kMoveContact) move_targets.push_back({x, y});
                return true;
            }
            bool touch_up(int c) override {
                ++total_ops;
                if (c == petit::VirtualJoystick::kMoveContact) ++move_ups;
                if (c == petit::VirtualJoystick::kActionContact) ++sprint_ups;
                return true;
            }
            bool click(int, int, int, int) override { ++total_ops; return true; }
            bool swipe(int, int, int, int, int, int, int) override { ++total_ops; return true; }
        };

        StepClock clk;
        StepTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        // (a) 空步骤与全 off 步骤：零触控零耗时成功返回
        const auto r_empty = petit::execute_post_home_movements(ctx, stick, {});
        EXPECT_TRUE(r_empty.ok);
        EXPECT_EQ(r_empty.steps_executed, 0);
        EXPECT_EQ(tb.total_ops, 0);
        EXPECT_NEAR(clk.now_s(), 0.0, 1e-9);

        // (b) 12s 长前移（带疾跑）+ 0.5s 等待 + 限幅超长步骤（99s 被钳制至 max_step_duration_s=2.0s）
        const std::vector<petit::PostHomeMovementStep> plan = {
            {petit::PostHomeMoveKind::Forward, 12.0, 0.0, /*sprint=*/true},
            {petit::PostHomeMoveKind::Wait, 0.5, 0.0, false},
            {petit::PostHomeMoveKind::Angle, 99.0, 90.0, false}, // 90°=正右 (+x)
        };
        const auto r_run = petit::execute_post_home_movements(ctx, stick, plan, /*max_step_duration_s=*/12.0);
        EXPECT_TRUE(r_run.ok);
        EXPECT_EQ(r_run.steps_executed, 3);
        // 12s 长按保持单次按住不中途抬指；共 2 个移动步，第 1 步有疾跑、第 3 步被限幅至 12.0s。
        EXPECT_EQ(tb.move_downs, 2);
        EXPECT_EQ(tb.move_ups, 2);
        EXPECT_EQ(tb.sprint_downs, 1);
        EXPECT_EQ(tb.sprint_ups, 1);
        EXPECT_NEAR(r_run.total_duration_s, 12.0 + 0.5 + 12.0, 1e-6);
        EXPECT_EQ(guard.active_count(), 0);
        // 最后一步 90°=正右，摇杆目标点 x 必须大于中心点 x！
        EXPECT_FALSE(tb.move_targets.empty());
        EXPECT_TRUE(tb.move_targets.back().x > stick.center().x + 80);

        // (c) 中途收到 ctx.should_stop()：立即中止并释放全部触点（绝不走完 10s，绝不进入后续步）
        std::atomic<bool> stop_flag{false};
        ctx.is_stopping = [&stop_flag]() { return stop_flag.load(); };
        clk.t = 0.0;
        clk.stop_flag = &stop_flag;
        clk.stop_at_t = 0.55;
        tb.move_downs = 0;
        tb.move_ups = 0;
        const std::vector<petit::PostHomeMovementStep> abort_plan = {
            {petit::PostHomeMoveKind::Backward, 10.0, 0.0, true},
            {petit::PostHomeMoveKind::Left, 2.0, 0.0, false},
        };
        const auto r_stop = petit::execute_post_home_movements(ctx, stick, abort_plan);
        EXPECT_FALSE(r_stop.ok);
        EXPECT_EQ(r_stop.steps_executed, 0);
        EXPECT_TRUE(clk.now_s() < 1.0);
        EXPECT_EQ(tb.move_downs, 1);
        EXPECT_EQ(tb.move_ups, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(BroadcastQuekeNameplateAndCreamChoiceCrop) {
    struct FakeClock final : public petit::IClock {
        double t = 0.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct ClickRecTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> clicks;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            clicks.push_back({x, y});
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct AlwaysIdleHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    };

    auto make_world = []() {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(72, 138, 86);
        img.fill_rect_bgr({260, 120, 760, 240}, 178, 198, 212);
        return img;
    };
    auto rect_contains_box = [](const petit::Rect& outer, const petit::Rect& inner) {
        return inner.x >= outer.x && inner.y >= outer.y &&
               inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
    };

    petit::CoordMapper mapper(1280, 720);
    const petit::Point advance_pt = mapper.point("dialogue_continue");

    // 1. 底部暗色播报框 + 空闲 HUD 可见时，仅依赖 has_broadcast_ocr_keyword 放行：
    //    实机 y=455 处的名牌「鹊可」及新增播报关键词必须被上扩至 y=445 的 bcast_roi 立即命中并点击推进点！
    for (const char* kw : {"鹊可", "实习主播", "超短波趣闻", "奇迹花车", "今日趣闻", "播报完毕"}) {
        FakeClock clk;
        ClickRecTouch tb;
        AlwaysIdleHud hud;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);

        struct BcastFrames final : public petit::IFrameSource {
            const ClickRecTouch* tb = nullptr;
            decltype(make_world)* world_fn = nullptr;
            petit::Result<petit::Image> capture() override {
                petit::Image img = (*world_fn)();
                if (tb->clicks.empty()) {
                    img.fill_rect_bgr({220, 535, 840, 130}, 30, 34, 40);
                    img.fill_rect_bgr({280, 565, 340, 18}, 236, 238, 242);
                }
                return petit::Result<petit::Image>::success(std::move(img));
            }
        } frames;
        frames.tb = &tb;
        frames.world_fn = &make_world;

        // 模拟实机 y=455..490 处名牌/播报词：严格校验传入的 roi 覆盖该框（旧 y=520 ROI 绝无法覆盖）。
        const petit::Rect nameplate_box{335, 455, 110, 35};
        bool saw_upper_bcast_roi = false;
        struct BcastOcr final : public petit::IOcrProvider {
            const ClickRecTouch* tb = nullptr;
            const char* keyword = nullptr;
            petit::Rect box{};
            bool* saw_upper = nullptr;
            decltype(rect_contains_box)* contains_fn = nullptr;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (tb->clicks.empty() && (*contains_fn)(roi, box) && roi.y <= 450 && roi.bottom() >= 660) {
                    *saw_upper = true;
                    return {{keyword, box, 0.98}};
                }
                return {};
            }
        } ocr;
        ocr.tb = &tb;
        ocr.keyword = kw;
        ocr.box = nameplate_box;
        ocr.saw_upper = &saw_upper_bcast_roi;
        ocr.contains_fn = &rect_contains_box;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
        EXPECT_TRUE(saw_upper_bcast_roi);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], advance_pt);
    }

    // 2. 奶油气泡可见时（如鹊可实机气泡 (281,468)-(1000,701)）：
    //    (a) 无框 dialogue_choice 扫描区下界必须裁剪至 y<=460，绝不把气泡内 y=524/546 的正文误判为选项点击！
    {
        FakeClock clk;
        ClickRecTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);

        struct CreamFrames final : public petit::IFrameSource {
            const ClickRecTouch* tb = nullptr;
            decltype(make_world)* world_fn = nullptr;
            petit::Result<petit::Image> capture() override {
                petit::Image img = (*world_fn)();
                if (tb->clicks.empty()) {
                    // 复刻实机鹊可奶油气泡范围 (281,468)-(1000,701) 与深色正文行
                    img.fill_rect_bgr({281, 468, 719, 233}, 212, 234, 236);
                    img.fill_rect_bgr({650, 515, 253, 18}, 60, 75, 95);
                    img.fill_rect_bgr({650, 538, 112, 18}, 60, 75, 95);
                }
                return petit::Result<petit::Image>::success(std::move(img));
            }
        } frames;
        frames.tb = &tb;
        frames.world_fn = &make_world;

        std::vector<petit::Rect> choice_rois_seen;
        struct CreamBodyOcr final : public petit::IOcrProvider {
            const ClickRecTouch* tb = nullptr;
            std::vector<petit::Rect>* seen = nullptr;
            petit::Rect base_choice{};
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (!tb->clicks.empty()) return {};
                // 记录所有落在右侧选项区的扫描 ROI（起点与 dialogue_choice 一致），并模拟气泡正文仅在 y=510..560 可见。
                if (roi.x == base_choice.x && roi.y == base_choice.y) {
                    seen->push_back(roi);
                    std::vector<petit::OcrHit> hits;
                    if (roi.bottom() > 510) {
                        hits.push_back({"本日晴天无云，大家上午", {650, 510, 253, 29}, 0.99});
                        hits.push_back({"更多碎钱、", {650, 533, 112, 27}, 0.99});
                    }
                    return hits;
                }
                return {};
            }
        } ocr;
        ocr.tb = &tb;
        ocr.seen = &choice_rois_seen;
        ocr.base_choice = mapper.roi("dialogue_choice");

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_FALSE(choice_rois_seen.empty());
        for (const auto& cr : choice_rois_seen) {
            EXPECT_TRUE(cr.bottom() <= 460);
        }
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        // 必须点击安全底部推进点 (640, 620)，绝不是气泡正文 (776, 524) 或 (706, 546)！
        EXPECT_EQ(tb.clicks[0], advance_pt);
    }

    //    (b) 奶油气泡上方（y=290..326，处于 y<=460 裁剪区内）的真实无框对话选项仍须正常命中点击！
    {
        FakeClock clk;
        ClickRecTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);

        struct CreamWithChoiceFrames final : public petit::IFrameSource {
            const ClickRecTouch* tb = nullptr;
            decltype(make_world)* world_fn = nullptr;
            petit::Result<petit::Image> capture() override {
                petit::Image img = (*world_fn)();
                if (tb->clicks.empty()) {
                    img.fill_rect_bgr({281, 468, 719, 233}, 212, 234, 236);
                    img.fill_rect_bgr({420, 560, 180, 16}, 60, 75, 95);
                }
                return petit::Result<petit::Image>::success(std::move(img));
            }
        } frames;
        frames.tb = &tb;
        frames.world_fn = &make_world;

        struct UpperChoiceOcr final : public petit::IOcrProvider {
            const ClickRecTouch* tb = nullptr;
            petit::Rect base_choice{};
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (!tb->clicks.empty()) return {};
                if (roi.x == base_choice.x && roi.y == base_choice.y && roi.bottom() <= 460 && roi.bottom() >= 326) {
                    return {{"取消", {780, 290, 120, 36}, 0.99}};
                }
                return {};
            }
        } ocr;
        ocr.tb = &tb;
        ocr.base_choice = mapper.roi("dialogue_choice");

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, /*relock_pitch_after=*/false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{840, 308}));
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
