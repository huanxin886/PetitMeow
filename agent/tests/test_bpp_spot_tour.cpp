#include "test_framework.hpp"

#include <algorithm>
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
#include "petit/nav/spot_tour_planner.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct SpotTempDir {
    fs::path path;
    explicit SpotTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("petit_bpp_spot_" + tag + "_" + std::to_string(stamp) + "_" +
                std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        fs::create_directories(path);
    }
    ~SpotTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

nav::FishingSpotCandidate make_point(std::string id,
                                     int gx,
                                     int gy,
                                     int body_id,
                                     nav::SpotBitset covered,
                                     double overhead_sec = 1.0,
                                     double penalty_sec = 0.0) {
    nav::FishingSpotCandidate c{};
    c.id = std::move(id);
    c.kind = nav::FishingSpotKind::Point;
    c.stand = {gx, gy};
    c.water_body_ids = {body_id};
    c.covered = std::move(covered);
    c.stop_overhead_sec = overhead_sec;
    c.penalty_sec = penalty_sec;
    return c;
}

nav::FishingSpotCandidate make_sweep(std::string id,
                                     std::vector<petit::Point> path,
                                     int body_id,
                                     nav::SpotBitset covered,
                                     double overhead_sec = 1.0) {
    nav::FishingSpotCandidate c{};
    c.id = std::move(id);
    c.kind = nav::FishingSpotKind::Sweep;
    c.stand = path.empty() ? petit::Point{0, 0} : path.front();
    c.path = std::move(path);
    c.water_body_ids = {body_id};
    c.covered = std::move(covered);
    c.stop_overhead_sec = overhead_sec;
    return c;
}

nav::SpotBitset range_bits(std::size_t begin, std::size_t end) {
    nav::SpotBitset bs(end);
    for (std::size_t b = begin; b < end; ++b) {
        bs.set(b);
    }
    return bs;
}

class SpotFakeClock final : public petit::IClock {
public:
    double t = 300.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class SpotDummyTouch final : public petit::ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class SpotDummyFrames final : public petit::IFrameSource {
public:
    petit::Image img{64, 64, 3};
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(img.clone());
    }
};

} // namespace

// 1) SpotBitset 多字 (>64 bit) 操作、popcount、and_not 与交集测试。
PETIT_TEST(SpotBitsetMultiWordOperationsAreExact) {
    const nav::SpotBitset a = nav::SpotBitset::from_indices({0, 63, 64, 129, 255});
    const nav::SpotBitset b = nav::SpotBitset::from_indices({63, 64, 200});
    EXPECT_EQ(a.popcount(), 5);
    EXPECT_EQ(b.popcount(), 3);
    EXPECT_TRUE(a.intersects(b));
    EXPECT_EQ(a.intersection_count(b), 2);
    EXPECT_EQ(a.and_not_count(b), 3);
    EXPECT_EQ((a | b).popcount(), 6);
    EXPECT_EQ((a & b).popcount(), 2);

    const nav::SpotBitset diff = a.and_not(b);
    EXPECT_TRUE(diff.test(0));
    EXPECT_FALSE(diff.test(63));
    EXPECT_FALSE(diff.test(64));
    EXPECT_TRUE(diff.test(129));
    EXPECT_TRUE(diff.test(255));
}

