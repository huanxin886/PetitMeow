#include "test_framework.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct V6PoseTempDir {
    fs::path path;
    explicit V6PoseTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> g_seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        path = fs::temp_directory_path() /
               ("petit_v6_pose_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq));
        fs::create_directories(path);
    }
    ~V6PoseTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class V6FakeClock final : public petit::IClock {
public:
    double t = 200.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class V6MockTouch final : public petit::ITouchBackend {
public:
    int ops = 0;
    int phone_clicks = 0;
    int map_close_clicks = 0;
    int map_swipes = 0;
    int joystick_ops = 0;
    bool phone_open = false;
    bool map_open = false;

    static bool near_pt(int x, int y, int tx, int ty, int tol = 8) {
        return std::abs(x - tx) <= tol && std::abs(y - ty) <= tol;
    }
    static bool is_joystick(int x, int y) {
        return std::hypot(static_cast<double>(x - 266), static_cast<double>(y - 523)) <= 135.0;
    }

    bool touch_down(int, int x, int y, int) override {
        ++ops;
        if (!map_open && is_joystick(x, y)) ++joystick_ops;
        return true;
    }
    bool touch_move(int, int x, int y, int) override {
        ++ops;
        if (!map_open && is_joystick(x, y)) ++joystick_ops;
        return true;
    }
    bool touch_up(int) override { ++ops; return true; }
    bool click(int x, int y, int, int) override {
        ++ops;
        if (near_pt(x, y, 62, 34)) {
            ++phone_clicks;
            phone_open = true;
            map_open = true;
        } else if (near_pt(x, y, 282, 516) || near_pt(x, y, 282, 570)) {
            phone_open = false;
            map_open = true;
        } else if (near_pt(x, y, 1212, 50)) {
            ++map_close_clicks;
            phone_open = false;
            map_open = false;
        } else if (near_pt(x, y, 83, 71)) {
            phone_open = false;
            map_open = false;
        }
        return true;
    }
    bool swipe(int x1, int y1, int, int, int, int, int) override {
        ++ops;
        if (!phone_open && map_open) ++map_swipes;
        if (!map_open && is_joystick(x1, y1)) ++joystick_ops;
        return true;
    }
};

class V6ScriptFrames final : public petit::IFrameSource {
public:
    explicit V6ScriptFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_(idx_++));
    }

private:
    std::function<petit::Image(int)> fn_;
    int idx_ = 0;
};

class V6ScriptOcr final : public petit::IOcrProvider {
public:
    explicit V6ScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

petit::Image make_solid(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void fill_rect_bgr(petit::Image& img, int x0, int y0, int w, int h,
                   std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int rx0 = std::max(0, x0);
    const int ry0 = std::max(0, y0);
    const int rx1 = std::min(img.width(), x0 + w);
    const int ry1 = std::min(img.height(), y0 + h);
    for (int y = ry0; y < ry1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = rx0; x < rx1; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

void draw_orange_arrow(petit::Image& img, double cx, double cy, double yaw_deg = 0.0) {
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
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
            const double c0 = cross(v0, v1, p);
            const double c1 = cross(v1, v2, p);
            const double c2 = cross(v2, v0, p);
            if ((c0 >= 0.0 && c1 >= 0.0 && c2 >= 0.0) || (c0 <= 0.0 && c1 <= 0.0 && c2 <= 0.0)) {
                row[x * 3 + 0] = 15;
                row[x * 3 + 1] = 135;
                row[x * 3 + 2] = 250;
            }
        }
    }
}

void draw_outlined_white_badge(petit::Image& img, const petit::Rect& box) {
    fill_rect_bgr(img, box.x - 2, box.y - 2, box.w + 4, box.h + 4, 24, 24, 24);
    for (int x = box.x + 3; x < box.right() - 3; x += 6) {
        fill_rect_bgr(img, x, box.y + 3, 2, std::max(4, box.h - 6), 248, 248, 248);
    }
}

petit::Image make_textured_map_canvas(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const double fx = static_cast<double>(x);
            const double fy = static_cast<double>(y);
            const double wave = 128.0 + 36.0 * std::sin(fx * 0.043 + fy * 0.029) +
                                28.0 * std::cos(fx * 0.089 - fy * 0.067) +
                                18.0 * std::sin((fx + fy) * 0.13);
            const std::uint32_t cell =
                static_cast<std::uint32_t>((x / 23) * 73856093u ^ (y / 23) * 19349663u);
            const double blk = static_cast<double>(cell % 37u) - 18.0;
            const int g = static_cast<int>(std::clamp(wave + blk + 14.0, 40.0, 225.0));
            const int b = static_cast<int>(std::clamp(wave - blk * 0.5 - 6.0, 35.0, 210.0));
            const int r = static_cast<int>(std::clamp(wave - blk * 0.3 - 14.0, 30.0, 200.0));
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::max(g, r + 12));
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    return img;
}

fs::path write_synthetic_island(const fs::path& pi_root,
                                const std::string& island_id,
                                const nav::GridData& grid,
                                const nav::CalibrationData& calib) {
    const auto dir_res = nav::island_dir_path(pi_root, island_id);
    EXPECT_TRUE(dir_res.ok());
    const fs::path idir = dir_res.value;
    fs::create_directories(idir);

    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "SynthIslandV6";
    meta.tile_size_px = grid.tile_size_px;
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.pano_w = static_cast<int>(std::lround(grid.width * grid.tile_size_px));
    meta.pano_h = static_cast<int>(std::lround(grid.height * grid.tile_size_px));
    meta.updated_at = 1770000000;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", calib).ok());
    const petit::Image synth_pano = make_textured_map_canvas(meta.pano_w, meta.pano_h);
    EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", synth_pano.view()).ok());
    nav::MapObject tree{};
    tree.id = "tree_0001";
    tree.species = "plain";
    tree.x = tree.trunk_x = 6.5;
    tree.y = tree.trunk_y = 6.5;
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {tree}).ok());
    nav::UserMapOverrides ov{};
    ov.island_id = island_id;
    ov.revision = 1;
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());
    return idir;
}

} // namespace

// ============================================================================
// 全画幅玩家定位、VO/位姿、统一 NavSession 返海与夜间 3D 树干
// ============================================================================

PETIT_TEST(V6PlayerLocatorFullScreenOffscreenAndCoastBearing) {
    // 1. 全画幅 1280x720 含南滩 y=520 亮橙三角检测。
    petit::Image map_img = make_solid(1280, 720, 75, 140, 82);
    draw_orange_arrow(map_img, 640.0, 520.0, 45.0);
    draw_orange_arrow(map_img, 320.0, 260.0, -90.0);
    const auto arrows = nav::detect_all_map_player_arrows(map_img.view(), 0.0, true);
    EXPECT_EQ(arrows.size(), std::size_t{2});
    bool saw_south = false;
    bool saw_west = false;
    for (const auto& a : arrows) {
        if (std::hypot(a.centroid_px.x - 640.0, a.centroid_px.y - 520.0) < 6.0) {
            saw_south = true;
            EXPECT_TRUE(std::abs(nav::angle_diff_deg(a.yaw_deg, 45.0)) < 12.0);
        }
        if (std::hypot(a.centroid_px.x - 320.0, a.centroid_px.y - 260.0) < 6.0) {
            saw_west = true;
            EXPECT_TRUE(std::abs(nav::angle_diff_deg(a.yaw_deg, -90.0)) < 12.0);
        }
    }
    EXPECT_TRUE(saw_south);
    EXPECT_TRUE(saw_west);

    // 2. 离屏小箭头：顶边 by=81（▲）与左下 x<54（◀）。
    petit::Image off_img = make_solid(1280, 720, 75, 140, 82);
    const petit::Rect top_name{600, 81, 64, 22};
    draw_outlined_white_badge(off_img, top_name);
    fill_rect_bgr(off_img, 623, 65, 15, 11, 22, 22, 22);
    for (int dy = 0; dy < 5; ++dy) {
        fill_rect_bgr(off_img, 630 - dy, 68 + dy, dy * 2 + 1, 1, 250, 250, 250);
    }
    // 左下 x<54 处 (22, 524) 深描边白色竖三角 ◀ (5x9，紧邻左下标签栏外侧 x<54 放行带) + 内侧浮空白字昵称条。
    fill_rect_bgr(off_img, 19, 517, 11, 15, 22, 22, 22);
    for (int dx = 0; dx < 5; ++dx) {
        fill_rect_bgr(off_img, 22 + dx, 524 - dx, 1, dx * 2 + 1, 250, 250, 250);
    }
    const petit::Rect left_name{34, 516, 44, 16};
    draw_outlined_white_badge(off_img, left_name);

    const nav::FullOcrCallback ocr_cb = [&](const petit::ImageView&, const petit::Rect&) {
        return std::vector<petit::OcrHit>{{"SynthNorth", top_name, 0.96}};
    };
    const auto offs = nav::detect_offscreen_arrows(off_img.view(), ocr_cb, "", "", true);
    bool saw_top_north = false;
    bool saw_bl_west = false;
    for (const auto& h : offs) {
        if (h.direction == nav::OffscreenDirection::North && h.dir_xy.y < -0.9) saw_top_north = true;
        if (h.direction == nav::OffscreenDirection::West && h.dir_xy.x < -0.9 && h.edge_px.x < 54.0) {
            saw_bl_west = true;
        }
    }
    EXPECT_TRUE(saw_top_north);
    EXPECT_TRUE(saw_bl_west);

    // 3. 投影有效区校验与扩扫网格钳位。
    petit::Image pano = make_solid(120, 80, 0, 0, 0);
    fill_rect_bgr(pano, 20, 20, 60, 40, 50, 120, 60);
    EXPECT_TRUE(nav::is_projected_pt_in_valid_pano(pano.view(), {45.0, 35.0}));
    EXPECT_FALSE(nav::is_projected_pt_in_valid_pano(pano.view(), {5.0, 5.0}));
    EXPECT_FALSE(nav::is_projected_pt_in_valid_pano(pano.view(), {-1.0, 35.0}));
    EXPECT_FALSE(nav::is_projected_pt_in_valid_pano(pano.view(), {std::numeric_limits<double>::quiet_NaN(), 35.0}));

    const auto c_lo = nav::clamp_reprobe_grid(1, 1);
    const auto c_hi = nav::clamp_reprobe_grid(15, 12);
    const auto c_ok = nav::clamp_reprobe_grid(5, 4);
    EXPECT_EQ(c_lo.first, 3);
    EXPECT_EQ(c_lo.second, 3);
    EXPECT_EQ(c_hi.first, 8);
    EXPECT_EQ(c_hi.second, 6);
    EXPECT_EQ(c_ok.first, 5);
    EXPECT_EQ(c_ok.second, 4);

    // 4. 外海方位角：内陆南侧有近距蓝色水潭，东侧边沿有重暗角外海 -> 必须忽略内陆潭指向正东 (+90°)。
    petit::Image coast_map = make_solid(1280, 720, 75, 145, 85);
    fill_rect_bgr(coast_map, 580, 330, 120, 90, 220, 110, 25);  // 更近但未触边的内陆水潭
    fill_rect_bgr(coast_map, 1080, 30, 200, 485, 42, 24, 10);   // 东侧触边重暗角深海
    const auto bearing = nav::find_nearest_map_coast_bearing(coast_map.view(), {640.0, 270.0});
    EXPECT_TRUE(bearing.has_value());
    EXPECT_TRUE(std::abs(nav::angle_diff_deg(*bearing, 90.0)) < 15.0);
}

PETIT_TEST(V6StallDetectorPoseInferenceAndSanitizeCalib) {
    // 1. StallDetector 绝不因 !vo.valid、match_failed 或超限跳变误判卡死。
    nav::StallDetector sd(5, 1.2, 0.15, 180.0);
    nav::VoObservation invalid_vo{};
    invalid_vo.valid = false;
    invalid_vo.texture_score = 0.8;
    for (int i = 0; i < 8; ++i) EXPECT_FALSE(sd.update(true, invalid_vo));
    EXPECT_EQ(sd.stuck_count(), 0);

    nav::VoObservation overstep_vo{};
    overstep_vo.valid = true;
    overstep_vo.texture_score = 0.8;
    overstep_vo.dx_px = 240.0;
    for (int i = 0; i < 8; ++i) EXPECT_FALSE(sd.update(true, overstep_vo));
    EXPECT_EQ(sd.stuck_count(), 0);

    nav::VoObservation stuck_vo{};
    stuck_vo.valid = true;
    stuck_vo.texture_score = 0.7;
    stuck_vo.dx_px = 0.2;
    stuck_vo.dy_px = 0.1;
    for (int i = 0; i < 4; ++i) EXPECT_FALSE(sd.update(true, stuck_vo));
    EXPECT_TRUE(sd.update(true, stuck_vo));

    // 2. PoseEstimator2D：!yaw_known 状态下直行后由真实位移反推 W 航向。
    nav::PoseEstimator2D est;
    nav::CalibrationData calib{};
    calib.v_walk = 3.0;
    est.reset(10.0, 10.0, 0.0, 0.25, 25.0, /*yaw_known=*/false);
    const nav::MotionCommand walk_cmd{0.5, true, false, 0.0, 1.0, 0.0};
    (void)est.predict_and_fuse(walk_cmd, nullptr, calib);
    (void)est.predict_and_fuse(walk_cmd, nullptr, calib);
    est.apply_map_anchor(13.0, 10.0, 0.0, 0.15, 3.0, /*yaw_known=*/false);
    EXPECT_TRUE(est.last_yaw_inferred());
    EXPECT_TRUE(est.pose().yaw_known);
    EXPECT_TRUE(std::abs(nav::angle_diff_deg(est.pose().yaw_deg, 90.0)) < 1.0);

    // 3. sanitize_calibration 清洗越界与 NaN 参数。
    nav::CalibrationData bad{};
    bad.v_walk = -3.0;
    bad.v_slow_walk = 99.0;
    bad.v_sprint = std::numeric_limits<double>::quiet_NaN();
    bad.deg_per_camera_px = 4.2;
    nav::sanitize_calibration(bad);
    EXPECT_TRUE(bad.v_walk >= 0.5 && bad.v_walk <= 8.0);
    EXPECT_TRUE(bad.v_slow_walk >= 0.25 && bad.v_slow_walk <= bad.v_walk + 1e-9);
    EXPECT_TRUE(bad.v_sprint >= bad.v_walk - 1e-9 && bad.v_sprint <= 12.0);
    EXPECT_TRUE(bad.deg_per_camera_px >= 0.08 && bad.deg_per_camera_px <= 0.45);
}

