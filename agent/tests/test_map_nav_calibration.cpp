#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/start_point_navigator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

namespace {

// 构造含 16x16 绿色区块线与非重复地标纹样的 3x3 平面合成世界，检验多行垂直相位锁定防 ±k*Ty 错位。
petit::Image make_periodic_chunk_world(int w, int h, int tx, int ty) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            // 中部保留低对比度白色广场，边缘叠加非周期海岸与坡度噪声模拟真实岛屿地形。
            const bool in_plaza = (x >= w / 4 && x <= (w * 3) / 4 && y >= h / 4 && y <= (h * 3) / 4);
            int b = in_plaza ? 226 : (68 + ((x * 3 + y * 5) % 23));
            int g = in_plaza ? 230 : (148 + ((x * 7 + y * 11) % 29));
            int r = in_plaza ? 228 : (72 + ((x * 13 + y * 3) % 19));
            if (x < 90 || x > w - 90 || y < 70 || y > h - 70) {
                b = 175 + ((x + y) % 11);
                g = 112 + ((x * 2 + y) % 9);
                r = 38 + ((y * 3) % 7);
            }
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(g);
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    // 放置 5 处非对称彩块地标，确保真实相位唯一可辨识。
    img.fill_rect_bgr({115, 95, 26, 20}, 30, 80, 210);
    img.fill_rect_bgr({w - 150, 105, 28, 22}, 220, 180, 35);
    img.fill_rect_bgr({125, h - 135, 30, 24}, 45, 50, 190);
    img.fill_rect_bgr({w - 165, h - 140, 24, 26}, 190, 60, 170);
    img.fill_rect_bgr({w / 2 - 14, h / 2 - 10, 28, 20}, 40, 120, 200);

    // 叠加固定周期 16x16 绿色区域负荷网格线。
    for (int x = 48; x < w - 16; x += tx) {
        img.fill_rect_bgr({x, 20, 2, h - 40}, 52, 234, 162);
    }
    for (int y = 40; y < h - 16; y += ty) {
        img.fill_rect_bgr({20, y, w - 40, 2}, 52, 234, 162);
    }
    return img;
}

} // namespace

PETIT_TEST(FlatGridMultiRowVerticalPhaseLockPreventsChunkSlip) {
    // 3x3 重叠瓦片（tw=320, th=240, dx=160, dy=118, Tx=96, Ty=80）。
    const int world_w = 640;
    const int world_h = 476;
    const petit::Image world = make_periodic_chunk_world(world_w, world_h, 96, 80);

    const int oxs[3] = {0, 160, 320};
    const int oys[3] = {0, 118, 236};
    std::vector<petit::nav::StitchTileInput> tiles;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            tiles.push_back({world.crop({oxs[c], oys[r], 320, 240}), c, r, std::nullopt});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = true;

    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stitch.stitched_count, 9);
    // 严格核验画布尺寸未发生 ±1 区块（±80px / ±96px）整格错位或折叠。
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.width()), static_cast<double>(world_w), 6.0);
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.height()), static_cast<double>(world_h), 6.0);
    EXPECT_NEAR(res.value.stitch.tile_origins_px[6].y, 236.0, 5.0);
    EXPECT_NEAR(res.value.stitch.tile_origins_px[8].x, 320.0, 5.0);
}

PETIT_TEST(FlatGridPreservesBoundaryShortVerticalStep) {
    // 4 行扫图：最北/最南物理边界行使用合法短步幅 dy=64，中间内部行使用常规步幅 dy=118，验证边界短步不被强行拉齐。
    const int world_w = 500;
    const int world_h = 486;
    const petit::Image world = make_periodic_chunk_world(world_w, world_h, 96, 80);

    const int oxs[2] = {0, 180};
    const int oys[4] = {0, 64, 182, 246};
    std::vector<petit::nav::StitchTileInput> tiles;
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 2; ++c) {
            tiles.push_back({world.crop({oxs[c], oys[r], 320, 240}), c, r, std::nullopt});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = true;

    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stitch.stitched_count, 8);
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.height()), static_cast<double>(world_h), 8.0);
    EXPECT_NEAR(res.value.stitch.tile_origins_px[2].y, 64.0, 5.0);
    EXPECT_NEAR(res.value.stitch.tile_origins_px[4].y, 182.0, 5.0);
    EXPECT_NEAR(res.value.stitch.tile_origins_px[6].y, 246.0, 6.0);
}

PETIT_TEST(PoseEstimatorPacketCaptureHeadingReplay) {
    using namespace petit::nav;
    // 使用实抓 cmd 150 的匿名相对位移向量（0.6 m/tile，Unity Y-up：+Z => -dy，+X => +dx）验证方向反推与不确定度收敛。
    CalibrationData calib{};
    sanitize_calibration(calib);
    constexpr double kMpc = bpp::kWorldGridMetersPerCell; // 0.6 m/tile

    // 1) 短基线（~0.58 格）vs 长基线（~6.91 格）：长基线几何航向不确定度必须显著低于短基线。
    double short_sigma = 0.0;
    {
        PoseEstimator2D pe;
        pe.reset(50.0, 100.0, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        MotionCommand cmd{0.45, true, false, 0.0, 1.0, 0.0};
        pe.predict_and_fuse(cmd, nullptr, calib);
        pe.apply_map_anchor(50.0, 100.0 - 0.58, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        EXPECT_TRUE(pe.last_yaw_inferred());
        short_sigma = pe.pose().sigma_yaw_deg;
    }

    double long_sigma = 0.0;
    {
        PoseEstimator2D pe;
        // 实抓直线北向段：dx=-0.2289m, dz=+4.1408m, real_yaw=357.372°（-2.628°）。
        const double dx_t = -0.2289 / kMpc;
        const double dy_t = -4.1408 / kMpc;
        pe.reset(50.0, 100.0, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        for (int i = 0; i < 6; ++i) {
            pe.predict_and_fuse(MotionCommand{0.25, true, false, 0.0, 1.0, 0.0}, nullptr, calib);
        }
        pe.apply_map_anchor(50.0 + dx_t, 100.0 + dy_t, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, 357.372)) < 1.0);
        long_sigma = pe.pose().sigma_yaw_deg;
    }
    EXPECT_TRUE(long_sigma < short_sigma);

    // 2) 实抓直线西向段：dx=-1.9921m, dz=-0.0471m, real_yaw=268.898°。
    {
        PoseEstimator2D pe;
        const double dx_t = -1.9921 / kMpc;
        const double dy_t = 0.0471 / kMpc;
        pe.reset(50.0, 100.0, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        for (int i = 0; i < 4; ++i) {
            pe.predict_and_fuse(MotionCommand{0.35, true, false, 0.0, 1.0, 0.0}, nullptr, calib);
        }
        pe.apply_map_anchor(50.0 + dx_t, 100.0 + dy_t, 0.0, 0.25, 35.0, /*yaw_known=*/false);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, 268.898)) < 1.0);
    }
}

PETIT_TEST(WorldGridMatchesCmd150SubcellRatioAndNorthSign) {
    using namespace petit::nav::bpp;
    const WorldGrid wg{};
    // 实抓验证：cmd 150.f2 为 0.3m/+832/+416，恰为 WorldGrid 0.6m/+416/+208 的 2 倍分辨率。
    EXPECT_NEAR(wg.meters_per_cell, 0.6, 1e-9);
    EXPECT_NEAR(wg.origin_gx * 2.0, 832.0, 1e-9);
    EXPECT_NEAR(wg.origin_gz * 2.0, 416.0, 1e-9);

    // 向北 (+Z) 移动时 WorldGrid 行号必须减小（屏幕上方为北）。
    const auto p0 = wg.world_position(0.0, 0.0);
    const auto p_north = wg.world_position(0.0, 6.0);
    const auto p_east = wg.world_position(6.0, 0.0);
    EXPECT_TRUE(p_north.second < p0.second);
    EXPECT_NEAR(p0.second - p_north.second, 10.0, 1e-9);
    EXPECT_NEAR(p_east.first - p0.first, 10.0, 1e-9);
}

PETIT_TEST(FlatGridUniversalSweepPriorPreventsPureOceanCornerDrift) {
    // 构造左侧/左上角大面积纯海 + 岛屿内陆的 3x4 合成场景，验证启用普适步距先验后纯海角块对齐外墙而不飘移。
    const int tw = 320, th = 220;
    const int step_x = 160, step_y = 110;
    const int world_w = tw + 3 * step_x; // 800
    const int world_h = th + 2 * step_y; // 440
    petit::Image world(world_w, world_h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < world_h; ++y) {
        std::uint8_t* row = world.row(y);
        for (int x = 0; x < world_w; ++x) {
            const bool is_land = (x >= 260 && x <= 740 && y >= 150 && y <= 390);
            int b = is_land ? (68 + ((x * 5 + y * 3) % 27)) : 165;
            int g = is_land ? (152 + ((x * 7 + y * 11) % 31)) : 96;
            int r = is_land ? (84 + ((x * 13 + y * 2) % 23)) : 28;
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(g);
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    world.fill_rect_bgr({300, 175, 28, 24}, 25, 70, 210);
    world.fill_rect_bgr({520, 210, 32, 26}, 215, 190, 40);
    world.fill_rect_bgr({640, 290, 30, 22}, 45, 55, 195);
    world.fill_rect_bgr({360, 315, 34, 24}, 190, 65, 175);
    for (int x = 48; x < world_w - 16; x += 96) world.fill_rect_bgr({x, 8, 2, world_h - 16}, 52, 234, 162);
    for (int y = 40; y < world_h - 16; y += 80) world.fill_rect_bgr({8, y, world_w - 16, 2}, 52, 234, 162);

    std::vector<petit::nav::StitchTileInput> tiles;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            tiles.push_back({world.crop({c * step_x, r * step_y, tw, th}), c, r, std::nullopt});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = true;
    cfg.nominal_step_x_px = static_cast<double>(step_x) / 0.92;
    cfg.nominal_step_y_px = static_cast<double>(step_y) / 0.92;
    cfg.serpentine_sweep = true;

    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stitch.stitched_count, 12);
    // 左上纯海角块 (r=0, c=0) 必须贴齐西侧外墙，绝不缩半步或被海面假匹配拉飘。
    EXPECT_NEAR(res.value.stitch.tile_origins_px[0].x, 0.0, 12.0);
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.width()), static_cast<double>(world_w), 12.0);
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.height()), static_cast<double>(world_h), 12.0);
}

PETIT_TEST(FlatGridTriStateMaskNeverPunchesInteriorDarkHole) {
    // 2x2 重叠瓦片，模拟静止角色或误检：所有覆盖世界中心 (240, 180) 的瓦片均带 player_mask_rect。
    const int world_w = 480, world_h = 360;
    const petit::Image world = make_periodic_chunk_world(world_w, world_h, 96, 80);
    const int oxs[2] = {0, 160};
    const int oys[2] = {0, 120};
    // 在中心米黄广场上放置明确的非蓝色参考块，验证不会变成纯黑或深海蓝空洞。
    petit::Image scene = world.clone();
    scene.fill_rect_bgr({190, 140, 100, 80}, 153, 207, 219);

    std::vector<petit::nav::StitchTileInput> tiles;
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 2; ++c) {
            const int ox = oxs[c];
            const int oy = oys[r];
            // 每张瓦片都屏蔽同一世界中心区域 (200..280, 150..210)
            petit::Rect mask{200 - ox, 150 - oy, 80, 60};
            tiles.push_back({scene.crop({ox, oy, 320, 240}), c, r, mask});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = true;

    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    const auto& pano = res.value.stitch.panorama_bgr;
    const int cx = std::clamp(240, 0, pano.width() - 1);
    const int cy = std::clamp(180, 0, pano.height() - 1);
    const std::uint8_t* p = pano.row(cy) + static_cast<std::size_t>(cx) * 3u;
    // 中心必须保留原始米黄/浅色地表（R、G 高且远大于纯黑/深海蓝）。
    EXPECT_TRUE(p[2] > 170 && p[1] > 170 && p[0] > 110);
}

PETIT_TEST(ChunkGridLineMaskDoesNotMaskCanopyOutsideGridBands) {
    // 构造 512x512 白色背景，叠加周期 256px 的绿色区块线与一块远离网格带的绿色树冠（中心 (128,128)）。
    petit::Image img(512, 512, petit::PixelFormat::BGR24, 0);
    img.fill_rect_bgr({0, 0, 512, 512}, 228, 232, 230);
    img.fill_rect_bgr({255, 0, 2, 512}, 52, 234, 162);
    img.fill_rect_bgr({0, 255, 512, 2}, 52, 234, 162);
    img.fill_rect_bgr({108, 108, 40, 40}, 60, 185, 110);
    const petit::Image mask = petit::nav::build_chunk_grid_line_mask(img.view(), 256.0, 0.0, 0.0);
    EXPECT_EQ(mask.width(), 512);
    EXPECT_EQ(mask.height(), 512);
    // 网格带外的树冠边缘与中心严禁被绿线排除掩膜屏蔽。
    EXPECT_EQ(mask.row(108)[108], 0);
    EXPECT_EQ(mask.row(128)[128], 0);
    EXPECT_EQ(mask.row(147)[147], 0);
    // 真正位于 16x16 周期网格带上的绿线像素应被正常屏蔽。
    EXPECT_EQ(mask.row(128)[255], 255);
    EXPECT_EQ(mask.row(255)[128], 255);
}

PETIT_TEST(ThreeTierJoystickStepCurveAndBppDefaults) {
    using namespace petit::nav;
    CalibrationData calib{};
    EXPECT_NEAR(calib.deg_per_camera_px, 0.215, 1e-6);
    apply_bpp_metric_defaults(calib);
    EXPECT_NEAR(calib.v_walk, 4.825, 1e-6);
    EXPECT_NEAR(calib.v_sprint, 6.748, 1e-6);
    EXPECT_NEAR(calib.v_slow_walk, 1.333, 1e-6);
    EXPECT_NEAR(calib.move_startup_deadtime_s, 0.195, 1e-6);

    // 三档阶跃验证：死区 <=0.15、慢走平台 (0.15, 0.65]、满速平台 >0.65。
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.10, false), 0.0, 1e-9);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.15, false), 0.0, 1e-9);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.25, false), 1.333, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.45, false), 1.333, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.60, false), 1.333, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.75, false), 4.825, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 1.00, false), 4.825, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.75, true), 6.748, 1e-6);
    EXPECT_NEAR(effective_motion_speed_tiles_s(calib, 0.15, true), 0.0, 1e-9);
}

PETIT_TEST(PoseEstimatorStatefulDeadtimePivotAndCliffLock) {
    using namespace petit::nav;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);

    // 1. 新落指扣除 0.195s 起步死区；持续按住（is_fresh_start=false）零死区。
    PoseEstimator2D pe_fresh, pe_cont;
    pe_fresh.reset(10.0, 10.0, 0.0, 0.1, 3.0, true, true);
    pe_cont.reset(10.0, 10.0, 0.0, 0.1, 3.0, true, true);
    pe_fresh.predict_and_fuse(MotionCommand{1.0, true, false, 0.0, 1.0, 0.0, true, 0.0, false}, nullptr, calib);
    pe_cont.predict_and_fuse(MotionCommand{1.0, true, false, 0.0, 1.0, 0.0, false, 0.0, false}, nullptr, calib);
    EXPECT_NEAR(10.0 - pe_fresh.pose().y, 4.825 * (1.0 - 0.195), 1e-4);
    EXPECT_NEAR(10.0 - pe_cont.pose().y, 4.825 * 1.0, 1e-4);

    // 2. 90° 急转扣除 0.10s pivot 滞后；跨越 1 层悬崖扣除 0.50s 动作锁。
    PoseEstimator2D pe_piv, pe_cliff;
    pe_piv.reset(10.0, 10.0, 0.0, 0.1, 3.0, true, true);
    pe_cliff.reset(10.0, 10.0, 0.0, 0.1, 3.0, true, true);
    pe_piv.predict_and_fuse(MotionCommand{1.0, true, false, 0.0, 1.0, 0.0, false, 90.0, false}, nullptr, calib);
    pe_cliff.predict_and_fuse(MotionCommand{1.0, true, false, 0.0, 1.0, 0.0, false, 0.0, true}, nullptr, calib);
    EXPECT_NEAR(10.0 - pe_piv.pose().y, 4.825 * 0.90, 1e-4);
    EXPECT_NEAR(10.0 - pe_cliff.pose().y, 4.825 * 0.50, 1e-4);

    // 3. 1 层下崖（2->1）必须标记 requires_jump=true，避免无跳撞崖边安全空气墙。
    bool jump_down = false;
    bool jump_beach = false;
    EXPECT_NEAR(elevation_step_extra_cost(2u, 1u, &jump_down), 2.0, 1e-9);
    EXPECT_TRUE(jump_down);
    EXPECT_NEAR(elevation_step_extra_cost(1u, 0u, &jump_beach), 0.0, 1e-9);
    EXPECT_FALSE(jump_beach);
}

