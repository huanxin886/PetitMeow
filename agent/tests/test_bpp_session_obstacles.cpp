#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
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

struct ObsTempDir {
    fs::path path;
    explicit ObsTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_bpp_obs_" + tag + "_" + std::to_string(stamp) + "_" +
                std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        fs::create_directories(path);
    }
    ~ObsTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

nav::GridData make_open_grid(int w, int h) {
    nav::GridData g{};
    g.width = w;
    g.height = h;
    g.tile_size_px = 32.0;
    g.cells.assign(static_cast<std::size_t>(w * h),
                   static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    return g;
}

class ObsDummyClock final : public petit::IClock {
public:
    double t = 500.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class ObsDummyTouch final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class ObsDummyFrames final : public petit::IFrameSource {
public:
    petit::Image img{64, 64, 3};
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(img.clone());
    }
};

} // namespace

// 1) 单次光流/瞬态碰撞（含 radius=1 的 3x3 内存观察）绝不首次落盘；
//    二次确认后仅持久化单格中心，且跨地图代次/换岛不串污染。
PETIT_TEST(SessionObstacleOverlayTwoHitSingleCellPersistenceAndRevisionMatch) {
    ObsTempDir tmp("two_hit");
    const fs::path persist = tmp.path / "learned_obstacles.json";
    const nav::GridData grid = make_open_grid(12, 12);

    nav::SessionObstacleOverlayConfig cfg{};
    cfg.island_id = "island_alpha";
    cfg.map_revision = 42;
    cfg.persistence_path = persist;
    cfg.confirmation_count = 2;

    nav::SessionObstacleOverlay overlay(grid, cfg);

    // 第 1 次 radius=1 碰撞：内存中封锁 3x3（9 格），但磁盘不得持久化任何格。
    nav::ObstacleContact c1{};
    c1.hit_gx = 5;
    c1.hit_gy = 5;
    c1.radius = 1;
    c1.scope = nav::ObstacleBlockScope::Session;
    c1.expires_at_ms = 100000;
    c1.evidence_id = "optical_flow_hit_1";
    const auto r1 = overlay.record(c1, {}, 1000);
    EXPECT_TRUE(r1.ok());
    EXPECT_EQ(r1.value.blocked_cells.size(), std::size_t{9});
    EXPECT_TRUE(r1.value.is_blocked(5, 5));
    EXPECT_TRUE(r1.value.is_blocked(4, 4));
    EXPECT_FALSE(fs::exists(persist));

    // 从新实例重载：确认单次碰撞未落盘。
    {
        nav::SessionObstacleOverlay reloaded(grid, cfg);
        const auto snap = reloaded.snapshot(1000);
        EXPECT_TRUE(snap.blocked_cells.empty());
    }

    // 第 2 次确认同一中心 (5, 5)（仍带 radius=1）：落盘时仅持久化单格中心 (5, 5)，绝不写死 3x3 墙！
    nav::ObstacleContact c2 = c1;
    c2.evidence_id = "optical_flow_hit_2";
    const auto r2 = overlay.record(c2, {}, 2000);
    EXPECT_TRUE(r2.ok());
    EXPECT_TRUE(fs::exists(persist));

    {
        nav::SessionObstacleOverlay reloaded(grid, cfg);
        const auto snap = reloaded.snapshot(2000);
        EXPECT_EQ(snap.blocked_cells.size(), std::size_t{1});
        EXPECT_TRUE(snap.is_blocked(5, 5));
        EXPECT_FALSE(snap.is_blocked(4, 5));
        EXPECT_FALSE(snap.is_blocked(6, 5));
        EXPECT_FALSE(snap.is_blocked(5, 4));
        EXPECT_FALSE(snap.is_blocked(5, 6));
    }

    // 地图代次变更或换岛后，旧持久障碍必须被严格忽略。
    {
        nav::SessionObstacleOverlayConfig rev_mismatch = cfg;
        rev_mismatch.map_revision = 43;
        nav::SessionObstacleOverlay reloaded(grid, rev_mismatch);
        EXPECT_TRUE(reloaded.snapshot(2000).blocked_cells.empty());
    }
    {
        nav::SessionObstacleOverlayConfig id_mismatch = cfg;
        id_mismatch.island_id = "island_beta";
        nav::SessionObstacleOverlay reloaded(grid, id_mismatch);
        EXPECT_TRUE(reloaded.snapshot(2000).blocked_cells.empty());
    }
}