PETIT_TEST(V6NavProfilesPatrolWaypointsAndCoastNav) {
    // 1. 全部 10 种 NavTaskProfile 精确映射校验。
    EXPECT_EQ(nav::nav_profile_from_tag("woodcutting"), nav::NavTaskProfile::Woodcutting);
    EXPECT_EQ(nav::nav_profile_from_tag("coastal_fishing"), nav::NavTaskProfile::CoastalFishing);
    EXPECT_EQ(nav::nav_profile_from_tag("river_fishing"), nav::NavTaskProfile::RiverFishing);
    EXPECT_EQ(nav::nav_profile_from_tag("bazaar_fishing"), nav::NavTaskProfile::BazaarFishing);
    EXPECT_EQ(nav::nav_profile_from_tag("coastal_pickup"), nav::NavTaskProfile::CoastalPickup);
    EXPECT_EQ(nav::nav_profile_from_tag("bug_catch"), nav::NavTaskProfile::BugCatch);
    EXPECT_EQ(nav::nav_profile_from_tag("tongs"), nav::NavTaskProfile::TongsCatch);
    EXPECT_EQ(nav::nav_profile_from_tag("npc_chat"), nav::NavTaskProfile::NpcChat);
    EXPECT_EQ(nav::nav_profile_from_tag("navigate_to_coast"), nav::NavTaskProfile::NavigateToCoast);
    EXPECT_EQ(nav::nav_profile_from_tag("auto_navigate"), nav::NavTaskProfile::AutoNavigate);

    // 2. 合成岛屿：西侧外海 (gx<3) + 内陆窄河 (gx=12, gy=4..13, 木桥于 (12,8))。
    V6PoseTempDir tmp("profiles_coast");
    nav::GridData grid{};
    grid.width = 20;
    grid.height = 16;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    for (int gy = 0; gy < grid.height; ++gy) {
        for (int gx = 0; gx < 3; ++gx) grid.set(gx, gy, nav::GridCellKind::WaterDeep);
    }
    for (int gy = 4; gy <= 13; ++gy) grid.set(12, gy, nav::GridCellKind::NarrowRiver);
    grid.set(12, 8, nav::GridCellKind::Bridge);

    nav::CalibrationData calib{};
    calib.arrow_foot_offset_px = 0.0;
    calib.v_walk = 3.2;
    calib.deg_per_camera_px = 0.25;
    const std::string island_id = "synth_v6_coast_isle";
    (void)write_synthetic_island(tmp.path, island_id, grid, calib);

    V6FakeClock clk;
    V6MockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    // 3. 对比 coastal_fishing / tongs（外海岸环带）vs river_fishing（内陆河岸+木桥优先）。
    {
        V6ScriptFrames dummy_frames([](int) { return make_solid(1280, 720, 60, 120, 65); });
        petit::TaskContext ctx{};
        ctx.frames = &dummy_frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = island_id;
        opt.allow_initial_map_open = false;
        EXPECT_TRUE(ns.try_attach(ctx, "coastal_fishing", opt));

        const auto coastal_wps = ns.build_patrol_waypoints("coastal_fishing", 3, 24);
        const auto tongs_wps = ns.build_patrol_waypoints("tongs", 3, 24);
        const auto river_wps = ns.build_patrol_waypoints("river_fishing", 3, 24);
        EXPECT_TRUE(coastal_wps.size() >= std::size_t{2});
        EXPECT_TRUE(tongs_wps.size() >= std::size_t{2});
        EXPECT_TRUE(river_wps.size() >= std::size_t{2});
        for (const auto& wp : coastal_wps) EXPECT_EQ(wp.gx, 3);
        for (const auto& wp : tongs_wps) EXPECT_EQ(wp.gx, 3);
        for (const auto& wp : river_wps) EXPECT_TRUE(wp.gx >= 11 && wp.gx <= 13);
        EXPECT_TRUE(std::hypot(river_wps.front().center_x() - 12.5, river_wps.front().center_y() - 8.5) <= 1.6);
    }

    // 4a. navigate_to_coast_unified：当前画面已在海边 -> 零触摸直接到位。
    {
        const petit::Image beach_frame = make_solid(1280, 720, 215, 115, 25);
        V6ScriptFrames beach_frames([&](int) { return beach_frame; });
        tb.ops = 0;
        petit::TaskContext ctx{};
        ctx.frames = &beach_frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, false);
        EXPECT_TRUE(cres.ok);
        EXPECT_TRUE(cres.arrived);
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4b. NavSession::navigate_to_coast：内陆开局经缓存岛图外海 A* 抵达岸边并实拍见海确认。
    {
        petit::Image map_frame = make_textured_map_canvas(1280, 720);
        draw_orange_arrow(map_frame, 6.5 * 32.0, 6.5 * 32.0, 0.0);
        const petit::Image inland_frame = make_solid(1280, 720, 58, 128, 62);
        petit::Image shore_frame = make_solid(1280, 720, 115, 168, 200);
        fill_rect_bgr(shore_frame, 0, 80, 1280, 220, 195, 125, 18);
        nav::NavSession ns;
        V6ScriptFrames coast_frames([&](int) {
            if (tb.map_open) return map_frame;
            return (ns.active() && ns.pose().x <= 4.5) ? shore_frame : inland_frame;
        });
        V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            return {};
        });
        tb.ops = 0;
        tb.phone_clicks = 0;
        tb.map_close_clicks = 0;
        tb.joystick_ops = 0;
        tb.phone_open = false;
        tb.map_open = false;

        petit::TaskContext ctx{};
        ctx.frames = &coast_frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = true;
        opt.island_id = island_id;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        petit::VirtualJoystick joy(guard, mapper, clk);
        const auto cres = ns.navigate_to_coast(ctx, joy, 25.0, false);
        EXPECT_TRUE(cres.ok);
        EXPECT_TRUE(cres.arrived);
        EXPECT_TRUE(cres.used_cached_map);
        EXPECT_TRUE(tb.joystick_ops >= 1);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(V6NightTreeTrunkAndMapInitConfig) {
    // 1. 昼间向光暖棕树干（满足 H∈[5,26], S∈[20,145], V∈[24,198] 与强垂直边界梯度）。
    petit::Image day_img = make_solid(640, 360, 125, 195, 130);
    for (int y = 75; y < 295; ++y) {
        std::uint8_t* row = day_img.row(y);
        for (int x = 296; x < 344; ++x) {
            const int shade = ((x - 296) % 6 < 3) ? 0 : 12;
            row[x * 3 + 0] = static_cast<std::uint8_t>(56 + shade / 2);
            row[x * 3 + 1] = static_cast<std::uint8_t>(92 + shade);
            row[x * 3 + 2] = static_cast<std::uint8_t>(128 + shade);
        }
    }
    const auto day_hit = nav::detect_3d_tree_trunk(day_img.view());
    EXPECT_TRUE(day_hit.has_value());
    EXPECT_EQ(day_hit->kind, std::string("warm_bark"));
    EXPECT_NEAR(day_hit->cx, 320.0, 12.0);

    // 2. 暗夜低照度背光冷灰/暗树皮（中位亮度低，触发 lum_scale 暗夜自适应阈值）。
    petit::Image night_img = make_solid(640, 360, 86, 82, 74);
    for (int y = 75; y < 295; ++y) {
        std::uint8_t* row = night_img.row(y);
        for (int x = 296; x < 344; ++x) {
            const int grain = ((x - 296) % 6 < 3) ? 0 : 5;
            row[x * 3 + 0] = static_cast<std::uint8_t>(38 + grain);
            row[x * 3 + 1] = static_cast<std::uint8_t>(34 + grain);
            row[x * 3 + 2] = static_cast<std::uint8_t>(28 + grain);
        }
    }
    const auto night_hit = nav::detect_3d_tree_trunk(night_img.view());
    EXPECT_TRUE(night_hit.has_value());
    EXPECT_TRUE(night_hit->kind == "cool_bark" || night_hit->kind == "dark_bark");
    EXPECT_NEAR(night_hit->cx, 320.0, 12.0);

    // 3. IslandMapInitConfig / IslandMapUpdateConfig 默认值与 JSON 覆盖。
    const auto init_def = nav::IslandMapInitConfig::from_json("{}");
    EXPECT_EQ(init_def.sweep_mode, std::string("flat_grid"));
    EXPECT_TRUE(init_def.use_spherical_unwarp);

    const auto init_ovr = nav::IslandMapInitConfig::from_json(
        R"({"sweep_mode":"fixed_grid","use_spherical_unwarp":false,"grid_cols":4,"grid_rows":4})");
    EXPECT_EQ(init_ovr.sweep_mode, std::string("fixed_grid"));
    EXPECT_FALSE(init_ovr.use_spherical_unwarp);
    EXPECT_EQ(init_ovr.grid_cols, 4);

    const auto upd_ovr = nav::IslandMapUpdateConfig::from_json(
        R"({"sweep_mode":"fixed_grid","use_spherical_unwarp":false})");
    EXPECT_EQ(upd_ovr.sweep_mode, std::string("fixed_grid"));
    EXPECT_FALSE(upd_ovr.use_spherical_unwarp);
}

PETIT_TEST(V6RoundedMobileArrowMinEnclosingTriangleYaw) {
    // 1. 模拟实机 1280x720 略圆角东西向橙色三角（顶点略磨圆导致 hull/inscribed > 1.42，
    //    且最长边 e0 > e1 > e2 满足 r_short > r_long），验证最小外接三角与对称边比规则精确恢复 +90° / -90°。
    auto draw_rounded_arrow = [](petit::Image& img, double cx, double cy, double yaw_deg) {
        const double rad = yaw_deg * nav::kDegToRad;
        const double ux = std::sin(rad), uy = -std::cos(rad);
        const double rx = -uy, ry = ux;
        const double x0 = cx + ux * 14.0, y0 = cy + uy * 14.0;
        const double x1 = cx - ux * 10.0 - rx * 8.0, y1 = cy - uy * 10.0 - ry * 8.0;
        const double x2 = cx - ux * 10.0 + rx * 8.0, y2 = cy - uy * 10.0 + ry * 8.0;
        auto cross = [](double px, double py, double ax, double ay, double bx, double by) {
            return (px - bx) * (ay - by) - (ax - bx) * (py - by);
        };
        for (int y = static_cast<int>(cy) - 20; y <= static_cast<int>(cy) + 20; ++y) {
            if (y < 0 || y >= img.height()) continue;
            std::uint8_t* row = img.row(y);
            for (int x = static_cast<int>(cx) - 20; x <= static_cast<int>(cx) + 20; ++x) {
                if (x < 0 || x >= img.width()) continue;
                const double px = x + 0.5, py = y + 0.5;
                // 切去尖端 2.8px 圆角以复现实机锯齿圆角轮廓。
                if (std::hypot(px - x0, py - y0) < 2.8) continue;
                if (std::hypot(px - x1, py - y1) < 2.2) continue;
                if (std::hypot(px - x2, py - y2) < 2.2) continue;
                const double d1 = cross(px, py, x0, y0, x1, y1);
                const double d2 = cross(px, py, x1, y1, x2, y2);
                const double d3 = cross(px, py, x2, y2, x0, y0);
                const bool has_neg = (d1 < 0.0) || (d2 < 0.0) || (d3 < 0.0);
                const bool has_pos = (d1 > 0.0) || (d2 > 0.0) || (d3 > 0.0);
                if (!(has_neg && has_pos)) {
                    row[x * 3 + 0] = 15;
                    row[x * 3 + 1] = 128;
                    row[x * 3 + 2] = 255;
                }
            }
        }
    };

    petit::Image east_img = make_solid(1280, 720, 120, 185, 115);
    draw_rounded_arrow(east_img, 640.0, 320.0, 90.0);
    const auto ehits = nav::detect_all_map_player_arrows(east_img.view());
    EXPECT_EQ(ehits.size(), std::size_t{1});
    EXPECT_TRUE(std::abs(nav::angle_diff_deg(ehits[0].yaw_deg, 90.0)) < 12.0);

    petit::Image west_img = make_solid(1280, 720, 120, 185, 115);
    draw_rounded_arrow(west_img, 640.0, 320.0, -90.0);
    const auto whits = nav::detect_all_map_player_arrows(west_img.view());
    EXPECT_EQ(whits.size(), std::size_t{1});
    EXPECT_TRUE(std::abs(nav::angle_diff_deg(whits[0].yaw_deg, -90.0)) < 12.0);

    // 正方形（min_enc/hull = 2.00）与正圆（1.654）仍被 1.45 门限严格拒绝。
    petit::Image decoys = make_solid(1280, 720, 120, 185, 115);
    fill_rect_bgr(decoys, 400, 260, 20, 20, 15, 128, 255);
    for (int y = 260; y <= 284; ++y) {
        for (int x = 700; x <= 724; ++x) {
            if (std::hypot(x - 712.0, y - 272.0) <= 11.0) {
                std::uint8_t* p = decoys.ptr(x, y);
                p[0] = 15;
                p[1] = 128;
                p[2] = 255;
            }
        }
    }
    EXPECT_TRUE(nav::detect_all_map_player_arrows(decoys.view()).empty());
}