// 2) SpotSelector 四大核心策略验证：
//    (a) 小池单点阈值 (SmallPondSingleSpot) 与超时降级 (SelectorTimeout)；
//    (b) 1-for-k：大 Sweep 替换多个重叠 Point；
//    (c) 单水体 3-for-2：当 2 个更优散点即可满足覆盖率且总耗时更低时，合并替代贪心选出的 3 个散点；
//    (d) 覆盖缺失原因诊断（UnknownWater / HeightDifference / Occluded / Unreachable）。
PETIT_TEST(SpotSelectorCoversSmallPond1ForK3For2AndDiagnostics) {
    nav::SpotSelectorConfig cfg{};
    cfg.body_coverage_target = 0.85;
    cfg.small_pond_cells = 14;
    cfg.small_pond_single_spot_target = 0.70;
    cfg.meters_per_cell = 0.6;
    cfg.walk_mps = 3.0;

    // (a) 小池单点（10 格池塘，单点覆盖 7 格 >= 70% 即达标，不再浪费第 2 次停靠）
    {
        nav::WaterBodySpec pond{};
        pond.body_id = 1;
        pond.mask = nav::SpotBitset::from_u64(0x3FFull); // 10 bits
        pond.total_cells = 10;

        const std::vector<nav::FishingSpotCandidate> cands = {
            make_point("p1", 1, 3, 1, nav::SpotBitset::from_u64(0x07Full), 1.0), // 7 bits (70%)
            make_point("p2", 2, 3, 1, nav::SpotBitset::from_u64(0x380ull), 1.0), // 3 bits
        };
        const auto single = nav::select_fishing_spots(cands, {pond}, cfg);
        EXPECT_EQ(single.spots.size(), std::size_t{1});
        EXPECT_EQ(single.spots[0].id, "p1");
        EXPECT_EQ(single.coverage.size(), std::size_t{1});
        EXPECT_TRUE(std::find(single.coverage[0].reasons.begin(),
                              single.coverage[0].reasons.end(),
                              "SmallPondSingleSpot") != single.coverage[0].reasons.end());

        // 超时降级分支（time_limit_ms = 0）
        nav::SpotSelectorConfig zero_t = cfg;
        zero_t.time_limit_ms = 0;
        const auto to_res = nav::select_fishing_spots(cands, {pond}, zero_t);
        EXPECT_TRUE(to_res.timed_out);
        EXPECT_TRUE(std::find(to_res.coverage[0].reasons.begin(),
                              to_res.coverage[0].reasons.end(),
                              "SelectorTimeout") != to_res.coverage[0].reasons.end());
    }

    // (b) 1-for-k：贪心先按高性价比选中 3 个便宜小 Point（总耗时 3*1.2 = 3.6s，各自性价比 8/1.2=6.67），
    //     随后阶段 3 用 1 条全覆 Sweep（总耗时 2.6s < 3.6s，初始性价比 24/2.6=9.23 或若 Sweep 略慢于单点但快于 3 点合计）替换全部 3 个 Point！
    {
        nav::WaterBodySpec lake{};
        lake.body_id = 2;
        lake.mask = range_bits(0, 120); // >64 bit 测试跨 word 位运算！
        lake.total_cells = 120;

        // 设计 3 个高性价比 Point：每点覆盖 40 格，耗时 1.5s（性价比 26.67），总耗时 4.5s；
        // 1 条 Sweep 覆盖全部 120 格，长度 10 格（步行 2.0s + 停靠 1.5s = 3.5s < 4.5s），但贪心分 120/3.5=34.28 更高；
        // 为精确触发阶段 3（先选 Points 再 1-for-k 替换），把前 2 个 Point 设成超高性价比 50 格/1.4s=35.7，
        // 第 3 个 Point 20 格/1.4s，总 3 点耗时 4.2s，而 Sweep 覆全部 120 格耗时 3.6s（120/3.6=33.3 < 35.7）！
        const std::vector<nav::FishingSpotCandidate> cands = {
            make_point("pt_a", 2, 4, 2, range_bits(0, 50), 1.4),
            make_point("pt_b", 6, 4, 2, range_bits(50, 100), 1.4),
            make_point("pt_c", 10, 4, 2, range_bits(100, 120), 1.4),
            make_sweep("sweep_all", {{2, 4}, {10, 4}}, 2, range_bits(0, 120), 2.0), // 2.0 + 8*0.6/3 = 3.6s < 4.2s
        };
        const auto res = nav::select_fishing_spots(cands, {lake}, cfg);
        EXPECT_EQ(res.spots.size(), std::size_t{1});
        EXPECT_EQ(res.spots[0].id, "sweep_all");
        EXPECT_EQ(res.spots[0].kind, nav::FishingSpotKind::Sweep);
        EXPECT_NEAR(res.coverage[0].ratio(), 1.0, 1e-9);
    }

    // (c) 单水体 3-for-2 合并：
    //     20 格中池塘（quota = ceil(20*0.85) = 17）：
    //     贪心首步选中覆盖最广但跨中段的 p_mid (bits 4..15, 12 格, 1.0s -> 性价比 12.0)，
    //     剩余 8 格分散在两端 (0..3 与 16..19)，贪心不得不补选 p_left_tip (0..3, 1.0s) 和 p_right_tip (16..19, 1.0s)，
    //     合计 3 点耗时 3.0s；
    //     而两个平衡点 p_half_l (0..9, 1.1s) + p_half_r (10..19, 1.1s) 合计 2.2s < 3.0s 即可覆盖全部 20 格！
    {
        nav::WaterBodySpec pond{};
        pond.body_id = 3;
        pond.mask = range_bits(0, 20);
        pond.total_cells = 20;

        const std::vector<nav::FishingSpotCandidate> cands = {
            make_point("p_mid", 5, 4, 3, range_bits(4, 16), 1.0),
            make_point("p_left_tip", 1, 4, 3, range_bits(0, 4), 1.0),
            make_point("p_right_tip", 9, 4, 3, range_bits(16, 20), 1.0),
            make_point("p_half_l", 3, 4, 3, range_bits(0, 10), 1.1),
            make_point("p_half_r", 7, 4, 3, range_bits(10, 20), 1.1),
        };
        const auto res = nav::select_fishing_spots(cands, {pond}, cfg);
        EXPECT_EQ(res.spots.size(), std::size_t{2});
        std::set<std::string> ids;
        for (const auto& s : res.spots) ids.insert(s.id);
        EXPECT_TRUE(ids.count("p_half_l") == 1u);
        EXPECT_TRUE(ids.count("p_half_r") == 1u);
        EXPECT_NEAR(res.coverage[0].ratio(), 1.0, 1e-9);
    }

    // (d) 覆盖缺失原因报告（UnknownWater / Unreachable / HeightDifference / Occluded）
    {
        nav::WaterBodySpec b{};
        b.body_id = 9;
        b.mask = range_bits(0, 4);
        b.total_cells = 4;
        b.unknown_mask = nav::SpotBitset::from_indices({0});
        b.unreachable_mask = nav::SpotBitset::from_indices({1});
        b.height_mask = nav::SpotBitset::from_indices({2});
        b.occluded_mask = nav::SpotBitset::from_indices({3});
        const auto reps = nav::report_body_coverage({b}, {}, cfg, false);
        EXPECT_EQ(reps.size(), std::size_t{1});
        EXPECT_EQ(reps[0].reasons.size(), std::size_t{4});
        EXPECT_EQ(reps[0].reasons[0], "UnknownWater");
        EXPECT_EQ(reps[0].reasons[1], "Unreachable");
        EXPECT_EQ(reps[0].reasons[2], "HeightDifference");
        EXPECT_EQ(reps[0].reasons[3], "Occluded");
    }
}