// 2) 楼梯/高程阶跃、木桥出入口与 1 格窄通道两端 3x3 豁免区全量保护：
//    既不被 radius=1 邻居波及，也不被 >=2 次碰撞永久落盘，且磁盘异常注入时加载端同样剔除。
PETIT_TEST(SessionObstacleOverlayProtectsStairsBridgesAndNarrowChannels3x3) {
    ObsTempDir tmp("protect_3x3");
    const fs::path persist = tmp.path / "learned_obstacles.json";

    nav::GridData grid = make_open_grid(24, 16);
    // 区域 A：木桥位于 (5, 4)，桥头平地为 (4, 4) 与 (6, 4) -> 桥头 3x3 须受保护。
    grid.set(5, 4, nav::GridCellKind::Bridge);

    // 区域 B：高程楼梯（elev=1 -> elev=2）位于 (12, 4) <-> (13, 4) -> 两端 3x3 须受保护。
    grid.elevation.assign(static_cast<std::size_t>(grid.width * grid.height), 1u);
    for (int y = 0; y < grid.height; ++y) {
        for (int x = 13; x < grid.width; ++x) {
            grid.set_elevation(x, y, 2u);
        }
    }
    // 除 (12,4)<->(13,4) 外，x=12 其余行封墙，使楼梯口孤立明确。
    for (int y = 0; y < grid.height; ++y) {
        if (y != 4) {
            grid.set(12, y, nav::GridCellKind::CliffHigh);
        }
    }

    // 区域 C：1 格水平窄通道 (5..7, 12)，上下两行 y=11, y=13 在 x=5..7 为硬障碍，
    // 通道出入口在 (4, 12) / (5, 12) 及 (7, 12) / (8, 12)，两端 3x3 须受保护。
    for (int x = 5; x <= 7; ++x) {
        grid.set(x, 11, nav::GridCellKind::Building);
        grid.set(x, 13, nav::GridCellKind::Building);
    }

    nav::SessionObstacleOverlayConfig cfg{};
    cfg.island_id = "island_prot";
    cfg.map_revision = 7;
    cfg.persistence_path = persist;
    cfg.confirmation_count = 2;

    nav::SessionObstacleOverlay overlay(grid, cfg);

    // 验证 3 类 3x3 保护区均精确命中。
    EXPECT_TRUE(overlay.is_protected(5, 4));  // 桥本体
    EXPECT_TRUE(overlay.is_protected(4, 3));  // 桥头 3x3 角落
    EXPECT_TRUE(overlay.is_protected(6, 5));  // 桥尾 3x3 角落
    EXPECT_TRUE(overlay.is_protected(12, 4)); // 楼梯底端
    EXPECT_TRUE(overlay.is_protected(13, 3)); // 楼梯顶端 3x3 角落
    EXPECT_TRUE(overlay.is_protected(4, 12)); // 窄通道左出口
    EXPECT_TRUE(overlay.is_protected(8, 11)); // 窄通道右出口 3x3 角落
    // 开阔区非保护格不受误伤。
    EXPECT_FALSE(overlay.is_protected(20, 12));

    // 对桥头 (4, 4)、楼梯口 (13, 4)、窄口 (4, 12) 各连撞 3 次：绝不落盘持久化！
    for (const petit::Point pt : {petit::Point{4, 4}, petit::Point{13, 4}, petit::Point{4, 12}}) {
        for (int k = 0; k < 3; ++k) {
            nav::ObstacleContact c{};
            c.hit_gx = pt.x;
            c.hit_gy = pt.y;
            c.radius = 1;
            c.scope = nav::ObstacleBlockScope::Session;
            c.expires_at_ms = 50000;
            c.evidence_id = "prot_hit_" + std::to_string(k);
            EXPECT_TRUE(overlay.record(c, {}, 100 + k).ok());
        }
    }
    // 对非保护区 (20, 12) 连撞 2 次：正常单格持久化。
    for (int k = 0; k < 2; ++k) {
        nav::ObstacleContact c{};
        c.hit_gx = 20;
        c.hit_gy = 12;
        c.radius = 1;
        c.scope = nav::ObstacleBlockScope::Session;
        c.expires_at_ms = 50000;
        c.evidence_id = "open_hit_" + std::to_string(k);
        EXPECT_TRUE(overlay.record(c, {}, 200 + k).ok());
    }

    // 重载验证：磁盘仅留 (20, 12)，所有桥/楼梯/窄口格均未永久封死。
    {
        nav::SessionObstacleOverlay reloaded(grid, cfg);
        const auto snap = reloaded.snapshot(300);
        EXPECT_EQ(snap.blocked_cells.size(), std::size_t{1});
        EXPECT_TRUE(snap.is_blocked(20, 12));
        EXPECT_FALSE(snap.is_blocked(4, 4));
        EXPECT_FALSE(snap.is_blocked(13, 4));
        EXPECT_FALSE(snap.is_blocked(4, 12));
    }

    // 即使外部篡改 learned_obstacles.json 强行写入受保护楼梯格，加载时也必须剔除。
    nav::LearnedObstaclesData injected{};
    injected.island_id = "island_prot";
    injected.map_revision = 7;
    injected.cells = {{13, 4}, {4, 12}, {20, 12}};
    EXPECT_TRUE(nav::save_learned_obstacles(persist, injected).ok());
    {
        nav::SessionObstacleOverlay reloaded(grid, cfg);
        const auto snap = reloaded.snapshot(300);
        EXPECT_EQ(snap.blocked_cells.size(), std::size_t{1});
        EXPECT_TRUE(snap.is_blocked(20, 12));
        EXPECT_FALSE(snap.is_blocked(13, 4));
        EXPECT_FALSE(snap.is_blocked(4, 12));
    }
}

