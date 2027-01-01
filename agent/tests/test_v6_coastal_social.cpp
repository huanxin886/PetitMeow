#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/resident_catalog.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;
namespace nav = petit::nav;

namespace {

struct V6SocialTempDir {
    fs::path path;
    explicit V6SocialTempDir(const std::string& tag) {
        static std::atomic<std::uint64_t> g_seq{1};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        path = fs::temp_directory_path() /
               ("petit_v6_soc_" + tag + "_" + std::to_string(stamp) + "_" + std::to_string(seq));
        fs::create_directories(path);
    }
    ~V6SocialTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class V6SocialClock final : public petit::IClock {
public:
    double t = 300.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override { if (s > 0.0) t += s; }
};

class V6SocialTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    int ops = 0, swipes = 0, phone_clicks = 0, map_app_clicks = 0, map_close_clicks = 0;
    bool phone_open = false;
    bool map_open = false;

    static bool near_pt(int x, int y, int tx, int ty) { return std::abs(x - tx) <= 8 && std::abs(y - ty) <= 8; }
    bool touch_down(int, int, int, int) override { ++ops; return true; }
    bool touch_move(int, int, int, int) override { ++ops; return true; }
    bool touch_up(int) override { ++ops; return true; }
    bool swipe(int, int, int, int, int, int, int) override { ++ops; ++swipes; return true; }
    bool click(int x, int y, int, int) override {
        ++ops;
        clicks.push_back({x, y});
        if (near_pt(x, y, 62, 34)) { ++phone_clicks; phone_open = true; map_open = true; }
        else if (near_pt(x, y, 282, 516) || near_pt(x, y, 282, 570)) { ++map_app_clicks; phone_open = false; map_open = true; }
        else if (near_pt(x, y, 1212, 50)) { ++map_close_clicks; phone_open = false; map_open = false; }
        else if (near_pt(x, y, 83, 71)) { phone_open = false; }
        return true;
    }
};

class V6SocialFrames final : public petit::IFrameSource {
public:
    explicit V6SocialFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(fn_(idx_++)); }
private:
    std::function<petit::Image(int)> fn_;
    int idx_ = 0;
};

class V6SocialOcr final : public petit::IOcrProvider {
public:
    explicit V6SocialOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn) : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }
private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

bool rects_overlap(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && a.right() > b.x && a.y < b.bottom() && a.bottom() > b.y;
}

petit::Image make_solid_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void fill_rect(petit::Image& img, int x0, int y0, int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int rx0 = std::max(0, x0), ry0 = std::max(0, y0);
    const int rx1 = std::min(img.width(), x0 + w), ry1 = std::min(img.height(), y0 + h);
    for (int y = ry0; y < ry1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = rx0; x < rx1; ++x) { row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r; }
    }
}

void fill_mask_rect(petit::Image& mask, int x0, int y0, int w, int h, std::uint8_t val = 255) {
    const int rx0 = std::max(0, x0), ry0 = std::max(0, y0);
    const int rx1 = std::min(mask.width(), x0 + w), ry1 = std::min(mask.height(), y0 + h);
    for (int y = ry0; y < ry1; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = rx0; x < rx1; ++x) row[x] = val;
    }
}

petit::Image make_dialogue_bubble_frame(const petit::CoordMapper& mapper) {
    petit::Image img = make_solid_bgr(1280, 720, 62, 118, 66);
    const petit::Rect bi = mapper.roi("bubble_interior");
    fill_rect(img, bi.x, bi.y, bi.w, bi.h, 212, 234, 236);
    fill_rect(img, bi.x + 12, bi.y + 12, std::min(bi.w - 24, 160), 10, 52, 52, 52);
    return img;
}

petit::Image make_text_input_modal_frame() {
    petit::Image img = make_solid_bgr(1280, 720, 48, 80, 52);
    fill_rect(img, 410, 220, 460, 210, 200, 235, 246);
    return img;
}

void draw_player_arrow_bgr(petit::Image& img, double cx, double cy) {
    // 朝正北 (yaw=0°) 等腰亮橙三角，质心位于 (cx, cy)。
    const nav::Vec2d v0{cx, cy - 16.0}, v1{cx + 8.0, cy + 8.0}, v2{cx - 8.0, cy + 8.0};
    auto cross = [](nav::Vec2d a, nav::Vec2d c, nav::Vec2d p) {
        return (c.x - a.x) * (p.y - a.y) - (c.y - a.y) * (p.x - a.x);
    };
    const int x0 = std::max(0, static_cast<int>(cx) - 9), x1 = std::min(img.width() - 1, static_cast<int>(cx) + 9);
    const int y0 = std::max(0, static_cast<int>(cy) - 17), y1 = std::min(img.height() - 1, static_cast<int>(cy) + 9);
    for (int y = y0; y <= y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x <= x1; ++x) {
            const nav::Vec2d p{static_cast<double>(x), static_cast<double>(y)};
            const double c0 = cross(v0, v1, p), c1 = cross(v1, v2, p), c2 = cross(v2, v0, p);
            if ((c0 >= 0.0 && c1 >= 0.0 && c2 >= 0.0) || (c0 <= 0.0 && c1 <= 0.0 && c2 <= 0.0)) {
                row[x * 3 + 0] = 15; row[x * 3 + 1] = 135; row[x * 3 + 2] = 250;
            }
        }
    }
}

petit::Image make_textured_social_map(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const double fx = static_cast<double>(x);
            const double fy = static_cast<double>(y);
            const double wave = 212.0 + 16.0 * std::sin(fx * 0.043 + fy * 0.029) +
                                14.0 * std::cos(fx * 0.089 - fy * 0.067) +
                                10.0 * std::sin((fx + fy) * 0.13);
            const std::uint32_t cell =
                static_cast<std::uint32_t>((x / 23) * 73856093u ^ (y / 23) * 19349663u);
            const double blk = static_cast<double>(cell % 25u) - 12.0;
            const int r = static_cast<int>(std::clamp(wave - blk * 0.3 - 12.0, 160.0, 232.0));
            const int g = static_cast<int>(std::clamp(wave + blk * 0.7 + 6.0, 175.0, 248.0));
            const int b = static_cast<int>(std::clamp(wave - blk * 0.5 - 4.0, 165.0, 240.0));
            row[x * 3 + 0] = static_cast<std::uint8_t>(b);
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::max(g, r + 10));
            row[x * 3 + 2] = static_cast<std::uint8_t>(r);
        }
    }
    return img;
}

fs::path create_cached_island(const fs::path& pi_root,
                              const std::string& island_id,
                              const nav::GridData& grid) {
    const auto dir_res = nav::island_dir_path(pi_root, island_id);
    EXPECT_TRUE(dir_res.ok());
    const fs::path idir = dir_res.value;
    fs::create_directories(idir);

    nav::IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = "SynthSocialIsle";
    meta.tile_size_px = grid.tile_size_px;
    meta.grid_w = grid.width;
    meta.grid_h = grid.height;
    meta.pano_w = static_cast<int>(std::lround(grid.width * grid.tile_size_px));
    meta.pano_h = static_cast<int>(std::lround(grid.height * grid.tile_size_px));
    meta.updated_at = 1770002222;

    nav::CalibrationData calib{};
    calib.arrow_foot_offset_px = 0.0;
    calib.v_walk = 3.2;
    calib.deg_per_camera_px = 0.25;

    EXPECT_TRUE(nav::save_island_meta(idir / "pano_meta.json", meta).ok());
    EXPECT_TRUE(nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
    EXPECT_TRUE(nav::save_calibration(idir / "calibration.json", calib).ok());
    const petit::Image synth_pano = make_textured_social_map(meta.pano_w, meta.pano_h);
    EXPECT_TRUE(nav::save_png_file(idir / "pano_rect.png", synth_pano.view()).ok());
    nav::MapObject tree{};
    tree.id = "tree_0001";
    tree.species = "plain";
    tree.x = 6.5;
    tree.y = 6.5;
    tree.trunk_x = 6.5;
    tree.trunk_y = 6.5;
    EXPECT_TRUE(nav::save_map_objects(idir / "objects.json", {tree}).ok());
    nav::UserMapOverrides ov{};
    ov.island_id = island_id;
    ov.revision = 1;
    EXPECT_TRUE(nav::save_user_overrides(idir / "user_overrides.json", ov).ok());
    return idir;
}

} // namespace

// ============================================================================
// 1. 精确 L2 EDT、2D 等高线海岸纯追踪（过滤内陆水洼）与转向律
// ============================================================================

PETIT_TEST(V6EdtL2AndCoastalContour2D) {
    // 1. compute_edt_l2 与暴力 O(W^2*H^2) 精确 L2 逐像素误差 < 1e-4。
    constexpr int kW = 36;
    constexpr int kH = 28;
    petit::Image blocked(kW, kH, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(blocked, 0, 0, 4, kH, 255);
    fill_mask_rect(blocked, 18, 10, 5, 4, 255);
    blocked.row(22)[30] = 255;

    const std::vector<float> edt = petit::compute_edt_l2(blocked.view());
    EXPECT_EQ(edt.size(), static_cast<std::size_t>(kW * kH));

    std::vector<std::pair<int, int>> obs;
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            if (blocked.row(y)[x] != 0) obs.emplace_back(x, y);
        }
    }
    double max_err = 0.0;
    for (int y = 0; y < kH; ++y) {
        for (int x = 0; x < kW; ++x) {
            double best = 1e18;
            for (const auto& [ox, oy] : obs) {
                const double d = std::hypot(static_cast<double>(x - ox), static_cast<double>(y - oy));
                if (d < best) best = d;
            }
            max_err = std::max(max_err, std::abs(static_cast<double>(edt[static_cast<std::size_t>(y * kW + x)]) - best));
        }
    }
    EXPECT_TRUE(max_err < 1e-4);

    // 2. plan_coastal_contour_2d：左侧触边外海 + 右侧近距内陆水洼 -> 仅沿触边外海规划有向巡逻轨。
    petit::Image ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(ocean, 0, 0, 82, 180, 255);     // 左侧触边外海 (x_720 = 0..328)
    fill_mask_rect(ocean, 165, 85, 28, 28, 255);   // 未触屏边的内陆孤立水洼（更接近角色 x=640）
    const auto plan = petit::plan_coastal_contour_2d(
        ocean.view(), petit::OceanSide::Left, {}, 55.0, 165.0, 280.0, 640.0, 420.0);
    EXPECT_TRUE(plan.has_value());
    EXPECT_EQ(plan->ocean_side, petit::OceanSide::Left);
    // 巡逻轨应落在左侧外海向右偏置 ~55px 处 (328 + 55 ≈ 383)，绝不被 x_720≈660..772 的内陆水洼吸走。
    EXPECT_TRUE(plan->nearest_x_720 > 330.0 && plan->nearest_x_720 < 440.0);
    EXPECT_TRUE(plan->target_y_720 < 420.0);
    EXPECT_TRUE(plan->arc_ahead_px > 40.0);

    // 3. contour_2d_steer_step：死区、>55° 原地转向、反号阻尼 vs 同号持续过弯增益。
    const auto dead = petit::contour_2d_steer_step(petit::OceanSide::Left, 4.0, 3.0);
    EXPECT_FALSE(dead.need_pivot);
    EXPECT_EQ(dead.dx, 0);

    const auto pivot = petit::contour_2d_steer_step(petit::OceanSide::Left, -68.0, -30.0);
    EXPECT_TRUE(pivot.need_pivot);
    EXPECT_TRUE(pivot.turning_seaward);
    EXPECT_TRUE(pivot.dx < -150);

    const auto osc = petit::contour_2d_steer_step(petit::OceanSide::Left, 24.0, -18.0);
    const auto sus = petit::contour_2d_steer_step(petit::OceanSide::Left, 24.0, 20.0);
    EXPECT_FALSE(osc.need_pivot);
    EXPECT_FALSE(sus.need_pivot);
    EXPECT_TRUE(std::abs(sus.dx) > std::abs(osc.dx));
}

// ============================================================================
// 2. 半岛对岸海面过滤、凹湾转向门控、弧线前向位移、远海地平线与 S-curve 掉头
// ============================================================================