PETIT_TEST(RoutePlannerStringPullCollapsesFlatStaircaseSafely) {
    using namespace petit::nav;
    GridData gd{};
    gd.width = 12;
    gd.height = 12;
    gd.tile_size_px = 16.0;
    gd.cells.assign(12u * 12u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    gd.elevation.assign(12u * 12u, 2u);
    WeightedTraversableGrid wg(gd);
    const auto open_res = plan_path_astar(wg, {1, 1}, {9, 4}, true);
    EXPECT_TRUE(open_res.found);
    // 开阔平地应拉直为起点与终点 2 个路点，彻底消除锯齿。
    EXPECT_EQ(open_res.waypoints.size(), std::size_t{2});

    // 若直线路径穿过障碍墙，必须保留绕行路点绝不穿墙。
    wg.set_cell_kind(5, 2, GridCellKind::Building);
    wg.set_cell_kind(5, 3, GridCellKind::Building);
    const auto obs_res = plan_path_astar(wg, {1, 1}, {9, 4}, true);
    EXPECT_TRUE(obs_res.found);
    EXPECT_TRUE(obs_res.waypoints.size() >= std::size_t{3});
}

namespace {

void draw_run6_arrow(petit::Image& img, int cx, int cy) {
    // 朝北的亮橙实心三角形（满足 detect_all_map_player_arrows 与 find_global_orange_arrows 双重色域/面积要求）。
    for (int dy = -12; dy <= 10; ++dy) {
        const int half_w = ((dy + 12) * 11) / 22;
        for (int dx = -half_w; dx <= half_w; ++dx) {
            const int x = cx + dx;
            const int y = cy + dy;
            if (x >= 0 && y >= 0 && x < img.width() && y < img.height()) {
                img.set_bgr(x, y, 24, 128, 250);
            }
        }
    }
}

void draw_run6_name_badge(petit::Image& img, const petit::Rect& box) {
    // 米白文字笔划 + 深棕描边，模拟真实浮动名牌。
    img.fill_rect_bgr({box.x - 2, box.y - 2, box.w + 4, box.h + 4}, 40, 48, 56);
    for (int x = box.x + 2; x < box.right() - 2; x += 6) {
        img.fill_rect_bgr({x, box.y + 3, 3, std::max(4, box.h - 6)}, 235, 240, 245);
    }
}

petit::Image make_run6_textured_pano(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const double wave = 122.0 + 36.0 * std::sin(x * 0.041 + y * 0.031) +
                                24.0 * std::cos(x * 0.083 - y * 0.061);
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(wave - 12.0, 28.0, 200.0));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(wave + 18.0, 46.0, 224.0));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(wave - 8.0, 32.0, 198.0));
        }
    }
    return img;
}

class Run6Clock final : public petit::IClock {
public:
    double now_s() const override { return t_; }
    void sleep_s(double s) override {
        if (s > 0.0) t_ += s;
    }
    double t_ = 0.0;
};

class Run6Touch final : public petit::ITouchBackend {
public:
    bool click(int x, int y, int = 0, int = 1) override {
        if (!phone_open && !map_open && x <= 120 && y <= 100) {
            phone_open = true;
            return true;
        }
        if (phone_open && x <= 120 && y <= 100) {
            phone_open = false;
            return true;
        }
        if (phone_open && x >= 200 && x <= 460 && y >= 350 && y <= 600) {
            phone_open = false;
            map_open = true;
            return true;
        }
        if (map_open && x >= 1180 && y <= 90) {
            map_open = false;
            phone_open = true;
            return true;
        }
        if (map_open && x <= 100 && y >= 170 && y <= 240) {
            ++zoom_in_clicks;
            return true;
        }
        return true;
    }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    bool touch_down(int, int, int, int = 1) override { return true; }
    bool touch_move(int, int, int, int = 1) override { return true; }
    bool touch_up(int) override { return true; }

    bool phone_open = false;
    bool map_open = false;
    int zoom_in_clicks = 0;
};

class Run6Frames final : public petit::IFrameSource {
public:
    std::function<petit::Image(bool map_open, int zoom_in_clicks)> maker;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(maker(map_open ? *map_open : false,
                                                          zoom_in_clicks ? *zoom_in_clicks : 0));
    }
    bool* map_open = nullptr;
    int* zoom_in_clicks = nullptr;
};

class Run6Ocr final : public petit::IOcrProvider {
public:
    std::function<std::vector<petit::OcrHit>(const petit::Rect& roi)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn ? fn(roi) : std::vector<petit::OcrHit>{};
    }
};

} // namespace

PETIT_TEST(HudExclusionCoversBottomLeftTabYellowPill) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(72, 128, 52);
    // 在实测左下「友邻」亮黄橙按钮区 (x=75..239, y=476..504) 绘制橙黄块，必须在排除区内被屏蔽。
    frame.fill_rect_bgr({75, 476, 164, 28}, 45, 178, 248);
    // 在中央合法地图区放置真实橙箭头。
    draw_run6_arrow(frame, 640, 320);

    const auto arrows = petit::nav::detect_all_map_player_arrows(frame.view());
    EXPECT_EQ(arrows.size(), std::size_t{1});
    EXPECT_NEAR(arrows.front().centroid_px.x, 640.0, 8.0);
    EXPECT_NEAR(arrows.front().centroid_px.y, 320.0, 8.0);

    const auto mp = petit::nav::locate_map_player(frame.view(), {}, {}, true);
    EXPECT_TRUE(mp.primary.has_value());
    EXPECT_EQ(mp.all_detections.size(), std::size_t{1});
    EXPECT_NEAR(mp.primary->player_pos.x, 640.0, 12.0);
}

PETIT_TEST(ReprobePhoneProfileAndSinglePlayerFallback) {
    using namespace petit::nav;
    const petit::Image pano = make_run6_textured_pano(1280, 720);
    const petit::Image world(1280, 720, petit::PixelFormat::BGR24, 0);
    IslandMeta meta{};
    meta.island_id = "run6_reprobe";
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 22;
    meta.tile_size_px = 32.0;
    meta.pano_w = 1280;
    meta.pano_h = 720;
    meta.flat_max_zoom = true;
    meta.use_spherical_unwarp = false;

    auto run_case = [&](bool provide_phone_name, bool two_players, bool* out_id_ok, std::string* out_name) {
        petit::Image map_img = pano.clone();
        const petit::Rect plate1{608, 272, 64, 18};
        draw_run6_name_badge(map_img, plate1);
        draw_run6_arrow(map_img, 640, 320);
        const petit::Rect plate2{828, 272, 64, 18};
        if (two_players) {
            draw_run6_name_badge(map_img, plate2);
            draw_run6_arrow(map_img, 860, 320);
        }

        Run6Clock clk;
        Run6Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        Run6Frames frames;
        frames.map_open = &tb.map_open;
        frames.zoom_in_clicks = &tb.zoom_in_clicks;
        frames.maker = [&](bool is_map, int) { return is_map ? map_img.clone() : world.clone(); };
        Run6Ocr ocr;
        ocr.fn = [&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi.y >= 70 && roi.y <= 90 && roi.h <= 50) {
                if (provide_phone_name) {
                    return {{"RealName", {152, 88, 85, 24}, 0.999}};
                }
                return {};
            }
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open) {
                if (std::abs((roi.x + roi.w / 2) - 640) <= 60) {
                    return {{"RealName", plate1, 0.95}};
                }
                if (two_players && std::abs((roi.x + roi.w / 2) - 860) <= 60) {
                    return {{"OtherOne", plate2, 0.95}};
                }
            }
            return {};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        CalibrationData calib{};
        calib.self_player_name = "WrongOcr";
        calib.arrow_foot_offset_px = 0.0;
        bool opened = false;
        const auto hit = reprobe_player_on_map(
            ctx, meta, {20.0, 11.0, 0.0}, calib, true, 0.0, &opened, pano.view(), out_name);
        EXPECT_TRUE(opened);
        if (hit.has_value() && out_id_ok != nullptr) *out_id_ok = hit->identity_confirmed;
        return hit;
    };

    // 1. 手机顶栏读到高置信真名时：自动覆盖历史错字并确认 identity_confirmed=true。
    {
        bool id_ok = false;
        std::string confirmed;
        const auto hit = run_case(true, false, &id_ok, &confirmed);
        EXPECT_TRUE(hit.has_value());
        EXPECT_TRUE(id_ok);
        EXPECT_EQ(confirmed, std::string("RealName"));
    }
    // 2. 手机顶栏无命中但画面确为单人唯一候选：安全退避定位，强制 identity_confirmed=false。
    {
        bool id_ok = true;
        std::string confirmed;
        const auto hit = run_case(false, false, &id_ok, &confirmed);
        EXPECT_TRUE(hit.has_value());
        EXPECT_FALSE(id_ok);
        EXPECT_TRUE(confirmed.empty());
    }
    // 3. 画面存在两名玩家且均不匹配 WrongOcr：严守多玩家防误锁，必须拒识返回 nullopt。
    {
        bool id_ok = true;
        std::string confirmed;
        const auto hit = run_case(false, true, &id_ok, &confirmed);
        EXPECT_FALSE(hit.has_value());
    }
}

PETIT_TEST(TryAttachWideFirstReprobesOnceForFlatMaxZoom) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_run6_wide_first";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_run6_wf";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    const petit::Image pano = make_run6_textured_pano(1280, 720);
    petit::Image map_img = pano.clone();
    draw_run6_arrow(map_img, 640, 320);
    const petit::Image world(1280, 720, petit::PixelFormat::BGR24, 0);

    GridData grid{};
    grid.width = 40;
    grid.height = 22;
    grid.tile_size_px = 32.0;
    grid.cells.assign(40u * 22u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 22;
    meta.tile_size_px = 32.0;
    meta.pano_w = 1280;
    meta.pano_h = 720;
    meta.flat_max_zoom = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.self_player_name = "WrongOcr";
    calib.arrow_foot_offset_px = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());
    EXPECT_TRUE(save_png_file(idir / "pano_rect.png", pano.view()).ok());

    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    Run6Frames frames;
    frames.map_open = &tb.map_open;
    frames.zoom_in_clicks = &tb.zoom_in_clicks;
    frames.maker = [&](bool is_map, int) { return is_map ? map_img.clone() : world.clone(); };
    Run6Ocr ocr;
    ocr.fn = [&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (tb.phone_open && roi.y >= 70 && roi.y <= 90 && roi.h <= 50) {
            return {{"TrueName", {152, 88, 85, 24}, 0.995}};
        }
        if (tb.phone_open && roi == mapper.roi("phone_apps")) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        return {};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = true;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));
    // 仅开图 1 次（宽视野定位后再点 8 次 '+'），不先盲拉最大放大且成功锚定、自动修复错名。
    EXPECT_EQ(session.map_open_count(), 1);
    EXPECT_TRUE(session.has_map_anchor());
    EXPECT_EQ(session.calibration().self_player_name, std::string("TrueName"));
    const auto reloaded = load_calibration(idir / "calibration.json");
    EXPECT_TRUE(reloaded.ok());
    EXPECT_EQ(reloaded.value.self_player_name, std::string("TrueName"));
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(WinterSnowFalseOceanGuardPreservesRealCoast) {
    // 1. 内陆冬季蓝白雪地帧（B=243,G=179,R=129）：零触摸入口必须识别并拒绝假海早停。
    petit::Image snow_img(640, 360, petit::PixelFormat::BGR24, 0);
    snow_img.fill_bgr(243, 179, 129);
    // 叠加顶部更亮雪空模拟真实冬夜。
    snow_img.fill_rect_bgr({0, 0, 640, 120}, 250, 200, 150);

    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(640, 360);
    Run6Frames frames;
    frames.maker = [&](bool, int) { return snow_img.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::NavSessionOptions opt{};
    opt.use_cached_map = false;
    const auto snow_res = petit::nav::navigate_to_coast_unified(ctx, opt, 5.0, false);
    EXPECT_FALSE(snow_res.arrived);

    // 2. 真实雪崖海岸（下屏雪地 + 上屏显著青绿深海 teal）：必须正常判定到达海边。
    petit::Image cliff_coast(640, 360, petit::PixelFormat::BGR24, 0);
    cliff_coast.fill_bgr(243, 179, 129);
    cliff_coast.fill_rect_bgr({0, 0, 640, 190}, 150, 145, 22);
    frames.maker = [&](bool, int) { return cliff_coast.clone(); };
    const auto coast_res = petit::nav::navigate_to_coast_unified(ctx, opt, 5.0, false);
    EXPECT_TRUE(coast_res.ok);
    EXPECT_TRUE(coast_res.arrived);
}

PETIT_TEST(VoYawIgnoredWhenStraightAndClampedWhenTurning) {
    using namespace petit::nav;
    CalibrationData calib{};
    sanitize_calibration(calib);
    PoseEstimator2D pe;

    // 1. 纯直行（camera_dx_px == 0）即使 2D RANSAC 给出极端假旋转，也不得篡改相机偏航。
    pe.reset(10.0, 10.0, 155.0, 0.2, 3.0, /*yaw_known=*/true);
    VoObservation fake_rot{};
    fake_rot.valid = true;
    fake_rot.inliers = 6;
    fake_rot.w_vo = 0.85;
    fake_rot.d_yaw_deg = 150.0;
    for (int i = 0; i < 4; ++i) {
        MotionCommand cmd{0.3, true, false, 0.0, 1.0, 0.0};
        pe.predict_and_fuse(cmd, &fake_rot, calib);
    }
    EXPECT_NEAR(pe.pose().yaw_deg, 155.0, 1e-6);

    // 2. 有实际转镜命令（+20°）时，同向极端 vo_dyaw 的单拍修正幅值严格钳位 <= 0.25 * |eff_dyaw| (= 5°)。
    pe.reset(10.0, 10.0, 100.0, 0.2, 3.0, /*yaw_known=*/true);
    VoObservation over_rot{};
    over_rot.valid = true;
    over_rot.inliers = 6;
    over_rot.w_vo = 0.85;
    over_rot.d_yaw_deg = -140.0; // vo_dyaw = +140°
    MotionCommand turn_cmd{0.2, true, false, 0.0, 1.0, 20.0 / calib.deg_per_camera_px};
    pe.predict_and_fuse(turn_cmd, &over_rot, calib);
    EXPECT_NEAR(pe.pose().yaw_deg, 125.0, 1e-6);
}

PETIT_TEST(ApplyMapAnchorUnlocksStaleYawOnLargePositionResidual) {
    using namespace petit::nav;
    CalibrationData calib{};
    sanitize_calibration(calib);
    PoseEstimator2D pe;
    // 若 walk 后发生原地转镜使 can_infer == false，且位置残差 > max(5.0, 0.35 * cmd_net)，必须解锁 yaw_known=false。
    pe.reset(122.0, 81.0, 155.0, 0.15, 3.0, /*yaw_known=*/true);
    for (int i = 0; i < 12; ++i) {
        MotionCommand walk{0.5, true, false, 0.0, 1.0, 0.0};
        pe.predict_and_fuse(walk, nullptr, calib);
    }
    MotionCommand big_post_turn{};
    big_post_turn.camera_dx_px = 110.0 / calib.deg_per_camera_px;
    pe.predict_and_fuse(big_post_turn, nullptr, calib);
    pe.apply_map_anchor(158.0, 88.0, 101.0, 0.15, 3.0, /*yaw_known=*/true);
    EXPECT_FALSE(pe.last_yaw_locked());
    EXPECT_FALSE(pe.pose().yaw_known);
    EXPECT_NEAR(pe.pose().yaw_deg, 101.0, 1e-6);
}

PETIT_TEST(PoseEstimatorInfersCameraYawOn25DegMismatchWhenLongWalk) {
    using namespace petit::nav;
    CalibrationData calib{};
    sanitize_calibration(calib);
    PoseEstimator2D pe;
    // 复现 Run 10 #2：锚点 (144.07, 90.80) 前探 0.65s 后实际抵达 (140.96, 88.13)（真实位移 4.10 格，方位 -49.38°），
    // 身体箭头 -24.06° 与真实位移角差 25.3°（小于旧阈值 35°），长步（>=2.0 格）下必须反推纠正至 -49.38°。
    pe.reset(144.07, 90.80, -161.49, 0.15, 3.0, /*yaw_known=*/true);
    MotionCommand probe{0.65, true, false, 0.0, 1.0, 0.0, true, 0.0, false};
    pe.predict_and_fuse(probe, nullptr, calib);
    pe.apply_map_anchor(140.96, 88.13, -24.06, 0.15, 3.0, /*yaw_known=*/true);
    EXPECT_TRUE(pe.last_yaw_inferred());
    EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, -49.38)) < 1.5);
}