// 3) 有向步进封禁 + 仅封单向不封反向 + TTL 衰减 + Sweep 清理 + A* 路由协同验证。
PETIT_TEST(SessionObstacleOverlayDirectedStepsDecaySweepAndAStarRouting) {
    ObsTempDir tmp("directed_decay");
    const fs::path persist = tmp.path / "learned_obstacles.json";
    nav::GridData grid = make_open_grid(8, 5);
    // 构造 1 格宽单行通路 (1,2) -> (2,2) -> (3,2)，上下封墙迫使路由检验单向步进。
    for (int x = 0; x < 8; ++x) {
        grid.set(x, 1, nav::GridCellKind::CliffHigh);
        grid.set(x, 3, nav::GridCellKind::CliffHigh);
    }

    nav::SessionObstacleOverlayConfig cfg{};
    cfg.island_id = "island_dir";
    cfg.map_revision = 11;
    cfg.persistence_path = persist;
    nav::SessionObstacleOverlay overlay(grid, cfg);

    // 有向封禁 (2,2) -> (3,2)：正向不通，但逆向 (3,2) -> (2,2) 必须保持畅通！
    const nav::DirectedGridStep fwd_step{2, 2, 3, 2};
    const auto blk = overlay.block_directed_step(fwd_step);
    EXPECT_TRUE(blk.ok() && blk.value);

    nav::WeightedTraversableGrid wg(grid);
    wg.apply_obstacle_snapshot(overlay.snapshot(1000));
    EXPECT_FALSE(std::isfinite(wg.edge_cost(2, 2, 3, 2)));
    EXPECT_TRUE(std::isfinite(wg.edge_cost(3, 2, 2, 2)));

    const auto fwd_path = nav::plan_path_astar(wg, {1, 2}, {5, 2}, /*allow_diagonal=*/false);
    const auto rev_path = nav::plan_path_astar(wg, {5, 2}, {1, 2}, /*allow_diagonal=*/false);
    EXPECT_FALSE(fwd_path.found);
    EXPECT_TRUE(rev_path.found);

    // 重载验证有向步进持久化生效；随后 unblock_directed_step 解除并验证再次持久化生效。
    {
        nav::SessionObstacleOverlay reloaded(grid, cfg);
        const auto snap = reloaded.snapshot(1000);
        EXPECT_TRUE(snap.is_step_blocked(2, 2, 3, 2));
        EXPECT_FALSE(snap.is_step_blocked(3, 2, 2, 2));
        EXPECT_TRUE(reloaded.unblock_directed_step(fwd_step));
    }
    {
        nav::SessionObstacleOverlay reloaded2(grid, cfg);
        EXPECT_FALSE(reloaded2.snapshot(1000).is_step_blocked(2, 2, 3, 2));
    }

    // 验证 Sweep 软惩罚 + end_sweep 清理 + TTL 过期衰减防过早持久化。
    nav::GridData open_g = make_open_grid(10, 10);
    nav::SessionObstacleOverlayConfig cfg2{};
    cfg2.island_id = "island_decay";
    cfg2.map_revision = 1;
    cfg2.persistence_path = tmp.path / "decay.json";
    nav::SessionObstacleOverlay ov2(open_g, cfg2);

    nav::ObstacleContact sweep_soft{};
    sweep_soft.hit_gx = 4;
    sweep_soft.hit_gy = 4;
    sweep_soft.radius = 0;
    sweep_soft.scope = nav::ObstacleBlockScope::Sweep;
    sweep_soft.expires_at_ms = 50000;
    sweep_soft.evidence_id = "soft_reef";
    sweep_soft.soft_seconds = 3.5;
    EXPECT_TRUE(ov2.record(sweep_soft, {}, 1000).ok());
    EXPECT_NEAR(ov2.snapshot(1000).soft_penalty(4, 4), 3.5, 1e-6);
    ov2.end_sweep();
    EXPECT_NEAR(ov2.snapshot(1000).soft_penalty(4, 4), 0.0, 1e-6);

    // 非法软惩罚（Session 作用域或非正数）必须拒绝。
    nav::ObstacleContact bad_soft = sweep_soft;
    bad_soft.scope = nav::ObstacleBlockScope::Session;
    EXPECT_FALSE(ov2.record(bad_soft, {}, 1000).ok());

    // 第 1 次 Session 命中在 t=2000 过期；第 2 次在 t=3000 到达时旧命中已衰减，计数为 1，不得落盘。
    nav::ObstacleContact exp1{};
    exp1.hit_gx = 6;
    exp1.hit_gy = 6;
    exp1.radius = 0;
    exp1.scope = nav::ObstacleBlockScope::Session;
    exp1.expires_at_ms = 2000;
    exp1.evidence_id = "transient_1";
    EXPECT_TRUE(ov2.record(exp1, {}, 1000).ok());
    EXPECT_EQ(ov2.decay_expired(2500), 1);

    nav::ObstacleContact exp2 = exp1;
    exp2.expires_at_ms = 9000;
    exp2.evidence_id = "transient_2";
    EXPECT_TRUE(ov2.record(exp2, {}, 3000).ok());
    EXPECT_EQ(ov2.session_hit_count(6, 6, 3000), 1);
    EXPECT_FALSE(fs::exists(cfg2.persistence_path));
}