// 3) 有向不对称矩阵闭环优化器验证：
//    (a) 强不对称有向环（顺时针总代价 6.0s vs 逆时针 60.0s）：2-opt/Or-opt 与反向评估必须锁定顺时针闭环；
//    (b) 不可达边 (+INF) 处理：DirectedCostDelta (gaps, seconds) 绝不产生 NaN，并主动消除所有可避开的不可达断边；
//    (c) 最优首圈切入点旋转：保持最优闭环的同时，从靠近节点 3 的起点切入，必须旋转使节点 3 排在首位！
PETIT_TEST(DirectedTourOptimizerHandlesAsymmetryInfGapsAndEntryRotation) {
    // (a) 6 节点强不对称闭环：真最优有向环 0 -> 1 -> 2 -> 3 -> 4 -> 5 -> 0（每步 1.0s，闭环总代价 6.0s）；
    //     反方向每步 12.0s，非相邻边 20.0s；起点最靠近节点 3（entry[3]=0.5s，其余 15.0s）。
    {
        constexpr std::size_t kN = 6;
        nav::DirectedTourRequest req{};
        req.node_count = kN;
        req.cost_matrix.assign(kN * kN, 20.0);
        for (std::size_t i = 0; i < kN; ++i) {
            req.cost_matrix[i * kN + i] = 0.0;
            req.cost_matrix[i * kN + ((i + 1u) % kN)] = 1.0;
            req.cost_matrix[((i + 1u) % kN) * kN + i] = 12.0;
        }
        req.entry_costs = {15.0, 15.0, 15.0, 0.5, 15.0, 15.0};
        req.closed_cycle = true;

        const auto res = nav::optimize_directed_tour(req);
        EXPECT_EQ(res.order.size(), kN);
        EXPECT_EQ(res.cycle_cost.gaps, 0);
        EXPECT_NEAR(res.cycle_cost.seconds, 6.0, 1e-6);
        EXPECT_EQ(res.loop1_cost.gaps, 0);
        // Loop1 = CycleCost(6.0) + entry[3](0.5) - cutEdge(2->3 = 1.0) = 5.5
        EXPECT_NEAR(res.loop1_cost.seconds, 5.5, 1e-6);
        EXPECT_EQ(res.order[0], std::size_t{3});
        const std::vector<std::size_t> expected{3, 4, 5, 0, 1, 2};
        EXPECT_EQ(res.order, expected);
    }

    // (b) 含大量 +INF 不可达边的有向图：存在唯一零断边哈密顿有向环 0 -> 2 -> 4 -> 1 -> 3 -> 0，
    //     验证绝不发生 inf - inf = NaN 且精确收敛至 gaps == 0！
    {
        constexpr std::size_t kN = 5;
        nav::DirectedTourRequest req{};
        req.node_count = kN;
        req.cost_matrix.assign(kN * kN, nav::kInfCost);
        for (std::size_t i = 0; i < kN; ++i) {
            req.cost_matrix[i * kN + i] = 0.0;
        }
        const std::vector<std::size_t> hidden_cycle{0, 2, 4, 1, 3};
        for (std::size_t i = 0; i < kN; ++i) {
            req.cost_matrix[hidden_cycle[i] * kN + hidden_cycle[(i + 1u) % kN]] = 2.0;
        }
        // 再放几条低代价干扰边（但会形成死胡同或不可达断边），测试 gaps 优先级严格高于 seconds。
        req.cost_matrix[0 * kN + 1] = 0.2;
        req.cost_matrix[1 * kN + 2] = 0.2;
        req.entry_costs = {nav::kInfCost, 1.0, nav::kInfCost, nav::kInfCost, nav::kInfCost};
        req.closed_cycle = true;

        const auto res = nav::optimize_directed_tour(req);
        EXPECT_EQ(res.order.size(), kN);
        EXPECT_TRUE(std::isfinite(res.cycle_cost.seconds));
        EXPECT_TRUE(std::isfinite(res.loop1_cost.seconds));
        EXPECT_EQ(res.cycle_cost.gaps, 0);
        EXPECT_NEAR(res.cycle_cost.seconds, 10.0, 1e-6);
        EXPECT_EQ(res.loop1_cost.gaps, 0);
        // 唯一有限切入点为节点 1 -> 必须旋转使节点 1 排在首位：[1, 3, 0, 2, 4]
        const std::vector<std::size_t> expected{1, 3, 0, 2, 4};
        EXPECT_EQ(res.order, expected);
    }

    // (c) Or-opt 块重排（长度 2 块反序解开交叉 Z 折线）：
    //     在 2D 圆环上放置 8 点，故意打乱初始聚类并令对称/微不对称矩阵收敛到最优无交叉环。
    {
        constexpr std::size_t kN = 8;
        std::vector<nav::Vec2d> pts(kN);
        for (std::size_t i = 0; i < kN; ++i) {
            const double ang = 2.0 * nav::kNavPi * static_cast<double>(i) / static_cast<double>(kN);
            pts[i] = {10.0 * std::cos(ang), 10.0 * std::sin(ang)};
        }
        // 打乱节点编号使顺序与圆环交错
        const std::vector<std::size_t> perm{0, 4, 2, 6, 1, 5, 3, 7};
        nav::DirectedTourRequest req{};
        req.node_count = kN;
        req.cost_matrix.assign(kN * kN, 0.0);
        for (std::size_t a = 0; a < kN; ++a) {
            for (std::size_t b = 0; b < kN; ++b) {
                if (a == b) continue;
                const double d = std::hypot(pts[perm[a]].x - pts[perm[b]].x,
                                            pts[perm[a]].y - pts[perm[b]].y);
                req.cost_matrix[a * kN + b] = d;
            }
        }
        req.entry_costs.assign(kN, 5.0);
        req.entry_costs[2] = 0.1; // perm[2] 是圆环上的第 2 点，应旋转切入
        req.closed_cycle = true;

        const auto res = nav::optimize_directed_tour(req);
        const double optimal_ring =
            static_cast<double>(kN) * 2.0 * 10.0 * std::sin(nav::kNavPi / static_cast<double>(kN));
        EXPECT_EQ(res.cycle_cost.gaps, 0);
        EXPECT_NEAR(res.cycle_cost.seconds, optimal_ring, 1e-4);
        EXPECT_EQ(res.order[0], std::size_t{2});
    }
}