PETIT_TEST(StepAlongPathAdvancesPastOvershotWaypointWithoutUTurn) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r14_wp_overshoot";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r14_wp";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 40;
    grid.height = 30;
    grid.tile_size_px = 16.0;
    grid.cells.assign(40u * 30u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    // 布置一道独立障碍墙，用于验证直线跳点时不会穿墙抄近路。
    grid.cells[static_cast<std::size_t>(18 * 40 + 20)] = static_cast<std::uint8_t>(GridCellKind::Building);

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 30;
    meta.tile_size_px = 16.0;
    meta.pano_w = 640;
    meta.pano_h = 480;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.v_walk = 4.5;
    calib.v_sprint = 6.3;
    calib.v_slow_walk = 1.3;
    calib.move_startup_deadtime_s = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    const petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 0);
    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    Run6Frames frames;
    frames.maker = [&](bool, int) { return blank.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));

    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur_frame;

    // 1. 平地航点越界 0.6 格（面向南 180°，已越过 (10,10) 朝向 (10,16)）：必须直行推进至目标，绝不做 180° 回头转镜。
    session.pose_estimator_mut().reset(10.5, 11.1, 180.0, 0.15, 3.0, true);
    const std::vector<TileCoord> flat_path = {TileCoord{10, 8}, TileCoord{10, 10}, TileCoord{10, 16}};
    EXPECT_FALSE(session.step_along_path(ctx, joy, blank, cur_frame, flat_path, 1, "to_coast", false));
    EXPECT_TRUE(std::abs(angle_diff_deg(session.pose().yaw_deg, 180.0)) < 15.0);
    EXPECT_TRUE(session.pose().y > 11.5);

    // 2. 钝角越过拐点但穿向 next_wp 被 Building 阻挡时，不得穿墙抄近路跳过拐点 (20,17)。
    session.pose_estimator_mut().reset(20.5, 16.2, 0.0, 0.15, 3.0, true);
    const std::vector<TileCoord> wall_path = {TileCoord{17, 17}, TileCoord{20, 17}, TileCoord{20, 20}};
    EXPECT_FALSE(session.step_along_path(ctx, joy, blank, cur_frame, wall_path, 1, "to_coast", false));
    // 仍应朝向 (20,17) 南侧靠近而非直接越过 (20,18) 建筑。
    EXPECT_TRUE(session.pose().y < 18.0);
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(MaybeReprobeKeepsYawUnknownWhenBlockedOnFlatMap) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r14_reprobe_yaw_leak";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r14_leak";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    const petit::Image pano = make_run6_textured_pano(1280, 720);
    petit::Image map_img = pano.clone();
    draw_run6_arrow(map_img, 640, 320);
    const petit::Image world(1280, 720, petit::PixelFormat::BGR24, 0);

    GridData grid{};
    grid.width = 40;
    grid.height = 22;
    grid.tile_size_px = 32.0;
    grid.cells.assign(40u * 22u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 22;
    meta.tile_size_px = 32.0;
    meta.pano_w = 1280;
    meta.pano_h = 720;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.self_player_name = "TrueName";
    calib.arrow_foot_offset_px = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());
    EXPECT_TRUE(save_png_file(idir / "pano_rect.png", pano.view()).ok());

    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    Run6Frames frames;
    frames.map_open = &tb.map_open;
    frames.zoom_in_clicks = &tb.zoom_in_clicks;
    frames.maker = [&](bool is_map, int) { return is_map ? map_img.clone() : world.clone(); };
    Run6Ocr ocr;
    ocr.fn = [&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (tb.phone_open && roi.y >= 70 && roi.y <= 90 && roi.h <= 50) {
            return {{"TrueName", {152, 88, 85, 24}, 0.995}};
        }
        if (tb.phone_open && roi == mapper.roi("phone_apps")) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        return {};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = true;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));
    // 初始锚点在 flat_max_zoom / bpp_used 下不得信任身体箭头。
    EXPECT_FALSE(session.pose().yaw_known);
    // 模拟被树挡住导致位移为 0 后重锚：inferred == false 时必须维持 yaw_known == false。
    EXPECT_TRUE(session.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true));
    EXPECT_FALSE(session.pose().yaw_known);
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(SnowNameplateAndWhiteArrowIsolatedFromBrightBackground) {
    using namespace petit::nav;
    // 在纯亮冬季雪地背景上绘制带深棕描边的铭牌文字块与 1px 描边白色离屏 ▼ 箭标，
    // 验证棕色描边通道与描边隔离白三角通道均可检出，且螺旋扫图前两步不立即折返。
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(232, 238, 230);

    // 模拟 4 字符深棕描边白芯铭牌（x=560..622, y=420..438，2px 字距匹配真实游戏排版）。
    for (int i = 0; i < 4; ++i) {
        const int x0 = 560 + i * 16;
        img.fill_rect_bgr({x0, 420, 14, 18}, 60, 88, 122);
        img.fill_rect_bgr({x0 + 2, 422, 10, 14}, 235, 240, 242);
        img.fill_rect_bgr({x0 + 6, 425, 2, 8}, 60, 88, 122);
    }
    // 铭牌正下方绘制完全封闭的 1px 深棕描边白色 ▼ 三角（9×7 尺寸匹配真实雪地离屏箭标，仅靠描边隔离）。
    img.fill_rect_bgr({584, 446, 15, 2}, 60, 88, 122);
    for (int row = 0; row < 6; ++row) {
        const int half = 5 - row;
        img.fill_rect_bgr({591 - half - 2, 448 + row, 2 * half + 5, 1}, 60, 88, 122);
        if (half >= 1) {
            img.fill_rect_bgr({591 - half, 448 + row, 2 * half + 1, 1}, 238, 242, 245);
        }
    }
    img.fill_rect_bgr({589, 454, 5, 2}, 60, 88, 122);

    const auto res = locate_map_player(img.view(), {}, {}, false, true, {});
    EXPECT_EQ(res.state, MapPlayerLocateState::OffScreen);
    EXPECT_TRUE(res.primary.has_value());
    EXPECT_TRUE(res.primary->white_arrow.has_value());
    EXPECT_NEAR(res.primary->player_pos.x, 591.0, 6.0);
    EXPECT_TRUE(res.primary->player_pos.y > 445.0 && res.primary->player_pos.y < 458.0);

    // 验证螺旋扫图前两步不发生 south -> north 原地折返。
    MapPlayerLocateFrameResult nf{};
    nf.frame_width = 1280;
    nf.frame_height = 720;
    nf.state = MapPlayerLocateState::NotFound;
    const auto p0 = plan_pan_direction(nf, {}, "", 0);
    const auto p1 = plan_pan_direction(nf, {}, p0.direction, 1);
    EXPECT_EQ(p0.direction, std::string("south"));
    EXPECT_TRUE(p1.direction != "north" && !p1.direction.empty());
}