// 4) NavSession 端到端集成：二次确认单格落盘 + 窄口 3x3 保护 + 有向步进封禁跨会话重载。
PETIT_TEST(NavSessionObstacleOverlayIntegrationAndReload) {
    ObsTempDir tmp("nav_session_obs");
    const std::string island_id = "synth_obs_island";
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
    fs::create_directories(idir);

    nav::GridData grid = make_open_grid(16, 12);
    // 构造窄通道 (8, 5)：(8, 4) 与 (8, 6) 为建筑，(7, 5) 和 (9, 5) 为通道两端出入口（受 3x3 保护）。
    grid.set(8, 4, nav::GridCellKind::Building);
    grid.set(8, 6, nav::GridCellKind::Building);

    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "ObsTest";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = grid.width * 32;
    meta.pano_h = grid.height * 32;
    meta.updated_at = 20261225;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", nav::CalibrationData{}).ok());
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());

    ObsDummyClock clk;
    ObsDummyTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ObsDummyFrames frames;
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
    ns.pose_estimator_mut().reset(2.5, 2.5, 90.0, 0.2, 3.0, true, true);

    // 窄通道入口 (7, 5) 落在 3x3 保护区内：learn_flat_obstacle_cell 连续调用两次也不得永久封死。
    EXPECT_TRUE(ns.obstacle_overlay() != nullptr);
    EXPECT_TRUE(ns.obstacle_overlay()->is_protected(7, 5));
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 7, 5));
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 7, 5));
    EXPECT_EQ(ns.grid().cell_kind(7, 5), nav::GridCellKind::Walkable);

    // 开阔格 (4, 8) 通过 record_dynamic_obstacle_hit(radius=1) 上报 1 次：内存中不可走，但不落盘。
    EXPECT_TRUE(ns.record_dynamic_obstacle_hit(ctx, 4, 8, /*radius=*/1,
                                               nav::ObstacleBlockScope::Session, "hit1"));
    EXPECT_FALSE(ns.grid().is_walkable(4, 8));
    EXPECT_FALSE(ns.grid().is_walkable(3, 8));

    // 再报第 2 次 + 有向封禁 (2,2)->(3,2)：仅 (4, 8) 单格与有向步进落盘。
    EXPECT_TRUE(ns.record_dynamic_obstacle_hit(ctx, 4, 8, /*radius=*/1,
                                               nav::ObstacleBlockScope::Session, "hit2"));
    EXPECT_TRUE(ns.block_directed_step(2, 2, 3, 2));

    // 新会话挂载：自动恢复 (4, 8) 单格阻塞（邻格 (3, 8) 恢复畅通！）与有向步进封禁。
    nav::NavSession ns2;
    EXPECT_TRUE(ns2.try_attach(ctx, "coastal_fishing", opt));
    EXPECT_FALSE(ns2.grid().is_walkable(4, 8));
    EXPECT_TRUE(ns2.grid().is_walkable(3, 8));
    EXPECT_TRUE(ns2.grid().is_directed_step_blacklisted({2, 2, 3, 2}));
    EXPECT_FALSE(ns2.grid().is_directed_step_blacklisted({3, 2, 2, 2}));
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