PETIT_TEST(V6ShorelineEdgeConcaveBayHorizonAndSmoothTurn) {
    // 1. row_shoreline_edge_720（通过 analyze_coastline 公开接口测试）：
    // 左海巡逻时，半岛对岸从右侧绕入甚至越过画面中线的海面必须被忽略，仍紧跟左侧海岸。
    petit::Image pen_mask(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(pen_mask, 0, 25, 70, 125, 255);    // 左侧巡逻海面 (edge_720 ≈ 276)
    fill_mask_rect(pen_mask, 145, 25, 175, 125, 255); // 半岛右侧对岸绕入过中线的海面（距左海 >= sep_px）
    const auto ca = petit::analyze_coastline(pen_mask.view(), petit::OceanSide::Left, 165.0);
    EXPECT_TRUE(ca.ahead_edge_x_720.has_value());
    EXPECT_TRUE(*ca.ahead_edge_x_720 >= 250.0 && *ca.ahead_edge_x_720 <= 310.0);

    // 2. apply_concave_bay_steering：脚前走廊+前方海面双受阻输出 >=230 原地过弯；仅远海顶带温和偏航 165。
    const double hard_bay = petit::apply_concave_bay_steering(
        petit::OceanSide::Left, 20.0, /*front=*/0.62, /*corridor=*/0.50, /*inward_bend=*/80.0);
    EXPECT_TRUE(hard_bay >= 230.0);
    const double soft_far = petit::apply_concave_bay_steering(
        petit::OceanSide::Left, 20.0, /*front=*/0.72, /*corridor=*/0.05, /*inward_bend=*/20.0);
    EXPECT_NEAR(soft_far, 165.0, 1e-6);
    const double unchanged = petit::apply_concave_bay_steering(
        petit::OceanSide::Left, 20.0, /*front=*/0.20, /*corridor=*/0.05, /*inward_bend=*/10.0);
    EXPECT_NEAR(unchanged, 20.0, 1e-6);

    // 3. curved_forward_progress_px 半角弧线前向位移还原。
    EXPECT_NEAR(petit::curved_forward_progress_px(0.0, 10.0, 0.0), 10.0, 1e-6);
    // angle=60° -> half=30°, dx=-5, dy=10*cos(30°)=8.660254 -> 10.0。
    EXPECT_NEAR(petit::curved_forward_progress_px(-5.0, 8.6602540378, 60.0), 10.0, 1e-4);

    // 4. ahead_horizon_ocean_ratio 顶部 30% 远海带占比。
    petit::Image hor_mask(320, 180, petit::PixelFormat::Gray8, 0);
    EXPECT_NEAR(petit::ahead_horizon_ocean_ratio(hor_mask.view()), 0.0, 1e-6);
    fill_mask_rect(hor_mask, 38, 0, 244, 54, 255);
    EXPECT_TRUE(petit::ahead_horizon_ocean_ratio(hor_mask.view()) > 0.95);

    // 5. SmoothTurnServo：首拍 0.48s 后退脱墙 + 过冲后自动 Rollback 回退至最佳目标并锁定。
    petit::SmoothTurnConfig tcfg{};
    petit::SmoothTurnServo servo(petit::OceanSide::Left, tcfg, /*close_to_rock=*/true);
    double now = 10.0;
    const auto s0 = servo.step(now, petit::OceanSide::Left, 0.20, true, 0.0, 0.0);
    EXPECT_EQ(s0.action, petit::SmoothTurnAction::Backoff);
    EXPECT_NEAR(s0.backoff_s, 0.48, 1e-6);

    bool recorded_good = false;
    bool saw_rollback = false;
    bool locked = false;
    for (int i = 0; i < 40; ++i) {
        now += 0.15;
        const int prog = std::abs(servo.net_yaw_dx());
        petit::SmoothTurnStep st{};
        if (!recorded_good && prog >= tcfg.min_turn_dx) {
            // 在达标角给出一次对岸合法候选（偏航略大未直接锁定），随后模拟丢海超预算触发 Rollback。
            recorded_good = true;
            st = servo.step(now, petit::OceanSide::Right, 0.25, true, 160.0, 0.05);
        } else if (recorded_good && !saw_rollback) {
            st = servo.step(now, petit::OceanSide::None, 0.0, false, std::nullopt, 0.0);
        } else {
            st = servo.step(now, petit::OceanSide::Right, 0.25, true, 160.0, 0.05);
        }
        if (st.action == petit::SmoothTurnAction::Rollback) {
            saw_rollback = true;
            EXPECT_TRUE(st.yaw_dx > 0); // old=Left 时 turn_sign=-1，回退增量必须反号为正
        }
        if (st.action == petit::SmoothTurnAction::Locked) {
            locked = true;
            EXPECT_EQ(st.target_side, petit::OceanSide::Right);
            break;
        }
    }
    EXPECT_TRUE(recorded_good);
    EXPECT_TRUE(saw_rollback);
    EXPECT_TRUE(locked);
}

// ============================================================================
// 3. 日落沙滩顶帽红圈、防吞食预检、烹饪槽品质拦截与【焕彩】词条区分
// ============================================================================

PETIT_TEST(V6BobberTophatSunsetRedRingCookingAndRadiant) {
    // 1. red_prominence_tophat_13x13 与日落暖红沙滩细红瞄准环检出。
    petit::Image sunset = make_solid_bgr(1280, 720, 95, 125, 190); // 大片暖红背景 R-max(G,B)=65
    constexpr double kCx = 640.0;
    constexpr double kCy = 340.0;
    constexpr double kRx = 42.0;
    constexpr double kRy = 30.0;
    for (int y = 290; y <= 390; ++y) {
        std::uint8_t* row = sunset.row(y);
        for (int x = 580; x <= 700; ++x) {
            const double norm = std::hypot((x - kCx) / kRx, (y - kCy) / kRy);
            if (std::abs(norm - 1.0) <= 0.085) {
                row[x * 3 + 0] = 20;
                row[x * 3 + 1] = 28;
                row[x * 3 + 2] = 248;
            }
        }
    }
    const petit::Image tophat = petit::BobberDetector::red_prominence_tophat_13x13(sunset.view());
    EXPECT_EQ(tophat.width(), 1280);
    EXPECT_EQ(tophat.height(), 720);
    EXPECT_EQ(tophat.row(180)[300], std::uint8_t{0}); // 均匀暖红沙滩完全归零
    EXPECT_TRUE(tophat.row(static_cast<int>(kCy))[static_cast<int>(kCx + kRx)] > 100);

    petit::CoordMapper mapper(1280, 720);
    const auto red_hit = petit::BobberDetector::detect_red_land_ring(sunset.view(), mapper);
    EXPECT_TRUE(red_hit.has_value());
    EXPECT_EQ(red_hit->state, petit::BobberState::Red);
    EXPECT_NEAR(red_hit->center.x, kCx, 10.0);
    EXPECT_NEAR(red_hit->center.y, kCy, 10.0);

    // 2. 防吞食空闲守卫 is_pre_eat_hud_ready：对话气泡期间拒绝补食，纯大世界画面放行。
    V6SocialClock clk;
    V6SocialTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    const petit::Image bubble_frame = make_dialogue_bubble_frame(mapper);
    const petit::Image clean_world = make_solid_bgr(1280, 720, 62, 118, 66);
    EXPECT_FALSE(petit::is_pre_eat_hud_ready(ctx, bubble_frame.view(), false));
    EXPECT_TRUE(petit::is_pre_eat_hud_ready(ctx, clean_world.view(), false));

    // 3. CookingDetector 食材槽分级（Normal/Blue 放行，Purple/Gold 拦截）与中性继续点 (590, 660)。
    using PxVec = std::vector<std::array<double, 3>>;
    const auto r_norm = petit::CookingDetector::classify_slot_bg_pixels(
        PxVec(20, petit::CookingDetector::kSlotSwatchNormalBgr));
    const auto r_blue = petit::CookingDetector::classify_slot_bg_pixels(
        PxVec(20, petit::CookingDetector::kSlotSwatchBlueBgr));
    const auto r_purp = petit::CookingDetector::classify_slot_bg_pixels(
        PxVec(20, petit::CookingDetector::kSlotSwatchPurpleBgr));
    const auto r_gold = petit::CookingDetector::classify_slot_bg_pixels(
        PxVec(20, petit::CookingDetector::kSlotSwatchGoldBgr));
    EXPECT_EQ(r_norm.rarity, petit::CookSlotRarity::Normal);
    EXPECT_EQ(r_blue.rarity, petit::CookSlotRarity::Blue);
    EXPECT_EQ(r_purp.rarity, petit::CookSlotRarity::Purple);
    EXPECT_EQ(r_gold.rarity, petit::CookSlotRarity::Gold);

    const petit::Point cont_pt = petit::CookingDetector::safe_continue_point(mapper);
    EXPECT_EQ(cont_pt.x, 590);
    EXPECT_EQ(cont_pt.y, 660);

    // 4. 【焕彩】个体解析绝不把「薄荷炫彩灯鱼」误判为焕彩，且前缀【焕彩】绝不截断其后鱼名。
    EXPECT_TRUE(petit::is_radiant_catch_text({"获得了【焕彩】锦鲤"}));
    EXPECT_FALSE(petit::is_radiant_catch_text({"获得了薄荷炫彩灯鱼"}));
    EXPECT_FALSE(petit::is_radiant_catch_text({"薄荷炫彩灯鱼"}));
    const auto info_rad = petit::extract_catch_info({"钓到了【焕彩】薄荷炫彩灯鱼"});
    EXPECT_TRUE(info_rad.is_radiant);
    EXPECT_EQ(info_rad.name.value_or(""), std::string("薄荷炫彩灯鱼"));

    const auto info_stingray_prefix = petit::extract_catch_info({"【焕彩】花尾燕魟"}, /*dialogue_only=*/false);
    EXPECT_TRUE(info_stingray_prefix.is_radiant);
    EXPECT_EQ(info_stingray_prefix.name.value_or(""), std::string("花尾燕魟"));

    const auto info_stingray_dlg = petit::extract_catch_info({"钓到了【焕彩】花尾燕缸"}, /*dialogue_only=*/true);
    EXPECT_TRUE(info_stingray_dlg.is_radiant);
    EXPECT_EQ(info_stingray_dlg.name.value_or(""), std::string("花尾燕魟"));

    const auto info_rare_koi = petit::extract_catch_info({"钓到了少见的【焕彩】锦鲤"}, /*dialogue_only=*/true);
    EXPECT_TRUE(info_rare_koi.is_radiant);
    EXPECT_EQ(info_rare_koi.name.value_or(""), std::string("锦鲤"));
}

// ============================================================================
// 4. 友邻 4 对双向异体字别名 & NPC 聊天安全护栏与严格零 PII
// ============================================================================

PETIT_TEST(V6ResidentCatalogAliasesAndNpcChatPr33) {
    // 1. 全部 4 对双向异体字别名校验。
    const std::array<std::pair<std::string_view, std::string_view>, 4> kPairs = {{
        {"萨飞里", "萨菲里"},
        {"绵朵莉", "棉朵莉"},
        {"缇卡", "媞卡"},
        {"热贝尔", "热贝儿"},
    }};
    for (const auto& [canon, var] : kPairs) {
        const auto c1 = nav::resident_name_candidates(canon);
        const auto c2 = nav::resident_name_candidates(var);
        EXPECT_EQ(c1.size(), std::size_t{2});
        EXPECT_EQ(c2.size(), std::size_t{2});
        EXPECT_TRUE(nav::text_matches_resident_name(var, canon));
        EXPECT_TRUE(nav::text_matches_resident_name(canon, var));
        EXPECT_FALSE(nav::text_matches_resident_name("无关文本", canon));
    }

    // 2. NpcChatConfig：target_preset、rounds=0 持续模式与显式名覆盖优先级。
    const auto cfg_preset = petit::NpcChatConfig::from_json(R"({"target_preset":"萨飞里","rounds":0})");
    EXPECT_EQ(cfg_preset.target_preset, std::string("萨飞里"));
    EXPECT_EQ(cfg_preset.target_name, std::string("萨飞里"));
    EXPECT_EQ(cfg_preset.rounds, 0);

    const auto cfg_ovr = petit::NpcChatConfig::from_json(
        R"({"target_preset":"萨飞里","target_name":"SynthExplicit01","rounds":"4"})");
    EXPECT_EQ(cfg_ovr.target_name, std::string("SynthExplicit01"));
    EXPECT_EQ(cfg_ovr.rounds, 4);

    // PR #1794: 250 / custom 1-999 rounds support and upper clamp at 999.
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":250})").rounds, 250);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":999})").rounds, 999);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":1500})").rounds, 999);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":-3})").rounds, 0);

    petit::CoordMapper mapper(1280, 720);
    const petit::Image dlg_frame = make_dialogue_bubble_frame(mapper);
    const petit::Image modal_frame = make_text_input_modal_frame();
    const petit::Image world_frame = make_solid_bgr(1280, 720, 62, 118, 66);
    const petit::Rect speaker_roi{330, 488, 250, 52};
    const petit::Rect choice_roi = mapper.roi("dialogue_choice");
    const petit::Rect modal_btns_roi{380, 450, 520, 85};
    const petit::Point cont_pt = mapper.point("dialogue_continue");

    // 3a. 误入非目标友邻对话：至多点击 1 次退出胶囊，绝不盲点 cont_pt，绝不计轮次。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return dlg_frame; });
        const petit::Rect exit_box{900, 420, 140, 40};
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, speaker_roi)) return {{"莫白", {360, 498, 70, 30}, 0.98}};
            if (rects_overlap(roi, choice_roi)) return {{"现在没事了", exit_box, 0.98}};
            return {};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::NpcChatConfig ncfg{};
        ncfg.target_name = "SynthPrivacyTarget888";
        ncfg.rounds = 2;
        ncfg.use_cached_map = false;
        ncfg.nav_mode = "nearby_only";
        const auto res = petit::run_npc_chat(ctx, ncfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks.front().x, exit_box.center().x);
        EXPECT_FALSE(tb.clicks.front().x == cont_pt.x && tb.clicks.front().y == cont_pt.y);
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("SynthPrivacyTarget888") == std::string::npos);
        }
    }

    // 3b. 自由输入弹窗连续 3 次取消无响应立即停机（3-strike cap），且日志零 PII。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return modal_frame; });
        const petit::Rect cancel_box{480, 470, 90, 36};
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, modal_btns_roi)) {
                return {{"取消", cancel_box, 0.99}, {"确认", {720, 470, 90, 36}, 0.99}};
            }
            return {};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::NpcChatConfig ncfg{};
        ncfg.target_name = "SynthModalTarget999";
        ncfg.rounds = 1;
        ncfg.use_cached_map = false;
        ncfg.nav_mode = "nearby_only";
        const auto res = petit::run_npc_chat(ctx, ncfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.text_modals_cancelled, 3);
        EXPECT_EQ(res.rounds_completed, 0);
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("SynthModalTarget999") == std::string::npos);
        }
    }

    // 3c. 偏好非输入优先级：跳过「最近看过一本书」，优先「对，我听了」与「最近没看书」。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int step = 0;
        V6SocialFrames frames([&](int) {
            ++step;
            return (step <= 4) ? dlg_frame : world_frame;
        });
        const petit::Rect chat_box{900, 340, 140, 36};
        const petit::Rect trig_box{900, 300, 140, 36};
        const petit::Rect gen_box{900, 380, 140, 36};
        const petit::Rect mem_box{900, 440, 140, 36};
        const petit::Rect dec_box{900, 490, 140, 36};
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, speaker_roi)) return {{"萨菲里", {360, 498, 80, 30}, 0.99}};
            if (!rects_overlap(roi, choice_roi)) return {};
            if (step == 1) return {{"找你聊天", chat_box, 0.99}};
            if (step == 2) {
                return {
                    {"最近看过一本书", trig_box, 0.99},
                    {"今天风很轻", gen_box, 0.99},
                    {"对，我听了", mem_box, 0.99},
                };
            }
            if (step == 3) {
                return {
                    {"最近读过……", trig_box, 0.99},
                    {"今天天气真好", gen_box, 0.99},
                    {"最近没看书", dec_box, 0.99},
                };
            }
            if (step == 4) return {{"找你聊天", chat_box, 0.99}};
            return {};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::NpcChatConfig ncfg{};
        ncfg.target_name = "萨飞里"; // 匹配名牌「萨菲里」异体字
        ncfg.rounds = 1;
        ncfg.use_cached_map = false;
        ncfg.nav_mode = "nearby_only";
        const auto res = petit::run_npc_chat(ctx, ncfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_TRUE(tb.clicks.size() >= std::size_t{3});
        EXPECT_EQ(tb.clicks[0].y, chat_box.center().y);
        EXPECT_EQ(tb.clicks[1].y, mem_box.center().y); // 优先记忆确认而非触发词/普通回复
        EXPECT_EQ(tb.clicks[2].y, dec_box.center().y); // 优先安全否定而非触发词/普通回复
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("萨飞里") == std::string::npos);
            EXPECT_TRUE(l.find("萨菲里") == std::string::npos);
            EXPECT_TRUE(l.find("对，我听了") == std::string::npos);
        }
    }
}

// ============================================================================
// 5. AutoNavigate(coast)、移动端 M 图友邻追踪与 River / Bazaar NavSession 接线
// ============================================================================