PETIT_TEST(IsolatedBridgeWaypointSkippedWhileWaterBridgeProtected) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r14c_bridge_skip";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r14c_br";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 40;
    grid.height = 30;
    grid.tile_size_px = 16.0;
    grid.cells.assign(40u * 30u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    // 1. 旱地孤立 Bridge 格 (10,10)：无水体相邻，越过后必须跳过避免 180° 回头。
    grid.cells[static_cast<std::size_t>(10 * 40 + 10)] = static_cast<std::uint8_t>(GridCellKind::Bridge);
    // 2. 真实河上窄桥 (20,10)：东西两侧为 WaterDeep，必须保护不被越界跳过。
    grid.cells[static_cast<std::size_t>(10 * 40 + 20)] = static_cast<std::uint8_t>(GridCellKind::Bridge);
    grid.cells[static_cast<std::size_t>(10 * 40 + 19)] = static_cast<std::uint8_t>(GridCellKind::WaterDeep);
    grid.cells[static_cast<std::size_t>(10 * 40 + 21)] = static_cast<std::uint8_t>(GridCellKind::WaterDeep);

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 30;
    meta.tile_size_px = 16.0;
    meta.pano_w = 640;
    meta.pano_h = 480;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.v_walk = 4.5;
    calib.v_sprint = 6.3;
    calib.v_slow_walk = 1.3;
    calib.move_startup_deadtime_s = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    const petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 0);
    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    Run6Frames frames;
    frames.maker = [&](bool, int) { return blank.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));

    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur_frame;

    // 旱地孤立 Bridge 越界 0.6 格后应继续向南推进（不掉头回 (10,10)）。
    session.pose_estimator_mut().reset(10.5, 11.1, 180.0, 0.15, 3.0, true);
    const std::vector<TileCoord> isolated_path = {TileCoord{10, 8}, TileCoord{10, 10}, TileCoord{10, 16}};
    EXPECT_FALSE(session.step_along_path(ctx, joy, blank, cur_frame, isolated_path, 1, "to_coast", false));
    EXPECT_TRUE(std::abs(angle_diff_deg(session.pose().yaw_deg, 180.0)) < 15.0);
    EXPECT_TRUE(session.pose().y > 11.5);

    // 真实河上窄桥越界 0.6 格后应保留桥面航点并回正至 (20,10) 中心避免斜擦落水。
    session.pose_estimator_mut().reset(20.5, 11.1, 180.0, 0.15, 3.0, true);
    const std::vector<TileCoord> real_bridge_path = {TileCoord{20, 8}, TileCoord{20, 10}, TileCoord{20, 16}};
    EXPECT_FALSE(session.step_along_path(ctx, joy, blank, cur_frame, real_bridge_path, 1, "to_coast", false));
    EXPECT_TRUE(session.pose().y < 11.0);
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(VoStaticTickVetoedWhenGroundAnnulusMoves) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r14e_vo_ground_mad";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r14e_vo";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 40;
    grid.height = 30;
    grid.tile_size_px = 16.0;
    grid.cells.assign(40u * 30u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 40;
    meta.grid_h = 30;
    meta.tile_size_px = 16.0;
    meta.pano_w = 640;
    meta.pano_h = 480;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.v_walk = 4.5;
    calib.move_startup_deadtime_s = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    const petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 0);
    Run6Frames frames;
    frames.maker = [&](bool, int) { return blank.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));
    session.pose_estimator_mut().reset(20.0, 20.0, 0.0, 0.15, 3.0, true);

    // 构造左侧固定高对比度任务栏纹理（落在默认 hud_margin_x=0.12 内）+ 显著变化的中部地面环带。
    petit::Image f0(1280, 720, petit::PixelFormat::BGR24, 0);
    petit::Image f1(1280, 720, petit::PixelFormat::BGR24, 0);
    f0.fill_bgr(170, 185, 195);
    f1.fill_bgr(120, 138, 150);
    for (int y = 160; y < 340; y += 20) {
        f0.fill_rect_bgr({160, y, 120, 8}, 240, 240, 240);
        f1.fill_rect_bgr({160, y, 120, 8}, 240, 240, 240);
        f0.fill_rect_bgr({160, y + 8, 120, 6}, 30, 30, 30);
        f1.fill_rect_bgr({160, y + 8, 120, 6}, 30, 30, 30);
    }

    const MotionCommand mcmd{0.45, true, false, 0.0, 1.0, 0.0, false, 0.0, false};
    const auto p_after = session.record_motion(f0, f1, mcmd);
    EXPECT_TRUE(p_after.y < 19.0);
    EXPECT_FALSE(session.is_stalled());
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(StepAlongPathElevDropCrossesEdgeAndBlacklistsStuckJump) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r14f_elev_jump";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r14f_elev";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 24;
    grid.height = 24;
    grid.tile_size_px = 16.0;
    grid.cells.assign(24u * 24u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    grid.elevation.assign(24u * 24u, 1u);
    for (int y = 0; y <= 10; ++y) {
        for (int x = 0; x < 24; ++x) {
            grid.elevation[static_cast<std::size_t>(y) * 24u + static_cast<std::size_t>(x)] = 2u;
        }
    }
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 24;
    meta.grid_h = 24;
    meta.tile_size_px = 16.0;
    meta.pano_w = 384;
    meta.pano_h = 384;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    calib.v_walk = 4.57;
    calib.move_startup_deadtime_s = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_grid_elevation_bin(idir / "elevation.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    struct CountingTouch final : public petit::ITouchBackend {
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        bool touch_down(int contact, int x, int y, int = 1) override {
            if (contact >= 2 && x >= 900 && y >= 350 && y <= 480) ++jump_taps;
            return true;
        }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        int jump_taps = 0;
    };

    // 1. 正常跨 2->1 下崖边（画面亮起真实跳跃图标）：不得因 dt<0.50s 被动作锁减至 0.0 冻结在 y=10.7，且 2 步内至多按 1 次跳。
    Run6Clock clk1;
    CountingTouch tb1;
    petit::TouchGuard guard1(tb1, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::Image cliff_jump_frame(1280, 720, petit::PixelFormat::BGR24, 0);
    petit::JumpPromptDetector::draw_test_icon(cliff_jump_frame, mapper);
    Run6Frames frames1;
    frames1.maker = [&](bool, int) { return cliff_jump_frame.clone(); };
    petit::TaskContext ctx1{};
    ctx1.frames = &frames1;
    ctx1.touch = &guard1;
    ctx1.clock = &clk1;
    ctx1.mapper = &mapper;

    NavSession s1;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(s1.try_attach(ctx1, "coast", opt));
    s1.pose_estimator_mut().reset(10.5, 10.7, 180.0, 0.15, 3.0, true);
    petit::VirtualJoystick joy1(guard1, mapper, clk1);
    petit::Image cur1;
    const std::vector<TileCoord> drop_path = {TileCoord{10, 10}, TileCoord{10, 11}, TileCoord{10, 15}};
    EXPECT_FALSE(s1.step_along_path(ctx1, joy1, cliff_jump_frame, cur1, drop_path, 2, "to_coast", false));
    EXPECT_TRUE(s1.pose().y > 11.1);
    EXPECT_EQ(tb1.jump_taps, 1);

    // 2. 真实顶墙下崖：非周期高纹理静止帧触发两次 stall 后不得被 else 清零计数，必须封边并返回 false。
    petit::Image textured(1280, 720, petit::PixelFormat::BGR24, 0);
    textured.fill_bgr(130, 135, 128);
    std::uint32_t rng = 0x9E3779B9u;
    for (int y = 160; y < 560; y += 20) {
        for (int x = 300; x < 980; x += 20) {
            rng = rng * 1664525u + 1013904223u;
            const auto b = static_cast<std::uint8_t>(40u + ((rng >> 24) % 190u));
            const auto g = static_cast<std::uint8_t>(40u + (((rng >> 16) & 0xFFu) % 190u));
            const auto r = static_cast<std::uint8_t>(40u + (((rng >> 8) & 0xFFu) % 190u));
            textured.fill_rect_bgr({x, y, 16, 16}, b, g, r);
        }
    }
    Run6Clock clk2;
    CountingTouch tb2;
    petit::TouchGuard guard2(tb2, petit::capability_for_backend(petit::BackendMode::Shizuku));
    Run6Frames frames2;
    frames2.maker = [&](bool, int) { return textured.clone(); };
    petit::TaskContext ctx2{};
    ctx2.frames = &frames2;
    ctx2.touch = &guard2;
    ctx2.clock = &clk2;
    ctx2.mapper = &mapper;

    NavSession s2;
    EXPECT_TRUE(s2.try_attach(ctx2, "coast", opt));
    s2.pose_estimator_mut().reset(10.5, 10.7, 180.0, 0.15, 3.0, true);
    petit::VirtualJoystick joy2(guard2, mapper, clk2);
    petit::Image cur2;
    EXPECT_FALSE(s2.step_along_path(ctx2, joy2, textured, cur2, drop_path, 16, "to_coast", false));
    EXPECT_TRUE(s2.grid().is_edge_blacklisted(GridEdge{10, 10, 10, 11}));
    EXPECT_TRUE(tb2.jump_taps < 10);
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(ClosedLoopLocatorRecoversOvershootAndZoomsOnSouthOffscreenHide) {
    using namespace petit::nav;
    const auto make_bg = []() {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        img.fill_bgr(170, 185, 195);
        return img;
    };
    auto draw_name_box = [](petit::Image& img, int bx, int by) {
        img.fill_rect_bgr({bx, by, 72, 22}, 245, 240, 232);
        img.fill_rect_bgr({bx + 4, by + 4, 10, 14}, 55, 65, 78);
        img.fill_rect_bgr({bx + 22, by + 4, 10, 14}, 55, 65, 78);
        img.fill_rect_bgr({bx + 40, by + 4, 10, 14}, 55, 65, 78);
        img.fill_rect_bgr({bx + 56, by + 4, 10, 14}, 55, 65, 78);
    };
    auto draw_offscreen_south = [&](petit::Image& img, int cx, int tip_y) {
        draw_name_box(img, cx - 36, tip_y - 34);
        for (int dy = 0; dy <= 10; ++dy) {
            const int half_w = ((10 - dy) * 8) / 10;
            for (int dx = -half_w; dx <= half_w; ++dx) {
                const int px = cx + dx;
                const int py = tip_y - 10 + dy;
                if (std::abs(dx) == half_w || dy == 0 || dy == 10) {
                    img.set_bgr(px, py, 28, 35, 45);
                } else {
                    img.set_bgr(px, py, 248, 250, 252);
                }
            }
        }
    };

    struct PanRecTouch final : public petit::ITouchBackend {
        bool click(int x, int y, int = 0, int = 1) override {
            if (x <= 100 && y >= 170 && y <= 240) ++zoom_in_clicks;
            return true;
        }
        bool swipe(int x0, int y0, int x1, int y1, int, int = 0, int = 1) override {
            const int dx = x1 - x0;
            const int dy = y1 - y0;
            if (std::abs(dx) >= std::abs(dy)) {
                pans.push_back(dx < 0 ? "east" : "west");
            } else {
                pans.push_back(dy < 0 ? "south" : "north");
            }
            return true;
        }
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        std::vector<std::string> pans;
        int zoom_in_clicks = 0;
    };

    // 1. 滑出视野闪失回拉：第 0 帧偏右触发 east，第 1 帧突然 NotFound，下一步必须回拉 west 而非重置回 south。
    petit::Image f_right = make_bg();
    draw_run6_arrow(f_right, 1120, 260);
    petit::Image f_empty = make_bg();
    int call_a = 0;
    Run6Frames fr_a;
    fr_a.maker = [&](bool, int) {
        const int idx = call_a++;
        return (idx == 0) ? f_right.clone() : f_empty.clone();
    };
    Run6Clock clk_a;
    PanRecTouch tb_a;
    petit::TouchGuard g_a(tb_a, petit::capability_for_backend(petit::BackendMode::Accessibility));
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx_a{};
    ctx_a.frames = &fr_a;
    ctx_a.touch = &g_a;
    ctx_a.clock = &clk_a;
    ctx_a.mapper = &mapper;
    (void)locate_player_on_map_closed_loop(
        ctx_a, "", 2, /*ensure_map_open=*/false, /*close_on_finish=*/false,
        /*enable_ocr=*/false, 0.0, /*zoom_max_after_found=*/false, "Home");
    EXPECT_TRUE(tb_a.pans.size() >= std::size_t{2});
    EXPECT_EQ(tb_a.pans[0], std::string("east"));
    EXPECT_EQ(tb_a.pans[1], std::string("west"));

    // 2. 宽视野南岸箭头沉入底部友邻栏后变为 NotFound：必须直接点击 '+' 切 max_zoom 而不继续盲扫。
    petit::Image f_south = make_bg();
    draw_offscreen_south(f_south, 640, 500);
    int call_b = 0;
    Run6Frames fr_b;
    fr_b.maker = [&](bool, int) {
        const int idx = call_b++;
        if (idx == 0) return f_south.clone();
        if (idx == 1 || idx == 2) return f_empty.clone();
        petit::Image f_in = make_bg();
        draw_run6_arrow(f_in, 640, 280);
        return f_in;
    };
    Run6Clock clk_b;
    PanRecTouch tb_b;
    petit::TouchGuard g_b(tb_b, petit::capability_for_backend(petit::BackendMode::Accessibility));
    petit::TaskContext ctx_b{};
    ctx_b.frames = &fr_b;
    ctx_b.touch = &g_b;
    ctx_b.clock = &clk_b;
    ctx_b.mapper = &mapper;
    const auto sum_b = locate_player_on_map_closed_loop(
        ctx_b, "", 6, /*ensure_map_open=*/false, /*close_on_finish=*/false,
        /*enable_ocr=*/false, 0.0, /*zoom_max_after_found=*/true, "Home");
    EXPECT_TRUE(tb_b.zoom_in_clicks >= 8);
    EXPECT_TRUE(sum_b.succeeded);
}

PETIT_TEST(WallSlideDoesNotInferWrongCameraYawAndMassiveDriftUnlocks) {
    using namespace petit::nav;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);

    // 1. 回放 Run 15 #1 擦墙微移：预期直走 ~3.0 格却仅西偏 0.59 格（ratio=0.19 < 0.55），
    //    绝不允许把墙面切线方位 -94.96° 当真相机航向覆写正确朝北 -5.42°！
    PoseEstimator2D pe;
    pe.reset(93.63, 27.76, -5.42, 0.15, 6.0, /*yaw_known=*/true, /*has_anchor=*/true);
    pe.predict_and_fuse(MotionCommand{0.85, true, false, 0.0, 1.0, 0.0, true, 0.0, false}, nullptr, calib);
    pe.apply_map_anchor(93.05, 27.81, -5.42, 0.15, 35.0, /*yaw_known=*/false);
    EXPECT_FALSE(pe.last_yaw_inferred());
    EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, -5.42)) < 1.0);

    // 2. 重度残差解锁：即便此前标记过卡滞，若锚点残差 > max(5.0, 0.50*cmd_net)，仍必须解锁触发前探重标。
    pe.mark_stalled();
    pe.predict_and_fuse(MotionCommand{0.85, true, false, 0.0, 1.0, 0.0, true, 0.0, false}, nullptr, calib);
    pe.apply_map_anchor(107.46, 26.91, 33.14, 0.15, 35.0, /*yaw_known=*/false);
    EXPECT_FALSE(pe.pose().yaw_known);
    EXPECT_FALSE(pe.last_yaw_locked());
}

PETIT_TEST(HazardBufferProtectsBuildingAndTrunkAndWpSkipRespectsElevAndSoftCost) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    GridData gd{};
    gd.width = 20;
    gd.height = 16;
    gd.tile_size_px = 16.0;
    gd.cells.assign(20u * 16u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    gd.set(10, 6, GridCellKind::Building);
    gd.set(10, 10, GridCellKind::Trunk);
    gd.elevation.assign(20u * 16u, 1u);
    for (int y = 0; y <= 7; ++y) {
        for (int x = 0; x < 20; ++x) {
            gd.elevation[static_cast<std::size_t>(y) * 20u + static_cast<std::size_t>(x)] = 2u;
        }
    }
    apply_hazard_soft_buffer(gd, 2.2, 4.5);
    WeightedTraversableGrid wg(gd);
    // 紧邻 Building 与 Trunk 的 Walkable 格必须具备 >= 2.2 的安全软缓冲代价。
    EXPECT_TRUE(wg.cell_cost(9, 6) >= 2.2 - 1e-5);
    EXPECT_TRUE(wg.cell_cost(11, 10) >= 2.2 - 1e-5);
    // A* 绕过 Building 时不应贴墙走 (9, 6) 而应外扩 >= 1 格缓冲。
    const auto plan = plan_path_astar(wg, {6, 6}, {14, 6}, true);
    EXPECT_TRUE(plan.found);
    for (const auto& wp : plan.waypoints) {
        EXPECT_FALSE(wp.gx == 9 && wp.gy == 6);
        EXPECT_FALSE(wp.gx == 11 && wp.gy == 6);
    }

    // 验证 step_along_path 不会跳过不同高程或高软代价缓冲路点。
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r15_wpskip_guard";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r15_wp";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 20;
    meta.grid_h = 16;
    meta.tile_size_px = 16.0;
    meta.pano_w = 320;
    meta.pano_h = 256;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    meta.use_spherical_unwarp = false;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    calib.move_startup_deadtime_s = 0.0;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(save_grid_elevation_bin(idir / "elevation.bin", gd, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    Run6Clock clk;
    struct JumpCheckTouch final : public petit::ITouchBackend {
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        bool touch_down(int contact, int x, int y, int = 1) override {
            if (contact >= 2 && x >= 900 && y >= 350 && y <= 480) ++jump_taps;
            return true;
        }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        int jump_taps = 0;
    };
    JumpCheckTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::Image uphill_jump_frame(1280, 720, petit::PixelFormat::BGR24, 0);
    petit::JumpPromptDetector::draw_test_icon(uphill_jump_frame, mapper);
    Run6Frames frames;
    frames.maker = [&](bool, int) { return uphill_jump_frame.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));
    // 起点在 (10.5, 8.2)（elev=1），前方 (10, 7) 为 elev=2 上崖路点且画面亮起跳跃图标；不得跳过 (10, 7) 直切 (10, 5)。
    session.pose_estimator_mut().reset(10.5, 8.2, 0.0, 0.15, 3.0, true);
    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur;
    const std::vector<TileCoord> uphill = {TileCoord{10, 8}, TileCoord{10, 7}, TileCoord{10, 5}};
    EXPECT_FALSE(session.step_along_path(ctx, joy, uphill_jump_frame, cur, uphill, 1, "to_coast", true));
    EXPECT_EQ(tb.jump_taps, 1);
    EXPECT_TRUE(session.pose().y > 6.7);
    joy.release_all();
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(StraightCliff45DegSlideBlockedAndOpenWalkInfersYaw) {
    using namespace petit::nav;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);

    // 1. 回放 r7 实抓 cmd 150：平直悬崖 45° 斜撞遵守 v_slide = v_free * sin(45°) ≈ 0.707，
    //    方位角误差达 45°；progress_ratio 门限 0.78 必须拒绝用切线方位覆写相机航向。
    PoseEstimator2D pe;
    pe.reset(102.0, 28.34, 0.0, 0.15, 6.0, /*yaw_known=*/true, /*has_anchor=*/true);
    // 相对镜头向右 45° 推杆 0.65s（cmd_net ≈ 2.2 格）；墙面强制纯东滑出 1.55 格（ratio ≈ 0.705）。
    pe.predict_and_fuse(MotionCommand{0.65, true, false, 45.0, 1.0, 0.0, true, 0.0, false}, nullptr, calib);
    const double cmd_dx = pe.pose().x - 102.0;
    const double cmd_dy = pe.pose().y - 28.34;
    const double cmd_net = std::hypot(cmd_dx, cmd_dy);
    pe.apply_map_anchor(102.0 + 0.707 * cmd_net, 28.34, 0.0, 0.15, 35.0, /*yaw_known=*/false);
    EXPECT_FALSE(pe.last_yaw_inferred());
    EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, 0.0)) < 1.0);

    // 2. 开阔地正常直行（ratio ≈ 0.92 >= 0.78）仍须精确反推出真实相机航向。
    pe.reset(100.0, 50.0, 0.0, 0.15, 35.0, /*yaw_known=*/false, /*has_anchor=*/true);
    pe.predict_and_fuse(MotionCommand{0.85, true, false, 0.0, 1.0, 0.0, true, 0.0, false}, nullptr, calib);
    const double open_net = std::hypot(pe.pose().x - 100.0, pe.pose().y - 50.0);
    pe.apply_map_anchor(100.0 + 0.92 * open_net, 50.0, 90.0, 0.15, 35.0, /*yaw_known=*/false);
    EXPECT_TRUE(pe.last_yaw_inferred());
    EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, 90.0)) < 1.0);
}