PETIT_TEST(V6MultiTilePanoViewportProjectionAndPannedReprobe) {
    // 1. 构造 2200x1500 多瓦片富纹理全景画布（非周期空间纹理，模拟真实岛屿地貌）。
    auto fill_island_texture = [](petit::Image& img) {
        for (int y = 0; y < img.height(); ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < img.width(); ++x) {
                const double fx = static_cast<double>(x);
                const double fy = static_cast<double>(y);
                const double v = 120.0 + 36.0 * std::sin(fx * 0.031 + fy * 0.017) +
                                 28.0 * std::cos(fx * 0.013 - fy * 0.043) +
                                 22.0 * std::sin((fx * fx * 1e-5) + fy * 0.029);
                const double g = std::clamp(v + 32.0, 20.0, 240.0);
                const double r = std::clamp(v - 10.0 + 18.0 * std::sin(fx * 0.007), 20.0, 240.0);
                const double b = std::clamp(v - 18.0 + 16.0 * std::cos(fy * 0.009), 20.0, 240.0);
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
        // 在画布各象限散布独特非重复地标色块，确保全图配准唯一。
        const struct Landmark { int x, y, w, h; std::uint8_t b, g, r; } lms[] = {
            {320, 240, 74, 46, 205, 165, 60},
            {1180, 260, 62, 58, 70, 210, 150},
            {440, 960, 88, 52, 85, 110, 200},
            {1540, 980, 76, 54, 65, 205, 160},
            {1720, 1140, 68, 48, 195, 145, 75},
            {1380, 820, 56, 66, 95, 140, 210},
        };
        for (const auto& lm : lms) {
            fill_rect_bgr(img, lm.x, lm.y, lm.w, lm.h, lm.b, lm.g, lm.r);
        }
    };

    petit::Image pano(2200, 1500, petit::PixelFormat::BGR24, 0);
    fill_island_texture(pano);

    // 2. 东南平移后视口 reprobe_player_on_map：第 1 帧位于中心无玩家，拖图后第 2 帧位于 (1020, 720) 视口，
    //    屏幕局部坐标 (520, 340) 的玩家脚底必须被精确配准回全景画布 (1540, 1060)！
    constexpr int kPanOx = 1020;
    constexpr int kPanOy = 720;
    petit::Image center_view = petit::Image::from_view(pano.subview({460, 390, 1280, 720}));
    petit::Image se_view = petit::Image::from_view(pano.subview({kPanOx, kPanOy, 1280, 720}));
    draw_orange_arrow(se_view, 520.0, 322.0, 0.0); // yaw=0° -> foot_px ≈ (520, 340)

    nav::IslandMeta meta{};
    meta.island_id = "multi_tile_se_test";
    meta.tile_size_px = 32.0;
    meta.pano_w = pano.width();
    meta.pano_h = pano.height();
    meta.grid_w = pano.width() / 32;
    meta.grid_h = pano.height() / 32;
    meta.use_spherical_unwarp = false;

    V6FakeClock clk;
    V6MockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
    petit::CoordMapper mapper(1280, 720);
    V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (tb.phone_open && roi == mapper.roi("phone_apps")) {
            return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
        }
        if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
            return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
        }
        return {};
    });
    const petit::Image world_view = make_solid(1280, 720, 62, 126, 68);
    V6ScriptFrames frames([&](int) {
        if (!tb.map_open) return world_view;
        return (tb.map_swipes == 0) ? center_view : se_view;
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::Pose2D pred{};
    pred.x = static_cast<double>(kPanOx + 520) / 32.0;
    pred.y = static_cast<double>(kPanOy + 340) / 32.0;
    nav::CalibrationData calib{};
    bool opened = false;
    const auto hit = nav::reprobe_player_on_map(ctx, meta, pred, calib, true, 0.0, &opened, pano.view());
    EXPECT_TRUE(opened);
    EXPECT_TRUE(hit.has_value());
    EXPECT_EQ(tb.map_close_clicks, 1);
    EXPECT_NEAR(hit->foot_px.x, static_cast<double>(kPanOx + 520), 6.0);
    EXPECT_NEAR(hit->foot_px.y, static_cast<double>(kPanOy + 340), 6.0);

    // 3. 球面反投影模式（use_spherical_unwarp=true）：验证 project_map_hit_to_pano_px 叠加球面投影 + 视口平移。
    petit::Image raw1280(1280, 720, petit::PixelFormat::BGR24, 0);
    fill_island_texture(raw1280);
    const nav::SphericalUnwarpSpec spec{};
    const nav::SphericalRemapLut lut = nav::build_spherical_remap_lut(1280, 720, spec);
    const petit::Image unwarped = nav::unwarp_spherical_bgr(raw1280.view(), lut);
    constexpr int kSphOx = 480;
    constexpr int kSphOy = 310;
    petit::Image sph_pano(2048, 1200, petit::PixelFormat::BGR24, 0);
    fill_island_texture(sph_pano);
    for (int y = 0; y < unwarped.height(); ++y) {
        const std::uint8_t* sr = unwarped.row(y);
        std::uint8_t* dr = sph_pano.row(kSphOy + y) + static_cast<std::size_t>(kSphOx) * 3u;
        for (int x = 0; x < unwarped.width(); ++x) {
            if (sr[x * 3 + 0] > 4 || sr[x * 3 + 1] > 4 || sr[x * 3 + 2] > 4) {
                dr[x * 3 + 0] = sr[x * 3 + 0];
                dr[x * 3 + 1] = sr[x * 3 + 1];
                dr[x * 3 + 2] = sr[x * 3 + 2];
            }
        }
    }
    petit::Image raw_with_arrow = raw1280.clone();
    draw_orange_arrow(raw_with_arrow, 640.0, 290.0, 0.0);
    const auto screen_hits = nav::detect_all_map_player_arrows(raw_with_arrow.view());
    EXPECT_EQ(screen_hits.size(), std::size_t{1});
    const auto exp_u = nav::project_frame_pt_to_unwarped(
        screen_hits[0].foot_px.x, screen_hits[0].foot_px.y, lut, spec);
    EXPECT_TRUE(exp_u.has_value());

    nav::IslandMeta sph_meta = meta;
    sph_meta.pano_w = sph_pano.width();
    sph_meta.pano_h = sph_pano.height();
    sph_meta.use_spherical_unwarp = true;
    const auto proj = nav::project_map_hit_to_pano_px(
        raw_with_arrow.view(), screen_hits[0], sph_pano.view(), sph_meta);
    EXPECT_TRUE(proj.has_value());
    EXPECT_NEAR(proj->foot_px.x, exp_u->x + kSphOx, 4.0);
    EXPECT_NEAR(proj->foot_px.y, exp_u->y + kSphOy, 4.0);
}

PETIT_TEST(V6PoseAnchorRejectsNonForwardStrafeAndBackoffYawOverwrite) {
    nav::CalibrationData calib{};
    nav::sanitize_calibration(calib);

    // 1. 倒退脱困（move_rel_deg = 180°）后开图纠偏（实机橙箭头会随身体翻成 180°）：
    //    严禁把身体箭头 180° 误当相机朝向，应经 real_bearing - pred_bearing 反推回真实 camera_yaw = 0°！
    {
        nav::PoseEstimator2D pe;
        pe.reset(10.0, 10.0, 0.0, 0.2, 3.0, /*yaw_known=*/true);
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand cmd{};
            cmd.dt_s = 0.25;
            cmd.moving = true;
            cmd.move_rel_deg = 180.0;
            cmd.move_magnitude = 1.0;
            pe.predict_and_fuse(cmd, nullptr, calib);
        }
        pe.apply_map_anchor(10.0, 12.4, 180.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(pe.pose().yaw_known);
        EXPECT_NEAR(pe.pose().yaw_deg, 0.0, 1e-6);
    }

    // 2. 横移绕障（move_rel_deg = +90°）位移不足未触发位移反推 -> 核心防反走锁生效，严禁用身体箭头 +90° 覆写 pose_.yaw_deg！
    {
        nav::PoseEstimator2D pe;
        pe.reset(10.0, 10.0, 0.0, 0.2, 3.0, /*yaw_known=*/true);
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand cmd{};
            cmd.dt_s = 0.25;
            cmd.moving = true;
            cmd.move_rel_deg = 90.0;
            cmd.move_magnitude = 1.0;
            pe.predict_and_fuse(cmd, nullptr, calib);
        }
        pe.apply_map_anchor(10.2, 10.0, 90.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_FALSE(pe.last_yaw_inferred());
        EXPECT_TRUE(pe.pose().yaw_known);
        EXPECT_NEAR(pe.pose().yaw_deg, 0.0, 1e-6);
    }

    // 3. 航向未知 + 横移（move_rel_deg = -90°）且实际向西移动 2.4 格：
    //    利用 pred_bearing(-90°) 与 real_bearing(-90°) 差值精确反推唯一相机朝向 0.0°，绝不把 -90° 轨迹角当相机朝向！
    {
        nav::PoseEstimator2D pe;
        pe.reset(10.0, 10.0, 0.0, 0.2, 35.0, /*yaw_known=*/false);
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand cmd{};
            cmd.dt_s = 0.25;
            cmd.moving = true;
            cmd.move_rel_deg = -90.0;
            cmd.move_magnitude = 1.0;
            pe.predict_and_fuse(cmd, nullptr, calib);
        }
        pe.apply_map_anchor(7.6, 10.0, -90.0, 0.15, 35.0, /*yaw_known=*/false);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(pe.pose().yaw_known);
        EXPECT_NEAR(pe.pose().yaw_deg, 0.0, 1e-6);
    }
}

PETIT_TEST(V6MapUpdateRefusesOverwriteOnAlignmentFailure) {
    V6PoseTempDir tmp("upd_align_guard");
    const std::string island_id = "align_guard_isle";
    const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
    fs::create_directories(idir);

    // 写入既有有效缓存（带独特纹理 pano_rect.png + 哨兵像素 + rev=9 user_overrides.json）。
    petit::Image old_pano = make_solid(320, 180, 238, 240, 242);
    fill_rect_bgr(old_pano, 40, 30, 80, 60, 45, 165, 55);
    fill_rect_bgr(old_pano, 190, 90, 70, 50, 195, 150, 55);
    old_pano.ptr(10, 10)[0] = 77;
    old_pano.ptr(10, 10)[1] = 88;
    old_pano.ptr(10, 10)[2] = 99;
    EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", old_pano.view()).ok());

    nav::IslandMeta old_meta{};
    old_meta.island_id = island_id;
    old_meta.tile_size_px = 32.0;
    old_meta.pano_w = 320;
    old_meta.pano_h = 180;
    old_meta.grid_w = 10;
    old_meta.grid_h = 6;
    old_meta.updated_at = 1700000123LL;
    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", old_meta).ok());

    nav::GridData gd{};
    gd.width = 10;
    gd.height = 6;
    gd.tile_size_px = 32.0;
    gd.cells.assign(60u, static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", gd, true).ok());
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());

    nav::UserMapOverrides old_ov{};
    old_ov.revision = 9;
    old_ov.island_id = island_id;
    old_ov.excluded_ids = {"protect_me"};
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", old_ov).ok());

    // 喂入完全无关且无纹理纯色帧（配准必失败）：必须返回 false 且完整保留既有缓存与 user_overrides！
    petit::Image unrelated = make_solid(320, 180, 120, 120, 120);
    V6FakeClock clk;
    V6MockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
    petit::CoordMapper mapper(1280, 720);
    V6ScriptFrames frames([&](int) { return unrelated; });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    nav::IslandMapUpdateConfig ucfg{};
    ucfg.pi_root = tmp.path;
    ucfg.island_id = island_id;
    ucfg.grid_cols = 1;
    ucfg.grid_rows = 1;
    ucfg.assume_min_zoom = true;
    EXPECT_FALSE(petit::run_island_map_update(ctx, ucfg));

    const auto pano_after = petit::load_png_file(idir / "pano_rect.png");
    const auto meta_after = nav::load_island_meta(idir / "pano_meta.json");
    const auto ov_after = nav::load_user_overrides(idir / "user_overrides.json");
    EXPECT_TRUE(pano_after.ok() && meta_after.ok() && ov_after.ok());
    EXPECT_EQ(pano_after.value.ptr(10, 10)[0], static_cast<std::uint8_t>(77));
    EXPECT_EQ(pano_after.value.ptr(10, 10)[1], static_cast<std::uint8_t>(88));
    EXPECT_EQ(pano_after.value.ptr(10, 10)[2], static_cast<std::uint8_t>(99));
    EXPECT_EQ(meta_after.value.updated_at, std::int64_t{1700000123LL});
    EXPECT_EQ(ov_after.value.revision, std::int64_t{9});
}