PETIT_TEST(V6AutoNavigateCoastMobileTrackingAndFishingNavWiring) {
    // 1. AutoNavigateConfig::from_json。
    const auto acfg_def = petit::AutoNavigateConfig::from_json("{}");
    EXPECT_EQ(acfg_def.target_type, std::string("npc"));
    EXPECT_TRUE(acfg_def.use_cached_map);
    EXPECT_TRUE(acfg_def.auto_open_map_track);

    const auto acfg = petit::AutoNavigateConfig::from_json(
        R"({"target_type":"coast","use_cached_map":false,"island_id":"synth_isle_77","auto_open_map_track":false})");
    EXPECT_EQ(acfg.target_type, std::string("coast"));
    EXPECT_FALSE(acfg.use_cached_map);
    EXPECT_EQ(acfg.island_id, std::string("synth_isle_77"));
    EXPECT_FALSE(acfg.auto_open_map_track);

    petit::CoordMapper mapper(1280, 720);

    // 2. run_auto_navigate(target_type="coast") 在已见海画面下直判到位。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image ocean_frame = make_solid_bgr(1280, 720, 215, 115, 25);
        V6SocialFrames frames([&](int) { return ocean_frame; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::AutoNavigateConfig ccfg{};
        ccfg.target_type = "coast";
        ccfg.use_cached_map = false;
        ccfg.timeout_s = 15.0;
        const auto res = petit::run_auto_navigate(ctx, ccfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.arrived);
        EXPECT_EQ(tb.ops, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. start_mobile_map_tracking：开图 -> 友邻页签 -> 扫描 9 头像槽（命中双向别名「萨菲里」）-> 点追踪 -> RAII 关图。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image world_frame = make_solid_bgr(1280, 720, 62, 118, 66);
        // 地图底部条背景浅米色 (205, 215, 220)，在第 2 个头像槽 (260, 602) 绘高对比棋盘头像通过 slot_has_portrait。
        petit::Image map_roster = make_solid_bgr(1280, 720, 205, 215, 220);
        for (int dy = -20; dy < 20; dy += 4) {
            for (int dx = -20; dx < 20; dx += 4) {
                const bool dark = (((dx + dy) / 4) % 2) == 0;
                fill_rect(map_roster, 260 + dx, 602 + dy, 4, 4,
                          dark ? 35 : 235, dark ? 45 : 210, dark ? 140 : 120);
            }
        }
        bool slot2_clicked = false;
        V6SocialFrames frames([&](int) { return tb.map_open ? map_roster : world_frame; });
        const petit::Rect tabs_roi{50, 465, 440, 95};
        const petit::Rect name_roi{960, 260, 310, 240};
        const petit::Rect track_roi{960, 475, 310, 115};
        const petit::Rect phone_apps = mapper.roi("phone_apps");
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!tb.map_open) return {};
            if (tb.phone_open && rects_overlap(roi, phone_apps)) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (tb.phone_open) return {};
            if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            if (rects_overlap(roi, tabs_roi)) return {{"友邻", {130, 480, 60, 32}, 0.99}};
            for (const auto& pt : tb.clicks) {
                if (std::abs(pt.x - 260) <= 10 && std::abs(pt.y - 602) <= 10) slot2_clicked = true;
            }
            if (slot2_clicked && rects_overlap(roi, name_roi)) {
                return {{"萨菲里", {1020, 310, 100, 34}, 0.98}};
            }
            if (slot2_clicked && rects_overlap(roi, track_roi)) {
                return {{"寻找友邻", {1040, 510, 120, 40}, 0.98}};
            }
            return {};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const bool tracked = petit::start_mobile_map_tracking(ctx, "萨飞里");
        EXPECT_TRUE(tracked);
        EXPECT_EQ(tb.phone_clicks, 1);
        EXPECT_EQ(tb.map_close_clicks, 1);
        EXPECT_FALSE(tb.map_open);
        EXPECT_EQ(guard.active_count(), 0);
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("keyevent 4") == std::string::npos);
            EXPECT_TRUE(l.find("萨飞里") == std::string::npos);
        }
    }

    // 3b. PR #1044：大地图友邻横向翻页查找（目标位于第 2 页）+ 未找到时无 PII 结构化诊断日志。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image world_frame = make_solid_bgr(1280, 720, 62, 118, 66);
        auto make_page = [&](int base_b, bool fill_tail) {
            petit::Image img = make_solid_bgr(1280, 720, 205, 215, 220);
            const std::array<int, 2> xs = fill_tail ? std::array<int, 2>{148, 932} : std::array<int, 2>{148, 260};
            for (int sx : xs) {
                for (int dy = -20; dy < 20; dy += 4) {
                    for (int dx = -20; dx < 20; dx += 4) {
                        const bool dark = (((dx + dy) / 4) % 2) == 0;
                        fill_rect(img, sx + dx, 602 + dy, 4, 4,
                                  dark ? base_b : 235, dark ? 45 : 210, dark ? 140 : 120);
                    }
                }
            }
            return img;
        };
        const petit::Image page1 = make_page(35, true);
        const petit::Image page2 = make_page(95, false);
        V6SocialFrames frames([&](int) {
            if (!tb.map_open) return world_frame;
            return (tb.swipes > 0) ? page2 : page1;
        });
        const petit::Rect tabs_roi{50, 465, 440, 95};
        const petit::Rect name_roi{960, 260, 310, 240};
        const petit::Rect track_roi{960, 475, 310, 115};
        const petit::Rect phone_apps = mapper.roi("phone_apps");
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!tb.map_open) return {};
            if (tb.phone_open && rects_overlap(roi, phone_apps)) {
                return {{"友呼", {180, 220, 60, 40}, 0.99}, {"地图", {252, 550, 60, 40}, 0.99}};
            }
            if (tb.phone_open) return {};
            if (roi.x >= 800 && roi.y <= 40) return {{"区域负荷显示", {920, 24, 140, 32}, 0.99}};
            if (rects_overlap(roi, tabs_roi)) return {{"友邻", {130, 480, 60, 32}, 0.99}};
            if (rects_overlap(roi, name_roi)) {
                if (tb.swipes > 0) return {{"云果", {1020, 310, 100, 34}, 0.98}};
                return {{"莫白", {1020, 310, 100, 34}, 0.98}};
            }
            if (rects_overlap(roi, track_roi)) {
                return {{"寻找友邻", {1040, 510, 120, 40}, 0.98}};
            }
            return {};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        EXPECT_TRUE(petit::start_mobile_map_tracking(ctx, "云果"));
        EXPECT_TRUE(tb.swipes >= 1);

        // 未找到时应输出结构化诊断（页签/扫描/停止），且绝不回显原始目标名或已见友邻名。
        tb.swipes = 0;
        tb.map_open = false;
        tb.phone_open = false;
        logs.clear();
        EXPECT_FALSE(petit::start_mobile_map_tracking(ctx, "不存在的友邻"));
        bool has_diag = false;
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("不存在的友邻") == std::string::npos);
            EXPECT_TRUE(l.find("莫白") == std::string::npos);
            EXPECT_TRUE(l.find("云果") == std::string::npos);
            if (l.find("页签=") != std::string::npos && l.find("扫描=") != std::string::npos &&
                l.find("停止=") != std::string::npos) {
                has_diag = true;
            }
        }
        EXPECT_TRUE(has_diag);

        // 任务被取消时应静默退出，不输出未找到告警。
        tb.swipes = 0;
        tb.map_open = false;
        tb.phone_open = false;
        logs.clear();
        ctx.is_stopping = []() { return true; };
        EXPECT_FALSE(petit::start_mobile_map_tracking(ctx, "云果"));
        EXPECT_TRUE(logs.empty());
        ctx.is_stopping = nullptr;
    }

    // 4. PetitRiverFishing & PetitBazaarBridgeFishing 统一 NavSession 接线验证。
    V6SocialTempDir tmp("fishing_nav");
    nav::GridData grid{};
    grid.width = 16;
    grid.height = 12;
    grid.tile_size_px = 32.0;
    grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));
    const std::string island_id = "synth_v6_fish_isle";
    const fs::path idir = create_cached_island(tmp.path, island_id, grid);

    petit::Image map_frame = make_textured_social_map(1280, 720);
    draw_player_arrow_bgr(map_frame, 6.5 * 32.0, 5.5 * 32.0);
    const petit::Image world_frame = make_solid_bgr(1280, 720, 62, 118, 66);

    // 4a. RiverFishing：开图挂载 NavSession("river_fishing")，退出经 NavIdleGuard 恢复 idle。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return tb.map_open ? map_frame : world_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.phone_open && rects_overlap(roi, mapper.roi("phone_apps"))) {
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

        petit::PatrolFishingConfig rcfg{};
        rcfg.patrol_minutes = 0.02;
        rcfg.auto_eat = false;
        rcfg.use_cached_map = true;
        rcfg.island_id = island_id;
        const auto rres = petit::run_river_fishing(ctx, rcfg);
        EXPECT_TRUE(rres.ok);
        EXPECT_EQ(tb.phone_clicks, 1);
        EXPECT_EQ(tb.map_close_clicks, 1);
        EXPECT_EQ(guard.active_count(), 0);
        const auto snap = nav::load_minimap_state(idir / "minimap_state.json");
        EXPECT_TRUE(snap.ok());
        EXPECT_EQ(snap.value.status, std::string("idle"));
    }

    // 4b. BazaarBridgeFishing：被动接入 NavSession("bazaar_fishing", allow_initial_map_open=false)，绝不开图。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return world_frame; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.debug_root = tmp.path;

        petit::PatrolFishingConfig bcfg{};
        bcfg.patrol_minutes = 0.02;
        bcfg.auto_eat = false;
        bcfg.avoid_competition = false;
        bcfg.use_cached_map = true;
        bcfg.island_id = island_id;
        const auto bres = petit::run_bazaar_bridge_fishing(ctx, bcfg);
        EXPECT_TRUE(bres.ok);
        EXPECT_EQ(tb.phone_clicks, 0);
        EXPECT_EQ(tb.map_close_clicks, 0);
        EXPECT_EQ(guard.active_count(), 0);
        const auto snap = nav::load_minimap_state(idir / "minimap_state.json");
        EXPECT_TRUE(snap.ok());
        EXPECT_EQ(snap.value.status, std::string("idle"));
    }
}

// ============================================================================
// 5. v0.2.1 近海白浪连通扩展（排除孤立白块、暖沙滩、木码头与角色剪影）
// ============================================================================