PETIT_TEST(SnowParticlesDoNotVetoVoStaticTick) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    // 构造带非周期高纹理背景的冻结帧 + 仅 8% 面积的亮白雪花噪点（均值 MAD > 5，但中位像素差 == 0）：
    // 必须识别为 vo_static_tick 冻结位姿积分，杜绝 Run 17a 飘雪顶墙盲推 8.4 格假到达！
    petit::Image f0(640, 360, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 360; ++y) {
        std::uint8_t* row = f0.row(y);
        for (int x = 0; x < 640; ++x) {
            const std::uint32_t h =
                static_cast<std::uint32_t>((x / 16) * 2654435761u ^ (y / 16) * 2246822519u);
            const int v = 50 + static_cast<int>(h % 110u);
            row[x * 3 + 0] = static_cast<std::uint8_t>(v);
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::min(255, v + 12));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::max(0, v - 8));
        }
    }
    petit::Image f1 = f0.clone();
    // 仅在稀疏 8% 像素洒上亮白飘雪（把均值差拉过 4.5，同时保持中位数 0）。
    for (int y = 20; y < 340; y += 5) {
        std::uint8_t* row = f1.row(y);
        for (int x = 20; x < 620; x += 20) {
            for (int dx = 0; dx < 8; ++dx) {
                const int px = x + dx;
                row[px * 3 + 0] = 250;
                row[px * 3 + 1] = 250;
                row[px * 3 + 2] = 250;
            }
        }
    }
    GridData gd{};
    gd.width = 16;
    gd.height = 16;
    gd.tile_size_px = 16.0;
    gd.cells.assign(16u * 16u, static_cast<std::uint8_t>(GridCellKind::Walkable));
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    const fs::path tmp_root = fs::temp_directory_path() / "petit_snow_vo_static_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "snow_vo_static_01";
    const fs::path idir = tmp_root / "cache" / "islands" / island_id;
    fs::create_directories(idir);
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.tile_size_px = 16.0;
    meta.grid_w = 16;
    meta.grid_h = 16;
    meta.pano_w = 256;
    meta.pano_h = 256;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    Run6Clock clk;
    struct NullTouch final : public petit::ITouchBackend {
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
    };
    NullTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(640, 360);
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));
    session.pose_estimator_mut().reset(8.0, 8.0, 0.0, 0.15, 3.0, true);
    const auto p_after = session.record_motion(f0, f1, MotionCommand{0.85, true, false, 0.0, 1.0, 0.0, false, 0.0, false});
    EXPECT_TRUE(std::abs(p_after.y - 8.0) < 1e-6);
    EXPECT_TRUE(session.stall_detector_mut().last_sample_was_zero_motion());
    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(BppFusionSealsSubmergedFishingRiverMoatPreservingBridgeAndBeaches) {
    using namespace petit::nav;
    using namespace petit::nav::bpp;

    const int gw = 24;
    const int gh = 20;
    CacheFusion fusion{};
    fusion.grid.width = gw;
    fusion.grid.height = gh;
    fusion.nav.width = gw;
    fusion.nav.height = gh;
    const std::size_t total = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    fusion.nav.heights.assign(total, std::numeric_limits<float>::quiet_NaN());
    fusion.nav.flags.assign(total, 0u);
    fusion.nav.coverage.assign(total, 0.0f);
    for (std::size_t li = 0; li < kLayerCount; ++li) {
        fusion.layers.masks[li] = LayerMask::filled(gw, gh, false);
        fusion.layers.present[li] = true;
    }

    auto set_nav = [&](int c, int r, float hv, float cov) {
        const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                static_cast<std::size_t>(c);
        fusion.nav.heights[idx] = hv;
        fusion.nav.coverage[idx] = cov;
        fusion.nav.flags[idx] = 1u;
    };

    // 北侧未开放岛屿沙滩（被环形沉水河道完全隔断）。
    for (int r = 2; r <= 4; ++r) {
        for (int c = 4; c <= 19; ++c) {
            set_nav(c, r, 0.05f, 0.95f);
            fusion.layers.masks[static_cast<std::size_t>(Layer::Beach)].set(c, r, true);
        }
    }
    // 环形沉水护城河：游戏 Navmesh 仍在河底烘焙了 cov=0.90, hv=0.02m 平面，但带 RiverBank + 稀疏 Fishing 钓点。
    for (int r = 5; r <= 8; ++r) {
        for (int c = 2; c <= 21; ++c) {
            set_nav(c, r, 0.02f, 0.90f);
            fusion.layers.masks[static_cast<std::size_t>(Layer::RiverBank)].set(c, r, true);
        }
    }
    for (int r = 9; r <= 15; ++r) {
        for (int c = 2; c <= 4; ++c) {
            set_nav(c, r, 0.02f, 0.90f);
            fusion.layers.masks[static_cast<std::size_t>(Layer::RiverBank)].set(c, r, true);
        }
        for (int c = 19; c <= 21; ++c) {
            set_nav(c, r, 0.02f, 0.90f);
            fusion.layers.masks[static_cast<std::size_t>(Layer::RiverBank)].set(c, r, true);
        }
    }
    fusion.layers.masks[static_cast<std::size_t>(Layer::Fishing)].set(10, 7, true);
    fusion.layers.masks[static_cast<std::size_t>(Layer::Fishing)].set(14, 7, true);

    // 南侧主岛高台 (elev=2) + 坡脚低地 (elev=1) + 广场 OpenArea + 可达南侧沙滩 (elev=0)。
    for (int r = 9; r <= 15; ++r) {
        for (int c = 5; c <= 18; ++c) {
            set_nav(c, r, 0.60f, 1.0f);
        }
    }
    for (int c = 5; c <= 18; ++c) {
        set_nav(c, 16, 0.15f, 1.0f);
    }
    for (int r = 11; r <= 14; ++r) {
        for (int c = 9; c <= 14; ++c) {
            fusion.layers.masks[static_cast<std::size_t>(Layer::OpenArea)].set(c, r, true);
        }
    }
    for (int c = 5; c <= 18; ++c) {
        set_nav(c, 17, 0.05f, 0.95f);
        fusion.layers.masks[static_cast<std::size_t>(Layer::Beach)].set(c, 17, true);
    }

    auto model_res = fuse_to_terrain_model(fusion.nav, fusion.layers, 16);
    EXPECT_TRUE(model_res.ok());
    fusion.model = std::move(model_res.value);
    GridData grid = terrain_model_to_grid_data(fusion.model);

    // 视觉检测在西河道 (3, 12) 有一座木桥：封河时必须保留桥面通行。
    GridData visual{};
    visual.width = gw;
    visual.height = gh;
    visual.tile_size_px = 16.0;
    visual.cells.assign(total, static_cast<std::uint8_t>(GridCellKind::Walkable));
    visual.set(3, 12, GridCellKind::Bridge);

    apply_exact_cache_nav_fusion(grid, fusion, &visual);

    // 1. 虽无 Fishing 标记但与 Fishing 连通的沉水河床 (6, 7) 与 (16, 7) 必须全部封为 WaterDeep 且 elevation==0。
    EXPECT_EQ(grid.get(6, 7), GridCellKind::WaterDeep);
    EXPECT_EQ(grid.get(16, 7), GridCellKind::WaterDeep);
    EXPECT_EQ(grid.elevation_at(6, 7), 0);
    // 2. 视觉桥梁、广场 OpenArea 与可达南岸沙滩必须完整保留。
    EXPECT_EQ(grid.get(3, 12), GridCellKind::Bridge);
    EXPECT_EQ(grid.get(11, 12), GridCellKind::Walkable);
    EXPECT_EQ(grid.get(11, 17), GridCellKind::Walkable);
    // 3. 主岛广场到北侧隔河未开放沙滩必须彻底不可达，而到南侧真沙滩可达。
    WeightedTraversableGrid wg(grid);
    EXPECT_FALSE(plan_path_astar(wg, {11, 12}, {11, 3}, true).found);
    EXPECT_TRUE(plan_path_astar(wg, {11, 12}, {11, 17}, true).found);
}

PETIT_TEST(FlatGridStitchUsesMeasuredPositionsWithoutCentralPlazaShear) {
    using namespace petit::nav;
    const int world_w = 1500;
    const int world_h = 960;
    const int tile_w = 560;
    const int tile_h = 360;
    const petit::Image world = make_periodic_chunk_world(world_w, world_h, 200, 180);

    // 3 行 × 4 列小步高重叠（含末列边界短步 + 中部低纹理白广场），附带 ±2px 实测位置先验。
    const std::vector<int> col_xs = {0, 200, 400, 520};
    const std::vector<int> row_ys = {0, 180, 360};
    std::vector<StitchTileInput> tiles;
    std::vector<Vec2d> gt_origins;
    for (int r = 0; r < static_cast<int>(row_ys.size()); ++r) {
        const bool rev = (r % 2 == 1);
        for (int idx = 0; idx < static_cast<int>(col_xs.size()); ++idx) {
            const int c = rev ? (static_cast<int>(col_xs.size()) - 1 - idx) : idx;
            const int x0 = col_xs[static_cast<std::size_t>(c)];
            const int y0 = row_ys[static_cast<std::size_t>(r)];
            StitchTileInput ti{};
            ti.bgr = world.crop({x0, y0, tile_w, tile_h});
            ti.grid_col = c;
            ti.grid_row = r;
            ti.has_measured_pos = true;
            // 叠加 ±2px 真实逐帧测量抖动，检验拼接器先用实测位移锚定再亚像素精化。
            ti.measured_x_px = static_cast<double>(x0 + ((r + c) % 3 - 1) * 2);
            ti.measured_y_px = static_cast<double>(y0 + ((r * 2 + c) % 3 - 1) * 2);
            tiles.push_back(std::move(ti));
            gt_origins.push_back({static_cast<double>(x0), static_cast<double>(y0)});
        }
    }

    FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = false;
    cfg.nominal_step_x_px = 200.0;
    cfg.nominal_step_y_px = 180.0;
    cfg.serpentine_sweep = true;

    const auto out = stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(out.ok());
    EXPECT_EQ(out.value.stitch.stitched_count, static_cast<int>(tiles.size()));
    const Vec2d ref0 = out.value.stitch.tile_origins_px[0];
    const Vec2d gt0 = gt_origins[0];
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const double ex = (out.value.stitch.tile_origins_px[i].x - ref0.x) - (gt_origins[i].x - gt0.x);
        const double ey = (out.value.stitch.tile_origins_px[i].y - ref0.y) - (gt_origins[i].y - gt0.y);
        EXPECT_TRUE(std::abs(ex) <= 2.5);
        EXPECT_TRUE(std::abs(ey) <= 2.5);
    }
}