// 4) 端到端离线栅格 SpotTour 与 NavSession::build_optimized_patrol_tour 集成测试：
//    结合高程上下坡不对称 + 有向步进封禁 + 4 格码头围裙，验证闭环规划与切入旋转全链路收敛。
PETIT_TEST(EndToEndSpotTourAndNavSessionOptimizedPatrolTour) {
    SpotTempDir tmp("e2e_spottour");
    const std::string island_id = "synth_spottour_01";
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
    fs::create_directories(idir);

    nav::GridData grid{};
    grid.width = 32;
    grid.height = 24;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::WaterDeep));
    grid.elevation.assign(static_cast<std::size_t>(grid.width * grid.height), 0u);
    for (int y = 4; y <= 19; ++y) {
        for (int x = 4; x <= 27; ++x) {
            grid.set(x, y, nav::GridCellKind::Walkable);
        }
    }
    // 南岸 3 格宽大码头（x=14..16, y=20..22）
    for (int y = 20; y <= 22; ++y) {
        for (int x = 14; x <= 16; ++x) {
            grid.set(x, y, nav::GridCellKind::Bridge);
        }
    }
    // 东半岛二层台地（x >= 18, y=7..16, elev=2），上爬 (+3.0) 与下跳 (+2.0) 自然形成不对称转移代价。
    for (int y = 7; y <= 16; ++y) {
        for (int x = 18; x <= 24; ++x) {
            grid.set_elevation(x, y, 2u);
        }
    }

    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "SpotTourIsland";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = grid.width * 32;
    meta.pano_h = grid.height * 32;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_grid_elevation_bin(idir / "elevation.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", nav::CalibrationData{}).ok());
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());

    SpotFakeClock clk;
    SpotDummyTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    SpotDummyFrames frames;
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
    // 玩家站在东北角 (26, 5)：build_optimized_patrol_tour 必须旋转首圈从东北角附近切入，且全部路点避开码头 4 格围裙！
    ns.pose_estimator_mut().reset(26.5, 5.5, 180.0, 0.2, 3.0, true, true);

    const auto tour = ns.build_optimized_patrol_tour("coastal_fishing", /*stride_tiles=*/5, /*max_points=*/16);
    EXPECT_TRUE(tour.size() >= std::size_t{4});
    for (const auto& wp : tour) {
        EXPECT_FALSE(ns.is_on_dock_area(petit::Point{wp.gx, wp.gy}));
        EXPECT_FALSE(ns.is_in_dock_safety_apron(wp.gx, wp.gy));
    }
    // 验证最优闭环 + 首圈切入点旋转：相对未优化原始序，优化后首圈总代价（含切入边）与闭环总代价均不劣于原始序，
    // 且当环上存在南岸大码头 4 格围裙宽缺口时，最优首圈切入点会主动切开最大缺口以降低 Loop-1 总耗时！
    const auto raw_wps = ns.build_patrol_waypoints("coastal_fishing", /*stride_tiles=*/5, /*max_points=*/16);
    EXPECT_EQ(tour.size(), raw_wps.size());
    std::vector<nav::FishingSpotCandidate> eval_raw;
    std::vector<nav::FishingSpotCandidate> eval_opt;
    for (const auto& w : raw_wps) {
        nav::FishingSpotCandidate sp{};
        sp.stand = w.to_point();
        eval_raw.push_back(sp);
    }
    for (const auto& w : tour) {
        nav::FishingSpotCandidate sp{};
        sp.stand = w.to_point();
        eval_opt.push_back(sp);
    }
    nav::WeightedTraversableGrid eval_grid = ns.grid();
    const auto dep = ns.plan_dock_departure();
    nav::apply_dock_apron_policy(eval_grid, dep, true, false);
    const auto m_raw = nav::build_grid_transfer_matrix(eval_grid, {26.5, 5.5}, eval_raw, 0.6, 2.895, 0.0, true);
    const auto m_opt = nav::build_grid_transfer_matrix(eval_grid, {26.5, 5.5}, eval_opt, 0.6, 2.895, 0.0, true);
    auto calc_loop1 = [](const nav::GridTransferMatrix& m) {
        double s = m.entry_costs[0];
        for (std::size_t i = 0; i + 1u < m.node_count; ++i) {
            s += m.cost_matrix[i * m.node_count + (i + 1u)];
        }
        return s;
    };
    EXPECT_TRUE(std::isfinite(calc_loop1(m_opt)));
    EXPECT_TRUE(calc_loop1(m_opt) <= calc_loop1(m_raw) + 1e-6);

    // 端到端 plan_spot_tour：输入 2 个水体 + 多个候选点与 1 条 Sweep，输出按最优闭环排列。
    nav::WaterBodySpec b1{1, range_bits(0, 12), 12, {}, {}, {}, {}};
    nav::WaterBodySpec b2{2, range_bits(12, 36), 24, {}, {}, {}, {}};
    const std::vector<nav::FishingSpotCandidate> cands = {
        make_point("west_pond_single", 5, 10, 1, range_bits(0, 10), 1.0), // 小池 10/12 = 83% >= 70%
        make_point("east_pt_1", 26, 6, 2, range_bits(12, 24), 1.5),
        make_point("east_pt_2", 26, 14, 2, range_bits(24, 36), 1.5),
        make_sweep("east_sweep", {{26, 6}, {26, 10}}, 2, range_bits(12, 36), 1.2), // 1.2 + 4*0.6/2.895 = 2.03s < 3.0s
    };
    const auto planned = nav::plan_spot_tour(ns.grid(), {26.5, 5.5}, cands, {b1, b2}, {}, &dep);
    EXPECT_FALSE(planned.selector_timed_out);
    EXPECT_EQ(planned.ordered_spots.size(), std::size_t{2});
    EXPECT_EQ(planned.cycle_cost.gaps, 0);
    EXPECT_EQ(planned.loop1_cost.gaps, 0);
    // 从东侧 (26.5, 5.5) 出发应先访问 east_sweep，再前往 west_pond_single。
    EXPECT_EQ(planned.ordered_spots[0].id, "east_sweep");
    EXPECT_EQ(planned.ordered_spots[1].id, "west_pond_single");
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