PETIT_TEST(V6ExtendOceanWithSurf) {
    // 1. 连通近海冷白浪成功并入；暖沙滩、孤立内陆白块与木码头区域不被并入。
    petit::Image frame = make_solid_bgr(320, 180, 110, 165, 200); // 暖干沙滩 (B-R = -90)
    fill_rect(frame, 0, 0, 90, 180, 180, 100, 30);               // 左侧深蓝海面
    fill_rect(frame, 90, 40, 8, 100, 235, 232, 225);             // 紧贴海面的冷白浪花带（0.03*w 内）
    fill_rect(frame, 125, 50, 16, 30, 240, 238, 232);            // 隔着暖沙滩的孤立内陆白块（不连通）

    petit::Image ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(ocean, 0, 0, 90, 180, 255);
    petit::Image pier(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(pier, 90, 120, 25, 20, 255); // 覆盖白浪带底部一段，应被保护

    const petit::Image ext = petit::extend_ocean_with_surf(frame.view(), ocean.view(), pier.view());
    EXPECT_EQ(ext.width(), 320);
    EXPECT_EQ(ext.height(), 180);
    EXPECT_EQ(ext.row(80)[95], std::uint8_t{255});   // 紧贴水线的白浪成功并入
    EXPECT_EQ(ext.row(65)[132], std::uint8_t{0});    // 孤立内陆白块未误扩
    EXPECT_EQ(ext.row(20)[102], std::uint8_t{0});    // 暖干沙滩未误扩
    EXPECT_EQ(ext.row(130)[102], std::uint8_t{0});   // 木码头区域被保护

    // 2. 角色剪影圆 (160, 104, r=12) 必须被清除，并切断白衣服将浪花桥接到内陆的路径。
    petit::Image avatar_frame = make_solid_bgr(320, 180, 110, 165, 200);
    fill_rect(avatar_frame, 0, 0, 135, 180, 180, 100, 30);
    fill_rect(avatar_frame, 135, 96, 55, 17, 238, 236, 232); // 横跨角色圆中心 (160, 104) 直到 x=189
    petit::Image avatar_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(avatar_ocean, 0, 0, 135, 180, 255);

    const petit::Image avatar_ext = petit::extend_ocean_with_surf(avatar_frame.view(), avatar_ocean.view());
    EXPECT_EQ(avatar_ext.row(104)[140], std::uint8_t{255}); // 角色海侧连通浪花保留
    EXPECT_EQ(avatar_ext.row(104)[160], std::uint8_t{0});   // 角色圆心受保护
    EXPECT_EQ(avatar_ext.row(104)[182], std::uint8_t{0});   // 被角色圆阻断的内陆白块不得桥接

    // 3. 原海面占比低于 15000/(1280*720) 时直接返回原掩膜拷贝。
    petit::Image tiny_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(tiny_ocean, 0, 0, 20, 20, 255); // 400 px < 938 px
    const petit::Image tiny_ext = petit::extend_ocean_with_surf(frame.view(), tiny_ocean.view());
    EXPECT_EQ(petit::count_nonzero(tiny_ext.view()), 400);

    // 4. 冬季雪地内陆河防护：大面积冷白雪地紧贴 ~7% 内陆河时，不得将白雪泛洪为近海白浪。
    petit::Image snow_frame = make_solid_bgr(320, 180, 224, 220, 216); // 全屏冷白雪地
    fill_rect(snow_frame, 0, 0, 80, 50, 180, 100, 30);                 // 左上角 ~6.9% 内陆河
    petit::Image river_mask(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(river_mask, 0, 0, 80, 50, 255);
    const petit::Image snow_ext = petit::extend_ocean_with_surf(snow_frame.view(), river_mask.view());
    EXPECT_EQ(petit::count_nonzero(snow_ext.view()), 4000);
}

PETIT_TEST(V6CoastalContourTracksRealWaterlineInsteadOfInflatedSurf) {
    // 白浪最多再外扩 0.03*w（320 宽 = 9.6px，720p 约 38px），不能把 55px 轨道推到白浪外缘。
    petit::Image frame = make_solid_bgr(320, 180, 185, 205, 215); // 暖干沙滩
    constexpr int kWaterW = 82;
    fill_rect(frame, 0, 0, kWaterW, 180, 195, 125, 18);          // 左侧真实海面，x_720 = 328
    fill_rect(frame, kWaterW, 0, 40, 180, 235, 232, 225);        // 40px 宽冷白浪花带

    petit::Image ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(ocean, 0, 0, kWaterW, 180, 255);

    const auto raw_plan = petit::plan_coastal_contour_2d(
        ocean.view(), petit::OceanSide::Left, {}, 55.0, 165.0, 280.0, 640.0, 420.0);
    EXPECT_TRUE(raw_plan.has_value());
    const double true_waterline_x_720 = static_cast<double>(kWaterW) * 4.0;
    const double raw_gap_px = raw_plan->nearest_x_720 - true_waterline_x_720;
    EXPECT_TRUE(raw_gap_px >= 43.0 && raw_gap_px <= 68.0); // 55px 基准 ± 等高线离散误差

    const petit::Image ext = petit::extend_ocean_with_surf(frame.view(), ocean.view());
    int ext_right = -1;
    for (int x = 0; x < 320; ++x) {
        if (ext.row(90)[x] != 0) ext_right = x;
    }
    EXPECT_TRUE(ext_right >= kWaterW);
    EXPECT_TRUE(ext_right <= kWaterW + 11); // 只并入紧贴水线的 <= 0.03*w，绝不吞掉整条 40px 白浪

    const auto ext_plan = petit::plan_coastal_contour_2d(
        ext.view(), petit::OceanSide::Left, {}, 55.0, 165.0, 280.0, 640.0, 420.0);
    EXPECT_TRUE(ext_plan.has_value());
    const double ext_gap_px = ext_plan->nearest_x_720 - true_waterline_x_720;
    EXPECT_TRUE(ext_gap_px > raw_gap_px);       // 白浪确实抬高了基准
    EXPECT_TRUE(ext_gap_px <= 100.0);            // 但仍贴近真实水线，不再出现旧 0.125*w 的 ~200px 漂移
}

// ============================================================================
// 6. v0.2.1 360° 抬头扫海占比（顶部裁剪 + 天空过滤）与回退步数
// ============================================================================

PETIT_TEST(V6OceanScanRatioAndRewindSteps) {
    // 1280x720 源帧 + 320x180 海面掩膜，测试跨分辨率最近邻采样与浅天蓝过滤。
    petit::Image bgr = make_solid_bgr(1280, 720, 100, 150, 180);
    fill_rect(bgr, 0, 0, 1280, 288, 240, 225, 195);    // 顶部 40% 浅天蓝 (H=100, S=48, V=240)
    fill_rect(bgr, 0, 288, 640, 216, 240, 225, 195);   // 中带左半浅天蓝
    fill_rect(bgr, 640, 288, 640, 216, 180, 90, 30);   // 中带右半深海蓝 (H=108, S=213, V=180)

    petit::Image mask(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(mask, 0, 0, 320, 126, 255); // 前 70% 行标为掩膜前景，后 30% 为陆地

    EXPECT_NEAR(petit::compute_ocean_scan_ratio(bgr.view(), mask.view(), 0.0, false), 0.70, 1e-6);
    EXPECT_NEAR(petit::compute_ocean_scan_ratio(bgr.view(), mask.view(), 0.40, false), 0.50, 1e-6);
    EXPECT_NEAR(petit::compute_ocean_scan_ratio(bgr.view(), mask.view(), 0.40, true), 0.25, 1e-6);
    EXPECT_NEAR(petit::compute_ocean_scan_ratio(bgr.view(), mask.view(), 0.0, true), 0.15, 1e-6);

    // 步数回退边界（含 best_step=1/9/18、越界钳位与 total_steps<=0）。
    EXPECT_EQ(petit::compute_rewind_scan_steps(1, 18), 17);
    EXPECT_EQ(petit::compute_rewind_scan_steps(9, 18), 9);
    EXPECT_EQ(petit::compute_rewind_scan_steps(18, 18), 0);
    EXPECT_EQ(petit::compute_rewind_scan_steps(0, 18), 17);
    EXPECT_EQ(petit::compute_rewind_scan_steps(25, 18), 0);
    EXPECT_EQ(petit::compute_rewind_scan_steps(5, 0), 0);
    EXPECT_EQ(petit::compute_rewind_scan_steps(5, -4), 0);
}

// ============================================================================
// 7. v0.2.1 Tier-1 / Tier-2 防死循环内陆轻绕预算决策（全分支）
// ============================================================================

PETIT_TEST(V6InlandNudgeBudgetAllBranches) {
    // 1. 冷却中 -> {0, 0.12}
    const auto b_cd = petit::select_inland_nudge_budget(true, 0, 0.30, 15.0, 0.0, 0.25, 45.0, 20.0);
    EXPECT_EQ(b_cd.max_stages, 0);
    EXPECT_NEAR(b_cd.min_ocean_ratio, 0.12, 1e-6);

    // 2. 连续快速卡死 -> {0, 0.12}
    const auto b_streak = petit::select_inland_nudge_budget(false, 1, 0.30, 50.0, 0.0, 0.25, 45.0, 20.0);
    EXPECT_EQ(b_streak.max_stages, 0);
    EXPECT_NEAR(b_streak.min_ocean_ratio, 0.12, 1e-6);

    // 3. 2D 缺海 (<0.05) -> {0, 0.14}；门槛已从 0.14 降到 0.05，因为浅滩边缘
    //    ocean_ratio 天然就低，误判成死角会白白掉头。
    const auto b_2d_low = petit::select_inland_nudge_budget(true, 0, 0.03, 50.0, 0.0, 0.25, 50.0, 20.0);
    EXPECT_EQ(b_2d_low.max_stages, 0);
    EXPECT_NEAR(b_2d_low.min_ocean_ratio, 0.14, 1e-6);

    // 4. 2D 实心陆地死角 (corridor < 0.15 且 dist >= 95px) -> {0, 0.14}
    const auto b_2d_dead = petit::select_inland_nudge_budget(true, 0, 0.22, 50.0, 0.0, 0.10, 95.0, 20.0);
    EXPECT_EQ(b_2d_dead.max_stages, 0);
    EXPECT_NEAR(b_2d_dead.min_ocean_ratio, 0.14, 1e-6);

    // 5. 2D 正常近岸卡阻 -> 1 阶, 保海阈值 0.14
    const auto b_2d_ok = petit::select_inland_nudge_budget(true, 0, 0.22, 50.0, 0.0, 0.10, 60.0, 20.0);
    EXPECT_EQ(b_2d_ok.max_stages, 1);
    EXPECT_NEAR(b_2d_ok.min_ocean_ratio, 0.14, 1e-6);

    // 6. 1D 缺海 (<0.05) vs 正常 1D -> 0 阶 vs 3 阶 (阈值 0.12)
    const auto b_1d_low = petit::select_inland_nudge_budget(false, 0, 0.03, 50.0, 0.0, 0.05, std::nullopt, 20.0);
    EXPECT_EQ(b_1d_low.max_stages, 0);
    EXPECT_NEAR(b_1d_low.min_ocean_ratio, 0.12, 1e-6);

    const auto b_1d_ok = petit::select_inland_nudge_budget(false, 0, 0.18, 50.0, 0.0, 0.05, std::nullopt, 20.0);
    EXPECT_EQ(b_1d_ok.max_stages, 3);
    EXPECT_NEAR(b_1d_ok.min_ocean_ratio, 0.12, 1e-6);
}

// ============================================================================
// 8. v0.2.1 纯 C++20 木码头视觉分割、障碍分析与归岸移交判定
// ============================================================================

PETIT_TEST(V6WoodenPierSegmentAnalyzeAndReturnHandoff) {
    // 1. 正样本：左侧海面 + 浅色中性干沙滩 + 紧贴海面探入前向通道的暖棕木码头。
    petit::Image pier_scene = make_solid_bgr(320, 180, 185, 205, 215); // 浅白干沙滩
    fill_rect(pier_scene, 0, 0, 115, 180, 180, 95, 35);                // 左侧海面
    fill_rect(pier_scene, 115, 36, 80, 54, 55, 105, 165);              // 暖棕木码头 (H=14, S=170, V=165)

    petit::Image ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(ocean, 0, 0, 115, 180, 255);

    const petit::Image pier_mask = petit::segment_wooden_pier(pier_scene.view(), ocean.view());
    EXPECT_EQ(pier_mask.width(), 320);
    EXPECT_EQ(pier_mask.height(), 180);
    EXPECT_TRUE(petit::count_nonzero(pier_mask.view()) > 2000);

    const petit::PierObstacleState pst = petit::analyze_pier_obstacle(pier_mask.view());
    EXPECT_TRUE(pst.detected);
    EXPECT_TRUE(pst.blocking_center);
    EXPECT_TRUE(pst.ahead_px >= 16000);
    EXPECT_TRUE(pst.pier_cx_720.has_value());
    EXPECT_TRUE(pst.pier_left_x_720.has_value());
    EXPECT_TRUE(pst.pier_right_x_720.has_value());
    EXPECT_TRUE(pst.pier_top_y_720.has_value());
    EXPECT_TRUE(pst.pier_bottom_y_720.has_value());
    EXPECT_NEAR(*pst.pier_left_x_720, 460.0, 24.0);
    EXPECT_NEAR(*pst.pier_right_x_720, 776.0, 24.0);
    EXPECT_NEAR(*pst.pier_top_y_720, 144.0, 20.0);
    EXPECT_NEAR(*pst.pier_bottom_y_720, 356.0, 20.0);
    EXPECT_TRUE(petit::is_pier_in_side_front(pst, 420.0));

    // 2. 负样本 A：纯夕阳暖棕沙滩覆盖整片陆地 -> 零误报。
    petit::Image sunset_beach = make_solid_bgr(320, 180, 65, 112, 172); // 夕阳染成木色的全沙滩
    fill_rect(sunset_beach, 0, 0, 100, 180, 180, 95, 35);
    petit::Image sunset_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(sunset_ocean, 0, 0, 100, 180, 255);
    const petit::Image sunset_pier = petit::segment_wooden_pier(sunset_beach.view(), sunset_ocean.view());
    EXPECT_EQ(petit::count_nonzero(sunset_pier.view()), 0);

    // 3. 负样本 B：远离海面的内陆木屋 (距离 > 6px) -> 零误报。
    petit::Image inland_wood = make_solid_bgr(320, 180, 185, 205, 215);
    fill_rect(inland_wood, 0, 0, 90, 180, 180, 95, 35);
    fill_rect(inland_wood, 180, 40, 55, 50, 55, 105, 165);
    petit::Image inland_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    fill_mask_rect(inland_ocean, 0, 0, 90, 180, 255);
    EXPECT_EQ(petit::count_nonzero(petit::segment_wooden_pier(inland_wood.view(), inland_ocean.view()).view()), 0);

    // 4. 负样本 C：无海面场景 -> 零误报。
    petit::Image no_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    EXPECT_EQ(petit::count_nonzero(petit::segment_wooden_pier(pier_scene.view(), no_ocean.view()).view()), 0);

    // 5. is_pier_in_side_front 与 pier_return_shoreline_reacquired（含晴天浅水透明区移交）。
    petit::PierObstacleState passed_pier{};
    passed_pier.total_px = 6000;
    passed_pier.ahead_px = 1200;
    passed_pier.blocking_center = false;
    passed_pier.pier_top_y_720 = 475.0; // 已滑落至脚后方 (>= 420 + 40)
    EXPECT_FALSE(petit::is_pier_in_side_front(passed_pier, 420.0));

    petit::CoastlineAnalysis coast{};
    coast.ocean_ratio = 0.20;
    coast.front_ocean_ratio = 0.10;
    coast.steer_err_x_720 = -120.0; // Left 海侧仍偏内陆，未回巡逻轨
    // 码头仍在侧前方时一律禁止移交。
    EXPECT_FALSE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Left, true, 0));
    // 码头仍可见 (>=3500) 且未回轨道时禁止移交。
    EXPECT_FALSE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Left, false, 5000));
    // 晴天浅水透明区：码头已消失 (<3500) 且 ocean_ratio >= 0.18 -> 安全移交！
    EXPECT_TRUE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Left, false, 1200));

    // 标准回轨（Left >= -65 / Right <= +65）与前方大海 (>=0.28) 移交。
    coast.ocean_ratio = 0.15;
    coast.steer_err_x_720 = -50.0;
    EXPECT_TRUE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Left, false, 5000));
    coast.steer_err_x_720 = 55.0;
    EXPECT_TRUE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Right, false, 5000));
    coast.steer_err_x_720 = 90.0;
    EXPECT_FALSE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Right, false, 5000));
    coast.front_ocean_ratio = 0.30;
    EXPECT_TRUE(petit::pier_return_shoreline_reacquired(coast, petit::OceanSide::Right, false, 5000));
}

// ============================================================================
// 9. v0.2.1 3-DOF 码头偏航对齐、甲板判定、绕行航点规划与摇杆扇区映射
// ============================================================================

PETIT_TEST(V6Pier3DofGeometryMath) {
    constexpr double kPi = 3.14159265358979323846;

    // 1. pier_yaw_align_dx：死区、超限置零、跨 ±180° 环绕与 [-180, 180] 限幅。
    EXPECT_EQ(petit::pier_yaw_align_dx(4.0, petit::OceanSide::Right), 0);
    EXPECT_EQ(petit::pier_yaw_align_dx(60.0, petit::OceanSide::Right), 0);
    EXPECT_EQ(petit::pier_yaw_align_dx(-10.0, petit::OceanSide::Right), 52);  // +10 * 8 * 0.65 = 52
    EXPECT_EQ(petit::pier_yaw_align_dx(-45.0, petit::OceanSide::Right), 180); // 限幅 +180
    EXPECT_EQ(petit::pier_yaw_align_dx(-170.0, petit::OceanSide::Left), -52); // target=180 -> err=-10
    EXPECT_EQ(petit::pier_yaw_align_dx(170.0, petit::OceanSide::Left), 52);   // target=180 -> err=+10

    // 2. is_pose_on_pier_deck 边界判定。
    EXPECT_TRUE(petit::is_pose_on_pier_deck(20.0, 0.0));
    EXPECT_TRUE(petit::is_pose_on_pier_deck(-10.0, -115.0));
    EXPECT_TRUE(petit::is_pose_on_pier_deck(-10.0, 145.0));
    EXPECT_FALSE(petit::is_pose_on_pier_deck(-10.5, 0.0));
    EXPECT_FALSE(petit::is_pose_on_pier_deck(20.0, -116.0));
    EXPECT_FALSE(petit::is_pose_on_pier_deck(20.0, 146.0));

    // 3. plan_pier_bypass_waypoints：甲板优先退坡 (-50, 10) 与左右海方向完整绕行序列。
    const auto wp_deck_r = petit::plan_pier_bypass_waypoints(40.0, 15.0, petit::OceanSide::Right);
    EXPECT_EQ(wp_deck_r.size(), 3u);
    EXPECT_NEAR(wp_deck_r[0].x, -50.0, 1e-6);
    EXPECT_NEAR(wp_deck_r[0].y, 10.0, 1e-6);
    EXPECT_NEAR(wp_deck_r[1].x, -32.0, 1e-6);
    EXPECT_NEAR(wp_deck_r[1].y, 105.0, 1e-6);
    EXPECT_NEAR(wp_deck_r[2].x, 185.0, 1e-6);
    EXPECT_NEAR(wp_deck_r[2].y, 210.0, 1e-6);

    const auto wp_app_r = petit::plan_pier_bypass_waypoints(60.0, -140.0, petit::OceanSide::Right);
    EXPECT_EQ(wp_app_r.size(), 3u);
    EXPECT_NEAR(wp_app_r[0].x, -32.0, 1e-6);
    EXPECT_NEAR(wp_app_r[0].y, -90.0, 1e-6);
    EXPECT_NEAR(wp_app_r[2].x, 185.0, 1e-6);

    const auto wp_deck_l = petit::plan_pier_bypass_waypoints(40.0, 15.0, petit::OceanSide::Left);
    EXPECT_EQ(wp_deck_l.size(), 3u);
    EXPECT_NEAR(wp_deck_l[0].x, -50.0, 1e-6);
    EXPECT_NEAR(wp_deck_l[0].y, 10.0, 1e-6);
    EXPECT_NEAR(wp_deck_l[1].y, -95.0, 1e-6);
    EXPECT_NEAR(wp_deck_l[2].x, 210.0, 1e-6);
    EXPECT_NEAR(wp_deck_l[2].y, -280.0, 1e-6);

    const auto wp_app_l = petit::plan_pier_bypass_waypoints(60.0, 180.0, petit::OceanSide::Left);
    EXPECT_EQ(wp_app_l.size(), 3u);
    EXPECT_NEAR(wp_app_l[0].y, 115.0, 1e-6);
    EXPECT_NEAR(wp_app_l[1].y, -95.0, 1e-6);
    EXPECT_NEAR(wp_app_l[2].y, -280.0, 1e-6);

    // 4. pier_world_delta_to_joystick_angle：标准朝向 + keep_forward=true 扩宽斜前扇区至 ±82°。
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(0.0, 100.0, 0.0, false), -kPi * 0.5, 1e-6);
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(0.0, -100.0, 180.0, false), -kPi * 0.5, 1e-6);
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(-50.0, 0.0, 180.0, false), 0.0, 1e-6);

    // ang = atan2(100, 25) ≈ 75.96°：默认退化为纯右移 (0.0)，keep_forward=true 保持斜前右 (-PI/4)。
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(100.0, 25.0, 0.0, false), 0.0, 1e-6);
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(100.0, 25.0, 0.0, true), -kPi * 0.25, 1e-6);
    // 左侧对称 -75.96°：默认纯左移 (PI)，keep_forward=true 保持斜前左 (-3*PI/4)。
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(-100.0, 25.0, 0.0, false), kPi, 1e-6);
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(-100.0, 25.0, 0.0, true), -kPi * 0.75, 1e-6);
    // 超过 82° (atan2(100, 10) ≈ 84.3°)：即便 keep_forward=true 仍转纯横移。
    EXPECT_NEAR(petit::pier_world_delta_to_joystick_angle(100.0, 10.0, 0.0, true), 0.0, 1e-6);
}