PETIT_TEST(HighCliffOverlookingSealedMoatDoesNotFakeCoastOrSelectCliffShore) {
    using namespace petit::nav;
    namespace fs = std::filesystem;
    const fs::path tmp_root = fs::temp_directory_path() / "petit_r18c_cliff_moat_guard";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_r18c_moat";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    // 24x24 岛屿：四周外海 WaterDeep，其中 y=0..6 连通外海（模拟北沉水护城河），
    // y=7..17 为 elev=2 高台雪地（(12,7) 紧邻北护城河但高程为 2），y=18 为 elev=1 过渡坡，y=19..20 为 elev=0 真南沙滩。
    GridData gd{};
    gd.width = 24;
    gd.height = 24;
    gd.tile_size_px = 16.0;
    gd.cells.assign(24u * 24u, static_cast<std::uint8_t>(GridCellKind::WaterDeep));
    gd.elevation.assign(24u * 24u, 0u);
    for (int y = 7; y <= 17; ++y) {
        for (int x = 4; x <= 19; ++x) {
            gd.set(x, y, GridCellKind::Walkable);
            gd.set_elevation(x, y, 2u);
        }
    }
    for (int x = 4; x <= 19; ++x) {
        gd.set(x, 18, GridCellKind::Walkable);
        gd.set_elevation(x, 18, 1u);
        gd.set(x, 19, GridCellKind::Walkable);
        gd.set_elevation(x, 19, 0u);
        gd.set(x, 20, GridCellKind::Walkable);
        gd.set_elevation(x, 20, 0u);
    }

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Home";
    meta.grid_w = 24;
    meta.grid_h = 24;
    meta.tile_size_px = 16.0;
    meta.pano_w = 384;
    meta.pano_h = 384;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(save_grid_elevation_bin(idir / "elevation.bin", gd, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    Run6Clock clk;
    Run6Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    // 构造雪崖高台俯瞰绿河道+远海画面（类似 Run 18c 实拍）：
    // 上中部蓝海（ocean>0.28），中带深绿护城河，下脚纯白雪地。
    petit::Image cliff_frame(1280, 720, petit::PixelFormat::BGR24, 0);
    cliff_frame.fill_bgr(235, 232, 228);                      // 脚下白雪
    cliff_frame.fill_rect_bgr({0, 80, 1280, 260}, 195, 125, 18); // 远处蓝海
    cliff_frame.fill_rect_bgr({0, 360, 1280, 160}, 65, 120, 40); // 中景深绿护城河
    Run6Frames frames;
    frames.maker = [&](bool, int) { return cliff_frame.clone(); };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession session;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(session.try_attach(ctx, "coast", opt));

    // 站在紧贴北护城河的 elev=2 高台 (12.5, 7.5) 时，选岸绝不能选中 elev=2 北崖 (12, 7)，必须选真南沙滩 (y==20, elev==0)！
    const auto shore = session.find_nearest_shore_tile(12.5f, 7.5f, "coast");
    EXPECT_TRUE(shore.has_value());
    EXPECT_EQ(shore->gy, 20);
    EXPECT_EQ(session.grid().elevation_at(shore->gx, shore->gy), 0);

    // 有缓存岛图时，navigate_to_coast_unified 必须交由缓存地图核验高程与拓扑距离，绝不靠单帧海面占比零触控抢跑假到达。
    NavSessionOptions uopt{};
    uopt.use_cached_map = true;
    uopt.pi_root = tmp_root;
    uopt.island_id = island_id;
    uopt.allow_initial_map_open = true;
    const auto ures = navigate_to_coast_unified(ctx, uopt, 1.5, /*allow_uncached_map_fallback=*/false);
    EXPECT_FALSE(ures.arrived);

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(MobileReal118pxGlowingJumpButtonDetectedByJumpPromptDetector) {
    petit::CoordMapper mapper(1280, 720);
    // 1. 真实比例 118x118 同心金黄环 + 中心米白跳跃小人图标必须稳定命中，得分 >= 0.85。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 30);
    petit::JumpPromptDetector::draw_test_icon(frame, mapper);
    EXPECT_TRUE(petit::JumpPromptDetector::is_visible(frame.view(), mapper));
    EXPECT_TRUE(petit::JumpPromptDetector::icon_match_score(frame.view(), mapper) >= 0.85);

    // 2. 纯黄色圆盘 + 无跳跃小人（或仅一个白圆点）必须严格拒绝，防止金色沙滩/非跳跃黄按钮误跳！
    petit::Image fake_dot(1280, 720, petit::PixelFormat::BGR24, 30);
    const int cx = 924 + 14 + 59;
    const int cy = 343 + 15 + 59;
    for (int y = 343; y < 343 + 136; ++y) {
        for (int x = 924; x < 924 + 136; ++x) {
            const double d = std::hypot(static_cast<double>(x - cx), static_cast<double>(y - cy));
            if (d <= 59.0) {
                fake_dot.set_bgr(x, y, 25, 148, 188);
            }
            if (d <= 22.0) {
                fake_dot.set_bgr(x, y, 245, 248, 250);
            }
        }
    }
    EXPECT_FALSE(petit::JumpPromptDetector::is_visible(fake_dot.view(), mapper));
}

PETIT_TEST(BppRasterizePreservesFourthElevationTierAndNarrowCliffLedgeGuard) {
    using namespace petit::nav;
    namespace bpp = petit::nav::bpp;
    namespace fs = std::filesystem;
    // 1. 验证 4 档陆地高程（0.01m / 0.61m / 1.21m / 1.81m 山顶）完整保留，不再把 1.81m 压平进 elev=3。
    const int W = 10, H = 6;
    bpp::NavGrid nav{};
    nav.width = W;
    nav.height = H;
    nav.heights.assign(static_cast<std::size_t>(W * H), std::numeric_limits<float>::quiet_NaN());
    nav.flags.assign(static_cast<std::size_t>(W * H), 0u);
    nav.coverage.assign(static_cast<std::size_t>(W * H), 0.0f);
    bpp::LayerMasks layers{};
    for (std::size_t i = 0; i < bpp::kLayerCount; ++i) {
        layers.masks[i] = bpp::LayerMask::filled(W, H, false);
    }
    const float col_h[6] = {-0.10f, 0.01f, 0.61f, 1.21f, 1.81f, 1.81f};
    for (int r = 1; r <= 4; ++r) {
        for (int c = 1; c <= 6; ++c) {
            const auto idx = static_cast<std::size_t>(r * W + c);
            nav.heights[idx] = col_h[c - 1];
            nav.coverage[idx] = 1.0f;
            if (c == 1) {
                layers.masks[static_cast<std::size_t>(bpp::Layer::Beach)].set(c, r, true);
            } else {
                layers.masks[static_cast<std::size_t>(bpp::Layer::OpenArea)].set(c, r, true);
            }
        }
    }
    const auto fused = bpp::fuse_to_terrain_model(nav, layers, 32);
    EXPECT_TRUE(fused.ok());
    const auto& m = fused.value;
    EXPECT_EQ(m.elevation_at(1, 2), 0);
    EXPECT_EQ(m.elevation_at(2, 2), 1);
    EXPECT_EQ(m.elevation_at(3, 2), 2);
    EXPECT_EQ(m.elevation_at(4, 2), 3);
    EXPECT_EQ(m.elevation_at(5, 2), 4);
    int cnt_e3 = 0, cnt_e4 = 0;
    for (int e : m.elevation) {
        if (e == 3) ++cnt_e3;
        if (e == 4) ++cnt_e4;
    }
    EXPECT_TRUE(cnt_e3 >= 4);
    EXPECT_TRUE(cnt_e4 >= 4);
    EXPECT_EQ(m.elevation_counts[3], cnt_e3 + cnt_e4); // 3 层与 4 层在统计摘要中保持兼容汇总

    const GridData gdata = bpp::terrain_model_to_grid_data(m);
    WeightedTraversableGrid grid(gdata);
    bool jump_34 = false;
    const double cost_34 = grid.edge_cost(4, 2, 5, 2, &jump_34);
    EXPECT_TRUE(std::isfinite(cost_34));
    EXPECT_TRUE(jump_34);
    // 若直接将 2 层与 4 层相邻（2 格陡崖），转移代价必须为 +INF。
    GridData sheer = gdata;
    sheer.set_elevation(4, 2, 2u);
    WeightedTraversableGrid sheer_grid(sheer);
    EXPECT_FALSE(std::isfinite(sheer_grid.edge_cost(4, 2, 5, 2)));
}

PETIT_TEST(FlatStallNoJumpImmediateDetourAndPersistentObstacleSelfLearning) {
    using namespace petit::nav;
    namespace fs = std::filesystem;

    const fs::path tmp_root = fs::temp_directory_path() / "petit_flat_stall_learn_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "synth_learn_obs_01";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 14;
    grid.height = 10;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(GridCellKind::Walkable));
    grid.set(9, 5, GridCellKind::Bridge);
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "LearnObs";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = grid.width * 32;
    meta.pano_h = grid.height * 32;
    CalibrationData calib{};
    calib.v_walk = 0.5;
    calib.deg_per_camera_px = 0.25;
    UserMapOverrides ov{};
    ov.island_id = island_id;
    ov.cell_overrides.push_back(CellOverride{8, 5, "walkable"});

    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    petit::Image textured(320, 180, 3);
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 320; ++x) {
            const double wave = 42.0 * std::sin(0.23 * x + 0.009 * x * y) +
                                34.0 * std::cos(0.29 * y + 0.005 * x * x);
            const int hash = (((x * 73) ^ (y * 151) ^ ((x + y) * 37)) & 31) - 16;
            const int g = std::clamp(static_cast<int>(std::lround(122.0 + wave)) + hash, 24, 232);
            textured.set_bgr(x, y, static_cast<std::uint8_t>(std::clamp(g - 18, 16, 224)),
                             static_cast<std::uint8_t>(g),
                             static_cast<std::uint8_t>(std::clamp(g - 12, 16, 228)));
        }
    }

    struct LocalClock final : petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct LocalTouch final : petit::ITouchBackend {
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct LocalFrames final : petit::IFrameSource {
        petit::Image img;
        explicit LocalFrames(petit::Image f) : img(std::move(f)) {}
        petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(img.clone()); }
    };

    LocalClock clk;
    LocalTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    LocalFrames frames(textured);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp_root;

    NavSession ns;
    NavSessionOptions opt{};
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
    ns.pose_estimator_mut().reset(5.5, 5.5, 90.0, 0.2, 3.0, true, true);

    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur;
    const std::vector<TileCoord> p1{{5, 5}, {6, 5}, {7, 5}, {8, 5}};
    // 1) 无跳跃按钮平地受阻第 1 次：必须单轮立即封禁 {5,5}->{6,5} 并立刻绕路（尚未永久封格）。
    EXPECT_FALSE(ns.step_along_path(ctx, joy, textured, cur, p1, /*max_steps=*/6, "to_coast", true));
    EXPECT_TRUE(ns.grid().is_edge_blacklisted(GridEdge{5, 5, 6, 5}));
    EXPECT_EQ(ns.grid().cell_kind(6, 5), GridCellKind::Walkable);
    ns.pose_estimator_mut().reset(5.5, 5.5, 90.0, 0.2, 3.0, true, true);
    const auto detour = ns.plan_path_to({8, 5});
    EXPECT_TRUE(detour.size() >= std::size_t{3});
    for (std::size_t i = 0; i + 1u < detour.size(); ++i) {
        const GridEdge e{detour[i].gx, detour[i].gy, detour[i + 1u].gx, detour[i + 1u].gy};
        const GridEdge blocked_e{5, 5, 6, 5};
        EXPECT_FALSE(e.canonical() == blocked_e.canonical());
    }

    // 2) 从北侧 (6, 4) 再次撞到同一平地格 (6, 5)（累计 2 次确认）：永久标为 Blocked 并持久化至 user_overrides.json。
    ns.stall_detector_mut().reset();
    ns.pose_estimator_mut().reset(6.5, 4.5, 180.0, 0.2, 3.0, true, true);
    const std::vector<TileCoord> p2{{6, 4}, {6, 5}, {6, 6}};
    EXPECT_FALSE(ns.step_along_path(ctx, joy, textured, cur, p2, /*max_steps=*/6, "to_coast", true));
    EXPECT_EQ(ns.grid().cell_kind(6, 5), GridCellKind::Blocked);

    const auto disk_ov = load_user_overrides(idir / "user_overrides.json");
    EXPECT_TRUE(disk_ov.ok());
    bool found_6_5 = false;
    for (const auto& cell : disk_ov.value.cell_overrides) {
        if (cell.gx == 6 && cell.gy == 5 && cell.kind == "blocked") {
            found_6_5 = true;
        }
    }
    EXPECT_TRUE(found_6_5);

    // 3) 保护护栏：绝不覆写 Bridge 或用户显式标记 walkable 的格，且低置信度（sigma > 1.2）不误学习。
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 9, 5));
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 9, 5));
    EXPECT_EQ(ns.grid().cell_kind(9, 5), GridCellKind::Bridge);
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 8, 5));
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 8, 5));
    EXPECT_EQ(ns.grid().cell_kind(8, 5), GridCellKind::Walkable);
    ns.pose_estimator_mut().reset(4.5, 4.5, 90.0, 2.5, 3.0, true, true);
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 5, 4));
    EXPECT_FALSE(ns.learn_flat_obstacle_cell(ctx, 5, 4));
    EXPECT_EQ(ns.grid().cell_kind(5, 4), GridCellKind::Walkable);

    // 4) 新会话重载缓存：首轮规划即自动避开已学习的 (6, 5)，绝不重复撞击！
    NavSession ns2;
    EXPECT_TRUE(ns2.try_attach(ctx, "navigate_to_coast", opt));
    EXPECT_EQ(ns2.grid().cell_kind(6, 5), GridCellKind::Blocked);
    ns2.pose_estimator_mut().reset(5.5, 5.5, 90.0, 0.2, 3.0, true, true);
    const auto fresh_path = ns2.plan_path_to({8, 5});
    EXPECT_TRUE(fresh_path.size() >= std::size_t{3});
    for (const auto& wp : fresh_path) {
        EXPECT_FALSE(wp.gx == 6 && wp.gy == 5);
    }

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(TaskStartPointCalibrationAutoResetAndWhiteLineHandoff) {
    using namespace petit::nav;
    namespace fs = std::filesystem;

    // 1. 验证 TaskStartPoint 读写持久化 + 覆盖去重（同 task_tag 仅保留 1 份）
    const fs::path tmp_root = fs::temp_directory_path() / "petit_start_point_nav_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "synth_start_pt_01";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir);

    GridData grid{};
    grid.width = 16;
    grid.height = 12;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "StartPt";
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.tile_size_px = 32.0;
    meta.pano_w = grid.width * 32;
    meta.pano_h = grid.height * 32;
    CalibrationData calib{};
    calib.v_walk = 2.0;
    calib.deg_per_camera_px = 0.25;
    UserMapOverrides ov{};
    ov.island_id = island_id;
    upsert_task_start_point(ov, TaskStartPoint{"pond_fishing", 7.25, 5.50, 90.0, true, "Pond"});
    upsert_task_start_point(ov, TaskStartPoint{"pond_fishing", 8.50, 6.25, 180.0, true, "PondNew"});
    EXPECT_EQ(ov.start_points.size(), std::size_t{1});
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    const auto loaded_ov = load_user_overrides(idir / "user_overrides.json");
    EXPECT_TRUE(loaded_ov.ok());
    const auto found = find_task_start_point(loaded_ov.value, "pond_fishing");
    EXPECT_TRUE(found.has_value());
    EXPECT_NEAR(found->x, 8.50, 1e-6);
    EXPECT_NEAR(found->y, 6.25, 1e-6);
    EXPECT_NEAR(found->yaw_deg, 180.0, 1e-6);

    // 2. 验证任务标签到「初始化导航点」选项名映射 & 导航模式解析
    EXPECT_EQ(init_start_point_option_for_tag("coastal_fishing"), std::string_view("CoastalFish_InitStartPoint"));
    EXPECT_EQ(init_start_point_option_for_tag("pond_fishing"), std::string_view("PondFish_InitStartPoint"));
    EXPECT_EQ(init_start_point_option_for_tag("woodcutting"), std::string_view("Wood_InitStartPoint"));
    EXPECT_EQ(init_start_point_option_for_tag("flower_picking"), std::string_view("Flower_InitStartPoint"));
    EXPECT_EQ(parse_patrol_nav_mode("map_patrol"), PatrolNavMode::MapPatrol);
    EXPECT_EQ(parse_patrol_nav_mode("white_line"), PatrolNavMode::WhiteLine);
    EXPECT_EQ(parse_patrol_nav_mode("coastal_visual"), PatrolNavMode::Visual);

    // 3. 验证清理默认配置后的停止条件：关闭自定义停止条件时，钓鱼默认不限条数（0）且 24h 兜底（86400s）。
    const auto coastal_def = petit::PatrolFishingConfig::from_json(R"({"nav_mode":"coastal_visual","map_nav_to_start":true})");
    EXPECT_EQ(coastal_def.effective_max_catches(), 0);
    EXPECT_EQ(coastal_def.effective_patrol_seconds(), 86400);
    EXPECT_TRUE(coastal_def.effective_map_nav_to_start());
    EXPECT_TRUE(coastal_def.effective_auto_nav_to_coast());

    const auto coastal_no_map = petit::PatrolFishingConfig::from_json(
        R"({"nav_mode":"coastal_visual","map_nav_to_start":false,"auto_nav_to_coast":true})");
    EXPECT_FALSE(coastal_no_map.effective_map_nav_to_start());
    EXPECT_FALSE(coastal_no_map.effective_use_map());
    EXPECT_FALSE(coastal_no_map.effective_auto_nav_to_coast());

    // 4. 验证未开启 map_nav_to_start 时零开图直接返回
    struct DummyClock final : petit::IClock {
        double t = 10.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct DummyTouch final : petit::ITouchBackend {
        int clicks = 0;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { ++clicks; return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct DummyFrames final : petit::IFrameSource {
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(petit::Image(1280, 720, 3));
        }
    };
    DummyClock clk;
    DummyTouch tb;
    petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DummyFrames frames;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    petit::VirtualJoystick joy(tg, mapper, clk);

    StartPointNavConfig off_cfg{};
    off_cfg.map_nav_to_start = false;
    off_cfg.init_start_point = false;
    off_cfg.task_tag = "pond_fishing";
    off_cfg.pi_root = tmp_root;
    off_cfg.island_id = island_id;
    const auto off_res = navigate_to_task_start_point(ctx, joy, off_cfg);
    EXPECT_TRUE(off_res.ok);
    EXPECT_FALSE(off_res.used_map_nav);
    EXPECT_EQ(tb.clicks, 0);

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(ZeroBlindJumpAndContinuousHeldMotionFlushAndCheckpointDensity) {
    using namespace petit::nav;
    namespace fs = std::filesystem;

    // 1. 检查点密度三档（low / medium / high）阈值单调性 + 严格枚举校验 + S1 16 键语义哈希零漂移。
    NavSessionOptions opt_low{}, opt_med{}, opt_high{};
    apply_checkpoint_density(parse_map_checkpoint_density("low"), opt_low);
    apply_checkpoint_density(parse_map_checkpoint_density("medium"), opt_med);
    apply_checkpoint_density(parse_map_checkpoint_density("high"), opt_high);
    EXPECT_TRUE(opt_low.sigma_reprobe_thresh > opt_med.sigma_reprobe_thresh);
    EXPECT_TRUE(opt_med.sigma_reprobe_thresh > opt_high.sigma_reprobe_thresh);
    EXPECT_TRUE(opt_low.min_reprobe_interval_s > opt_med.min_reprobe_interval_s);
    EXPECT_TRUE(opt_med.min_reprobe_interval_s > opt_high.min_reprobe_interval_s);
    EXPECT_TRUE(opt_low.long_leg_reprobe_tiles > opt_med.long_leg_reprobe_tiles);
    EXPECT_TRUE(opt_med.long_leg_reprobe_tiles > opt_high.long_leg_reprobe_tiles);
    EXPECT_TRUE(is_valid_map_checkpoint_density("low"));
    EXPECT_TRUE(is_valid_map_checkpoint_density("medium"));
    EXPECT_TRUE(is_valid_map_checkpoint_density("high"));
    EXPECT_FALSE(is_valid_map_checkpoint_density("ultra"));

    const auto v_def = petit::parse_and_validate_patrol_fishing_config(R"({"map_nav_to_start":true})");
    const auto v_low = petit::parse_and_validate_patrol_fishing_config(
        R"({"map_nav_to_start":true,"map_checkpoint_density":"low"})");
    const auto v_bad = petit::parse_and_validate_patrol_fishing_config(
        R"({"map_nav_to_start":true,"map_checkpoint_density":"extreme"})");
    EXPECT_TRUE(v_def.ok);
    EXPECT_TRUE(v_low.ok);
    EXPECT_EQ(v_low.config.map_checkpoint_density, std::string("low"));
    EXPECT_EQ(v_def.semantic_hash, v_low.semantic_hash);
    EXPECT_FALSE(v_bad.ok);
    EXPECT_EQ(v_bad.reject_code, std::string("CONFIG_INVALID_ENUM"));

    const auto pond_ok = petit::PondFishingConfig::from_json(R"({"map_checkpoint_density":"high","map_nav_timeout_s":240})");
    EXPECT_TRUE(pond_ok.error.empty());
    EXPECT_EQ(pond_ok.map_checkpoint_density, std::string("high"));
    EXPECT_NEAR(pond_ok.map_nav_timeout_s, 240.0, 1e-6);
    const auto pond_bad = petit::PondFishingConfig::from_json(R"({"map_checkpoint_density":"invalid"})");
    EXPECT_EQ(pond_bad.error, std::string("invalid_map_checkpoint_density"));
    const auto pond_bad_t = petit::PondFishingConfig::from_json(R"({"map_nav_timeout_s":10})");
    EXPECT_EQ(pond_bad_t.error, std::string("invalid_map_nav_timeout_s"));

    const auto v_to = petit::parse_and_validate_patrol_fishing_config(
        R"({"map_nav_to_start":true,"map_nav_timeout_s":240})");
    EXPECT_TRUE(v_to.ok);
    EXPECT_NEAR(v_to.config.map_nav_timeout_s, 240.0, 1e-6);
    EXPECT_EQ(v_def.semantic_hash, v_to.semantic_hash);
    const auto v_to_bad = petit::parse_and_validate_patrol_fishing_config(
        R"({"map_nav_to_start":true,"map_nav_timeout_s":999})");
    EXPECT_FALSE(v_to_bad.ok);
    EXPECT_EQ(v_to_bad.reject_code, std::string("CONFIG_OUT_OF_RANGE"));
    const auto wood_to = AutoWoodcuttingConfig::from_json(R"({"map_nav_timeout_s":180})");
    EXPECT_TRUE(wood_to.valid);
    EXPECT_NEAR(wood_to.map_nav_timeout_s, 180.0, 1e-6);
    EXPECT_FALSE(AutoWoodcuttingConfig::from_json(R"({"map_nav_timeout_s":5})").valid);
    const auto flw_to = AutoFlowerPickingConfig::from_json(R"({"map_nav_timeout_s":300})");
    EXPECT_TRUE(flw_to.valid);
    EXPECT_NEAR(flw_to.map_nav_timeout_s, 300.0, 1e-6);
    EXPECT_FALSE(AutoFlowerPickingConfig::from_json(R"({"map_nav_timeout_s":601})").valid);

    // 2. 零盲跳 + 持续持杆墙钟无损结转（flush_held_motion）：
    //    在标记 Cliff1 的格上但画面无跳跃图标时，step_along_path 严禁点击 contact 2 盲跳；
    //    同时 keep_holding=true 后外部耗时 1.2s 再调用 flush_held_motion 必须精准记入 1.2 * v_walk 步程（不截断在 0.85s）。
    const fs::path tmp_root = fs::temp_directory_path() / "petit_zero_blind_jump_flush_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_zero_blind_jump";
    const fs::path idir = tmp_root / "cache" / "islands" / island_id;
    fs::create_directories(idir, ec);

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.grid_w = 24;
    meta.grid_h = 12;
    meta.tile_size_px = 16.0;
    meta.pano_w = 24 * 16;
    meta.pano_h = 12 * 16;
    (void)save_island_meta(idir / "pano_meta.json", meta);

    GridData gd{};
    gd.width = 24;
    gd.height = 12;
    gd.tile_size_px = 16.0;
    gd.cells.assign(static_cast<std::size_t>(24 * 12), static_cast<std::uint8_t>(GridCellKind::Walkable));
    gd.set(6, 6, GridCellKind::Cliff1); // 规划格为 Cliff1，但画面并无跳跃图标
    (void)save_grid_bin(idir / "grid.bin", gd);

    CalibrationData calib{};
    calib.v_walk = 4.85;
    calib.speed_calibrated = true;
    calib.vo_translation_calibrated = false;
    (void)save_calibration(idir / "calibration.json", calib);

    struct TraceTouch final : petit::ITouchBackend {
        int c2_downs = 0;
        bool touch_down(int c, int, int, int) override {
            if (c == 2) ++c2_downs;
            return true;
        }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct StepClock final : petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct PlainFrames final : petit::IFrameSource {
        petit::Image img{1280, 720, 3, 80};
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(img.clone());
        }
    };

    StepClock clk;
    TraceTouch tb;
    petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    PlainFrames frames;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    NavSession nav;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.allow_initial_map_open = false;
    opt.auto_jump_on_prompt = true;
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    EXPECT_TRUE(nav.try_attach(ctx, "navigate_to_coast", opt));
    nav.pose_estimator_mut().reset(5.5, 6.5, 90.0, 0.2, 3.0, true);

    petit::VirtualJoystick joy(tg, mapper, clk);
    petit::Image cur;
    const std::vector<TileCoord> path{{5, 6}, {6, 6}, {12, 6}, {18, 6}};
    (void)nav.step_along_path(ctx, joy, frames.img, cur, path, /*max_steps=*/1, "to_coast", /*keep_holding=*/true);
    // 画面无跳跃图标：即便路径格标为 Cliff1 也绝不能盲按跳跃键！
    EXPECT_EQ(tb.c2_downs, 0);
    EXPECT_TRUE(joy.is_moving());

    // 模拟 step_along_path 外部跑 ONNX/寻路耗时 1.20s（超出旧 0.85s 截断上限），flush_held_motion 必须完整记账。
    const double x_before_flush = nav.pose().x;
    clk.sleep_s(1.20);
    nav.flush_held_motion(ctx, joy, /*release_after=*/true);
    EXPECT_FALSE(joy.is_moving());
    EXPECT_NEAR(nav.pose().x - x_before_flush, 1.20 * 4.85, 0.15);

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(GridPlayerRegistrationCrossWeatherAndTimeInvariant) {
    using namespace petit;
    using namespace petit::nav;

    IslandMeta m{};
    m.grid_w = 96;
    m.grid_h = 72;
    m.tile_size_px = 8.0;
    m.flat_max_zoom = true;
    m.use_spherical_unwarp = false;

    Image pano(768, 576, 3);
    for (int y = 0; y < pano.height(); ++y) {
        for (int x = 0; x < pano.width(); ++x) {
            const int a = x / 29, b = y / 31;
            pano.set_bgr(x,
                         y,
                         40 + (a * 17 + b * 53 + a * b * 7) % 160,
                         70 + (a * 13 + b * 37 + a * b * 11) % 135,
                         44 + (a * 83 + b * 29) % 165);
        }
    }

    Image base_frame(640, 360, 3);
    base_frame.fill_bgr(75, 125, 90);
    const Rect rc = FlatGridCropSpec{}.resolve_crop(base_frame.view());
    m.grid_projection = {rc.w, rc.h, 260.0, 0.00036, 144.0, 112.0};
    const double cx = rc.x + 260.0, cy = rc.y + (rc.h - 1) * 0.5;
    PlayerArrowHit hit{};
    hit.foot_px = {cx + 90.0, cy - 35.0};
    hit.centroid_px = hit.apex_px = hit.foot_px;

    const double exp_tx = 48.0 + 10.0 / (1.0 - 35.0 * 0.00036);
    const double exp_ty = 36.0 - 5.0 / (1.0 - 35.0 * 0.00036);

    auto render_transformed = [&](const auto& xform) -> Image {
        Image fr(640, 360, 3);
        fr.fill_bgr(40, 60, 50);
        for (int y = rc.y; y < rc.bottom(); ++y) {
            for (int x = rc.x; x < rc.right(); ++x) {
                const double d = 1.0 + (y - cy) * 0.00036;
                const int u = std::clamp(static_cast<int>(8.0 * (48.0 + (x - cx) / 9.0 / d)), 0, pano.width() - 1);
                const int v = std::clamp(static_cast<int>(8.0 * (36.0 + (y - cy) / 7.0 / d)), 0, pano.height() - 1);
                const auto* p = pano.row(v) + u * 3;
                std::uint8_t ob = 0, og = 0, orr = 0;
                xform(p[0], p[1], p[2], ob, og, orr);
                fr.set_bgr(x, y, ob, og, orr);
            }
        }
        return fr;
    };

    auto clamp_u8 = [](double val) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(std::lround(val), 0l, 255l));
    };

    // 1. 白天基准
    {
        const Image day = render_transformed([](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                                std::uint8_t& ob, std::uint8_t& og, std::uint8_t& orr) {
            ob = b; og = g; orr = r;
        });
        double ncc = 0.0;
        const auto pos = project_map_hit_to_pano_px(day.view(), hit, pano.view(), m, std::nullopt, &ncc);
        EXPECT_TRUE(pos.has_value());
        EXPECT_TRUE(ncc >= 0.90);
        EXPECT_NEAR(pos->foot_px.x / 8.0, exp_tx, 0.4);
        EXPECT_NEAR(pos->foot_px.y / 8.0, exp_ty, 0.4);
    }

    // 2. 夜晚（整体大幅降暗 + 蓝色冷偏移）
    {
        const Image night = render_transformed([&](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                                   std::uint8_t& ob, std::uint8_t& og, std::uint8_t& orr) {
            ob = clamp_u8(b * 0.56 + 18.0);
            og = clamp_u8(g * 0.44 + 10.0);
            orr = clamp_u8(r * 0.36 + 6.0);
        });
        double ncc = 0.0;
        const auto pos = project_map_hit_to_pano_px(night.view(), hit, pano.view(), m, std::nullopt, &ncc);
        EXPECT_TRUE(pos.has_value());
        EXPECT_TRUE(ncc >= 0.85);
        EXPECT_NEAR(pos->foot_px.x / 8.0, exp_tx, 0.4);
        EXPECT_NEAR(pos->foot_px.y / 8.0, exp_ty, 0.4);
    }

    // 3. 黄昏/日落（强暖橙偏移）
    {
        const Image sunset = render_transformed([&](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                                    std::uint8_t& ob, std::uint8_t& og, std::uint8_t& orr) {
            ob = clamp_u8(b * 0.62 + 8.0);
            og = clamp_u8(g * 0.82 + 12.0);
            orr = clamp_u8(r * 1.12 + 22.0);
        });
        double ncc = 0.0;
        const auto pos = project_map_hit_to_pano_px(sunset.view(), hit, pano.view(), m, std::nullopt, &ncc);
        EXPECT_TRUE(pos.has_value());
        EXPECT_TRUE(ncc >= 0.85);
        EXPECT_NEAR(pos->foot_px.x / 8.0, exp_tx, 0.4);
        EXPECT_NEAR(pos->foot_px.y / 8.0, exp_ty, 0.4);
    }

    // 4. 雪雾/阴天（强去饱和度 + 高亮雾抬升：验证低色度方差下亮度+梯度平滑接管）
    {
        const Image snow_fog = render_transformed([&](std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                                      std::uint8_t& ob, std::uint8_t& og, std::uint8_t& orr) {
            const double lum = 0.114 * b + 0.587 * g + 0.299 * r;
            const double db = 0.20 * b + 0.80 * lum;
            const double dg = 0.20 * g + 0.80 * lum;
            const double dr = 0.20 * r + 0.80 * lum;
            ob = clamp_u8(db * 0.65 + 78.0);
            og = clamp_u8(dg * 0.65 + 76.0);
            orr = clamp_u8(dr * 0.65 + 74.0);
        });
        double ncc = 0.0;
        const auto pos = project_map_hit_to_pano_px(snow_fog.view(), hit, pano.view(), m, std::nullopt, &ncc);
        EXPECT_TRUE(pos.has_value());
        EXPECT_TRUE(ncc >= 0.78);
        EXPECT_NEAR(pos->foot_px.x / 8.0, exp_tx, 0.4);
        EXPECT_NEAR(pos->foot_px.y / 8.0, exp_ty, 0.4);
    }

    // 5. 纯平坦海面必须拒识
    {
        Image flat_sea(640, 360, 3);
        flat_sea.fill_bgr(145, 85, 38);
        EXPECT_FALSE(project_map_hit_to_pano_px(flat_sea.view(), hit, pano.view(), m).has_value());
    }

    // 6. 远距对称区域双峰竞争：无先验时严格拒识，提供正确物理连续先验 predicted_pano_px 时精准消歧
    {
        IslandMeta sm = m;
        sm.grid_w = 144;
        Image sym_pano(1152, 576, 3);
        for (int y = 0; y < sym_pano.height(); ++y) {
            for (int x = 0; x < sym_pano.width(); ++x) {
                const int lx = x % 576; // 左右半图完全重复（相距 72 格），两处中心 (36,36) 与 (108,36) 视口内零接缝全同
                const int a = lx / 29, b = y / 31;
                sym_pano.set_bgr(x,
                                 y,
                                 40 + (a * 17 + b * 53 + a * b * 7) % 160,
                                 70 + (a * 13 + b * 37 + a * b * 11) % 135,
                                 44 + (a * 83 + b * 29) % 165);
            }
        }
        Image sym_fr(640, 360, 3);
        sym_fr.fill_bgr(40, 60, 50);
        // 真实位于右侧副本中心 (108, 36)，距中缝与右边界各 36 格，完整覆盖视口无截断
        const double true_cx = 108.0;
        for (int y = rc.y; y < rc.bottom(); ++y) {
            for (int x = rc.x; x < rc.right(); ++x) {
                const double d = 1.0 + (y - cy) * 0.00036;
                const int u = std::clamp(static_cast<int>(8.0 * (true_cx + (x - cx) / 9.0 / d)), 0, sym_pano.width() - 1);
                const int v = std::clamp(static_cast<int>(8.0 * (36.0 + (y - cy) / 7.0 / d)), 0, sym_pano.height() - 1);
                const auto* p = sym_pano.row(v) + u * 3;
                sym_fr.set_bgr(x, y, p[0], p[1], p[2]);
            }
        }
        // 无先验 -> 双峰距 72 格等高 -> 拒识
        EXPECT_FALSE(project_map_hit_to_pano_px(sym_fr.view(), hit, sym_pano.view(), sm, std::nullopt).has_value());
        // 带附近先验 -> 精准锁定右侧副本
        const double exp_right_tx = true_cx + 10.0 / (1.0 - 35.0 * 0.00036);
        const Vec2d pred_px{exp_right_tx * 8.0 + 16.0, exp_ty * 8.0 - 12.0};
        const auto disamb = project_map_hit_to_pano_px(sym_fr.view(), hit, sym_pano.view(), sm, pred_px);
        EXPECT_TRUE(disamb.has_value());
        EXPECT_NEAR(disamb->foot_px.x / 8.0, exp_right_tx, 0.4);
        EXPECT_NEAR(disamb->foot_px.y / 8.0, exp_ty, 0.4);
    }

    // 7. 异常远跳（误锚点瞬移 16 格）严禁反推假相机航向，同时保留未标定速差 1.30->4.85 的短距反推能力。
    {
        CalibrationData calib{};
        sanitize_calibration(calib);
        calib.v_walk = 4.85;
        calib.speed_calibrated = true;
        PoseEstimator2D pe;
        pe.reset(100.74, 44.33, 0.0, 0.15, 25.0, /*yaw_known=*/false, /*has_anchor=*/true);
        MotionCommand probe{1.05, true, false, 0.0, 1.0, 0.0, true, 0.0, false};
        pe.predict_and_fuse(probe, nullptr, calib);
        pe.apply_map_anchor(93.67, 29.50, -1.14, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_FALSE(pe.last_yaw_inferred());
        EXPECT_NEAR(pe.pose().yaw_deg, -1.14, 1e-3);
    }
}

PETIT_TEST(Nav100xClassifiedEdtClearanceAndPass2Fallback) {
    using namespace petit::nav;

    // 1. 宽敞平地上存在房屋与树木：A* 必须绕开至少 >=2.0 格（>=1.2m）硬安全区，零贴房/贴树擦边。
    GridData gd{};
    gd.width = 40;
    gd.height = 30;
    gd.tile_size_px = 16.0;
    gd.cells.assign(static_cast<std::size_t>(gd.width * gd.height),
                    static_cast<std::uint8_t>(GridCellKind::Walkable));
    // 中央放置 4x4 房屋 (x=18..21, y=13..16)
    for (int y = 13; y <= 16; ++y) {
        for (int x = 18; x <= 21; ++x) {
            gd.set(x, y, GridCellKind::Building);
        }
    }
    // 房屋上方放置一棵果树对象 (x=19.5, y=9.5)
    std::vector<MapObject> objs;
    MapObject tree{};
    tree.id = "t1";
    tree.species = "fruit";
    tree.x = 19.5;
    tree.y = 9.5;
    tree.trunk_x = 19.5;
    tree.trunk_y = 9.5;
    objs.push_back(tree);

    WeightedTraversableGrid wg(gd);
    wg.refresh_soft_buffer();
    wg.apply_classified_obstacle_clearance(objs);
    EXPECT_TRUE(wg.has_hard_avoid());
    EXPECT_TRUE(wg.is_hard_avoid(17, 14)); // 距房屋 1 格
    EXPECT_TRUE(wg.is_hard_avoid(19, 8));  // 距果树 1 格
    EXPECT_FALSE(wg.is_hard_avoid(15, 14)); // 距房屋 3 格安全

    const auto res = plan_path_astar(wg, {5, 14}, {34, 14}, true, 0);
    EXPECT_TRUE(res.found);
    EXPECT_TRUE(!res.waypoints.empty());
    for (const auto& wp : res.waypoints) {
        EXPECT_FALSE(wg.is_hard_avoid(wp.gx, wp.gy));
        for (int by = 13; by <= 16; ++by) {
            for (int bx = 18; bx <= 21; ++bx) {
                EXPECT_TRUE(std::hypot(wp.gx - bx, wp.gy - by) >= 1.99);
            }
        }
        EXPECT_TRUE(std::hypot(wp.gx - 19, wp.gy - 9) >= 1.99);
    }

    // 2. 仅剩 1 格宽窄门：Pass 1 连通分量门控 O(1) 判定不可达并立即无缝回退 Pass 2，不返回空路径。
    GridData narrow{};
    narrow.width = 24;
    narrow.height = 16;
    narrow.tile_size_px = 16.0;
    narrow.cells.assign(static_cast<std::size_t>(narrow.width * narrow.height),
                        static_cast<std::uint8_t>(GridCellKind::Walkable));
    for (int y = 0; y < narrow.height; ++y) {
        if (y != 8) {
            narrow.set(12, y, GridCellKind::Building);
        }
    }
    WeightedTraversableGrid wnarrow(narrow);
    wnarrow.refresh_soft_buffer();
    wnarrow.apply_classified_obstacle_clearance({});
    EXPECT_TRUE(wnarrow.is_hard_avoid(12, 8)); // 窄门距左右墙 1 格 -> 标为 hard_avoid
    const auto res_narrow = plan_path_astar(wnarrow, {3, 1}, {20, 1}, true, 0);
    EXPECT_TRUE(res_narrow.found);
    EXPECT_TRUE(res_narrow.waypoints.size() >= 2u);
    bool passed_gate = false;
    for (std::size_t i = 1; i < res_narrow.waypoints.size(); ++i) {
        const auto& a = res_narrow.waypoints[i - 1];
        const auto& b = res_narrow.waypoints[i];
        const int steps = std::max(1, static_cast<int>(std::ceil(std::hypot(b.x - a.x, b.y - a.y) * 4.0)));
        for (int k = 0; k <= steps; ++k) {
            const double t = static_cast<double>(k) / static_cast<double>(steps);
            const int gx = static_cast<int>(std::floor(a.x + t * (b.x - a.x)));
            const int gy = static_cast<int>(std::floor(a.y + t * (b.y - a.y)));
            EXPECT_TRUE(wnarrow.is_walkable(gx, gy));
            if (gx == 12 && gy == 8) passed_gate = true;
        }
    }
    EXPECT_TRUE(passed_gate);

    // 3. 紧贴房屋的木质门廊（标为 Bridge 但周围无水域）必须同等施加建筑硬避让，而真正跨水木桥仍保持豁免。
    GridData porch{};
    porch.width = 20;
    porch.height = 14;
    porch.tile_size_px = 16.0;
    porch.cells.assign(static_cast<std::size_t>(porch.width * porch.height),
                       static_cast<std::uint8_t>(GridCellKind::Walkable));
    porch.set(5, 6, GridCellKind::Building);
    porch.set(6, 6, GridCellKind::Bridge); // 贴屋无水门廊
    porch.set(14, 6, GridCellKind::Building);
    porch.set(15, 6, GridCellKind::Bridge);
    porch.set(15, 5, GridCellKind::WaterDeep); // 真实跨水木桥
    WeightedTraversableGrid wporch(porch);
    wporch.refresh_soft_buffer();
    wporch.apply_classified_obstacle_clearance({});
    EXPECT_TRUE(wporch.is_hard_avoid(6, 6));
    EXPECT_FALSE(wporch.is_hard_avoid(15, 6));
}

PETIT_TEST(Nav100xLockedCamera360SteeringAndDecoupledKinematicsAndZeroReprobe) {
    using namespace petit::nav;
    namespace fs = std::filesystem;

    // 1. 精确验证解耦动力学 compute_effective_motion_dt（零二次扣除 + 跟踪 reseat 驻留 + 连续转身成本）。
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    {
        MotionCommand m{};
        m.dt_s = 1.00;
        m.moving = true;
        m.is_fresh_start = true;
        m.pivot_deg = 0.0;
        m.decoupled_kinematics = true;
        m.move_start_dwell_s = 0.065;
        EXPECT_NEAR(compute_effective_motion_dt(m, calib), 1.00 - 0.120, 1e-6);

        // 180° 急转不再像旧版扣除 0.195 + 0.10 = 0.295s，而是精确扣除 0.065 + 0.055 + 0.079 = 0.199s。
        m.pivot_deg = 180.0;
        EXPECT_NEAR(compute_effective_motion_dt(m, calib), 1.00 - 0.199, 1e-6);

        // reseat 驻留升至 0.100s 时精确同步扣除。
        m.pivot_deg = 0.0;
        m.move_start_dwell_s = 0.100;
        EXPECT_NEAR(compute_effective_motion_dt(m, calib), 1.00 - 0.155, 1e-6);
    }

    // 2. BPP 缓存岛上 L 型 90° 拐弯 + 180° 折返：多指锁镜头 360° 转向保证 0 次 contact 1 drag_camera、
    //    摇杆中心自动校准至 (265, 520)、且 Low 检查点密度下长途零周期重定位。
    const fs::path tmp_root = fs::temp_directory_path() / "petit_nav100x_locked360_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_nav100x_360";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir, ec);

    GridData gd{};
    gd.width = 48;
    gd.height = 48;
    gd.tile_size_px = 16.0;
    gd.cells.assign(static_cast<std::size_t>(gd.width * gd.height),
                    static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "Locked360Test";
    meta.grid_w = gd.width;
    meta.grid_h = gd.height;
    meta.tile_size_px = 16.0;
    meta.pano_w = gd.width * 16;
    meta.pano_h = gd.height * 16;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    struct LocalClock final : petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct LocalTouch final : petit::ITouchBackend {
        int c1_events = 0;
        int c0_down_x = 0;
        int c0_down_y = 0;
        bool has_c0_down = false;
        bool touch_down(int contact, int x, int y, int) override {
            if (contact == 1) ++c1_events;
            if (contact == 0 && !has_c0_down) {
                c0_down_x = x;
                c0_down_y = y;
                has_c0_down = true;
            }
            return true;
        }
        bool touch_move(int contact, int, int, int) override {
            if (contact == 1) ++c1_events;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct LocalFrames final : petit::IFrameSource {
        petit::Image img;
        petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(img.clone()); }
    };

    LocalClock clk;
    LocalTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    LocalFrames frames;
    frames.img = petit::Image(640, 360, petit::PixelFormat::BGR24, 0);
    frames.img.fill_bgr(220, 224, 226); // 纯白雪地无纹理 -> VO w_vo=0

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp_root;

    NavSession ns;
    NavSessionOptions opt{};
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    apply_checkpoint_density(MapCheckpointDensity::Low, opt);
    EXPECT_TRUE(opt.zero_periodic_reprobe);
    EXPECT_TRUE(ns.try_attach(ctx, "auto_navigate", opt));

    // 模拟开局完成 1 次定位与前探锁航向（相机朝正北 0°），走一条向东 (+90°) 再向南 (+180°) 的多拐角路径。
    ns.pose_estimator_mut().reset(10.5, 10.5, 0.0, 0.15, 2.0, /*yaw_known=*/true, /*has_anchor=*/true);
    std::vector<TileCoord> path{{10, 10}, {22, 10}, {22, 24}, {14, 24}};

    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur;
    const bool arrived = ns.step_along_path(ctx, joy, frames.img, cur, path, /*max_steps=*/40, "nav100x", false);
    EXPECT_TRUE(arrived);
    // 全程 0 次 contact 1 拖拽转镜，相机航向 0.000° 漂移！
    EXPECT_EQ(tb.c1_events, 0);
    EXPECT_NEAR(ns.pose().yaw_deg, 0.0, 1e-6);
    // 摇杆圆心自动校准至 (265, 520)（消除 1.91° 方向偏置）。
    EXPECT_TRUE(joy.calibrated_center().has_value());
    EXPECT_EQ(joy.calibrated_center()->x, 265);
    EXPECT_EQ(joy.calibrated_center()->y, 520);
    EXPECT_TRUE(tb.has_c0_down);
    EXPECT_EQ(tb.c0_down_x, 265);
    EXPECT_EQ(tb.c0_down_y, 520);
    // 锁镜头模式下走完 ~34 格（>20m）纯雪地 sigma_xy 仍远低于旧版膨胀值（<1.5 格）。
    EXPECT_TRUE(ns.pose().sigma_xy < 1.5);

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(Nav100xOmnidirectional360WallSlideDetection) {
    using namespace petit::nav;
    namespace fs = std::filesystem;

    const fs::path tmp_root = fs::temp_directory_path() / "petit_nav100x_slide360_test";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    const std::string island_id = "isle_nav100x_slide";
    const fs::path idir = island_dir_path(tmp_root, island_id).value;
    fs::create_directories(idir, ec);

    GridData gd{};
    gd.width = 24;
    gd.height = 24;
    gd.tile_size_px = 16.0;
    gd.cells.assign(static_cast<std::size_t>(gd.width * gd.height),
                    static_cast<std::uint8_t>(GridCellKind::Walkable));
    IslandMeta meta{};
    meta.island_id = island_id;
    meta.grid_w = gd.width;
    meta.grid_h = gd.height;
    meta.tile_size_px = 16.0;
    meta.flat_max_zoom = true;
    meta.bpp_used = true;
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    EXPECT_TRUE(save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(save_calibration(idir / "calibration.json", calib).ok());
    EXPECT_TRUE(save_map_objects(idir / "objects.json", {}).ok());
    UserMapOverrides ov{};
    ov.island_id = island_id;
    EXPECT_TRUE(save_user_overrides(idir / "user_overrides.json", ov).ok());

    auto make_textured_shifted = [](int ox, int oy) {
        petit::Image img(640, 360, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 360; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 640; ++x) {
                const int wx = x - ox;
                const int wy = y - oy;
                const int cell = ((wx / 24) * 31 + (wy / 24) * 17) ^ ((wx / 11) * 13 + (wy / 13) * 29);
                const int v = 50 + (std::abs(cell) % 160);
                row[x * 3 + 0] = static_cast<std::uint8_t>(v);
                row[x * 3 + 1] = static_cast<std::uint8_t>((v + 40) % 240);
                row[x * 3 + 2] = static_cast<std::uint8_t>((v + 90) % 240);
            }
        }
        return img;
    };

    petit::TaskContext ctx{};
    ctx.debug_root = tmp_root;
    NavSession ns;
    NavSessionOptions opt{};
    opt.pi_root = tmp_root;
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(ns.try_attach(ctx, "auto_navigate", opt));

    // 向右横移 (move_rel_deg = +90°)：预期地面光流向左 (dx=-10, dy=0)，正常移动 2 拍绝不误报滑墙！
    const petit::Image f0 = make_textured_shifted(0, 0);
    const petit::Image f_good = make_textured_shifted(-10, 0);
    MotionCommand cmd_right{0.35, true, false, 90.0, 1.0, 0.0, false, 0.0, false, true, 0.0};
    (void)ns.record_motion(f0, f_good, cmd_right);
    (void)ns.record_motion(f0, f_good, cmd_right);
    EXPECT_FALSE(ns.is_stalled());

    // 同一侧推 (+90°) 下若实际沿墙垂直向下滑出（地面光流纯垂直 dy=+10, dx=0，偏离预期 90°）：连续 2 拍必触发滑墙告警！
    const petit::Image f_slide = make_textured_shifted(0, 10);
    (void)ns.record_motion(f0, f_slide, cmd_right);
    EXPECT_FALSE(ns.is_stalled());
    (void)ns.record_motion(f0, f_slide, cmd_right);
    EXPECT_TRUE(ns.is_stalled());

    fs::remove_all(tmp_root, ec);
}

PETIT_TEST(Nav100xMeasuredPosFastStitchSkipFinalRectify) {
    using namespace petit::nav;

    // 构造 2x2 含 16x16 绿线与地标的合成世界，注入精确实测坐标 measured_x/y，验证跳过冗余 Phase 2 与尾部重采样的正确性。
    const petit::Image world = make_periodic_chunk_world(640, 480, 128, 128);
    const int tw = 380;
    const int th = 280;
    const int dx_true = 200;
    const int dy_true = 160;
    std::vector<StitchTileInput> tiles;
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 2; ++c) {
            StitchTileInput t{};
            t.grid_row = r;
            t.grid_col = c;
            t.has_measured_pos = true;
            t.measured_x_px = static_cast<double>(c * dx_true);
            t.measured_y_px = static_cast<double>(r * dy_true);
            t.bgr = world.crop({c * dx_true, r * dy_true, tw, th});
            tiles.push_back(std::move(t));
        }
    }

    FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = true;
    cfg.skip_final_chunk_rectify = true;
    cfg.repair_black_holes = false;
    cfg.nominal_step_x_px = static_cast<double>(dx_true);
    cfg.nominal_step_y_px = static_cast<double>(dy_true);
    const auto res = stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stitch.stitched_count, 4);
    EXPECT_TRUE(res.value.stitch.mean_pair_ncc >= 0.85);
    EXPECT_FALSE(res.value.chunk_grid.grid_detected); // 已跳过尾部 rectify_pano_by_chunk_grid
    EXPECT_FALSE(res.value.unrectified_pano_bgr.empty());
    // 校验拼接画布相对真实坐标精度误差 <= 2.5px
    const auto& origins = res.value.stitch.tile_origins_px;
    EXPECT_EQ(origins.size(), 4u);
    EXPECT_NEAR(origins[1].x - origins[0].x, static_cast<double>(dx_true), 2.5);
    EXPECT_NEAR(origins[2].y - origins[0].y, static_cast<double>(dy_true), 2.5);
    EXPECT_NEAR(origins[3].x - origins[0].x, static_cast<double>(dx_true), 2.5);
    EXPECT_NEAR(origins[3].y - origins[0].y, static_cast<double>(dy_true), 2.5);
}

PETIT_TEST(Nav100xSnowfieldMotionNotFrozenAndShoreSnapPreservesYaw) {
    using namespace petit::nav;

    // 1. 贴岸 1 格涉水吸附（set_position_preserving_yaw）严禁破坏刚用未吸附亚像素点反推的精确 camera_yaw。
    CalibrationData calib{};
    apply_bpp_metric_defaults(calib);
    PoseEstimator2D pe;
    pe.reset(12.65, 94.42, 0.0, 0.15, 25.0, /*yaw_known=*/false, /*has_anchor=*/true);
    // 沿 move_rel_deg=+90° 走 1.2s（~5.2 格）；真实相机朝向 -136.5°，则真实位移角 = -46.5°（向西北）。
    MotionCommand probe{1.20, true, false, 90.0, 1.0, 0.0, true, 0.0, false, true, 0.065};
    pe.predict_and_fuse(probe, nullptr, calib);
    const double true_cam = -136.5;
    const double move_rad = (true_cam + 90.0) * (3.14159265358979323846 / 180.0);
    const double raw_x = 12.65 + 4.5 * std::sin(move_rad);
    const double raw_y = 94.42 - 4.5 * std::cos(move_rad);
    pe.apply_map_anchor(raw_x, raw_y, -46.5, 0.20, 35.0, /*yaw_known=*/false);
    EXPECT_TRUE(pe.last_yaw_inferred());
    EXPECT_TRUE(std::abs(angle_diff_deg(pe.pose().yaw_deg, true_cam)) < 0.25);

    // 随后将位置吸附到整数陆地格心 (9.5, 90.5)：yaw_deg 与 last_yaw_inferred_ 必须纹丝不动！
    const double inferred_before = pe.pose().yaw_deg;
    pe.set_position_preserving_yaw(9.5, 90.5, 0.65);
    EXPECT_NEAR(pe.pose().x, 9.5, 1e-6);
    EXPECT_NEAR(pe.pose().y, 90.5, 1e-6);
    EXPECT_NEAR(pe.pose().sigma_xy, 0.65, 1e-6);
    EXPECT_NEAR(pe.pose().yaw_deg, inferred_before, 1e-6);
    EXPECT_TRUE(pe.last_yaw_inferred());
}