PETIT_TEST(V6CoastNavigatorSurfAntiWallAndStopSafety) {
    // 1. Tier 1 白浪扩展防空气墙：原始海面仅 ~5.6% (<0.14 且 >=0.02)，但紧贴连通冷白浪覆盖前向走廊 ->
    //    零触控直接判定已到海边，严禁继续直走顶白浪空气墙。
    {
        petit::Image surf_shore = make_solid(1280, 720, 115, 168, 200); // 暖干沙滩
        fill_rect_bgr(surf_shore, 420, 140, 440, 118, 195, 125, 18);    // 原始深海 ~5.6%
        fill_rect_bgr(surf_shore, 460, 258, 360, 160, 235, 232, 225);   // 连通冷白浪覆盖前向走廊 (540..740, 230..410)

        const auto raw_oc = petit::segment_open_ocean(surf_shore.view());
        EXPECT_TRUE(raw_oc.ocean_ratio >= 0.02 && raw_oc.ocean_ratio < 0.14);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return surf_shore; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, false);
        EXPECT_TRUE(cres.ok);
        EXPECT_TRUE(cres.arrived);
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. guarded_walk_to_ocean 地平线直走途中遇到白浪走廊 -> 首步早停，不空耗 2.2s 顶墙。
    {
        petit::Image horizon_frame = make_solid(1280, 720, 115, 168, 200);
        fill_rect_bgr(horizon_frame, 200, 16, 880, 100, 195, 125, 18); // 顶部远海 ~9.5%（horizon >= 0.08, raw < 0.14）

        petit::Image surf_arrived = make_solid(1280, 720, 115, 168, 200);
        fill_rect_bgr(surf_arrived, 420, 140, 440, 118, 195, 125, 18);
        fill_rect_bgr(surf_arrived, 460, 258, 360, 160, 235, 232, 225);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int cap_idx = 0;
        V6ScriptFrames frames([&](int) { return (cap_idx++ == 0) ? horizon_frame : surf_arrived; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, false);
        EXPECT_TRUE(cres.ok);
        EXPECT_TRUE(cres.arrived);
        EXPECT_TRUE(tb.joystick_ops >= 1);
        EXPECT_TRUE(cap_idx <= 3);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 停止信号安全退出：开局已停止零动作 + 守卫直走中途停止安全释放摇杆不发多余动作。
    {
        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([](int) { return make_solid(1280, 720, 58, 128, 62); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.is_stopping = []() { return true; };

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, true);
        EXPECT_FALSE(cres.ok);
        EXPECT_FALSE(cres.arrived);
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }
    {
        petit::Image horizon_frame = make_solid(1280, 720, 115, 168, 200);
        fill_rect_bgr(horizon_frame, 200, 16, 880, 100, 195, 125, 18);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        int cap_idx = 0;
        V6ScriptFrames frames([&](int) {
            if (++cap_idx >= 2) stop_flag = true;
            return horizon_frame;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, true);
        EXPECT_FALSE(cres.ok);
        EXPECT_FALSE(cres.arrived);
        EXPECT_EQ(tb.phone_clicks, 0); // 停止后严禁继续进入 Tier 3 开图
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(V6NavSessionOnlineSpeedEmaConvergenceAndRejectGuards) {
    V6PoseTempDir tmp("online_speed_ema");
    nav::GridData grid{};
    grid.width = 40;
    grid.height = 22;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));

    auto run_reprobe_scenario = [&](const std::string& island_id,
                                    double init_v_walk,
                                    double init_dpp,
                                    double true_v_walk,
                                    double true_dpp,
                                    bool test_cam_drag,
                                    std::vector<double>& out_v_hist,
                                    double& out_dpp,
                                    std::vector<std::string>& out_logs) -> fs::path {
        nav::CalibrationData calib{};
        calib.v_walk = init_v_walk;
        calib.v_sprint = std::max(init_v_walk * 1.5, 4.8);
        calib.v_slow_walk = std::min(init_v_walk * 0.55, init_v_walk);
        calib.deg_per_camera_px = init_dpp;
        calib.arrow_foot_offset_px = 0.0;
        const fs::path idir = write_synthetic_island(tmp.path, island_id, grid, calib);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        double cur_x_tiles = 6.5;
        // 避开实测左下「友邻/设施/房屋」胶囊 UI 排除区 (x=68..545, y=469..537)，保持在真实可见空地。
        double cur_y_tiles = 10.5;
        double cur_yaw_deg = 90.0; // 正东 (+x)

        auto make_map_frame = [&]() -> petit::Image {
            petit::Image img = make_textured_map_canvas(1280, 720);
            draw_orange_arrow(img, cur_x_tiles * 32.0, cur_y_tiles * 32.0, cur_yaw_deg);
            return img;
        };
        const petit::Image world_frame = make_solid(1280, 720, 62, 126, 68);
        V6ScriptFrames frames([&](int) { return tb.map_open ? make_map_frame() : world_frame; });
        V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;
        ctx.log = [&](std::string_view line) { out_logs.emplace_back(line); };

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = island_id;
        opt.allow_initial_map_open = true;
        opt.min_reprobe_interval_s = 0.0;
        EXPECT_TRUE(ns.try_attach(ctx, "woodcutting", opt));
        EXPECT_NEAR(ns.calibration().v_walk, init_v_walk, 1e-6);

        const petit::Image empty_img;
        for (int round = 0; round < 3; ++round) {
            if (test_cam_drag && round == 0) {
                // 单向水平拉镜 +80px：真实转角 = 80 * true_dpp，测试 deg_per_camera_px 同步收敛。
                constexpr double kDragPx = 80.0;
                (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.0, false, false, 0.0, 0.0, kDragPx});
                cur_yaw_deg = nav::normalize_angle_deg(cur_yaw_deg + kDragPx * true_dpp);
            }
            // 直行 1.0s（4 拍 × 0.25s），真实沿 cur_yaw_deg 前进 true_v_walk * 1.0 tiles。
            for (int step = 0; step < 4; ++step) {
                (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 0.0, 1.0, 0.0});
                clk.sleep_s(0.25);
            }
            const double rad = cur_yaw_deg * nav::kDegToRad;
            cur_x_tiles += true_v_walk * 1.0 * std::sin(rad);
            cur_y_tiles += -true_v_walk * 1.0 * std::cos(rad);
            EXPECT_TRUE(ns.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true));
            out_v_hist.push_back(ns.calibration().v_walk);
        }
        out_dpp = ns.calibration().deg_per_camera_px;
        return idir;
    };

    // 1. 初始 v_walk 偏高 50%（4.5 vs 真实 3.0）且 deg_per_camera_px 偏高（0.25 vs 真实 0.20）：
    //    3 次锚定后 v_walk 单调下降收敛至 3.0、deg_per_camera_px 下降收敛、落盘持久化且发射无 PII METRIC。
    {
        std::vector<double> vh;
        std::vector<std::string> logs;
        double final_dpp = 0.25;
        const fs::path idir = run_reprobe_scenario(
            "synth_ema_high_50", 4.5, 0.25, 3.0, 0.20, true, vh, final_dpp, logs);
        EXPECT_EQ(vh.size(), std::size_t{3});
        EXPECT_TRUE(vh[0] < 4.5 && vh[1] < vh[0] && vh[2] < vh[1]);
        EXPECT_TRUE(vh[2] > 3.0 && std::abs(vh[2] - 3.0) < 0.70);
        EXPECT_TRUE(final_dpp < 0.25 && final_dpp >= 0.20);

        const auto persisted = nav::load_calibration(idir / "calibration.json");
        EXPECT_TRUE(persisted.ok());
        EXPECT_NEAR(persisted.value.v_walk, vh[2], 1e-4);
        EXPECT_NEAR(persisted.value.deg_per_camera_px, final_dpp, 1e-4);

        bool saw_speed_metric = false;
        for (const auto& line : logs) {
            EXPECT_TRUE(line.find("synth_ema_high_50") == std::string::npos);
            if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) {
                const auto jp = petit::parse_json(line.substr(17));
                EXPECT_TRUE(jp.ok() && jp.value.is_object());
                EXPECT_TRUE(jp.value.contains("pred_dist"));
                EXPECT_TRUE(jp.value.contains("actual_dist"));
                EXPECT_TRUE(jp.value.contains("speed_ratio"));
                EXPECT_TRUE(jp.value.contains("v_walk"));
                EXPECT_TRUE(jp.value.contains("deg_per_camera_px"));
                const auto* idv = jp.value.find("island_id");
                EXPECT_TRUE(idv != nullptr && idv->is_string() && idv->as_string().rfind("isle_", 0) == 0);
                saw_speed_metric = true;
            }
        }
        EXPECT_TRUE(saw_speed_metric);
    }

    // 2. 初始 v_walk 偏低 40%（1.8 vs 真实 3.0）：3 次锚定后严格单调上升逼近真实 3.0。
    {
        std::vector<double> vh;
        std::vector<std::string> logs;
        double final_dpp = 0.25;
        (void)run_reprobe_scenario("synth_ema_low_40", 1.8, 0.25, 3.0, 0.25, false, vh, final_dpp, logs);
        EXPECT_EQ(vh.size(), std::size_t{3});
        EXPECT_TRUE(vh[0] > 1.8 && vh[1] > vh[0] && vh[2] > vh[1]);
        EXPECT_TRUE(vh[2] < 3.0 && vh[2] > 2.35);
    }

    // 3. 卡死与折返污染拒收守卫：stalled / 180° 折返 / 90° L 形绕障 / 过短位移(<1.2)均不得修改 v_walk。
    {
        nav::CalibrationData calib{};
        calib.v_walk = 3.2;
        calib.deg_per_camera_px = 0.25;
        calib.arrow_foot_offset_px = 0.0;
        const std::string gid = "synth_ema_guard";
        (void)write_synthetic_island(tmp.path, gid, grid, calib);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        double cur_x = 10.5;
        double cur_y = 10.5;
        auto make_map_frame = [&]() -> petit::Image {
            petit::Image img = make_textured_map_canvas(1280, 720);
            draw_orange_arrow(img, cur_x * 32.0, cur_y * 32.0, 90.0);
            return img;
        };
        const petit::Image world_frame = make_solid(1280, 720, 62, 126, 68);
        V6ScriptFrames frames([&](int) { return tb.map_open ? make_map_frame() : world_frame; });
        V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = gid;
        opt.allow_initial_map_open = true;
        opt.min_reprobe_interval_s = 0.0;
        EXPECT_TRUE(ns.try_attach(ctx, "woodcutting", opt));

        const petit::Image empty_img;
        // 3a. 卡死触发 reprobe：即便位移异常也不得污染 v_walk。
        for (int i = 0; i < 4; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 0.0, 1.0, 0.0});
        }
        cur_x += 1.6;
        EXPECT_TRUE(ns.maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false, /*force=*/true));
        EXPECT_NEAR(ns.calibration().v_walk, 3.2, 1e-9);

        // 3b. 180° 折返（前行 1.2s + 倒退 0.5s，straightness ≈ 0.41 < 0.85）：拒收。
        for (int i = 0; i < 4; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.30, true, false, 0.0, 1.0, 0.0});
        }
        for (int i = 0; i < 2; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 180.0, 1.0, 0.0});
        }
        cur_x += 2.2;
        EXPECT_TRUE(ns.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true));
        EXPECT_NEAR(ns.calibration().v_walk, 3.2, 1e-9);

        // 3c. 90° L 形绕障（前行 1.0s + 右横移 1.0s，straightness ≈ 0.707 < 0.85）：拒收。
        for (int i = 0; i < 4; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 0.0, 1.0, 0.0});
        }
        for (int i = 0; i < 4; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 90.0, 1.0, 0.0});
        }
        cur_x += 3.0;
        cur_y += 3.0;
        EXPECT_TRUE(ns.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true));
        EXPECT_NEAR(ns.calibration().v_walk, 3.2, 1e-9);

        // 3d. 过短位移（dist_actual = 0.8 < 1.2）：拒收。
        for (int i = 0; i < 2; ++i) {
            (void)ns.record_motion(empty_img, empty_img, nav::MotionCommand{0.25, true, false, 0.0, 1.0, 0.0});
        }
        cur_x += 0.8;
        EXPECT_TRUE(ns.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true));
        EXPECT_NEAR(ns.calibration().v_walk, 3.2, 1e-9);
    }
}