PETIT_TEST(V6UpstreamFootprintsCustomStopLineSnapAndTidalGuard) {
    // 1. FixedFishingConfig & PatrolFishingConfig 字段解析（兼容整数与字符串）。
    const auto fcfg = petit::FixedFishingConfig::from_json(
        R"({"auto_claim_footprints":true,"custom_stop":true,"custom_target_catches":"12","custom_max_duration_minutes":"25"})");
    EXPECT_TRUE(fcfg.auto_claim_footprints);
    EXPECT_TRUE(fcfg.custom_stop);
    EXPECT_EQ(fcfg.custom_target_catches, 12);
    EXPECT_NEAR(fcfg.custom_max_duration_minutes, 25.0, 1e-6);

    const auto pcfg = petit::PatrolFishingConfig::from_json(
        R"({"auto_claim_footprints":true,"custom_stop":true,"custom_target_catches":8,"custom_max_duration_minutes":30})");
    EXPECT_TRUE(pcfg.auto_claim_footprints);
    EXPECT_TRUE(pcfg.custom_stop);
    EXPECT_EQ(pcfg.custom_target_catches, 8);
    EXPECT_NEAR(pcfg.custom_max_duration_minutes, 30.0, 1e-6);

    // 2. 自定义停止条件开启但双阈值为 0 时安全停机（不抛出、不空转）。
    petit::CoordMapper mapper(1280, 720);
    V6SocialClock clk;
    V6SocialTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    const petit::Image frame = make_solid_bgr(1280, 720, 126, 118, 51);
    V6SocialFrames frames([&](int) { return frame; });
    petit::BiteDetector bite;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;

    // 自定义停止条件开了但两项阈值都是 0：按「不限」执行（最长 1440 分钟），不再拒绝启动。
    // 旧契约返回 InvalidCustomStop，会把想跑通宵的用户直接掉（v0.3.3 修正）
    EXPECT_TRUE(petit::custom_stop_is_unbounded(true, 0, 0.0));
    EXPECT_FALSE(petit::custom_stop_is_unbounded(true, 0, 30.0));
    EXPECT_FALSE(petit::custom_stop_is_unbounded(true, 8, 0.0));
    EXPECT_FALSE(petit::custom_stop_is_unbounded(false, 0, 0.0));

    // 3. 断线/脱钩关键词判定。
    EXPECT_TRUE(petit::is_line_snap_texts({"鱼线断了"}));
    EXPECT_TRUE(petit::is_line_snap_texts({"哎呀，鱼跑了！"}));
    EXPECT_TRUE(petit::is_line_snap_texts({"已脱钩"}));
    EXPECT_FALSE(petit::is_line_snap_texts({"获得了海鲈鱼"}));

    // 4. 南部赶海浅滩稍深青蓝水色 (RGB=51,118,126, H≈94.3) 不得被误判为巨石墙。
    const petit::Image empty_mask;
    EXPECT_FALSE(petit::has_ahead_boulder_wall(frame.view(), empty_mask.view()));

    // 5. 4-DOF 静态陆地地标里程计：静止钉死 dy≈0、前向步行 dy≈+48。
    petit::Image shore1 = make_solid_bgr(1280, 720, 145, 160, 175);
    // 用确定性伪随机非重复复合岩块纹理铺满陆地区（避开重复方格导致描述子自相似），验证匹配与平移恢复。
    std::uint32_t rng = 0x12345678u;
    auto next_u = [&]() -> std::uint32_t {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };
    for (int i = 0; i < 180; ++i) {
        const int gx = 80 + static_cast<int>(next_u() % 1100u);
        const int gy = 140 + static_cast<int>(next_u() % 430u);
        const int w1 = 10 + static_cast<int>(next_u() % 26u);
        const int h1 = 10 + static_cast<int>(next_u() % 26u);
        const std::uint8_t c1 = static_cast<std::uint8_t>(30 + (next_u() % 190u));
        const std::uint8_t c2 = static_cast<std::uint8_t>(30 + (next_u() % 190u));
        shore1.fill_rect_bgr({gx, gy, w1, h1}, c1, c1, c1);
        shore1.fill_rect_bgr({gx + (w1 / 3), gy + (h1 / 3), std::max(4, w1 / 2), std::max(4, h1 / 2)},
                             c2, c2, c2);
    }
    petit::Image shore_walk = make_solid_bgr(1280, 720, 145, 160, 175);
    for (int y = 48; y < 720; ++y) {
        std::copy_n(shore1.row(y - 48), static_cast<std::size_t>(1280 * 3), shore_walk.row(y));
    }
    const auto f1 = petit::extract_shore_features(shore1.view());
    const auto f_same = petit::extract_shore_features(shore1.view());
    const auto f_walk = petit::extract_shore_features(shore_walk.view());
    EXPECT_TRUE(f1.keypoints.size() >= 20u);
    const auto m_pin = petit::match_shore_progress(f1, f_same);
    EXPECT_TRUE(m_pin.matched);
    EXPECT_TRUE(m_pin.inliers >= 20);
    EXPECT_NEAR(m_pin.dy_1280, 0.0, 2.0);
    EXPECT_NEAR(m_pin.dx_1280, 0.0, 2.0);

    const auto m_walk = petit::match_shore_progress(f1, f_walk);
    EXPECT_TRUE(m_walk.matched);
    EXPECT_NEAR(m_walk.dy_1280, 48.0, 6.0);
    EXPECT_NEAR(m_walk.dx_1280, 0.0, 6.0);
}

PETIT_TEST(V6GoldRingAutoReelAssistAndZeroOcrFastCast) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 构造黄钩咬钩气泡图标，验证常规检出与满屏纯金拒识。
    auto make_bite_tpl = []() {
        petit::Image tpl(26, 34, 3);
        tpl.fill_bgr(50, 169, 218);
        for (int y = 0; y < 34; ++y) {
            for (int x = 0; x < 26; ++x) {
                const double d = std::hypot(static_cast<double>(x - 13), static_cast<double>(y - 14));
                if (d <= 9.5) tpl.set_bgr(x, y, 104, 213, 243);
            }
        }
        tpl.fill_rect_bgr({14, 7, 3, 12}, 59, 88, 109);
        tpl.fill_rect_bgr({9, 17, 7, 3}, 59, 88, 109);
        tpl.fill_rect_bgr({8, 13, 3, 6}, 59, 88, 109);
        tpl.fill_rect_bgr({12, 6, 6, 4}, 59, 88, 109);
        tpl.set_bgr(15, 8, 104, 213, 243);
        return tpl;
    };
    const petit::Image bite_tpl = make_bite_tpl();
    auto make_tagged_ring = [&bite_tpl](bool idle_tag, bool with_bite) {
        petit::Image img = make_solid_bgr(1280, 720, 86, 63, 11);
        if (with_bite) {
            const int ox = 560, oy = 270;
            for (int y = 0; y < bite_tpl.height(); ++y) {
                for (int x = 0; x < bite_tpl.width(); ++x) {
                    const std::uint8_t* p = bite_tpl.ptr(x, y);
                    img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
                }
            }
        }
        img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
        return img;
    };
    {
        petit::BiteDetector probe_det;
        EXPECT_TRUE(probe_det.set_template(bite_tpl));
        const petit::Image bite_img = make_tagged_ring(false, true);
        EXPECT_TRUE(probe_det.detect(bite_img.view(), mapper).has_value());

        const petit::Image dim_solid = make_solid_bgr(1280, 720, 76, 162, 192);
        EXPECT_FALSE(probe_det.detect(dim_solid.view(), mapper).has_value());
    }

    class TagHud final : public petit::IHudProbe {
    public:
        bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
            return !f.empty() && f.ptr(0, 0)[2] == 1;
        }
        bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
            return is_idle_hud(f, m);
        }
    };
    TagHud hud;

    // 2. PetitAutoReel 检测到黄钩咬钩图标时立即提竿收鱼。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(bite_tpl));
        V6SocialFrames frames([&](int idx) {
            if (idx == 0) return make_tagged_ring(false, false);
            if (idx == 1) return make_tagged_ring(false, true);
            auto img = make_tagged_ring(clk.now_s() >= 301.2, false);
            if (clk.now_s() >= 300.8) {
                const petit::Rect tr = mapper.roi("catch_toast");
                img.fill_rect_bgr(tr, 28, 32, 38);
                img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        petit::AutoReelConfig acfg{};
        acfg.max_catches = 1;
        acfg.auto_eat = false;
        acfg.ocr_catch_name = false;
        const auto ar = petit::run_auto_reel(ctx, acfg);
        EXPECT_EQ(ar.total_catches, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3. PetitExplorationAssist 自动收线：非空闲态黄钩咬钩图标出现时立即收鱼。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(bite_tpl));
        V6SocialFrames frames([&](int idx) {
            if (idx == 0) return make_tagged_ring(false, true);
            auto img = make_tagged_ring(clk.now_s() >= 301.2, false);
            if (clk.now_s() >= 300.8) {
                const petit::Rect tr = mapper.roi("catch_toast");
                img.fill_rect_bgr(tr, 28, 32, 38);
                img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = false;
        ecfg.enable_dialogue = false;
        ecfg.enable_auto_eat = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.enable_footprints = false;
        ecfg.enable_encyclopedia = false;
        ecfg.enable_auto_reel = true;
        ecfg.max_ticks = 4;
        const auto er = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_EQ(er.fish_caught, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4. PetitFixedFishing 抛竿确认在已离开空闲态时跳过 center_toast OCR，并由黄钩咬钩图标极速提竿。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(bite_tpl));
        int hot_phase_ocr_calls = 0;
        int stage = 0;
        V6SocialOcr ocr([&](const petit::Rect&) {
            if (stage >= 1 && clk.now_s() < 302.0) {
                ++hot_phase_ocr_calls;
            }
            return std::vector<petit::OcrHit>{};
        });
        V6SocialFrames frames([&](int) {
            if (stage == 0) {
                if (tb.ops > 0) {
                    stage = 1;
                    return make_tagged_ring(false, false);
                }
                return make_tagged_ring(true, false);
            }
            if (stage == 1) {
                stage = 2;
                return make_tagged_ring(false, true);
            }
            auto img = make_tagged_ring(clk.now_s() >= 302.0, false);
            if (clk.now_s() >= 301.5) {
                const petit::Rect tr = mapper.roi("catch_toast");
                img.fill_rect_bgr(tr, 28, 32, 38);
                img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;

        petit::FixedFishingConfig fcfg{};
        fcfg.max_casts = 1;
        fcfg.auto_aim = false;
        fcfg.auto_eat = false;
        fcfg.ocr_catch_name = false;
        const auto fr = petit::run_fixed_fishing(ctx, fcfg);
        EXPECT_EQ(fr.total_catches, 1);
        // cast_confirm 与 wait_bite 热阶段全程零 OCR 阻塞。
        EXPECT_EQ(hot_phase_ocr_calls, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(V6FishTrajectoryTrackerAndDynamicIntercept) {
    petit::FishTrajectoryTracker tr;
    // 1. 匀速右游鱼影（80 px/s）：准确估计速度、遮挡帧连续外推、动态截击提前量随距离与方向自适应。
    tr.reset(10.0, 500.0, 260.0, 1.0);
    tr.observe(10.15, 512.0, 260.0, 1.0);
    tr.observe(10.30, 524.0, 260.0, 1.0);
    tr.observe(10.45, 536.0, 260.0, 1.0);
    EXPECT_NEAR(tr.vx(), 80.0, 4.0);
    EXPECT_NEAR(tr.vy(), 0.0, 4.0);

    // 帧间 0.20s 无新观测仍外推至 ~552。
    const auto [ext_x, ext_y] = tr.predict_position(10.65, 1.0);
    EXPECT_NEAR(ext_x, 552.0, 4.0);
    EXPECT_NEAR(ext_y, 260.0, 2.0);

    // 鱼身基准低延迟补偿：远距/游离鱼略大于迎面鱼，且严格留在鱼身包络内（<=28px，绝不超前鱼头落空水）。
    const auto [lead_away_x, lead_away_y] = tr.predict_intercept(10.45, petit::Point{420, 260}, 1.0, 260.0);
    const auto [lead_toward_x, lead_toward_y] = tr.predict_intercept(10.45, petit::Point{550, 260}, 1.0, 260.0);
    EXPECT_TRUE(lead_away_x > 536.0 + 12.0 && lead_away_x <= 536.0 + 28.1);
    // 圈距鱼心仅 14px 时必须禁用前视，否则近距多出的几 px 会直接制造过冲。
    EXPECT_NEAR(lead_toward_x, 536.0, 1e-6);
    EXPECT_TRUE(lead_away_x > lead_toward_x + 4.0);
    EXPECT_NEAR(lead_away_y, 260.0, 2.0);
    EXPECT_NEAR(lead_toward_y, 260.0, 2.0);

    // 2. 鱼影突然掉头左游（-70 px/s）：瞬清陈旧向右动量，不沿旧方向过冲。
    tr.observe(10.60, 525.5, 260.0, 1.0);
    EXPECT_TRUE(tr.vx() < -45.0);
    const auto [rev_x, rev_y] = tr.predict_intercept(10.60, petit::Point{560, 260}, 1.0, 260.0);
    EXPECT_TRUE(rev_x < 525.5 - 4.0 && rev_x >= 525.5 - 28.1);
    EXPECT_NEAR(rev_y, 260.0, 2.0);

    // 3. 弧线转弯轨迹：向下弯转时保持鱼身方向跟进，但不因二次加速度项大幅冲过鱼头。
    petit::FishTrajectoryTracker curve;
    curve.reset(20.0, 600.0, 220.0, 1.0);
    curve.observe(20.15, 612.0, 222.0, 1.0);
    curve.observe(20.30, 622.0, 230.0, 1.0);
    curve.observe(20.45, 630.0, 244.0, 1.0);
    EXPECT_TRUE(curve.vy() > 40.0);
    EXPECT_TRUE(curve.ay() > 20.0);
    const auto [cx, cy] = curve.predict_intercept(20.45, petit::Point{600, 320}, 1.0, 260.0);
    EXPECT_TRUE(cx > 630.0);
    EXPECT_TRUE(cy > 244.0 + 6.0 && cy <= 244.0 + 28.1);
}

PETIT_TEST(V6SeedVelocityAndAimFirstLiveSnapPreservesVelocity) {
    // 1. FishTrajectoryTracker::seed_velocity 第 0 帧即给出鱼游前方拦截点，并限幅与忽略低速噪声。
    {
        petit::FishTrajectoryTracker uninit;
        uninit.seed_velocity(80.0, 0.0, 1.0);
        EXPECT_FALSE(uninit.initialized());
        EXPECT_NEAR(uninit.vx(), 0.0, 1e-6);

        petit::FishTrajectoryTracker tr;
        tr.reset(10.0, 500.0, 260.0, 1.0);
        EXPECT_EQ(tr.observation_count(), 1);
        const auto [p0_x, p0_y] = tr.predict_intercept(10.0, petit::Point{420, 260}, 1.0, 260.0);
        EXPECT_NEAR(p0_x, 500.0, 1e-6);
        EXPECT_NEAR(p0_y, 260.0, 1e-6);

        // 低于 4.0 * s 的极慢抖动不注入速度。
        tr.seed_velocity(3.0, 0.0, 1.0);
        EXPECT_EQ(tr.observation_count(), 1);
        EXPECT_NEAR(tr.vx(), 0.0, 1e-6);

        // 注入右游初速 90 px/s：第 0 帧（t=10.0）立即带鱼身补偿（留在 <=28px 鱼身包络内，不过冲鱼头）。
        tr.seed_velocity(90.0, 0.0, 1.0);
        EXPECT_EQ(tr.observation_count(), 2);
        EXPECT_NEAR(tr.vx(), 90.0, 1e-6);
        EXPECT_NEAR(tr.vy(), 0.0, 1e-6);
        const auto [lead_x, lead_y] = tr.predict_intercept(10.0, petit::Point{420, 260}, 1.0, 260.0);
        EXPECT_TRUE(lead_x > 500.0 + 12.0 && lead_x <= 500.0 + 28.1);
        EXPECT_NEAR(lead_y, 260.0, 1e-6);

        // 超过 180.0 * s 限幅至 180.0 * s，且截击偏移严格限制在鱼身包络 <=28px 内。
        tr.seed_velocity(400.0, 0.0, 1.0);
        EXPECT_NEAR(tr.vx(), 180.0, 1e-6);
        EXPECT_NEAR(tr.vy(), 0.0, 1e-6);
        const auto [capped_x, capped_y] = tr.predict_intercept(10.0, petit::Point{420, 260}, 1.0, 260.0);
        EXPECT_NEAR(capped_x, 500.0 + 28.0, 0.5);
        EXPECT_NEAR(capped_y, 260.0, 1e-6);
    }

    // 2. aim_and_cast_reticle_guarded 带 initial_fish_velocity 时，first_live_snap 不清零初速并输出速度/预判遥测。
    constexpr double kPi = 3.14159265358979323846;
    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    auto make_dashed_bobber = [&](int cx, int cy) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(190, 120, 20);
        for (int y = 0; y < hit_tpl.height(); ++y) {
            for (int x = 0; x < hit_tpl.width(); ++x) {
                const std::uint8_t* p = hit_tpl.ptr(x, y);
                img.set_bgr(cx - hit_tpl.width() / 2 + x, cy - hit_tpl.height() / 2 + y, p[0], p[1], p[2]);
            }
        }
        for (int a = 0; a < 360; ++a) {
            if ((a / 15) % 2 == 1) continue;
            const double rad = static_cast<double>(a) * kPi / 180.0;
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (56.0 + t) * std::cos(rad)));
                const int py = static_cast<int>(std::lround(cy + 8 + (36.0 + t * (36.0 / 56.0)) * std::sin(rad)));
                img.set_bgr(px, py, 248, 248, 248);
            }
        }
        return img;
    };

    struct MoveRecorderTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> moves;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    const petit::Image dashed_f = make_dashed_bobber(500, 312);

    // 2a. 首帧 dt < 0.05s：first_live_snap 走 reset + seed_velocity，保留初速 v=(90,0) 并立即向右提前量推杆。
    {
        V6SocialClock clk;
        MoveRecorderTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(hit_tpl, {});

        V6SocialFrames frames([&](int) { return dashed_f.clone(); });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow fs{};
            fs.cx = 500;
            fs.cy = 320;
            return std::vector<petit::FishShadow>{fs};
        };

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {500, 320}, 0.20, 0.08, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::make_pair(90.0, 0.0),
            petit::CastStrategy::V034Classic);
        EXPECT_TRUE(ar.cast_released);
        // 圈与鱼心重合且仍是 miss 时必须冻结手指，低速前视不能再把圈推离鱼身。
        EXPECT_TRUE(tb.moves.empty());
        bool saw_seeded_telemetry = false;
        for (const auto& l : logs) {
            if (l.find("抛竿圈瞄准中") != std::string::npos &&
                l.find("v=(90,0) -> aim=(") != std::string::npos) {
                saw_seeded_telemetry = true;
            }
        }
        EXPECT_TRUE(saw_seeded_telemetry);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2b. 首帧 dt >= 0.05s 且鱼影距预测点 <= 140px：first_live_snap 走 observe() 平滑融合初速而非清零。
    {
        V6SocialClock clk;
        MoveRecorderTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(hit_tpl, {});

        V6SocialFrames frames([&](int) {
            clk.sleep_s(0.10); // 模拟真机抓帧耗时 100ms (>= 0.05s)
            return dashed_f.clone();
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow fs{};
            fs.cx = 509; // 0.10s * 90px/s = +9px，贴合初速预测
            fs.cy = 320;
            return std::vector<petit::FishShadow>{fs};
        };

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {500, 320}, 0.20, 0.12, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::make_pair(90.0, 0.0),
            petit::CastStrategy::V034Classic);
        EXPECT_TRUE(ar.cast_released);
        // 9px 已在 12px 冻结区内：保持手指不动，等分类器复检而不是叠加前视。
        EXPECT_TRUE(tb.moves.empty());
        bool saw_blended_telemetry = false;
        for (const auto& l : logs) {
            if (l.find("抛竿圈瞄准中") != std::string::npos &&
                l.find("body=(509,320) v=(90,0) -> aim=(") != std::string::npos) {
                saw_blended_telemetry = true;
            }
        }
        EXPECT_TRUE(saw_blended_telemetry);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2c. 首帧鱼影跳变 > 140px（仍在 250px 首帧匹配窗内）：reset 后重新 seed_velocity，保留初速不归零。
    {
        V6SocialClock clk;
        MoveRecorderTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(hit_tpl, {});

        V6SocialFrames frames([&](int) {
            clk.sleep_s(0.10);
            return dashed_f.clone();
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow fs{};
            fs.cx = 680; // 距预测点 509 达 171px (> 140px, <= 250px)
            fs.cy = 320;
            return std::vector<petit::FishShadow>{fs};
        };

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {500, 320}, 0.20, 0.12, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::make_pair(90.0, 0.0),
            petit::CastStrategy::V034Classic);
        EXPECT_TRUE(ar.cast_released);
        bool saw_reseeded_telemetry = false;
        for (const auto& l : logs) {
            if (l.find("抛竿圈瞄准中") != std::string::npos &&
                l.find("body=(680,320) v=(90,0) -> aim=(") != std::string::npos) {
                saw_reseeded_telemetry = true;
            }
        }
        EXPECT_TRUE(saw_reseeded_telemetry);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(V6FishingStatsStructuredMetricEvents) {
    petit::CoordMapper mapper(1280, 720);

    auto make_bite_tpl = []() {
        petit::Image tpl(26, 34, 3);
        tpl.fill_bgr(50, 169, 218);
        for (int y = 0; y < 34; ++y) {
            for (int x = 0; x < 26; ++x) {
                const double d = std::hypot(static_cast<double>(x - 13), static_cast<double>(y - 14));
                if (d <= 9.5) tpl.set_bgr(x, y, 104, 213, 243);
            }
        }
        tpl.fill_rect_bgr({14, 7, 3, 12}, 59, 88, 109);
        tpl.fill_rect_bgr({9, 17, 7, 3}, 59, 88, 109);
        tpl.fill_rect_bgr({8, 13, 3, 6}, 59, 88, 109);
        tpl.fill_rect_bgr({12, 6, 6, 4}, 59, 88, 109);
        tpl.set_bgr(15, 8, 104, 213, 243);
        return tpl;
    };
    const petit::Image bite_tpl = make_bite_tpl();
    auto make_tagged_ring = [&bite_tpl](bool idle_tag, bool with_bite) {
        petit::Image img = make_solid_bgr(1280, 720, 86, 63, 11);
        if (with_bite) {
            const int ox = 560, oy = 270;
            for (int y = 0; y < bite_tpl.height(); ++y) {
                for (int x = 0; x < bite_tpl.width(); ++x) {
                    const std::uint8_t* p = bite_tpl.ptr(x, y);
                    img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
                }
            }
        }
        img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
        return img;
    };

    class TagHud final : public petit::IHudProbe {
    public:
        bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
            return !f.empty() && f.ptr(0, 0)[2] == 1;
        }
        bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
            return is_idle_hud(f, m);
        }
    };
    TagHud hud;

    auto extract_metrics = [](const std::vector<std::string>& logs) {
        std::vector<petit::JsonValue> out;
        constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
        for (const auto& line : logs) {
            if (line.rfind(kPrefix, 0) == 0) {
                auto parsed = petit::parse_json(line.substr(kPrefix.size()));
                EXPECT_TRUE(parsed.ok());
                EXPECT_TRUE(parsed.value.is_object());
                out.push_back(std::move(parsed.value));
            }
        }
        return out;
    };

    // 1. run_fixed_fishing (mode="spot")：发出 fish_session_start / fish_catch（含鱼名、焕彩、计数、时长）/ fish_session_end。
    std::string spot_sid;
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(bite_tpl));
        const petit::Rect catch_toast_roi = mapper.roi("catch_toast");
        V6SocialOcr ocr([&](const petit::Rect& roi) {
            if (rects_overlap(roi, catch_toast_roi)) {
                return std::vector<petit::OcrHit>{petit::OcrHit{"获得 锦鲤【焕彩】", roi, 0.98}};
            }
            return std::vector<petit::OcrHit>{};
        });
        int stage = 0;
        V6SocialFrames frames([&](int) {
            if (stage == 0) {
                if (tb.ops > 0) {
                    stage = 1;
                    return make_tagged_ring(false, false);
                }
                return make_tagged_ring(true, false);
            }
            if (stage == 1) {
                stage = 2;
                return make_tagged_ring(false, true);
            }
            return make_tagged_ring(clk.now_s() >= 302.0, false);
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig fcfg{};
        fcfg.max_casts = 1;
        fcfg.auto_aim = false;
        fcfg.auto_eat = false;
        fcfg.ocr_catch_name = true;
        const auto fr = petit::run_fixed_fishing(ctx, fcfg);
        EXPECT_EQ(fr.total_catches, 1);
        EXPECT_EQ(guard.active_count(), 0);

        const auto metrics = extract_metrics(logs);
        const petit::JsonValue* ev_start = nullptr;
        const petit::JsonValue* ev_catch = nullptr;
        const petit::JsonValue* ev_end = nullptr;
        int start_cnt = 0, catch_cnt = 0, end_cnt = 0;
        for (const auto& obj : metrics) {
            const auto* ph = obj.find("phase");
            if (!ph) continue;
            if (ph->as_string() == "fish_session_start") { ev_start = &obj; ++start_cnt; }
            else if (ph->as_string() == "fish_catch") { ev_catch = &obj; ++catch_cnt; }
            else if (ph->as_string() == "fish_session_end") { ev_end = &obj; ++end_cnt; }
        }
        EXPECT_EQ(start_cnt, 1);
        EXPECT_EQ(catch_cnt, 1);
        EXPECT_EQ(end_cnt, 1);
        EXPECT_TRUE(ev_start != nullptr && ev_catch != nullptr && ev_end != nullptr);

        EXPECT_EQ(ev_start->find("task")->as_string(), "fixed_fishing");
        EXPECT_EQ(ev_start->find("mode")->as_string(), "spot");
        spot_sid = ev_start->find("session_id")->as_string();
        EXPECT_TRUE(spot_sid.rfind("spot_", 0) == 0);

        EXPECT_EQ(ev_catch->find("task")->as_string(), "fixed_fishing");
        EXPECT_EQ(ev_catch->find("mode")->as_string(), "spot");
        EXPECT_EQ(ev_catch->find("session_id")->as_string(), spot_sid);
        EXPECT_EQ(ev_catch->find("fish_name")->as_string(), "锦鲤");
        EXPECT_TRUE(ev_catch->find("is_radiant")->as_bool());
        EXPECT_FALSE(ev_catch->find("is_new")->as_bool());
        EXPECT_FALSE(ev_catch->find("is_gold_shadow")->as_bool());
        EXPECT_EQ(ev_catch->find("casts")->as_int(), 1);
        EXPECT_EQ(ev_catch->find("catches")->as_int(), 1);
        EXPECT_EQ(ev_catch->find("red_events")->as_int(), 0);
        EXPECT_EQ(ev_catch->find("eats")->as_int(), 0);
        EXPECT_EQ(ev_catch->find("escaped")->as_int(), 0);
        EXPECT_EQ(ev_catch->find("timeouts")->as_int(), 0);
        const double catch_dur = ev_catch->find("duration_s")->as_double();
        EXPECT_TRUE(catch_dur > 0.0);

        EXPECT_EQ(ev_end->find("task")->as_string(), "fixed_fishing");
        EXPECT_EQ(ev_end->find("mode")->as_string(), "spot");
        EXPECT_EQ(ev_end->find("session_id")->as_string(), spot_sid);
        EXPECT_EQ(ev_end->find("status")->as_string(), "completed");
        EXPECT_EQ(ev_end->find("casts")->as_int(), 1);
        EXPECT_EQ(ev_end->find("catches")->as_int(), 1);
        EXPECT_EQ(ev_end->find("radiant_catches")->as_int(), 1);
        EXPECT_EQ(ev_end->find("new_catches")->as_int(), 0);
        EXPECT_EQ(ev_end->find("red_events")->as_int(), 0);
        EXPECT_EQ(ev_end->find("eats")->as_int(), 0);
        EXPECT_EQ(ev_end->find("escaped")->as_int(), 0);
        EXPECT_EQ(ev_end->find("timeouts")->as_int(), 0);
        EXPECT_TRUE(ev_end->find("duration_s")->as_double() >= catch_dur);
    }

    // 2. run_auto_reel (mode="assist")：未开 OCR 时 fish_name 为空串，start/catch/end 均合法且 session_id 唯一。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(bite_tpl));
        V6SocialFrames frames([&](int idx) {
            if (idx == 0) return make_tagged_ring(false, false);
            if (idx == 1) return make_tagged_ring(false, true);
            auto img = make_tagged_ring(clk.now_s() >= 301.2, false);
            if (clk.now_s() >= 300.8) {
                const petit::Rect tr = mapper.roi("catch_toast");
                img.fill_rect_bgr(tr, 28, 32, 38);
                img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
            }
            return img;
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoReelConfig acfg{};
        acfg.max_catches = 1;
        acfg.auto_eat = false;
        acfg.ocr_catch_name = false;
        const auto ar = petit::run_auto_reel(ctx, acfg);
        EXPECT_EQ(ar.total_catches, 1);
        EXPECT_EQ(guard.active_count(), 0);

        const auto metrics = extract_metrics(logs);
        const petit::JsonValue* ev_start = nullptr;
        const petit::JsonValue* ev_catch = nullptr;
        const petit::JsonValue* ev_end = nullptr;
        int start_cnt = 0, catch_cnt = 0, end_cnt = 0;
        for (const auto& obj : metrics) {
            const auto* ph = obj.find("phase");
            if (!ph) continue;
            if (ph->as_string() == "fish_session_start") { ev_start = &obj; ++start_cnt; }
            else if (ph->as_string() == "fish_catch") { ev_catch = &obj; ++catch_cnt; }
            else if (ph->as_string() == "fish_session_end") { ev_end = &obj; ++end_cnt; }
        }
        EXPECT_EQ(start_cnt, 1);
        EXPECT_EQ(catch_cnt, 1);
        EXPECT_EQ(end_cnt, 1);
        EXPECT_TRUE(ev_start != nullptr && ev_catch != nullptr && ev_end != nullptr);

        const std::string assist_sid = ev_start->find("session_id")->as_string();
        EXPECT_EQ(ev_start->find("task")->as_string(), "auto_reel");
        EXPECT_EQ(ev_start->find("mode")->as_string(), "assist");
        EXPECT_TRUE(assist_sid.rfind("assist_", 0) == 0);
        EXPECT_TRUE(assist_sid != spot_sid);

        EXPECT_EQ(ev_catch->find("task")->as_string(), "auto_reel");
        EXPECT_EQ(ev_catch->find("mode")->as_string(), "assist");
        EXPECT_EQ(ev_catch->find("session_id")->as_string(), assist_sid);
        EXPECT_EQ(ev_catch->find("fish_name")->as_string(), "");
        EXPECT_FALSE(ev_catch->find("is_radiant")->as_bool());
        EXPECT_FALSE(ev_catch->find("is_new")->as_bool());
        EXPECT_FALSE(ev_catch->find("is_gold_shadow")->as_bool());
        EXPECT_EQ(ev_catch->find("casts")->as_int(), 1);
        EXPECT_EQ(ev_catch->find("catches")->as_int(), 1);
        EXPECT_TRUE(ev_catch->find("duration_s")->as_double() > 0.0);

        EXPECT_EQ(ev_end->find("task")->as_string(), "auto_reel");
        EXPECT_EQ(ev_end->find("mode")->as_string(), "assist");
        EXPECT_EQ(ev_end->find("session_id")->as_string(), assist_sid);
        EXPECT_EQ(ev_end->find("status")->as_string(), "completed");
        EXPECT_EQ(ev_end->find("casts")->as_int(), 1);
        EXPECT_EQ(ev_end->find("catches")->as_int(), 1);
        EXPECT_EQ(ev_end->find("radiant_catches")->as_int(), 0);
        EXPECT_EQ(ev_end->find("new_catches")->as_int(), 0);
        EXPECT_TRUE(ev_end->find("duration_s")->as_double() >= ev_catch->find("duration_s")->as_double());
    }
}

PETIT_TEST(V7NightUltraLowNearshoreTidalAndPier) {
    petit::CoordMapper mapper(320, 180);

    // 1. 夜间极低画质宽翠绿赶海浅滩（左侧深海 + 中右大面积翡翠绿/暗绿斑驳浅滩）：
    //    即使深海占比 >12%，也必须识别出 tidal_mask_small 与 on_tidal_flat=true，同时 raw_deep 保持纯深海不膨胀。
    {
        petit::Image tidal_frame = make_solid_bgr(320, 180, 95, 118, 36); // 夜间翡翠浅滩 (H≈81, S≈178, V≈118)
        fill_rect(tidal_frame, 0, 0, 108, 180, 112, 82, 2);               // 左侧夜间深海 (H≈98, S≈250, V≈112)
        fill_rect(tidal_frame, 145, 72, 42, 40, 88, 92, 38);              // 脚旁暗斑浅滩 (H≈88, S≈148, V≈92)

        const petit::CoastalSceneSegment sc = petit::segment_coastal_scene(tidal_frame.view(), nullptr, &mapper);
        EXPECT_TRUE(sc.raw_deep_ocean_ratio >= 0.14 && sc.raw_deep_ocean_ratio <= 0.40);
        EXPECT_TRUE(sc.tidal_ratio >= 0.45);
        EXPECT_TRUE(sc.on_tidal_flat);
    }

    // 2. 夜间干沙滩 + 右侧深海/低饱和暗涉水槽(S≈118, R/B≈0.54)/冷蓝白浪 + 左下隔着沙滩的青绿星纹草地：
    //    近岸暗涉水槽与冷色白浪并入导航水掩膜，左下孤立草地不与大海连通，严禁误标 on_tidal_flat。
    {
        petit::Image beach_frame = make_solid_bgr(320, 180, 84, 68, 74);  // 夜间冷棕干沙滩 (B=84, G=68, R=74)
        fill_rect(beach_frame, 224, 0, 96, 180, 130, 98, 2);              // 右侧深海
        fill_rect(beach_frame, 212, 0, 12, 180, 78, 65, 42);              // 紧贴深海的低饱和暗色涉水槽 (20-28-07 实测色)
        fill_rect(beach_frame, 206, 30, 6, 130, 178, 152, 145);           // 夜间冷蓝白浪花 (B-R=33>=18)
        fill_rect(beach_frame, 0, 90, 95, 90, 89, 88, 17);                // 左下孤立青绿草地（与右海相隔 >100px 干沙滩）

        const petit::CoastalSceneSegment sc = petit::segment_coastal_scene(beach_frame.view(), nullptr, &mapper);
        EXPECT_FALSE(sc.on_tidal_flat);
        EXPECT_TRUE(sc.ocean.ocean_ratio > sc.raw_deep_ocean_ratio); // 近岸暗涉水槽已测地并入导航海面
        const petit::Image ext = petit::extend_ocean_with_surf(
            beach_frame.view(), sc.ocean.mask_small.view(), sc.pier_mask_small.view());
        EXPECT_EQ(ext.row(95)[208], std::uint8_t{255});              // 夜间冷蓝白浪成功并入 steer 掩膜
    }

    // 3. 夜间极低画质暗棕木栈桥（V≈62, R=62, G=46, B=36 -> R-B=26>=18）：紧贴海面时可检出，夜沙滩/巨石零误报。
    {
        petit::Image night_pier = make_solid_bgr(320, 180, 84, 68, 74);   // 夜间干沙滩 (R<B)
        fill_rect(night_pier, 0, 0, 110, 180, 115, 85, 2);                // 左侧夜间深海
        fill_rect(night_pier, 110, 38, 76, 52, 36, 46, 62);               // 夜间暗木栈桥
        fill_rect(night_pier, 195, 35, 65, 55, 115, 78, 55);              // 夜间海岸巨石 (B=115 > R=55)

        petit::Image ocean(320, 180, petit::PixelFormat::Gray8, 0);
        fill_mask_rect(ocean, 0, 0, 110, 180, 255);
        const petit::Image pm = petit::segment_wooden_pier(night_pier.view(), ocean.view());
        EXPECT_TRUE(petit::count_nonzero(pm.view()) >= 1500);
        EXPECT_EQ(pm.row(60)[220], std::uint8_t{0}); // 巨石像素零误检
    }

    // 4. Rect::clamped 与 count_nonzero 极端大整数无符号/有符号溢出防护（UBSan 零告警）。
    {
        petit::Image mask(320, 180, petit::PixelFormat::Gray8, 255);
        const petit::Rect huge_roi{100, 50, std::numeric_limits<int>::max(), std::numeric_limits<int>::max()};
        const petit::Rect clamped = huge_roi.clamped(mask.width(), mask.height());
        EXPECT_EQ(clamped.x, 100);
        EXPECT_EQ(clamped.y, 50);
        EXPECT_EQ(clamped.w, 220);
        EXPECT_EQ(clamped.h, 130);
        EXPECT_EQ(petit::count_nonzero(mask.view(), huge_roi), 220 * 130);
    }
}

PETIT_TEST(V6NpcChatSkipKeywordsAntiBlindAndDualModal) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image dlg_frame = make_dialogue_bubble_frame(mapper);
    const petit::Image modal_frame = make_text_input_modal_frame();
    const petit::Rect choice_roi = mapper.roi("dialogue_choice");
    const petit::Rect modal_btns_roi = mapper.map_roi({petit::Anchor::Center, -260.0, 90.0, 520.0, 85.0});
    const petit::Rect modal_title_roi = mapper.map_roi({petit::Anchor::Center, -110.0, -215.0, 220.0, 95.0});

    // 1. 仅含扩展高风险屏蔽词（含金色胶囊 + 取消寻找/取消追踪）且无退出项时：0 次点击、绝不盲点金色或首项。
    {
        petit::Image gold_skip_frame = dlg_frame;
        // 绘制金色胶囊（BGR≈[90,195,245]）+ 深色字迹以触发 DialogueDetector::find_choice_pills。
        fill_rect(gold_skip_frame, 880, 220, 180, 42, 90, 195, 245);
        fill_rect(gold_skip_frame, 910, 232, 90, 14, 30, 35, 45);
        petit::DialogueDetector dd;

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return gold_skip_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, choice_roi)) {
                return {
                    {"送礼物", {880, 220, 180, 42}, 0.99},
                    {"友邻服饰", {880, 272, 180, 42}, 0.99},
                    {"去星海", {880, 324, 180, 42}, 0.99},
                    {"取消寻找", {880, 376, 180, 42}, 0.99},
                    {"取消追踪", {880, 428, 180, 42}, 0.99},
                    {"商城", {880, 480, 180, 42}, 0.99},
                };
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.prefer_gold_choice = true;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 2. 「取消」子串（如「先取消吧」）按退出处理，绝不误点同框扩展屏蔽词（如「一起散步」「开石」「扩建」）。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Rect cancel_exit_box{890, 360, 150, 38};
        V6SocialFrames frames([&](int) { return dlg_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, choice_roi)) {
                return {
                    {"一起散步", {890, 210, 150, 38}, 0.99},
                    {"开石", {890, 260, 150, 38}, 0.99},
                    {"扩建", {890, 310, 150, 38}, 0.99},
                    {"先取消吧", cancel_exit_box, 0.99},
                };
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_FALSE(tb.clicks.empty());
        for (const auto& pt : tb.clicks) {
            EXPECT_EQ(pt.x, cancel_exit_box.center().x);
            EXPECT_EQ(pt.y, cancel_exit_box.center().y);
        }
    }

    // 3. 自由输入弹窗双核校验：
    // 3a) 裸「取消」无确认/无标题输入关键词 -> 拒绝误点（0 次取消）。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int frames_seen = 0;
        V6SocialFrames frames([&](int) {
            ++frames_seen;
            return modal_frame;
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rects_overlap(roi, modal_btns_roi)) {
                return {{"取消", {480, 470, 90, 36}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return frames_seen >= 3; };

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_EQ(res.text_modals_cancelled, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3b) 「取消」+ 标题区命中「请输入」/「请入」（即使未识别到确认钮）-> 双核通过并点击取消。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return (tb.clicks.size() == 2u) ? modal_frame : dlg_frame; });
        const petit::Rect cancel_box{480, 470, 90, 36};
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const std::size_t step = tb.clicks.size();
            if (step == 2u) {
                if (rects_overlap(roi, modal_btns_roi)) {
                    return {{"取消", cancel_box, 0.99}};
                }
                if (rects_overlap(roi, modal_title_roi)) {
                    return {{"请输入内容", {560, 175, 160, 34}, 0.99}};
                }
                return {};
            }
            if (rects_overlap(roi, choice_roi)) {
                if (step == 0u || step >= 3u) {
                    return {{"找你聊天", {900, 240, 120, 32}, 0.99}};
                }
                if (step == 1u) {
                    // 全候选均带输入触发词时仍可安全级联回退而不盲点。
                    return {{"最近看过一本书……", {900, 220, 180, 32}, 0.99},
                            {"最近读过……", {900, 270, 160, 32}, 0.99}};
                }
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.text_modals_cancelled, 1);
    }
}

PETIT_TEST(V6NpcChatChoicePillOcrDotsGateAndSubmenu) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image dlg_frame = make_dialogue_bubble_frame(mapper);
    const petit::Rect choice_roi = mapper.roi("dialogue_choice");

    // 辅助：在对话帧右侧绘制炭黑选项胶囊（满足 DialogueDetector::find_choice_pills 炭黑 + 白字面积条件）。
    auto draw_charcoal_pill = [&](petit::Image& img, const petit::Rect& r) {
        fill_rect(img, r.x, r.y, r.w, r.h, 46, 50, 56);
        fill_rect(img, r.x + 20, r.y + 12, std::max(24, r.w / 2), 14, 240, 244, 248);
    };

    // 1. 逐胶囊 +6x4 局部 OCR 直接命中 ChatEntry 时，无需补跑 dialogue_choice 整框 OCR；
    //    且当某胶囊空字触发整框补扫时，未落入胶囊盒的背景杂字绝不当作 NormalReply 点击。
    {
        const petit::Rect pill_chat{820, 220, 180, 42};
        const petit::Rect pill_exit{820, 290, 180, 42};
        petit::Image pills_frame = dlg_frame;
        draw_charcoal_pill(pills_frame, pill_chat);
        draw_charcoal_pill(pills_frame, pill_exit);
        // 确认合成帧确实被 find_choice_pills 检出 2 个胶囊。
        const auto detected = petit::DialogueDetector::find_choice_pills(pills_frame.view(), mapper);
        EXPECT_EQ(detected.size(), std::size_t{2});

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int full_choice_ocr_calls = 0;
        V6SocialFrames frames([&](int) {
            return (tb.clicks.size() == 0u || tb.clicks.size() >= 2u) ? pills_frame : dlg_frame;
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == choice_roi) {
                ++full_choice_ocr_calls;
                if (tb.clicks.size() == 1u) {
                    return {{"今天心情不错", {840, 240, 140, 32}, 0.99}};
                }
                return {};
            }
            if (rects_overlap(roi, pill_chat)) {
                return {{"找你聊天", pill_chat, 0.99}};
            }
            if (rects_overlap(roi, pill_exit)) {
                return {{"再见", pill_exit, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        // step 0 与 step 2 走逐胶囊 OCR 零整框调用，仅 step 1（无视觉胶囊的普通回复帧）调用了 1 次整框 OCR。
        EXPECT_EQ(full_choice_ocr_calls, 1);
        EXPECT_TRUE(tb.clicks.size() >= std::size_t{2});
        EXPECT_EQ(tb.clicks[0].x, pill_chat.center().x);
        EXPECT_EQ(tb.clicks[0].y, pill_chat.center().y);
    }

    // 2. 空胶囊连续 3 次 OCR 为空立即安全停机，且绝不点击 dialogue_continue（也绝不误点未落入胶囊盒的背景杂字）。
    {
        const petit::Rect pill_empty{820, 220, 180, 42};
        petit::Image empty_pill_frame = dlg_frame;
        draw_charcoal_pill(empty_pill_frame, pill_empty);
        EXPECT_EQ(petit::DialogueDetector::find_choice_pills(empty_pill_frame.view(), mapper).size(), std::size_t{1});

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return empty_pill_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 整框 OCR 在远离胶囊盒处返回一条背景散落文字：必须被过滤，不作为普通回复误点。
            if (roi == choice_roi) {
                return {{"背景杂字", {660, 100, 80, 24}, 0.95}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3. 三圆点等待波浪门控先于选项 OCR 执行：不触发 dialogue_choice OCR，不点 dialogue_continue，并正确推进 progressed。
    {
        petit::Image dots_frame = dlg_frame;
        // 在 dialogue_dots_geom (610, 666, 62, 22) 内先铺奶油底，再绘 3 个等高深色圆点（宽/高=10px，面积=100px）。
        fill_rect(dots_frame, 608, 662, 68, 28, 212, 234, 236);
        fill_rect(dots_frame, 614, 672, 10, 10, 60, 70, 85);
        fill_rect(dots_frame, 634, 672, 10, 10, 60, 70, 85);
        fill_rect(dots_frame, 654, 672, 10, 10, 60, 70, 85);
        petit::DialogueDetector dd;
        EXPECT_TRUE(dd.has_waiting_dots(dots_frame.view(), mapper));

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int frame_no = 0;
        int ocr_during_dots = 0;
        V6SocialFrames frames([&](int) {
            ++frame_no;
            if (frame_no == 1 || frame_no >= 4) return dlg_frame;
            return dots_frame; // 帧 2、3 为三圆点等待动画
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if ((frame_no == 2 || frame_no == 3) && rects_overlap(roi, choice_roi)) {
                ++ocr_during_dots;
            }
            if ((frame_no == 1 || frame_no >= 4) && roi == choice_roi) {
                return {{"找你聊天", {880, 240, 140, 34}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(ocr_during_dots, 0);
        // 仅首帧点了「找你聊天」，三圆点帧零点击；第 4 帧重现「找你聊天」直接结算完成 1 轮。
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
    }

    // 4. 二级菜单 1.6s 防重点击 + 二级入口随机「聊/谈/说」文案兜底。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int frame_no = 0;
        const petit::Rect sub_box{880, 220, 150, 34};
        const petit::Rect rand_chat_box{880, 260, 150, 34};
        const petit::Rect exit_box{880, 320, 150, 34};
        const petit::Rect reply_box{880, 240, 150, 34};
        V6SocialFrames frames([&](int) {
            ++frame_no;
            return dlg_frame;
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != choice_roi) return {};
            // 帧 1~3：点完「找你有点事」后菜单慢转场停留在原菜单（耗时 < 1.6s），绝不重复点击。
            if (frame_no <= 3) {
                return {{"找你有点事", sub_box, 0.99}, {"再见", exit_box, 0.99}};
            }
            // 帧 4：进入二级菜单，聊天入口为非常规随机文案「一起谈心吧」+「现在没事了」。
            if (frame_no == 4) {
                return {{"一起谈心吧", rand_chat_box, 0.99}, {"现在没事了", exit_box, 0.99}};
            }
            // 帧 5：普通回复。
            if (frame_no == 5) {
                return {{"太有意思了", reply_box, 0.99}};
            }
            // 帧 6：回到一级菜单，结算完成 1 轮。
            return {{"找你有点事", sub_box, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        // 严格 3 次点击：1 次「找你有点事」（帧 2/3 被 1.6s 防重拦下）+ 1 次「一起谈心吧」+ 1 次「太有意思了」。
        EXPECT_EQ(tb.clicks.size(), std::size_t{3});
        EXPECT_EQ(tb.clicks[0].y, sub_box.center().y);
        EXPECT_EQ(tb.clicks[1].y, rand_chat_box.center().y);
        EXPECT_EQ(tb.clicks[2].y, reply_box.center().y);
    }
}

PETIT_TEST(V6NpcChatReacquireHudTrackShortCircuitAndRoi) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image world_frame = make_solid_bgr(1280, 720, 62, 118, 66);
    const petit::Image dlg_frame = make_dialogue_bubble_frame(mapper);
    const petit::Rect pickup_roi = mapper.roi("pickup_prompt");
    const petit::Rect choice_roi = mapper.roi("dialogue_choice");
    const petit::Rect top_right_roi = mapper.roi("top_right_hud");
    const petit::Rect speaker_roi = mapper.map_roi({petit::Anchor::BottomCenter, -310.0, -232.0, 250.0, 52.0});

    // 1. reacquire_wait_s=2.5：第 4 帧（~0.75s）才浮现交互胶囊，就近重获直接点击进对话，绝不切开图寻路。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_idx = 0;
        bool in_dlg = false;
        const petit::Rect talk_box{760, 405, 120, 32};
        const petit::Rect chat_box{880, 240, 140, 34};
        const petit::Rect reply_box{880, 280, 140, 34};
        V6SocialFrames frames([&](int) {
            ++cap_idx;
            if (!tb.clicks.empty()) in_dlg = true;
            return in_dlg ? dlg_frame : world_frame;
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!in_dlg && cap_idx >= 4 && roi == pickup_roi) {
                return {{"云果", talk_box, 0.99}};
            }
            if (in_dlg && rects_overlap(roi, speaker_roi)) {
                return {{"云果", {360, 498, 70, 30}, 0.99}};
            }
            if (in_dlg && roi == choice_roi) {
                if (tb.clicks.size() == 1u || tb.clicks.size() >= 3u) {
                    return {{"找你聊天", chat_box, 0.99}};
                }
                return {{"今天天气真好", reply_box, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.target_name = "云果";
        cfg.rounds = 1;
        cfg.nav_mode = "auto";
        cfg.use_cached_map = false;
        cfg.reacquire_wait_s = 2.5;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.nav_attempts, 0);
        EXPECT_EQ(tb.phone_clicks, 0);
    }

    // 2. HUD 转场延展 3.2s -> 6.5s：点击前为主世界 HUD，点击后 HUD 消失转场 4.5s 才出气泡，期间绝不重点击且不切开图。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        double first_click_t = -1.0;
        const petit::Rect talk_box{760, 405, 120, 32};
        const petit::Rect chat_box{880, 240, 140, 34};
        const petit::Rect reply_box{880, 280, 140, 34};
        V6SocialFrames frames([&](int) {
            if (!tb.clicks.empty() && first_click_t < 0.0) first_click_t = clk.now_s();
            if (first_click_t >= 0.0 && (clk.now_s() - first_click_t) >= 4.5) {
                return dlg_frame;
            }
            return world_frame;
        });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const bool clicked = !tb.clicks.empty();
            const bool bubble_ready = (first_click_t >= 0.0 && (clk.now_s() - first_click_t) >= 4.5);
            if (!clicked && roi == top_right_roi) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}}; // 点击前处于主世界 HUD
            }
            if (!clicked && roi == pickup_roi) {
                return {{"云果", talk_box, 0.99}};
            }
            if (bubble_ready && rects_overlap(roi, speaker_roi)) {
                return {{"云果", {360, 498, 70, 30}, 0.99}};
            }
            if (bubble_ready && roi == choice_roi) {
                if (tb.clicks.size() == 1u || tb.clicks.size() >= 3u) {
                    return {{"找你聊天", chat_box, 0.99}};
                }
                return {{"风景很好", reply_box, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.target_name = "云果";
        cfg.rounds = 1;
        cfg.nav_mode = "auto";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.nav_attempts, 0);
        // 严格 3 次点击：1 次交互胶囊 + 1 次「找你聊天」+ 1 次回复（4.5s 转场中无重复交互点击）。
        EXPECT_EQ(tb.clicks.size(), std::size_t{3});
    }

    // 3. start_mobile_map_tracking == false 短路：目标不在地图友邻栏时禁止空跑 65s 寻路，2 次失败后快速停机。
    {
        V6SocialClock clk;
        const double t0 = clk.now_s();
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return world_frame; });
        V6SocialOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {}; // 既打不开地图也找不到目标 -> start_mobile_map_tracking 返回 false
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.target_name = "云果";
        cfg.rounds = 1;
        cfg.nav_mode = "auto";
        cfg.nav_timeout_s = 65.0;
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.nav_attempts, 2);
        // 短路跳过 65s x 2 = 130s 空跑寻路，实际虚拟耗时应远小于 30s。
        EXPECT_TRUE((clk.now_s() - t0) < 30.0);
    }

    // 4. 空目标 auto 自动降级原地：绝不开地图也不触发寻路。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return world_frame; });
        V6SocialOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.target_name.clear();
        cfg.target_preset.clear();
        cfg.rounds = 1;
        cfg.nav_mode = "auto";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_EQ(res.nav_attempts, 0);
        EXPECT_EQ(tb.phone_clicks, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 5. 有目标名时禁用泛用词「交谈/对话/聊天」盲搭话；无目标名时允许「交谈」触发交互。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return world_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == pickup_roi) {
                return {{"交谈", {760, 405, 90, 32}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg_named{};
        cfg_named.target_name = "云果";
        cfg_named.rounds = 1;
        cfg_named.nav_mode = "nearby_only";
        cfg_named.use_cached_map = false;
        const auto r_named = petit::run_npc_chat(ctx, cfg_named);
        EXPECT_EQ(r_named.rounds_completed, 0);
        EXPECT_TRUE(tb.clicks.empty()); // 指定了「云果」，绝不凭泛用「交谈」盲搭话

        petit::NpcChatConfig cfg_any{};
        cfg_any.target_name.clear();
        cfg_any.rounds = 1;
        cfg_any.nav_mode = "nearby_only";
        cfg_any.use_cached_map = false;
        int stop_ticks = 0;
        ctx.is_stopping = [&]() { return !tb.clicks.empty() || ++stop_ticks >= 20; };
        (void)petit::run_npc_chat(ctx, cfg_any);
        EXPECT_FALSE(tb.clicks.empty()); // 空目标允许泛用「交谈」触发点击
    }

    // 6. 16:10 平板与 21:9 黑边屏下 BottomCenter speaker_roi 缩放与 Center 弹窗 ROI 对齐校验。
    {
        // 6a) 16:10 (1280x800, vertical_scale = 0.9)：speaker_roi 须落于底边缩放区间 (y≈568..620)，而非旧 TopLeft y=488。
        petit::CoordMapper tablet_mapper(1280, 800);
        EXPECT_NEAR(tablet_mapper.vertical_scale(), 0.9, 1e-3);
        petit::Image tablet_dlg = make_solid_bgr(1280, 800, 62, 118, 66);
        const petit::Rect tbi = tablet_mapper.bottom_anchored_roi("bubble_interior");
        fill_rect(tablet_dlg, tbi.x, tbi.y, tbi.w, tbi.h, 212, 234, 236);
        fill_rect(tablet_dlg, tbi.x + 12, tbi.y + 12, std::min(tbi.w - 24, 160), 10, 52, 52, 52);
        EXPECT_TRUE(petit::DialogueDetector::has_cream_bubble_body(tablet_dlg.view(), tablet_mapper));
        const petit::Rect expected_spk = petit::CoordMapper::scale_bottom_anchored_roi(
            tablet_mapper.map_roi({petit::Anchor::BottomCenter, -310.0, -232.0, 250.0, 52.0}),
            tablet_mapper.safe_rect().bottom(),
            tablet_mapper.frame_height(),
            tablet_mapper.vertical_scale(),
            0);
        EXPECT_TRUE(expected_spk.y >= 560 && expected_spk.bottom() <= 625);

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return tablet_dlg; });
        bool saw_scaled_spk_roi = false;
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == expected_spk) {
                saw_scaled_spk_roi = true;
                return {{"莫白", {expected_spk.x + 10, expected_spk.y + 8, 70, 28}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &tablet_mapper;

        petit::NpcChatConfig cfg{};
        cfg.target_name = "云果";
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(saw_scaled_spk_roi);
        EXPECT_FALSE(res.ok); // 精确识别出非目标「莫白」并中止
        EXPECT_EQ(res.rounds_completed, 0);
    }
    {
        // 6b) 21:9 带 160px 黑边 (1600x720, insets={160,0,160,0})：居中暖米白输入弹窗与双核按钮正确居中对齐。
        petit::CoordMapper wide_mapper(1600, 720, petit::Insets{160, 0, 160, 0});
        petit::Image wide_modal = make_solid_bgr(1600, 720, 10, 10, 10);
        const petit::Rect center_box = wide_mapper.map_roi({petit::Anchor::Center, -230.0, -140.0, 460.0, 210.0});
        EXPECT_EQ(center_box.x, 160 + 410);
        fill_rect(wide_modal, center_box.x, center_box.y, center_box.w, center_box.h, 200, 232, 245);
        const petit::Rect wide_btns = wide_mapper.map_roi({petit::Anchor::Center, -260.0, 90.0, 520.0, 85.0});
        EXPECT_EQ(wide_btns.x, 160 + 380);
        const petit::Rect cancel_box{wide_btns.x + 80, wide_btns.y + 20, 90, 36};

        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return wide_modal; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == wide_btns) {
                return {{"取消", cancel_box, 0.99}, {"确定", {wide_btns.x + 340, wide_btns.y + 20, 90, 36}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &wide_mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.text_modals_cancelled, 3);
        EXPECT_EQ(tb.clicks.front().x, cancel_box.center().x);
    }
}

PETIT_TEST(V6NpcChatRounds150AndInfiniteStop) {
    // 1. 默认值与 10 档/自定义次数解析（1/5/10/20/50/100/150/250/999/0）、负数归零、超界钳位 999（PR #1794）。
    const auto def_cfg = petit::NpcChatConfig::from_json("{}");
    EXPECT_EQ(def_cfg.rounds, 5);
    EXPECT_FALSE(def_cfg.prefer_gold_choice);
    EXPECT_NEAR(def_cfg.reacquire_wait_s, 2.5, 1e-6);

    for (int tier : {1, 5, 10, 20, 50, 100, 150, 250, 999, 0}) {
        const auto c = petit::NpcChatConfig::from_json("{\"rounds\":" + std::to_string(tier) + "}");
        EXPECT_EQ(c.rounds, tier);
    }
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":-1})").rounds, 0);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":"-8"})").rounds, 0);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":1000})").rounds, 999);
    EXPECT_EQ(petit::NpcChatConfig::from_json(R"({"rounds":"1500"})").rounds, 999);

    // 2. 无限模式（rounds=0）：完成 2 轮后收到手动停止信号应返回 ok=true 且精确统计 2 轮。
    petit::CoordMapper mapper(1280, 720);
    const petit::Image dlg_frame = make_dialogue_bubble_frame(mapper);
    const petit::Rect choice_roi = mapper.roi("dialogue_choice");
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return dlg_frame; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != choice_roi) return {};
            // 偶数次点击后处主菜单（点找你聊天），奇数次点击后处回复菜单（点安全回复）。
            if ((tb.clicks.size() % 2u) == 0u) {
                return {{"找你聊天", {880, 240, 140, 34}, 0.99}};
            }
            return {{"今天风很轻", {880, 280, 140, 34}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        // 第 5 次点击对应第 2 轮结算完成并开启第 3 轮的菜单前：第 0(chat)->1(reply)->2(回菜单结算第1轮+点chat)->3(reply)->4(回菜单结算第2轮+点chat)。
        ctx.is_stopping = [&]() { return tb.clicks.size() >= 5u; };

        petit::NpcChatConfig cfg{};
        cfg.rounds = 0; // 无限（手动停止）
        cfg.nav_mode = "nearby_only";
        cfg.use_cached_map = false;
        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 2);
    }
}

PETIT_TEST(V6NpcChatIndoorMapOpenFastFailOnAttemptOne) {
    // #1792: 室内点击「地图」后提示当前区域暂不可用或被拒绝弹回时，首次开图失败即快速止损不再重试多次。
    petit::CoordMapper mapper(1280, 720);
    petit::Image plain(1280, 720, petit::PixelFormat::BGR24, 90);
    const petit::Rect phone_apps_roi = mapper.roi("phone_apps");
    const petit::Rect modal_roi = petit::Rect{180, 120, 920, 500};

    // 1) 室内弹出「该服务在当前区域暂不可用」横幅 -> 首次开图即快败。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return plain; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (tb.clicks.size() == 1u && roi == phone_apps_roi) {
                return {
                    {"穿搭", {160, 220, 80, 32}, 0.99},
                    {"地图", {280, 220, 80, 32}, 0.99},
                };
            }
            if (tb.clicks.size() >= 2u && roi == modal_roi) {
                return {{"该服务在当前区域暂不可用", {380, 320, 420, 40}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.target_name = "云果";
        cfg.nav_mode = "auto_nav";
        cfg.use_cached_map = false;

        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.nav_attempts, 1);
        EXPECT_TRUE(res.message.find("未能打开地图界面") != std::string::npos);
    }

    // 2) 点击「地图」后被室内静默拒绝仍停留在手机菜单（未弹出横幅也未进入大地图）-> 同样判定室内拒绝并首次快败。
    {
        V6SocialClock clk;
        V6SocialTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        V6SocialFrames frames([&](int) { return plain; });
        V6SocialOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // click 1 打开手机 -> click 2 点地图后仍停在手机菜单 -> dismiss_phone_menu_if_open 点关闭 (click 3) 后关闭手机。
            if (tb.clicks.size() >= 1u && tb.clicks.size() <= 2u && roi == phone_apps_roi) {
                return {
                    {"穿搭", {160, 220, 80, 32}, 0.99},
                    {"地图", {280, 220, 80, 32}, 0.99},
                };
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::NpcChatConfig cfg{};
        cfg.rounds = 1;
        cfg.target_name = "云果";
        cfg.nav_mode = "auto_nav";
        cfg.use_cached_map = false;

        const auto res = petit::run_npc_chat(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.nav_attempts, 1);
        EXPECT_TRUE(res.message.find("未能打开地图界面") != std::string::npos);
    }
}