PETIT_TEST(NavSessionKeepHoldingConcurrentYawFollowAndArcJoystick) {
    struct MultiTouchTrace final : public petit::ITouchBackend {
        int c0_downs = 0;
        int c0_moves = 0;
        int c0_ups = 0;
        int c1_downs = 0;
        int c1_while_c0_down = 0;
        bool c0_active = false;
        double c1_dx_sum = 0.0;
        int c1_x0 = 0;
        int c1_x1 = 0;
        bool c1_active = false;

        bool touch_down(int c, int x, int, int) override {
            if (c == 0) {
                ++c0_downs;
                c0_active = true;
            } else if (c == 1) {
                ++c1_downs;
                c1_active = true;
                c1_x0 = c1_x1 = x;
                if (c0_active) ++c1_while_c0_down;
            }
            return true;
        }
        bool touch_move(int c, int x, int, int) override {
            if (c == 0) ++c0_moves;
            if (c == 1 && c1_active) c1_x1 = x;
            return true;
        }
        bool touch_up(int c) override {
            if (c == 0) {
                ++c0_ups;
                c0_active = false;
            } else if (c == 1 && c1_active) {
                c1_dx_sum += static_cast<double>(c1_x1 - c1_x0);
                c1_active = false;
            }
            return true;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    // 1. VirtualJoystick::push 在已按住且角度差 <=110° 时走 2 步极短弧线过渡（不抬指）。
    {
        V6FakeClock clk;
        MultiTouchTrace tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);

        EXPECT_TRUE(stick.push(-petit::VirtualJoystick::kPi * 0.5, 1.0));
        const int moves_before = tb.c0_moves;
        const int ups_before = tb.c0_ups;
        EXPECT_TRUE(stick.push(-petit::VirtualJoystick::kPi * 0.25, 1.0)); // +45° <= 110°
        EXPECT_EQ(tb.c0_ups, ups_before);                                  // 零抬指
        EXPECT_TRUE((tb.c0_moves - moves_before) >= 3);                    // 2 步弧线过渡 + 终点
        stick.release_all();
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. NavSession::step_along_path(..., keep_holding=true)：
    //    连续推杆不抬指（c0_ups==0）+ 40° 偏航角并发触发 contact 1 相机偏航跟随。
    V6PoseTempDir tmp("keep_hold_yaw");
    nav::GridData grid{};
    grid.width = 24;
    grid.height = 16;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    nav::CalibrationData calib{};
    calib.v_walk = 3.0;
    calib.deg_per_camera_px = 0.25;
    calib.arrow_foot_offset_px = 0.0;
    const std::string island_id = "synth_keep_hold_01";
    (void)write_synthetic_island(tmp.path, island_id, grid, calib);

    V6FakeClock clk;
    MultiTouchTrace tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    const petit::Image world_frame = make_solid(320, 180, 62, 126, 68);
    V6ScriptFrames frames([&](int) { return world_frame; });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp.path;

    nav::NavSession ns;
    nav::NavSessionOptions opt{};
    opt.island_id = island_id;
    opt.allow_initial_map_open = false;
    EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
    // 起始位于 (4.5, 10.5)，初始朝向 yaw=60°，目标在正东 (14.5, 10.5)（desired_yaw=90°，yaw_err=+30° ∈ (10°, 38°]）。
    ns.pose_estimator_mut().reset(4.5, 10.5, 60.0, 0.2, 3.0, true);

    std::vector<nav::TileCoord> path;
    for (int gx = 4; gx <= 14; ++gx) path.push_back({gx, 10});

    petit::VirtualJoystick joy(guard, mapper, clk);
    petit::Image cur;
    {
        petit::MoveReleaseGuard mg(&joy);
        const bool arrived = ns.step_along_path(
            ctx, joy, world_frame, cur, path, /*max_steps=*/3, "to_coast", /*keep_holding=*/true);
        EXPECT_FALSE(arrived);               // 尚未抵达终点 (14.5, 10.5)
        EXPECT_TRUE(guard.is_pressed(0));    // keep_holding=true：尾部未松开左摇杆！
        EXPECT_EQ(tb.c0_ups, 0);             // 全程 0 次抬指，彻底消除一顿一顿
        EXPECT_TRUE(tb.c1_while_c0_down >= 1); // 并发 contact 1 相机偏航跟随发生在 contact 0 按住期间
        EXPECT_TRUE(tb.c1_dx_sum > 20.0);    // 朝正向 (+40°) 柔和追正相机
    }
    EXPECT_EQ(guard.active_count(), 0); // MoveReleaseGuard RAII 离开作用域必然释放左摇杆
}

PETIT_TEST(EnsureIslandMapReadyRebuildsZeroOceanCacheOnce) {
    V6PoseTempDir tmp("zero_ocean_rebuild");
    nav::GridData no_ocean_grid{};
    no_ocean_grid.width = 16;
    no_ocean_grid.height = 12;
    no_ocean_grid.tile_size_px = 32.0;
    no_ocean_grid.cells.assign(static_cast<std::size_t>(no_ocean_grid.width * no_ocean_grid.height),
                               static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    nav::CalibrationData calib{};
    const std::string island_id = "synth_zero_ocean_01";
    (void)write_synthetic_island(tmp.path, island_id, no_ocean_grid, calib);

    V6FakeClock clk;
    V6MockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    const petit::Image world_frame = make_solid(320, 180, 62, 126, 68);
    V6ScriptFrames frames([&](int) { return world_frame; });

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp.path;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    nav::NavSession ns;
    nav::NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.island_id = island_id;
    opt.allow_initial_map_open = true;

    bool attempted = false;
    // 旧图 WaterDeep == 0：第一次必须检测到无外海废图并尝试自动建图，attempted 置为 true；
    const bool r1 = petit::ensure_island_map_ready(ctx, ns, "coastal_fishing", opt, /*require_valid_ocean=*/true, &attempted);
    EXPECT_FALSE(r1);
    EXPECT_TRUE(attempted);
    EXPECT_EQ(petit::count_water_deep_cells(ns.grid()), 0);
    bool logged_zero_ocean = false;
    for (const auto& l : logs) {
        if (l.find("外海格数为 0") != std::string::npos) logged_zero_ocean = true;
    }
    EXPECT_TRUE(logged_zero_ocean);

    // 同一次任务内第二次调用：attempted==true 必须直接短路返回 false，绝不反复重扫！
    const int ops_after_first = tb.ops;
    const bool r2 = petit::ensure_island_map_ready(ctx, ns, "coastal_fishing", opt, /*require_valid_ocean=*/true, &attempted);
    EXPECT_FALSE(r2);
    EXPECT_EQ(tb.ops, ops_after_first);
}

PETIT_TEST(NavigateToCoastUnifiedCachedMapAlreadyAtCoastZeroTouch) {
    // 场景：use_cached_map=true 且具备可写 debug_root（尚无岛屿缓存），但角色首帧已站在开阔海边。
    // 必须直接零触控到位返回 arrived=true，绝不触发 ensure_island_map_ready 全岛开图建图！
    V6PoseTempDir tmp("coast_already_arrived_cached");

    petit::Image coast_frame = make_solid(1280, 720, 115, 168, 200);       // 沙滩底色
    fill_rect_bgr(coast_frame, 0, 80, 1280, 260, 195, 125, 18);            // 开阔深蓝外海（ocean_ratio > 0.25）

    V6FakeClock clk;
    V6MockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    V6ScriptFrames frames([&](int) { return coast_frame; });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.debug_root = tmp.path;

    nav::NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.allow_initial_map_open = true;

    const auto cres = nav::navigate_to_coast_unified(ctx, opt, 15.0, /*allow_uncached_map_fallback=*/true);
    EXPECT_TRUE(cres.ok);
    EXPECT_TRUE(cres.arrived);
    EXPECT_EQ(tb.ops, 0);
    EXPECT_EQ(tb.phone_clicks, 0);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(PlanFlatCalibrationPathSnapsBuildingEdgeStartToFlatTerrain) {
    nav::GridData gd{};
    gd.width = 36;
    gd.height = 24;
    gd.tile_size_px = 32.0;
    gd.cells.assign(static_cast<std::size_t>(gd.width * gd.height),
                    static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    // 在 (24..28, 11..15) 放置小木屋建筑体，模拟角色贴着侧门 (28, 13) 站立，而 3 格外 (31, 13) 为大广场平地。
    for (int y = 11; y <= 15; ++y) {
        for (int x = 24; x <= 28; ++x) {
            gd.cells[static_cast<std::size_t>(y * gd.width + x)] =
                static_cast<std::uint8_t>(nav::GridCellKind::Building);
        }
    }
    // 再放一栋 9x9 大建筑测试超出 ±3 格无法吸附时必须安全失败。
    for (int y = 1; y <= 9; ++y) {
        for (int x = 1; x <= 9; ++x) {
            gd.cells[static_cast<std::size_t>(y * gd.width + x)] =
                static_cast<std::uint8_t>(nav::GridCellKind::Building);
        }
    }

    nav::WeightedTraversableGrid grid(gd);

    // 1. 起点落在小木屋边缘 Building 格 (28, 13) -> 自动在 ±3 格内吸附至邻接平地 (29, 13) 并规划纯平路径至 (31, 13)。
    const auto spot = nav::find_nearest_calibration_spot(grid, {28.27, 13.37}, {}, 2.0, 12);
    EXPECT_TRUE(spot.has_value());
    const auto path = nav::plan_flat_calibration_path(grid, {28, 13}, {31, 13});
    EXPECT_TRUE(path.found);
    EXPECT_TRUE(path.waypoints.size() >= std::size_t{2});
    EXPECT_EQ(path.waypoints.front().gx, 29);
    EXPECT_EQ(path.waypoints.front().gy, 13);
    EXPECT_EQ(path.waypoints.back().gx, 31);
    EXPECT_EQ(path.waypoints.back().gy, 13);
    for (const auto& wp : path.waypoints) {
        EXPECT_FALSE(wp.jump);
        EXPECT_EQ(grid.cell_kind(wp.gx, wp.gy), nav::GridCellKind::Walkable);
    }

    // 2. 目标格 goal 仍严格要求为平地（Building 格直接拒绝）。
    const auto bad_goal = nav::plan_flat_calibration_path(grid, {29, 13}, {27, 13});
    EXPECT_FALSE(bad_goal.found);

    // 3. 起点位于 9x9 建筑正中 (5, 5)，±3 格内全无平地 -> 安全返回未找到。
    const auto deep_inside = nav::plan_flat_calibration_path(grid, {5, 5}, {31, 13});
    EXPECT_FALSE(deep_inside.found);
}

PETIT_TEST(CoastNavigatorUsesCoastalSegmenterAiAndRejectsColdBlueSnow) {
    // 1. 纯 C++ 降级兜底：清晨/雪夜冷蓝紫雪地 + 暖色小木屋墙 -> 绝不误判为开阔海面，也不 0 秒谎称已在海边。
    {
        petit::Image snow_cabin = make_solid(1280, 720, 206, 190, 186);      // 高亮低饱和冷灰蓝/冷紫雪地 (V=206, S=25)
        fill_rect_bgr(snow_cabin, 0, 280, 720, 300, 112, 92, 82);            // 冷蓝紫雪影 (V=112, B-G=20)
        fill_rect_bgr(snow_cabin, 820, 120, 360, 260, 52, 96, 148);          // 暖棕小木屋木墙 (dusk_warm > 0.10)

        const auto oc_cpp = petit::segment_open_ocean(snow_cabin.view());
        EXPECT_TRUE(oc_cpp.ocean_ratio < 0.05);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return snow_cabin; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 2.0, /*allow_uncached_map_fallback=*/false);
        EXPECT_FALSE(cres.arrived);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. 当本机存在 ORT 与 coastal_seg.onnx 时，验证 coast_navigator 优先走 ONNX 语义分割而非绕过回退纯 C++。
    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(seg_model)) {
        petit::CoastalAiBundle bundle;
        petit::ResourceResolver resolver(repo_res, fs::path{});
        EXPECT_TRUE(bundle.load_from_resolver(resolver, 2));
        EXPECT_TRUE(bundle.segmenter.ready());

        // 构造纯 C++ PlumTwilight 会判为大面积海面（ocean_ratio > 0.30）、但 coastal_seg.onnx 识别为纯陆地/非海面的帧，
        // 做严格 A/B 对比证明 coast_navigator 确实调用了 segment_coastal_scene(..., &bundle.segmenter, ctx.mapper)！
        petit::Image plum_land = make_solid(1280, 720, 60, 100, 140);
        fill_rect_bgr(plum_land, 0, 100, 720, 560, 86, 88, 108);

        petit::CoordMapper mapper(1280, 720);
        const auto raw_cpp = petit::segment_open_ocean(plum_land.view(), &mapper);
        const auto ai_sc = petit::segment_coastal_scene(plum_land.view(), &bundle.segmenter, &mapper);
        EXPECT_TRUE(raw_cpp.ocean_ratio >= 0.14);
        EXPECT_TRUE(ai_sc.from_onnx);
        EXPECT_TRUE(ai_sc.ocean.from_onnx);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6ScriptFrames frames([&](int) { return plum_land; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.coastal_ai = &bundle;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 2.0, /*allow_uncached_map_fallback=*/false);
        const bool expected_arrived = (ai_sc.ocean.ocean_ratio >= 0.14);
        EXPECT_EQ(cres.arrived, expected_arrived);
        if (!expected_arrived) {
            EXPECT_FALSE(cres.arrived); // 纯 C++ 会 0 秒误判 arrived=true，接入 ONNX 后绝不再误判！
        }
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(CoastNavigatorRejectsBlindReachedAndFlatStallBlacklistsEdge) {
    // 1. 校验未标定默认速度与 sanitize_calibration 对齐手机端实测初值 (1.30 / 0.75 / 1.82)。
    //    sprint/walk = 1.398 来自真机内存坐标实测（sprint 4.180 / walk 2.989 m/s）。
    {
        const nav::CalibrationData def{};
        EXPECT_NEAR(def.v_walk, 1.30, 1e-9);
        EXPECT_NEAR(def.v_slow_walk, 0.75, 1e-9);
        EXPECT_NEAR(def.v_sprint, 1.82, 1e-9);

        nav::CalibrationData bad{};
        bad.v_walk = -1.0;
        bad.v_slow_walk = 0.0;
        bad.v_sprint = std::numeric_limits<double>::quiet_NaN();
        nav::sanitize_calibration(bad);
        EXPECT_NEAR(bad.v_walk, 1.30, 1e-9);
        EXPECT_NEAR(bad.v_slow_walk, 0.75, 1e-9);
        EXPECT_NEAR(bad.v_sprint, 1.82, 1e-9);
    }

    // 2. Tier 2 假到位拦截：内陆开局死算走到西岸格 (3, 6)，但全程实拍无海面且重开 M 图箭头仍在原地 ->
    //    绝不谎报 arrived=true，且强制触发 maybe_reprobe 纠偏！
    {
        V6PoseTempDir tmp("blind_reached_reject");
        nav::GridData grid{};
        grid.width = 16;
        grid.height = 12;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        for (int gy = 0; gy < grid.height; ++gy) {
            for (int gx = 0; gx < 3; ++gx) {
                grid.cells[static_cast<std::size_t>(gy * grid.width + gx)] =
                    static_cast<std::uint8_t>(nav::GridCellKind::WaterDeep);
            }
        }
        nav::CalibrationData calib{};
        calib.v_walk = 2.0;
        calib.deg_per_camera_px = 0.25;
        calib.arrow_foot_offset_px = 0.0;
        const std::string island_id = "synth_blind_coast_01";
        (void)write_synthetic_island(tmp.path, island_id, grid, calib);

        petit::Image map_frame = make_textured_map_canvas(1280, 720);
        draw_orange_arrow(map_frame, 6.5 * 32.0, 6.5 * 32.0, 0.0);
        const petit::Image pure_inland = make_solid(1280, 720, 58, 128, 62);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return tb.map_open ? map_frame : pure_inland; });
        V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.use_cached_map = true;
        opt.island_id = island_id;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        petit::VirtualJoystick joy(guard, mapper, clk);
        const auto cres = ns.navigate_to_coast(ctx, joy, 25.0, /*allow_uncached_map_fallback=*/false);
        EXPECT_FALSE(cres.arrived);           // 实拍无海面，严禁谎报抵达！
        EXPECT_TRUE(ns.reprobe_count() >= 1); // 假到位已强制触发 M 图纠偏！
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. step_along_path 平地（非跳跃）碰河/碰墙卡滞 -> 连续失步自动封禁前方平地边并促使 A* 绕行！
    {
        V6PoseTempDir tmp("flat_stall_blacklist");
        nav::GridData grid{};
        grid.width = 16;
        grid.height = 12;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        nav::CalibrationData calib{};
        calib.v_walk = 0.5; // 低速确保连续卡滞期间仍停留在起始格 (5, 6) 上验证精准封边 {5,6,6,6}
        calib.deg_per_camera_px = 0.25;
        calib.arrow_foot_offset_px = 0.0;
        const std::string island_id = "synth_flat_stall_01";
        (void)write_synthetic_island(tmp.path, island_id, grid, calib);

        // 构造静态无周期高梯度纹理地面帧，确保 VO 高置信观测到零位移 (dx=0, dy=0) 并触发 StallDetector。
        petit::Image textured(320, 180, 3);
        for (int y = 0; y < 180; ++y) {
            for (int x = 0; x < 320; ++x) {
                const double wave = 42.0 * std::sin(0.23 * x + 0.009 * x * y) +
                                    34.0 * std::cos(0.29 * y + 0.005 * x * x);
                const int hash = (((x * 73) ^ (y * 151) ^ ((x + y) * 37)) & 31) - 16;
                const int g = std::clamp(static_cast<int>(std::lround(122.0 + wave)) + hash, 24, 232);
                const int b = std::clamp(g - 18, 16, 224);
                const int r = std::clamp(g - 12, 16, 228);
                textured.set_bgr(x, y, static_cast<std::uint8_t>(b),
                                 static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r));
            }
        }

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return textured; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = island_id;
        opt.allow_initial_map_open = false;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        ns.pose_estimator_mut().reset(5.5, 6.5, 90.0, 0.2, 3.0, true);

        const std::vector<nav::TileCoord> path{{5, 6}, {6, 6}, {7, 6}, {8, 6}};
        petit::VirtualJoystick joy(guard, mapper, clk);
        petit::Image cur;
        for (int round = 0; round < 6 && !ns.grid().is_edge_blacklisted({5, 6, 6, 6}); ++round) {
            const bool arrived = ns.step_along_path(
                ctx, joy, textured, cur, path, /*max_steps=*/6, "to_coast", /*keep_holding=*/true);
            EXPECT_FALSE(arrived);
        }
        joy.release_all();
        EXPECT_TRUE(ns.grid().is_edge_blacklisted({5, 6, 6, 6}));
        EXPECT_TRUE(ns.grid().blacklisted_edge_count() >= std::size_t{1});

        // 封边后再次规划到 (8, 6)：A* 必须绕开已封禁平地边 {5,6}->{6,6}！
        ns.pose_estimator_mut().reset(5.5, 6.5, 90.0, 0.2, 3.0, true);
        const auto rerouted = ns.plan_path_to({8, 6});
        EXPECT_TRUE(rerouted.size() >= std::size_t{3});
        bool crossed_blocked = false;
        for (std::size_t i = 0; i + 1u < rerouted.size(); ++i) {
            const nav::GridEdge e{rerouted[i].gx, rerouted[i].gy, rerouted[i + 1u].gx, rerouted[i + 1u].gy};
            if (e.canonical() == nav::GridEdge{5, 6, 6, 6}.canonical()) {
                crossed_blocked = true;
            }
        }
        EXPECT_FALSE(crossed_blocked);

        // 回归验证：按边独立统计真实 VO 零位移，切入新绕行路径在低纹理雪地帧上走 4 步，
        // 即使公共 is_stalled() 仍为 true 供外层消费，新绕行首边也绝不会被连坐封禁！
        petit::Image low_tex_snow(320, 180, 3);
        low_tex_snow.fill_bgr(228, 224, 220);
        V6ScriptFrames snow_frames([&](int) { return low_tex_snow; });
        ctx.frames = &snow_frames;
        petit::Image snow_cur;
        (void)ns.step_along_path(
            ctx, joy, low_tex_snow, snow_cur, rerouted, /*max_steps=*/4, "to_coast", /*keep_holding=*/false);
        const nav::GridEdge detour_first{rerouted[0].gx, rerouted[0].gy, rerouted[1].gx, rerouted[1].gy};
        EXPECT_FALSE(ns.grid().is_edge_blacklisted(detour_first));
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4. 外海 3x3 开运算掐断内陆宽河入海口：即使 2 格宽内陆河直通外海，find_nearest_shore_tile 也绝不误选内陆河岸！
    {
        V6PoseTempDir tmp("outer_ocean_river_mouth");
        nav::GridData grid{};
        grid.width = 28;
        grid.height = 22;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        // 四周 4 格宽开阔外海
        for (int y = 0; y < grid.height; ++y) {
            for (int x = 0; x < grid.width; ++x) {
                if (x < 4 || x >= grid.width - 4 || y < 4 || y >= grid.height - 4) {
                    grid.set(x, y, nav::GridCellKind::WaterDeep);
                }
            }
        }
        // 中央一条 2 格宽内陆宽河 (x=13..14, y=4..14) 直接汇入北侧外海 (y=0..3)
        for (int y = 4; y <= 14; ++y) {
            grid.set(13, y, nav::GridCellKind::WaterDeep);
            grid.set(14, y, nav::GridCellKind::WaterDeep);
        }
        nav::CalibrationData calib{};
        const std::string island_id = "synth_river_mouth_01";
        (void)write_synthetic_island(tmp.path, island_id, grid, calib);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::Image land(320, 180, 3);
        land.fill_bgr(90, 130, 95);
        V6ScriptFrames frames([&](int) { return land; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = island_id;
        opt.allow_initial_map_open = false;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));

        // 玩家站在内陆河中段东岸 (15.5, 11.5)：紧贴内陆河 (14,11)，但真实最近外海应在东/南/北真实外海边！
        const auto shore = ns.find_nearest_shore_tile(15.5f, 11.5f, "navigate_to_coast");
        EXPECT_TRUE(shore.has_value());
        if (shore.has_value()) {
            // 绝不可选在距离玩家仅 0 格的内陆河岸 (15, 11) 或 (15, 10..14)！
            const bool is_inland_river_bank = (shore->gx == 15 && shore->gy >= 7 && shore->gy <= 14);
            EXPECT_FALSE(is_inland_river_bank);
            // 必须紧邻真实外海边界 (x==4 || x==23 || y==4 || y==17)
            const bool on_true_outer_shore =
                (shore->gx == 4 || shore->gx == 23 || shore->gy == 4 || shore->gy == 17);
            EXPECT_TRUE(on_true_outer_shore);
        }
    }
}

PETIT_TEST(CameraYawDecouplingDijkstraShoreAndFailedShoreBlacklist) {
    // a) 斜推摇杆防身体箭头覆写 + 任意推角位移反推真实 camera_yaw：
    //    模型初始误判相机朝北 0°（真实相机朝南 180°），右斜推 +90°（模型预测向东 +90°，实际向西 -90° 移动 2.4 格），
    //    M 图传回身体箭头 -90° -> apply_map_anchor 必须按 real_bearing - pred_bearing 精确反推出真实 camera_yaw = -180°！
    {
        nav::CalibrationData calib{};
        nav::sanitize_calibration(calib);
        nav::PoseEstimator2D pe;
        pe.reset(12.0, 12.0, 0.0, 0.2, 3.0, /*yaw_known=*/true);
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand cmd{};
            cmd.dt_s = 0.25;
            cmd.moving = true;
            cmd.move_rel_deg = 90.0;
            cmd.move_magnitude = 1.0;
            pe.predict_and_fuse(cmd, nullptr, calib);
        }
        pe.apply_map_anchor(9.6, 12.0, -90.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(pe.pose().yaw_known);
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(pe.pose().yaw_deg, 180.0)) < 1e-6);

        // 位移不足（0.2 格 < 0.45）且刚斜推 +90° -> 核心防反走锁禁止身体箭头 +110° 覆写已知 camera_yaw = 20°！
        pe.reset(12.0, 12.0, 20.0, 0.2, 3.0, /*yaw_known=*/true);
        for (int i = 0; i < 3; ++i) {
            nav::MotionCommand cmd{};
            cmd.dt_s = 0.25;
            cmd.moving = true;
            cmd.move_rel_deg = 90.0;
            cmd.move_magnitude = 1.0;
            pe.predict_and_fuse(cmd, nullptr, calib);
        }
        pe.apply_map_anchor(12.2, 12.0, 110.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_FALSE(pe.last_yaw_inferred());
        EXPECT_NEAR(pe.pose().yaw_deg, 20.0, 1e-6);
    }

    // b) Dijkstra 真实绕河选岸优于直线欧氏距离：
    //    玩家位于 (10.5, 10.5)：距北岸 (10,4) 直线 6 格但被宽河隔断（绕东端河头需 >50 格），
    //    距南岸 (10,21) 直线 11 格且平地直达 -> 必须直接选中南岸 (gy==21) 绝不死磕北岸！
    {
        V6PoseTempDir tmp("dijkstra_shore_bypass_river");
        nav::GridData grid{};
        grid.width = 42;
        grid.height = 26;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        // 四周 4 格开阔外海：北岸 y=4，南岸 y=21，西岸 x=4，东岸 x=37。
        for (int y = 0; y < grid.height; ++y) {
            for (int x = 0; x < grid.width; ++x) {
                if (x < 4 || x >= grid.width - 4 || y < 4 || y >= grid.height - 4) {
                    grid.set(x, y, nav::GridCellKind::WaterDeep);
                }
            }
        }
        // 在 y=7..8 铺设横贯中部的宽河（x=4..36，仅最东端 x=37 留 1 格绕河通路），并在西侧 x=4..6, y=9..21 设崖壁隔离西岸。
        for (int x = 4; x <= 36; ++x) {
            grid.set(x, 7, nav::GridCellKind::WaterDeep);
            grid.set(x, 8, nav::GridCellKind::WaterDeep);
        }
        for (int y = 9; y <= 21; ++y) {
            grid.set(5, y, nav::GridCellKind::CliffHigh);
            grid.set(6, y, nav::GridCellKind::CliffHigh);
        }
        nav::CalibrationData calib{};
        const std::string island_id = "synth_dijkstra_shore_01";
        (void)write_synthetic_island(tmp.path, island_id, grid, calib);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::Image land = make_solid(320, 180, 80, 130, 85);
        V6ScriptFrames frames([&](int) { return land; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = island_id;
        opt.allow_initial_map_open = false;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));

        const auto shore = ns.find_nearest_shore_tile(10.5f, 10.5f, "navigate_to_coast");
        EXPECT_TRUE(shore.has_value());
        if (shore.has_value()) {
            EXPECT_EQ(shore->gy, 21); // 严格选中直达南岸，绕开直线更近但被河阻隔的北岸 (gy==4)！
        }
    }

    // c) 假到位自动拉黑假岸格转向开阔南沙滩：
    //    玩家从 (11.5, 8.5) 出发，先走较近的北岸 (y=4) 实拍无海面 -> 自动拉黑北岸 ±3 格并 reprobe，
    //    下一轮自动转向开阔南沙滩 (y=15) 并实拍见海成功返回 arrived=true！
    {
        V6PoseTempDir tmp("failed_shore_blacklist_to_south");
        nav::GridData grid{};
        grid.width = 22;
        grid.height = 20;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        // 仅南北两侧设 4 格开阔外海（北岸 y=4，南岸 y=15），东西为陆地边缘避免侧岸干扰。
        for (int y = 0; y < grid.height; ++y) {
            for (int x = 0; x < grid.width; ++x) {
                if (y < 4 || y >= grid.height - 4) {
                    grid.set(x, y, nav::GridCellKind::WaterDeep);
                }
            }
        }
        // 在北岸两侧加宽假岸区宽度以外区域为 CliffHigh，确保拉黑 (11,4) ±3 格后最近开阔真沙滩在南岸 (y=15)。
        for (int x = 0; x < grid.width; ++x) {
            if (x < 8 || x > 14) {
                grid.set(x, 4, nav::GridCellKind::CliffHigh);
            }
        }
        nav::CalibrationData calib{};
        calib.v_walk = 2.0;
        calib.deg_per_camera_px = 0.25;
        calib.arrow_foot_offset_px = 0.0;
        const std::string island_id = "synth_blacklist_shore_01";
        (void)write_synthetic_island(tmp.path, island_id, grid, calib);

        const petit::Image pure_land = make_solid(1280, 720, 58, 128, 62);
        petit::Image south_ocean = make_solid(1280, 720, 115, 168, 200);
        fill_rect_bgr(south_ocean, 0, 80, 1280, 240, 195, 125, 18);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        nav::NavSession ns;
        V6ScriptFrames frames([&](int) {
            if (tb.map_open) {
                petit::Image mf = make_textured_map_canvas(1280, 720);
                const double px = ns.active() ? std::clamp(ns.pose().x, 1.0, 20.0) : 11.5;
                const double py = ns.active() ? std::clamp(ns.pose().y, 4.5, 15.5) : 8.5;
                draw_orange_arrow(mf, px * 32.0, py * 32.0, 0.0);
                return mf;
            }
            // 北岸假海区全程无海面，只有真正走到南岸 (y >= 13.5) 实拍才见开阔外海！
            return (ns.active() && ns.pose().y >= 13.5) ? south_ocean : pure_land;
        });
        V6ScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && roi == mapper.roi("phone_apps")) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (!tb.phone_open && tb.map_open && roi.x >= 800 && roi.y <= 40) {
                return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = true;
        opt.island_id = island_id;
        opt.allow_initial_map_open = true;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        ns.pose_estimator_mut().reset(11.5, 8.5, 0.0, 0.2, 3.0, true);

        petit::VirtualJoystick joy(guard, mapper, clk);
        const auto cres = ns.navigate_to_coast(ctx, joy, 45.0, /*allow_uncached_map_fallback=*/false);
        EXPECT_TRUE(cres.ok);
        EXPECT_TRUE(cres.arrived);
        EXPECT_TRUE(ns.pose().y >= 13.5);     // 成功放弃假北岸并转抵真正开阔的南沙滩！
        EXPECT_TRUE(ns.reprobe_count() >= 1); // 经过了前探定航与假岸纠偏
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(CoastSkyBandRejectAndIdleHudWorldInteractPillsSafe) {
    // 1. 顶部蓝天/夜空（仅 y < 35% 为亮蓝，中下部为广场石砖）+ 底部奶油对话框：
    //    navigate_to_coast 绝不可误判 arrived=true（无论是否触发 horizon 压俯视复检）！
    {
        petit::Image sky_and_plaza = make_solid(1280, 720, 128, 122, 118); // 广场石砖
        fill_rect_bgr(sky_and_plaza, 0, 0, 1280, 235, 224, 152, 42);       // 上部 32% 亮蓝夜空/天空
        fill_rect_bgr(sky_and_plaza, 220, 520, 840, 150, 225, 238, 246);   // 底部奶油对话气泡

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return sky_and_plaza; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSessionOptions opt{};
        opt.use_cached_map = false;
        const auto cres = nav::navigate_to_coast_unified(ctx, opt, 2.0, /*allow_uncached_map_fallback=*/false);
        EXPECT_FALSE(cres.arrived);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2. 大世界空闲 HUD（idle_hud=true）且无对话气泡时，身旁 NPC 出现的 2 个交互胶囊（如「聊天」「小柴犬」）
    //    严禁被 recover_from_accidental_dialogue 误点触发 NPC 对话！
    {
        struct AlwaysIdleHud final : public petit::IHudProbe {
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
        };
        petit::Image world_with_npc_pills = make_solid(1280, 720, 110, 125, 112);
        // 在 dialogue_choice ROI (740..1240, 160..520) 绘制 2 个浅米白交互胶囊
        fill_rect_bgr(world_with_npc_pills, 860, 280, 220, 44, 218, 235, 245);
        fill_rect_bgr(world_with_npc_pills, 860, 340, 220, 44, 218, 235, 245);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        V6ScriptFrames frames([&](int) { return world_with_npc_pills; });
        V6ScriptOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"聊天", {880, 286, 80, 30}, 0.96}, {"友邻", {880, 346, 80, 30}, 0.95}};
        });
        AlwaysIdleHud idle_hud;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &idle_hud;

        const petit::ImageView fv = world_with_npc_pills.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, nullptr, 3.0, false, &fv);
        EXPECT_FALSE(rec.was_blocked);
        EXPECT_TRUE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 玩家站在被标为 Building 的建筑檐角/广场边缘格内时，NavSession::plan_path_to 必须自动吸附到最近可通行格，
    //    绝不可返回空路径导致 Tier 2 缓存岛图寻路 0 步直接退出！
    {
        V6PoseTempDir tmp("plan_snap_from_bldg");
        nav::GridData grid{};
        grid.width = 16;
        grid.height = 14;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        for (int gy = 4; gy <= 8; ++gy) {
            for (int gx = 5; gx <= 9; ++gx) {
                grid.set(gx, gy, nav::GridCellKind::Building);
            }
        }
        nav::CalibrationData calib{};
        const std::string iid = "synth_snap_bldg_01";
        (void)write_synthetic_island(tmp.path, iid, grid, calib);

        V6FakeClock clk;
        V6MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::Image land = make_solid(320, 180, 80, 120, 80);
        V6ScriptFrames frames([&](int) { return land; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = iid;
        opt.allow_initial_map_open = false;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        ns.pose_estimator_mut().reset(7.5, 6.5, 0.0, 0.2, 3.0, true); // 位于 5x5 Building 中心 (7, 6)
        const auto path = ns.plan_path_to({7, 12}, true);
        EXPECT_TRUE(path.size() >= std::size_t{4});
        EXPECT_EQ(path.back().gx, 7);
        EXPECT_EQ(path.back().gy, 12);
    }

    // 4. 自动跳跃：Walkable 格上实时画面亮出右下黄色跳跃圆钮（jump_prompt ROI (924,343,136x136)）时，
    //    step_along_path 必须在多指模式下保持 contact 0 不抬指，同时用 contact 2 并发点击 jump_button (992,411)！
    {
        struct JumpTraceTouch final : public petit::ITouchBackend {
            int c0_ups = 0;
            int c2_downs = 0;
            int c2_while_c0_down = 0;
            int c2_x = -1, c2_y = -1;
            bool c0_down = false;
            bool touch_down(int c, int x, int y, int) override {
                if (c == 0) c0_down = true;
                if (c == 2) {
                    ++c2_downs;
                    c2_x = x;
                    c2_y = y;
                    if (c0_down) ++c2_while_c0_down;
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int c) override {
                if (c == 0) {
                    ++c0_ups;
                    c0_down = false;
                }
                return true;
            }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };

        V6PoseTempDir tmp("auto_jump_prompt");
        nav::GridData grid{};
        grid.width = 16;
        grid.height = 12;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        nav::CalibrationData calib{};
        const std::string iid = "synth_auto_jump_01";
        (void)write_synthetic_island(tmp.path, iid, grid, calib);

        // 在 jump_prompt ROI (924,343,136x136) 内渲染真实跳跃小人图标
        petit::Image ledge_frame = make_solid(1280, 720, 90, 120, 95);
        petit::CoordMapper mapper(1280, 720);
        petit::JumpPromptDetector::draw_test_icon(ledge_frame, mapper);

        V6FakeClock clk;
        JumpTraceTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6ScriptFrames frames([&](int) { return ledge_frame; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        nav::NavSession ns;
        nav::NavSessionOptions opt{};
        opt.island_id = iid;
        opt.allow_initial_map_open = false;
        // 默认关闭 auto_jump_on_prompt：碰到黄色跳跃图标绝不自动按跳
        EXPECT_FALSE(opt.auto_jump_on_prompt);
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        ns.pose_estimator_mut().reset(4.5, 6.5, 90.0, 0.2, 3.0, true);
        {
            const std::vector<nav::TileCoord> path0{{4, 6}, {5, 6}, {6, 6}};
            petit::VirtualJoystick joy0(guard, mapper, clk);
            petit::Image cur0;
            (void)ns.step_along_path(ctx, joy0, ledge_frame, cur0, path0, 2, "to_coast", true);
            joy0.release_all();
            EXPECT_EQ(tb.c2_downs, 0);
            tb.c0_ups = 0;
        }
        // 显式开启 auto_jump_on_prompt=true：保持 contact 0 不抬指并用 contact 2 并发按跳
        opt.auto_jump_on_prompt = true;
        EXPECT_TRUE(ns.try_attach(ctx, "navigate_to_coast", opt));
        ns.pose_estimator_mut().reset(4.5, 6.5, 90.0, 0.2, 3.0, true);

        const std::vector<nav::TileCoord> path{{4, 6}, {5, 6}, {6, 6}, {7, 6}, {8, 6}, {9, 6}};
        petit::VirtualJoystick joy(guard, mapper, clk);
        petit::Image cur;
        {
            petit::MoveReleaseGuard mg(&joy);
            (void)ns.step_along_path(ctx, joy, ledge_frame, cur, path, /*max_steps=*/2, "to_coast", /*keep_holding=*/true);
            EXPECT_EQ(tb.c0_ups, 0);
            EXPECT_TRUE(tb.c2_downs >= 1);
            EXPECT_TRUE(tb.c2_while_c0_down >= 1);
            EXPECT_NEAR(tb.c2_x, 992, 4);
            EXPECT_NEAR(tb.c2_y, 411, 4);
        }
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. 大角度静止预转向 (>55°) 不污染 walk_dyaw_deg_ + 停步后原地转镜防身体箭头覆写 camera_yaw：
    //    a) 初始朝北 0°，经静止预转向转到朝南 180° 后直行；若真实仍向北移动（模拟外力/漂移），
    //       apply_map_anchor 必须能借位移反推立刻纠正回真实 camera_yaw=0°。
    //    b) 直行后停步再原地转镜 +75°（body_yaw 仍指原行进方向，camera_yaw 已偏转 +75°），
    //       apply_map_anchor 绝不得用旧身体箭头覆盖已转正的 camera_yaw！
    {
        nav::CalibrationData calib{};
        nav::sanitize_calibration(calib);
        nav::PoseEstimator2D pe;
        pe.reset(12.0, 12.0, 0.0, 0.2, 3.0, /*yaw_known=*/true);
        // 起步前静止原地转镜 180°（此时 cmd_path_len_ == 0）
        for (int i = 0; i < 4; ++i) {
            nav::MotionCommand turn{};
            turn.camera_dx_px = 45.0 / calib.deg_per_camera_px;
            pe.predict_and_fuse(turn, nullptr, calib);
        }
        // 模型以为面向南 180° 直走 3 格，但 M 图锚定实测向北移动 3 格 (12.0, 9.0)
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand walk{};
            walk.dt_s = 0.4;
            walk.moving = true;
            walk.move_rel_deg = 0.0;
            walk.move_magnitude = 1.0;
            pe.predict_and_fuse(walk, nullptr, calib);
        }
        pe.apply_map_anchor(12.0, 9.0, 175.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_TRUE(pe.last_yaw_inferred());
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(pe.pose().yaw_deg, 0.0)) < 1e-6);

        // b) 面向东 90° 直走 3 格至 (15.0, 9.0)，停步后原地转镜 +75° 至 165°（但身体箭头仍朝东 90°）：
        //    apply_map_anchor 传入 body_yaw=90° 时必须保留/反推出真实 camera_yaw=165° 而非被 90° 覆写！
        pe.reset(12.0, 9.0, 90.0, 0.2, 3.0, /*yaw_known=*/true);
        for (int i = 0; i < 6; ++i) {
            nav::MotionCommand walk{};
            walk.dt_s = 0.4;
            walk.moving = true;
            walk.move_rel_deg = 0.0;
            walk.move_magnitude = 1.0;
            pe.predict_and_fuse(walk, nullptr, calib);
        }
        nav::MotionCommand post_turn{};
        post_turn.camera_dx_px = 75.0 / calib.deg_per_camera_px;
        pe.predict_and_fuse(post_turn, nullptr, calib);
        pe.apply_map_anchor(15.0, 9.0, 90.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(pe.pose().yaw_deg, 165.0)) < 1e-6);
    }
}

PETIT_TEST(MaxZoomProjectionCacheRoundTripAndLegacy) {
    V6PoseTempDir tmp("projection");
    const auto file = tmp.path / "pano_meta.json";
    petit::nav::IslandMeta meta{};
    meta.flat_max_zoom = true;
    EXPECT_TRUE(petit::nav::save_island_meta(file, meta).ok());
    const auto legacy = petit::nav::load_island_meta(file);
    EXPECT_TRUE(legacy.ok());
    EXPECT_FALSE(legacy.value.grid_projection.valid());
    meta.grid_projection = {1127,501,530.5,0.0001786,260.93,233.44};
    EXPECT_TRUE(petit::nav::save_island_meta(file, meta).ok());
    const auto loaded = petit::nav::load_island_meta(file);
    EXPECT_TRUE(loaded.ok());
    const auto& p = loaded.value.grid_projection;
    EXPECT_TRUE(p.valid());
    EXPECT_NEAR(p.pitch_y, 233.44, 1e-6);
    EXPECT_NEAR(p.k, 0.0001786, 1e-9);
    meta.grid_projection.k = 1.0;
    EXPECT_FALSE(meta.grid_projection.valid());
}

// NAV-06：未锚定临时中心严禁参与航向反推，失败前探不得锁死重试，且前探不污染速度标定。
PETIT_TEST(Nav06UnanchoredCenterDoesNotInferFakeYawAndProbeFailureAllowsRetry) {
    // (a) PoseEstimator2D：reset(..., has_anchor=false) 首次收到真实锚点（距临时中心 20 格），
    //     只建立真实锚点并保留箭头真实朝向 180°，绝不用瞬移向量反推假航向 (90°) 覆写箭头。
    {
        nav::PoseEstimator2D est;
        nav::CalibrationData calib{};
        calib.v_walk = 2.0;
        est.reset(10.0, 10.0, 0.0, 4.0, 90.0, /*yaw_known=*/false, /*has_anchor=*/false);
        EXPECT_FALSE(est.has_anchor());

        const nav::MotionCommand walk_cmd{0.65, true, false, 0.0, 1.0, 0.0};
        (void)est.predict_and_fuse(walk_cmd, nullptr, calib);
        // 真实位置在 (30, 10)（相对临时中心向东瞬移 20 格），箭头实际朝南 180°。
        est.apply_map_anchor(30.0, 10.0, 180.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_FALSE(est.last_yaw_inferred());
        EXPECT_TRUE(est.has_anchor());
        EXPECT_TRUE(est.pose().yaw_known);
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(est.pose().yaw_deg, 180.0)) < 1e-6);

        // 建立真实锚点后，第二段真实向西直行（实测从 30->27）才正常反推真实相机航向 -90°(270°)。
        (void)est.predict_and_fuse(walk_cmd, nullptr, calib);
        est.apply_map_anchor(27.0, 10.0, 180.0, 0.15, 3.0, /*yaw_known=*/true);
        EXPECT_TRUE(est.last_yaw_inferred());
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(est.pose().yaw_deg, -90.0)) < 1.0);
    }

    // (b) NavSession 端到端：初始未找到玩家（临时中心未锚定）-> 触控失败/原地受阻均不锁 camera_yaw_verified_
    //     -> 恢复真实移动后前探重试成功并正确反推航向，且不把前探短步写入 speed_calibrated。
    {
        V6PoseTempDir tmp("nav06_probe");
        const std::string island_id = "isle_nav06";
        const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
        fs::create_directories(idir);

        nav::GridData grid{};
        grid.width = 40;
        grid.height = 22;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        nav::IslandMeta meta{};
        meta.island_id = island_id;
        meta.display_name = "Nav06";
        meta.grid_w = grid.width;
        meta.grid_h = grid.height;
        meta.tile_size_px = 32.0;
        meta.pano_w = 1280;
        meta.pano_h = 720;
        meta.use_spherical_unwarp = false;
        nav::CalibrationData calib{};
        calib.arrow_foot_offset_px = 0.0;
        calib.v_walk = 2.0;
        calib.speed_calibrated = false;

        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
        EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
        EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", calib).ok());
        EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());
        nav::UserMapOverrides ov{};
        ov.island_id = island_id;
        EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());
        const petit::Image nav06_pano = make_textured_map_canvas(1280, 720);
        EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", nav06_pano.view()).ok());

        auto make_blank_map = [&]() {
            petit::Image img = nav06_pano.clone();
            fill_rect_bgr(img, 0, 650, 1280, 70, 59, 64, 65);
            return img;
        };
        auto draw_arrow_on_map = [&](double cx, double cy, double yaw_deg) {
            petit::Image img = make_blank_map();
            const double rad = yaw_deg * (3.14159265358979323846 / 180.0);
            const double fx = std::sin(rad), fy = -std::cos(rad);
            const double rx = std::cos(rad), ry = std::sin(rad);
            const double ax = cx + fx * 18.0, ay = cy + fy * 18.0;
            const double bx = cx - fx * 10.0 - rx * 10.0, by = cy - fy * 10.0 - ry * 10.0;
            const double dx = cx - fx * 10.0 + rx * 10.0, dy = cy - fy * 10.0 + ry * 10.0;
            auto cross2 = [](double x1, double y1, double x2, double y2) { return x1 * y2 - y1 * x2; };
            for (int y = std::max(0, static_cast<int>(cy - 24)); y <= std::min(719, static_cast<int>(cy + 24)); ++y) {
                for (int x = std::max(0, static_cast<int>(cx - 24)); x <= std::min(1279, static_cast<int>(cx + 24)); ++x) {
                    const double c1 = cross2(bx - ax, by - ay, x - ax, y - ay);
                    const double c2 = cross2(dx - bx, dy - by, x - bx, y - by);
                    const double c3 = cross2(ax - dx, ay - dy, x - dx, y - dy);
                    if ((c1 >= 0 && c2 >= 0 && c3 >= 0) || (c1 <= 0 && c2 <= 0 && c3 <= 0)) {
                        std::uint8_t* p = img.ptr(x, y);
                        p[0] = 15;
                        p[1] = 128;
                        p[2] = 255;
                    }
                }
            }
            return img;
        };

        class Nav06Touch final : public petit::ITouchBackend {
        public:
            bool fail_joystick = false;
            bool touch_down(int, int x, int y, int) override {
                if (fail_joystick && std::hypot(x - 266.0, y - 523.0) <= 160.0) return false;
                return true;
            }
            bool touch_move(int, int x, int y, int) override {
                if (fail_joystick && std::hypot(x - 266.0, y - 523.0) <= 160.0) return false;
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };

        V6FakeClock clk;
        Nav06Touch touch_be;
        petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::Image active_frame = make_blank_map();
        V6ScriptFrames frames([&](int) { return active_frame.clone(); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSession session;
        nav::NavSessionOptions opt{};
        opt.pi_root = tmp.path;
        opt.island_id = island_id;
        opt.allow_initial_map_open = true;
        EXPECT_TRUE(session.try_attach(ctx, "coastal_fishing", opt));
        EXPECT_FALSE(session.has_map_anchor());
        EXPECT_FALSE(session.pose_estimator_mut().has_anchor());
        EXPECT_FALSE(session.camera_yaw_verified());

        petit::VirtualJoystick joy(tg, mapper, clk);

        // 1) 玩家真实位于 (30*32, 10*32)，但摇杆推失败：应建立 A 锚且绝不将瞬移差值当成功，不锁 verified。
        active_frame = draw_arrow_on_map(30.0 * 32.0, 10.0 * 32.0, 180.0);
        touch_be.fail_joystick = true;
        EXPECT_FALSE(session.verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/false));
        EXPECT_TRUE(session.has_map_anchor());
        EXPECT_TRUE(session.pose_estimator_mut().has_anchor());
        EXPECT_FALSE(session.camera_yaw_verified());
        EXPECT_FALSE(session.pose_estimator_mut().last_yaw_inferred());

        // 2) 摇杆恢复但角色被卡死在原地不动 (30, 10) -> (30, 10)：必须返回 false 且不锁 verified。
        touch_be.fail_joystick = false;
        EXPECT_FALSE(session.verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/false));
        EXPECT_FALSE(session.camera_yaw_verified());

        // 3) 角色正常向东前移 3 格到 (33, 10)（身体箭头仍朝 180°）：前探重试成功并锁 camera_yaw_verified_，
        //    正确反推相机航向为 90°（正东），且不污染 speed_calibrated。
        int cap_after_move = 0;
        V6ScriptFrames frames_move([&](int) {
            ++cap_after_move;
            if (cap_after_move <= 2) return draw_arrow_on_map(30.0 * 32.0, 10.0 * 32.0, 180.0);
            return draw_arrow_on_map(33.0 * 32.0, 10.0 * 32.0, 180.0);
        });
        ctx.frames = &frames_move;
        EXPECT_TRUE(session.verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/false));
        EXPECT_TRUE(session.camera_yaw_verified());
        EXPECT_TRUE(session.pose_estimator_mut().last_yaw_inferred());
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(session.pose().yaw_deg, 90.0)) < 15.0);
        EXPECT_FALSE(session.calibration().speed_calibrated);
    }

    // (c) 前探第 1 腿遇阻触发 allow_turn_retry 右转 +90° 后，第 2 腿由真实位移反推出带初始偏差的相机航向：
    //     前探右转拉镜不得泄漏 reprobe_cam_drag_dx_ 污染 deg_per_camera_px / yaw_calibrated / calibration.json。
    {
        V6PoseTempDir tmp("nav06_turn_retry_calib");
        const std::string island_id = "isle_nav06_turn";
        const fs::path idir = nav::island_dir_path(tmp.path, island_id).value;
        fs::create_directories(idir);

        nav::GridData grid{};
        grid.width = 40;
        grid.height = 22;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
        nav::IslandMeta meta{};
        meta.island_id = island_id;
        meta.display_name = "Nav06Turn";
        meta.grid_w = grid.width;
        meta.grid_h = grid.height;
        meta.tile_size_px = 32.0;
        meta.pano_w = 1280;
        meta.pano_h = 720;
        meta.use_spherical_unwarp = false;
        nav::CalibrationData calib{};
        calib.arrow_foot_offset_px = 0.0;
        calib.v_walk = 2.0;
        calib.deg_per_camera_px = 0.25;
        calib.speed_calibrated = false;
        calib.yaw_calibrated = false;

        EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
        EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
        EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", calib).ok());
        EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {}).ok());
        nav::UserMapOverrides ov{};
        ov.island_id = island_id;
        EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());
        const petit::Image nav06_turn_pano = make_textured_map_canvas(1280, 720);
        EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", nav06_turn_pano.view()).ok());

        auto draw_arrow_turn = [&](double cx, double cy, double yaw_deg) {
            petit::Image img = nav06_turn_pano.clone();
            fill_rect_bgr(img, 0, 650, 1280, 70, 59, 64, 65);
            const double rad = yaw_deg * (3.14159265358979323846 / 180.0);
            const double fx = std::sin(rad), fy = -std::cos(rad);
            const double rx = std::cos(rad), ry = std::sin(rad);
            const double ax = cx + fx * 18.0, ay = cy + fy * 18.0;
            const double bx = cx - fx * 10.0 - rx * 10.0, by = cy - fy * 10.0 - ry * 10.0;
            const double dx = cx - fx * 10.0 + rx * 10.0, dy = cy - fy * 10.0 + ry * 10.0;
            auto cross2 = [](double x1, double y1, double x2, double y2) { return x1 * y2 - y1 * x2; };
            for (int y = std::max(0, static_cast<int>(cy - 24)); y <= std::min(719, static_cast<int>(cy + 24)); ++y) {
                for (int x = std::max(0, static_cast<int>(cx - 24)); x <= std::min(1279, static_cast<int>(cx + 24)); ++x) {
                    const double c1 = cross2(bx - ax, by - ay, x - ax, y - ay);
                    const double c2 = cross2(dx - bx, dy - by, x - bx, y - by);
                    const double c3 = cross2(ax - dx, ay - dy, x - dx, y - dy);
                    if ((c1 >= 0 && c2 >= 0 && c3 >= 0) || (c1 <= 0 && c2 <= 0 && c3 <= 0)) {
                        std::uint8_t* p = img.ptr(x, y);
                        p[0] = 15;
                        p[1] = 128;
                        p[2] = 255;
                    }
                }
            }
            return img;
        };

        class Nav06TurnTouch final : public petit::ITouchBackend {
        public:
            int drag_count = 0;
            bool touch_down(int contact, int x, int, int) override {
                if (contact == 1 || x >= 500) {
                    ++drag_count;
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override {
                ++drag_count;
                return true;
            }
        };

        V6FakeClock clk;
        Nav06TurnTouch touch_be;
        petit::TouchGuard tg(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int post_turn_caps = 0;
        V6ScriptFrames frames([&](int) {
            // 右转镜头（drag_count > 0）后第 2 腿完成 f0/f1 捕获后，在 maybe_reprobe 处移动到 (22.6, 11.5)（约 120°）。
            if (touch_be.drag_count > 0) {
                ++post_turn_caps;
                if (post_turn_caps >= 3) {
                    return draw_arrow_turn(22.6 * 32.0, 11.5 * 32.0, 0.0);
                }
            }
            return draw_arrow_turn(20.0 * 32.0, 10.0 * 32.0, 0.0);
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        nav::NavSession session;
        nav::NavSessionOptions opt{};
        opt.pi_root = tmp.path;
        opt.island_id = island_id;
        opt.allow_initial_map_open = true;
        EXPECT_TRUE(session.try_attach(ctx, "coastal_fishing", opt));
        EXPECT_TRUE(session.has_map_anchor());
        EXPECT_FALSE(session.calibration().yaw_calibrated);

        petit::VirtualJoystick joy(tg, mapper, clk);
        EXPECT_TRUE(session.verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/true));
        EXPECT_TRUE(touch_be.drag_count > 0);
        EXPECT_TRUE(session.camera_yaw_verified());
        EXPECT_TRUE(session.pose_estimator_mut().last_yaw_inferred());
        EXPECT_TRUE(std::abs(nav::angle_diff_deg(session.pose().yaw_deg, 120.0)) < 15.0);
        EXPECT_FALSE(session.calibration().yaw_calibrated);
        EXPECT_FALSE(session.calibration().speed_calibrated);
        EXPECT_NEAR(session.calibration().deg_per_camera_px, 0.25, 1e-6);

        const auto disk_calib = nav::load_calibration(idir / "calibration.json");
        EXPECT_TRUE(disk_calib.ok());
        EXPECT_FALSE(disk_calib.value.yaw_calibrated);
        EXPECT_NEAR(disk_calib.value.deg_per_camera_px, 0.25, 1e-6);
    }
}
