#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"
#include "petit/redline_detector.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../src/tasks/fishing/core/fishing_metrics.hpp"

namespace {

class V8Clock final : public petit::IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class V8Touch final : public petit::ITouchBackend {
public:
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

class V8Frames final : public petit::IFrameSource {
public:
    std::function<petit::Result<petit::Image>()> fn;
    explicit V8Frames(std::function<petit::Result<petit::Image>()> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override { return fn(); }
};

class V8Ocr final : public petit::IOcrProvider {
public:
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    explicit V8Ocr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

// 绘制带深色描边的白色浮动名牌笔画（模拟 M 大地图名字标签）。
void stamp_floating_name_badge(petit::Image& img, const petit::Rect& box) {
    img.fill_rect_bgr({box.x - 2, box.y - 2, box.w + 4, box.h + 4}, 32, 42, 34);
    for (int y = box.y + 2; y < box.bottom() - 2; y += 3) {
        for (int x = box.x + 2; x < box.right() - 2; ++x) {
            if (((x + y) % 3) != 0) {
                img.set_bgr(x, y, 245, 248, 250);
            }
        }
    }
}

// 绘制等腰亮橙朝向三角（apex_dir: 0=北, 1=东, 2=南）。
void stamp_orange_arrow_triangle(petit::Image& img, int cx, int cy, int apex_dir) {
    for (int dy = -8; dy <= 8; ++dy) {
        for (int dx = -8; dx <= 8; ++dx) {
            bool inside = false;
            if (apex_dir == 0) { // North (-y)
                const int r = dy + 8; // 0..16
                inside = (r >= 0 && std::abs(dx) <= (r / 2 + 1) && dy <= 5);
            } else if (apex_dir == 1) { // East (+x)
                const int r = 8 - dx; // 0..16
                inside = (r >= 0 && std::abs(dy) <= (r / 2 + 1) && dx >= -5);
            } else { // South (+y)
                const int r = 8 - dy;
                inside = (r >= 0 && std::abs(dx) <= (r / 2 + 1) && dy >= -5);
            }
            if (inside) {
                img.set_bgr(cx + dx, cy + dy, 32, 132, 246);
            }
        }
    }
}

} // namespace

// 1. 1600x720 超宽屏黑边自动识别 + 椭圆形停靠带右侧白色离屏小箭头（复现 a23b9a226f425de80001d5540dca6e26_720.jpg）。
PETIT_TEST(PillarboxAutoInsetsAndOffscreenArrow1600x720) {
    petit::Image frame(1600, 720, 3, 0); // 两侧 [0..159] 与 [1440..1599] 为黑边
    frame.fill_rect_bgr({160, 0, 1280, 720}, 62, 118, 52);
    // 右上悬浮窗关闭 × 落在黑边顶部 (1536, 61)，不得干扰 y∈[14%..86%] 黑边检测。
    frame.fill_rect_bgr({1528, 53, 16, 16}, 240, 240, 240);

    const petit::Insets ins = petit::CoordMapper::detect_pillarbox_insets(frame.view());
    EXPECT_EQ(ins.left, 160);
    EXPECT_EQ(ins.right, 160);
    EXPECT_EQ(ins.top, 0);
    EXPECT_EQ(ins.bottom, 0);

    // 在 16:9 活跃视口右侧椭圆停靠带 (x=1246..1304, y=296..314) 绘制「鸟鸟鸟哩 ▶」（距 1440 右边约 136px）。
    const petit::Rect name_box{1246, 296, 58, 18};
    stamp_floating_name_badge(frame, name_box);
    // 右侧紧邻白色向右小三角 ▶ (x=1309..1316, y=299..310) + 深色描边
    frame.fill_rect_bgr({1307, 297, 12, 16}, 28, 38, 30);
    for (int dx = 0; dx < 6; ++dx) {
        for (int dy = -(5 - dx); dy <= (5 - dx); ++dy) {
            frame.set_bgr(1310 + dx, 305 + dy, 245, 248, 250);
        }
    }

    auto full_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
        return {{"鸟鸟鸟哩", name_box, 0.96}};
    };
    const auto res = petit::nav::locate_player_adaptive(
        frame.view(), {}, full_ocr, "鸟鸟鸟哩", "梨子星", 18.0);
    EXPECT_FALSE(res.found);
    EXPECT_TRUE(res.offscreen);
    EXPECT_FALSE(res.offscreen_hits.empty());
    EXPECT_EQ(res.offscreen_hits.front().direction, petit::nav::OffscreenDirection::East);
    EXPECT_TRUE(res.offscreen_hits.front().dir_xy.x > 0.8);
}

// 2. M 图名字下方棕橙色角色「小方块」精确锚定 foot_px + 橙三角方向解算 + Issue #5 单字昵称支持。
PETIT_TEST(PlayerLocatorSquareCubePositionArrowYawAndSingleCharName) {
    petit::Image frame(1600, 720, 3, 0);
    frame.fill_rect_bgr({160, 0, 1280, 720}, 78, 125, 48);

    // 模拟 e9199bb1b5dd16df75bc95cd517e14ab_720.jpg 最大放大态 + Issue #5 单字昵称 "月"：
    // 名字在 (840, 232, 20, 18)，橙色北向三角夹在 (850, 259)，真正的棕橙角色小方块在 (842, 272, 16, 18)！
    const petit::Rect single_name_box{840, 232, 20, 18};
    stamp_floating_name_badge(frame, single_name_box);
    stamp_orange_arrow_triangle(frame, 850, 259, /*North=*/0);
    // 棕橙色 3D 角色小方块 (BGR ≈ (68, 128, 188) -> H≈18, S≈163, V=188，明显低于亮橙箭头 V>=196)
    frame.fill_rect_bgr({842, 272, 16, 18}, 68, 128, 186);

    auto full_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
        return {{"月", single_name_box, 0.92}};
    };
    const auto res_n = petit::nav::locate_player_adaptive(
        frame.view(), {}, full_ocr, "月", "梨子星", 18.0);
    EXPECT_TRUE(res_n.found);
    EXPECT_EQ(res_n.player.matched_name, std::string("月"));
    EXPECT_TRUE(res_n.player.yaw_known);
    EXPECT_NEAR(res_n.player.yaw_deg, 0.0, 18.0);
    // foot_px 必须落在棕色角色小方块 (850, ~283) 上，而不是跟着橙三角偏移！
    EXPECT_NEAR(res_n.player.foot_px.x, 850.0, 3.5);
    EXPECT_NEAR(res_n.player.foot_px.y, 283.0, 4.5);

    // 再测试角色朝东（橙三角移到棕色小方块东侧 x=872, y=281，小方块仍在 850, 281）：
    petit::Image frame_e(1600, 720, 3, 0);
    frame_e.fill_rect_bgr({160, 0, 1280, 720}, 78, 125, 48);
    stamp_floating_name_badge(frame_e, single_name_box);
    frame_e.fill_rect_bgr({842, 272, 16, 18}, 68, 128, 186);
    stamp_orange_arrow_triangle(frame_e, 872, 281, /*East=*/1);

    const auto res_e = petit::nav::locate_player_adaptive(
        frame_e.view(), {}, full_ocr, "月", "梨子星", 18.0);
    EXPECT_TRUE(res_e.found);
    EXPECT_TRUE(res_e.player.yaw_known);
    EXPECT_NEAR(res_e.player.yaw_deg, 90.0, 20.0);
    EXPECT_NEAR(res_e.player.foot_px.x, 850.0, 3.5);
    EXPECT_NEAR(res_e.player.foot_px.y, 283.0, 4.5);
}

// 3. PR #54 Tier-A 平面最大放大网格拼接 + 16x16 绿色区域负荷区块拉正 + 绿网格线零伪树冠干扰。
PETIT_TEST(Pr54FlatGridStitchAnd16x16ChunkGridRectify) {
    // 构造一张含水平周期 Tx=96px、垂直透视压缩周期 Ty=80px 的 520x400 合成岛图，以及 2 棵带暗树干的圆树冠。
    petit::Image world(520, 400, 3);
    world.fill_bgr(145, 95, 25); // 外海蓝底
    world.fill_rect_bgr({48, 40, 424, 320}, 72, 152, 88); // 陆地草坪
    // 添加不对称广场与沙地纹理提供唯一互相关配准锚点
    world.fill_rect_bgr({150, 120, 110, 95}, 148, 182, 196);
    world.fill_rect_bgr({310, 210, 85, 70}, 125, 175, 198);

    // 绘制 16x16 区域负荷绿色区块网格线（Tx=96, Ty=80 -> 真实拉正后每格应为 96/16 = 6.0 px/tile）
    for (int x = 64; x < 470; x += 96) {
        world.fill_rect_bgr({x, 40, 2, 320}, 55, 232, 165);
    }
    for (int y = 56; y < 358; y += 80) {
        world.fill_rect_bgr({48, y, 424, 2}, 55, 232, 165);
    }

    // 绘制一棵标准立体树冠 + 下方细暗树干（避开网格线交叉点）
    for (int dy = -11; dy <= 11; ++dy) {
        for (int dx = -11; dx <= 11; ++dx) {
            if (dx * dx + dy * dy <= 121) {
                world.set_bgr(290 + dx, 140 + dy, 42, 188, 62);
            }
        }
    }
    world.fill_rect_bgr({287, 151, 6, 8}, 28, 48, 52);

    // 切为 2x2 重叠瓦片
    std::vector<petit::nav::StitchTileInput> tiles;
    const int tw = 320, th = 250;
    const int oxs[2] = {0, 200};
    const int oys[2] = {0, 150};
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 2; ++c) {
            petit::Image sub = world.crop({oxs[c], oys[r], tw, th});
            std::optional<petit::Rect> pmask;
            if (r == 0 && c == 1) {
                // 在 (0,1) 重叠区内放置玩家橙标并标记 player_mask，验证融合后被干净地形完全抹除
                sub.fill_rect_bgr({40, 80, 18, 18}, 20, 130, 250);
                pmask = petit::Rect{34, 74, 30, 30};
            }
            tiles.push_back({std::move(sub), c, r, pmask});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = true;
    cfg.repair_black_holes = true;
    cfg.default_tile_size_px = 32.0;

    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stitch.stitched_count, 4);
    EXPECT_TRUE(res.value.chunk_grid.grid_detected);
    EXPECT_NEAR(res.value.chunk_grid.period_x_px, 96.0, 3.0);
    EXPECT_NEAR(res.value.chunk_grid.period_y_px, 80.0, 3.0);
    EXPECT_NEAR(res.value.chunk_grid.tile_size_px, 6.0, 0.25);
    EXPECT_NEAR(res.value.stitch.panorama_bgr.width(), 520.0, 6.0);
    // 高度 400 按 Tx/Ty = 96/80 = 1.20 等比拉正为 ~480px 正方形区块网格！
    EXPECT_NEAR(res.value.stitch.panorama_bgr.height(), 480.0, 18.0);
    EXPECT_FALSE(res.value.chunk_grid.grid_line_mask.empty());

    // 验证绿线屏蔽掩膜注入 ClassicalVoxelObjectDetector 后不会把绿色区块线误检为成排树木/建筑，
    // 且远离网格带的真实树冠仍被正常保留（不再依赖旧版过度屏蔽整图的伪通过断言）。
    petit::nav::IslandMeta meta{};
    meta.tile_size_px = res.value.chunk_grid.tile_size_px;
    meta.pano_w = res.value.stitch.panorama_bgr.width();
    meta.pano_h = res.value.stitch.panorama_bgr.height();
    meta.grid_w = static_cast<int>(std::ceil(meta.pano_w / meta.tile_size_px));
    meta.grid_h = static_cast<int>(std::ceil(meta.pano_h / meta.tile_size_px));

    petit::nav::ClassicalDetectorConfig dcfg{};
    dcfg.grid_line_exclusion = res.value.chunk_grid.grid_line_mask.clone();
    petit::nav::ClassicalVoxelObjectDetector det(dcfg);
    const auto vdet = det.detect(res.value.stitch.panorama_bgr.view(), meta);
    EXPECT_TRUE(vdet.ok());
    const double Tx = res.value.chunk_grid.period_x_px;
    const double Ty = res.value.chunk_grid.period_y_px;
    const double px = res.value.chunk_grid.phase_x_px;
    const double py = res.value.chunk_grid.phase_y_px;
    int grid_line_false_pos = 0;
    for (const auto& obj : vdet.value.objects) {
        if (obj.species == "building") continue;
        const double ox = obj.x * meta.tile_size_px;
        const double oy = obj.y * meta.tile_size_px;
        double dx = std::fmod(ox - px, Tx); if (dx < 0.0) dx += Tx;
        double dy = std::fmod(oy - py, Ty); if (dy < 0.0) dy += Ty;
        const double dist_x = std::min(dx, Tx - dx);
        const double dist_y = std::min(dy, Ty - dy);
        if (dist_x <= 3.0 || dist_y <= 3.0) {
            ++grid_line_false_pos;
        }
    }
    EXPECT_EQ(grid_line_false_pos, 0);
    EXPECT_TRUE(vdet.value.objects.size() >= 1u);
}

// 4. 冷蓝灰海岸礁石 + 白浪泡沫/焦散青绿浅海阻挡判定（复现 e20898453e10e4e351927a3f3437ac21_720.jpg）。
PETIT_TEST(CoastalSlateBlueBoulderVsSurfFoamAndCyanSea) {
    petit::Image frame(1280, 720, 3);
    // 右侧与前方为焦散青绿浅海 + 白浪泡沫带（绝不能被误计入 right_walkable >= 0.18！）
    frame.fill_bgr(155, 175, 42); // 青绿浅海 BGR=(155,175,42) -> H≈86, S=194, V=175
    // 左前巨型冷蓝灰海岸立体礁石（含明暗立体阴影面 BGR=(138,112,92)..(172,146,122)，H≈108, S≈72）
    for (int y = 140; y < 520; ++y) {
        for (int x = 120; x < 780; ++x) {
            const bool dark_band = ((y / 36) % 2) == 0;
            if (dark_band) {
                frame.set_bgr(x, y, 112, 92, 74);
            } else {
                frame.set_bgr(x, y, 168, 144, 120);
            }
        }
    }
    // 礁石脚下浪花白沫带 (x=660..840, y=260..520)
    frame.fill_rect_bgr({680, 260, 150, 240}, 225, 222, 214);

    const auto ocean = petit::segment_open_ocean(frame.view());
    EXPECT_TRUE(ocean.ocean_ratio >= 0.15);

    const auto b3d = petit::detect_close_3d_boulder_block(frame.view(), ocean.mask_small.view());
    EXPECT_TRUE(b3d.detected);
    EXPECT_TRUE(b3d.center_rock >= 0.25);
    EXPECT_TRUE(b3d.right_walkable < 0.18);
}

// 5. 夕阳大块红滩 Top-Hat 抑制 (#200) + 去角圆掩膜红礼物标 (#169) + 每日金色奖励球 (400/25) 识别。
PETIT_TEST(SunsetTopHatAndDailyFootprintsRewardBubble) {
    petit::CoordMapper mapper(1280, 720);
    petit::IlluminantEstimate sunset{};
    sunset.is_strong_sunset = true;

    // #200：满屏夕阳红沙滩底色上叠加一条宽渐变红橙反光带（局部红度仅比邻域高 8 < 24） -> 必须被 11x11 Top-Hat 抑制！
    petit::Image sunset_blob(1280, 720, 3);
    sunset_blob.fill_bgr(70, 90, 205); // 基底红度 = 205 - 90 = 115
    for (int i = 0; i < 160; ++i) {
        for (int dy = -1; dy <= 1; ++dy) {
            sunset_blob.set_bgr(460 + i, 260 + dy, 65, 85, 216); // 红度 = 131，Top-Hat = 16 < 24
        }
    }
    EXPECT_FALSE(petit::RedLineDetector::detect(sunset_blob.view(), mapper, sunset).has_value());

    // 同一夕阳底色上真紧绷亮红线（BGR=(15,15,252)，红度=237，Top-Hat=122 >= 24） -> 必须稳定检出！
    for (int i = 0; i < 160; ++i) {
        for (int dy = -1; dy <= 1; ++dy) {
            sunset_blob.set_bgr(460 + i, 340 + dy, 15, 15, 252);
        }
    }
    EXPECT_TRUE(petit::RedLineDetector::detect(sunset_blob.view(), mapper, sunset).has_value());

    // #169 + 络米足迹每日金色奖励气泡（复现 1ee79ff734b980267e6595e02f7e3592_720.jpg 右下角 400/25 奖励球）
    petit::ClaimVision cv;
    const petit::ResourceResolver resolver(PETIT_REPO_RESOURCE_DIR, "");
    (void)cv.load_from_resolver(resolver);

    petit::Image daily(1280, 720, 3);
    daily.fill_bgr(175, 198, 142); // 每日页青绿天幕背景
    const petit::Rect reward_roi{830, 385, 425, 265};
    // 绘制金色圆形奖励泡 (center=(1055, 500), r=56, BGR=(115, 212, 246) -> H≈22, S≈136, V=246)
    for (int dy = -56; dy <= 56; ++dy) {
        for (int dx = -68; dx <= 68; ++dx) {
            if ((dx * dx) / (68.0 * 68.0) + (dy * dy) / (56.0 * 56.0) <= 1.0) {
                daily.set_bgr(1055 + dx, 500 + dy, 115, 212, 246);
            }
        }
    }
    // 右上角红色礼物小圆标 (center=(1108, 452), r=11, BGR=(58, 72, 236)) + 白色十字丝带
    for (int dy = -11; dy <= 11; ++dy) {
        for (int dx = -11; dx <= 11; ++dx) {
            if (dx * dx + dy * dy <= 121) {
                const bool ribbon = (std::abs(dx) <= 1 && std::abs(dy) <= 6) ||
                                    (std::abs(dy) <= 1 && std::abs(dx) <= 6);
                if (ribbon) {
                    daily.set_bgr(1108 + dx, 452 + dy, 245, 246, 250);
                } else {
                    daily.set_bgr(1108 + dx, 452 + dy, 58, 72, 236);
                }
            }
        }
    }

    const auto bubble_pt = petit::ClaimVision::find_daily_reward_bubble(daily.view(), reward_roi, 1.0);
    EXPECT_TRUE(bubble_pt.has_value());
    EXPECT_NEAR(static_cast<double>(bubble_pt->x), 1055.0, 15.0);
    EXPECT_NEAR(static_cast<double>(bubble_pt->y), 500.0, 15.0);
}

// 6. 钓鱼途中只读教学弹窗「学会了」自动关闭 (#228) + 含付费词安全拒点 + 结束帧断线防误记 +1 (Issue #3)。
PETIT_TEST(GuideModalAutoDismissAndEarlyLineSnapGuard) {
    petit::CoordMapper mapper(1280, 720);
    V8Clock clock;
    V8Touch backend;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    petit::Image guide_frame(1280, 720, 3);
    guide_frame.fill_bgr(90, 80, 50);
    // 居中米白色教学卡片
    guide_frame.fill_rect_bgr({380, 180, 520, 340}, 212, 232, 242);
    EXPECT_TRUE(petit::detail::has_center_guide_modal_cue(guide_frame.view(), mapper));

    bool inject_forbid = false;
    V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi == mapper.roi("blocking_modal")) {
            if (inject_forbid) {
                return {{"消耗 100 星石购买", {460, 260, 240, 32}, 0.98},
                        {"学会了", {580, 460, 120, 40}, 0.99}};
            }
            return {{"什么是紧绷红线", {510, 210, 260, 34}, 0.98},
                    {"学会了", {580, 460, 120, 40}, 0.99}};
        }
        const petit::Rect ct = mapper.roi("center_toast");
        if (roi.x <= ct.x && roi.y <= ct.y && roi.right() >= ct.right() && roi.bottom() >= ct.bottom()) {
            return {{"鱼线断了，鱼儿溜走了", {480, 210, 320, 36}, 0.97}};
        }
        return {};
    });
    V8Frames frames([&]() { return petit::Result<petit::Image>::success(guide_frame.clone()); });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 正常只读教学弹窗 -> 自动点击「学会了」中心 (640, 480)
    std::string kind;
    EXPECT_TRUE(petit::detail::dismiss_blocking_overlay_if_safe(ctx, guide_frame.view(), &kind));
    EXPECT_EQ(kind, std::string("guide_modal"));
    EXPECT_EQ(backend.clicks.size(), 1u);
    EXPECT_EQ(backend.clicks.front().x, 640);
    EXPECT_EQ(backend.clicks.front().y, 480);

    // 混入付费/消耗敏感词 -> 严禁自动点击！
    inject_forbid = true;
    EXPECT_FALSE(petit::detail::dismiss_blocking_overlay_if_safe(ctx, guide_frame.view(), &kind));
    EXPECT_EQ(backend.clicks.size(), 1u);

    // Issue #3：收竿结束当帧 end_frame 检出「鱼线断了」
    EXPECT_TRUE(petit::detail::is_line_snap_in_frame(ctx, guide_frame.view()));
}

PETIT_TEST(flat_grid_exterior_fill_no_sand_extrusion) {
    petit::Image img(160, 120, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 120; ++y) {
        const int left_valid = (y < 60) ? 30 : 60;
        for (int x = left_valid; x < 160; ++x) {
            if (y >= 60 && x < 100) {
                img.set_bgr(x, y, 110, 210, 235);
            } else {
                img.set_bgr(x, y, 115, 75, 20);
            }
        }
    }
    const petit::Image filled = petit::nav::fill_pano_exterior_black_margins(img.view());
    EXPECT_EQ(filled.width(), 160);
    EXPECT_EQ(filled.height(), 120);
    for (int y = 0; y < 120; ++y) {
        const std::uint8_t* row = filled.row(y);
        for (int x = 0; x < 160; ++x) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * 3u;
            EXPECT_TRUE(std::max({px[0], px[1], px[2]}) > 4u);
            if (y >= 60 && x < 50) {
                EXPECT_TRUE(static_cast<int>(px[0]) > static_cast<int>(px[2]) + 30);
            }
        }
    }
}

// 7. 复现用户实拍 1000142997.jpg：L 型折角深海 + 正前方可走亮翠绿赶海浅滩不误判撞海打转，且亮绿底盘左摇杆圆心校准与重按自愈生效。
PETIT_TEST(LShapedEmeraldTidalFlatNoSpinAndJoystickCalibration) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame(1280, 720, 3);
    // 脚下与右半部为苔绿浅滩陆地 BGR=(66, 163, 105)
    frame.fill_bgr(66, 163, 105);
    // 红线右侧正前方为可自由涉水行走的亮翡翠青绿浅滩水洼 BGR=(141, 189, 2)，H≈82, B-G=-48
    frame.fill_rect_bgr({585, 36, 390, 396}, 141, 189, 2);
    // 红线左侧为真实不可通行的 L 型深海落差线 BGR=(156, 144, 19)，H≈93, B-G=+12：
    // 左下横臂 (x=0..585, y=0..432) + 左上纵臂向北延伸 (x=0..585, y=0..432)
    frame.fill_rect_bgr({0, 0, 585, 432}, 156, 144, 19);

    const petit::CoastalSceneSegment sc = petit::segment_coastal_scene(frame.view(), nullptr, &mapper);
    EXPECT_TRUE(sc.raw_deep_ocean_ratio >= 0.12);
    EXPECT_TRUE(sc.tidal_ratio >= 0.12);
    // 正前方可走亮翠绿浅滩 (700, 220) -> 320x180 坐标 (175, 55) 严禁被并入导航障碍水掩膜！
    EXPECT_EQ(sc.ocean.mask_small.row(55)[175], std::uint8_t{0});

    const auto plan = petit::plan_coastal_contour_2d(
        sc.ocean.mask_small.view(), petit::OceanSide::Left, sc.pier_mask_small.view(), 85.0);
    EXPECT_TRUE(plan.has_value());
    // 沿红线正北偏东平滑直行（偏角应落在 [-10°, +26°]，绝非旧逻辑 +85.7° 原地打转！）
    EXPECT_TRUE(plan->bearing_deg >= -10.0 && plan->bearing_deg <= 26.0);
    const auto st = petit::contour_2d_steer_step(petit::OceanSide::Left, plan->bearing_deg, 0.0);
    EXPECT_FALSE(st.need_pivot);

    // 在亮苔绿滩涂背景上绘制 1000142997 同款半透明暗底盘 + 居中浅白摇杆圆钮 (cx=248, cy=514)
    const int jcx = 248, jcy = 514;
    for (int dy = -104; dy <= 104; ++dy) {
        for (int dx = -104; dx <= 104; ++dx) {
            const double r = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            if (r <= 98.0) {
                // 半透明暗底盘混合 (0.80 * bg + 0.20 * dark)
                frame.set_bgr(jcx + dx, jcy + dy, 54, 134, 86);
            }
            if (r >= 24.0 && r <= 35.0) {
                // 中心闲置圆钮亮环
                frame.set_bgr(jcx + dx, jcy + dy, 182, 206, 188);
            }
        }
    }
    const auto det_center = petit::VirtualJoystick::detect_hud_joystick_center(frame.view(), mapper);
    EXPECT_TRUE(det_center.has_value());
    EXPECT_NEAR(static_cast<double>(det_center->x), static_cast<double>(jcx), 6.0);
    EXPECT_NEAR(static_cast<double>(det_center->y), static_cast<double>(jcy), 6.0);

    V8Clock clk;
    V8Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VirtualJoystick stick(guard, mapper, clk);
    EXPECT_TRUE(stick.calibrate_from_frame(frame.view()));
    EXPECT_TRUE(stick.walk_forward(1.0));
    EXPECT_TRUE(stick.reseat(-petit::VirtualJoystick::kPi * 0.5, 1.0, 0.04));
    EXPECT_TRUE(stick.is_moving());
    stick.release_all();
}

// 8. 拍照模式多特征结构指纹识别、(1240, 43) 自动退出、2 帧防抖、负样本零误报与跨 tick 限流熔断。
PETIT_TEST(PhotoModeDetectionAndAutoExit1228x38) {
    auto build_realistic_photo_frame = [](int w, int h) -> petit::Image {
        petit::Image img(w, h, 3);
        const double sx = static_cast<double>(w) / 1280.0;
        const double sy = static_cast<double>(h) / 720.0;
        const double s = std::min(sx, sy);
        // 内部取景画面（模拟亮天空 + 地板）
        img.fill_bgr(200, 175, 130);
        // 四周半透明暗色圆角取景框：顶部偏亮透天空 (V≈99)，底部偏暗 (V≈74)，差值 25 > 旧上限 22
        img.fill_rect_bgr({0, 0, w, static_cast<int>(std::lround(34.0 * sy))}, 99, 95, 88);
        img.fill_rect_bgr({0, h - static_cast<int>(std::lround(34.0 * sy)), w, static_cast<int>(std::lround(34.0 * sy))}, 74, 70, 66);
        img.fill_rect_bgr({0, 0, static_cast<int>(std::lround(34.0 * sx)), h}, 72, 68, 65);
        img.fill_rect_bgr({w - static_cast<int>(std::lround(84.0 * sx)), 0, static_cast<int>(std::lround(84.0 * sx)), static_cast<int>(std::lround(360.0 * sy))}, 96, 92, 86);
        img.fill_rect_bgr({w - static_cast<int>(std::lround(84.0 * sx)), static_cast<int>(std::lround(360.0 * sy)), static_cast<int>(std::lround(84.0 * sx)), h - static_cast<int>(std::lround(360.0 * sy))}, 71, 68, 64);

        // 右侧居中同心圆环快门 (1235, 359)：外暗底 + 奶油白环 r∈[22,42] + 内核深色相机剪影 r<19
        const int scx = w - static_cast<int>(std::lround(45.0 * s));
        const int scy = h / 2 - static_cast<int>(std::lround(1.0 * s));
        const int r_outer = static_cast<int>(std::lround(42.0 * s));
        const int r_inner = static_cast<int>(std::lround(19.0 * s));
        for (int dy = -r_outer; dy <= r_outer; ++dy) {
            for (int dx = -r_outer; dx <= r_outer; ++dx) {
                const int px = scx + dx;
                const int py = scy + dy;
                if (px < 0 || px >= w || py < 0 || py >= h) continue;
                const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
                if (d <= static_cast<double>(r_inner)) {
                    img.set_bgr(px, py, 54, 58, 62); // 深色相机剪影
                } else if (d <= static_cast<double>(r_outer)) {
                    img.set_bgr(px, py, 204, 224, 232); // 奶油白快门环
                }
            }
        }

        // 右上纯白「×」退出图标 (1240, 43)（位于暗底之上）
        const int xcx = w - static_cast<int>(std::lround(40.0 * s));
        const int xcy = static_cast<int>(std::lround(43.0 * s));
        const int arm = std::max(4, static_cast<int>(std::lround(11.0 * s)));
        const int thick = std::max(2, static_cast<int>(std::lround(3.5 * s)));
        for (int dy = -arm; dy <= arm; ++dy) {
            for (int dx = -arm; dx <= arm; ++dx) {
                if (std::abs(dx - dy) <= thick || std::abs(dx + dy) <= thick) {
                    const int px = xcx + dx;
                    const int py = xcy + dy;
                    if (px >= 0 && px < w && py >= 0 && py < h) {
                        img.set_bgr(px, py, 240, 244, 248);
                    }
                }
            }
        }
        return img;
    };

    // 8a. 720p 与 1080p 真机同构正样本（含上偏亮透天空、中心相机剪影、纯白 ×）必须稳定识别并点击 (1240, 43)
    {
        petit::CoordMapper mapper720(1280, 720);
        const petit::Image photo720 = build_realistic_photo_frame(1280, 720);
        EXPECT_TRUE(petit::is_photo_mode_open(photo720.view(), mapper720));

        petit::CoordMapper mapper1080(1920, 1080);
        const petit::Image photo1080 = build_realistic_photo_frame(1920, 1080);
        EXPECT_TRUE(petit::is_photo_mode_open(photo1080.view(), mapper1080));

        V8Clock clk;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper720, clk);
        petit::Image world(1280, 720, 3);
        world.fill_bgr(135, 150, 65);
        int cap_idx = 0;
        // cap 0: 2 帧确认帧仍为 photo720；cap 1+: 点击退出后恢复主世界 world
        V8Frames frames([&]() {
            return petit::Result<petit::Image>::success((cap_idx++ == 0) ? photo720.clone() : world.clone());
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper720;

        petit::PhotoModeDismissBudget budget{};
        EXPECT_TRUE(petit::dismiss_photo_mode_if_open(ctx, photo720.view(), &stick, &budget));
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_NEAR(static_cast<double>(tb.clicks.front().x), 1240.0, 4.0);
        EXPECT_NEAR(static_cast<double>(tb.clicks.front().y), 43.0, 4.0);
    }

    // 8b. 2 帧防抖：单帧闪现后第 2 帧恢复主世界，必须零点击拦截
    {
        petit::CoordMapper mapper(1280, 720);
        const petit::Image photo = build_realistic_photo_frame(1280, 720);
        petit::Image world(1280, 720, 3);
        world.fill_bgr(135, 150, 65);
        V8Clock clk;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);
        V8Frames frames([&]() { return petit::Result<petit::Image>::success(world.clone()); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        EXPECT_FALSE(petit::dismiss_photo_mode_if_open(ctx, photo.view(), &stick));
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 8c. 负样本零误报：旧实心白圆（无相机剪影）、鱼塘深绿草地 + 奶白圆斑、米白背包页、主世界角落 HUD 均须返回 false
    {
        petit::CoordMapper mapper(1280, 720);
        // 负样本 1：旧合成实心白圆（无四周边框与相机剪影）
        petit::Image legacy_solid(1280, 720, 3);
        legacy_solid.fill_bgr(135, 150, 65);
        legacy_solid.fill_rect_bgr({1196, 0, 84, 720}, 28, 30, 32);
        for (int dy = -26; dy <= 26; ++dy) {
            for (int dx = -26; dx <= 26; ++dx) {
                if (dx * dx + dy * dy <= 676) legacy_solid.set_bgr(1222 + dx, 360 + dy, 242, 244, 246);
            }
        }
        EXPECT_FALSE(petit::is_photo_mode_open(legacy_solid.view(), mapper));

        // 负样本 2：鱼塘深绿草地 BGR=(51, 78, 69) + 右侧奶白圆斑（线上误报元凶）
        petit::Image pond_grass(1280, 720, 3);
        pond_grass.fill_bgr(51, 78, 69);
        pond_grass.fill_rect_bgr({0, 0, 500, 720}, 215, 220, 225); // 左侧雪地
        for (int dy = -35; dy <= 35; ++dy) {
            for (int dx = -35; dx <= 35; ++dx) {
                if (dx * dx + dy * dy <= 1225) pond_grass.set_bgr(1222 + dx, 360 + dy, 232, 238, 240);
            }
        }
        EXPECT_FALSE(petit::is_photo_mode_open(pond_grass.view(), mapper));

        // 负样本 3：已打开的米白背包界面 + 右上深色 ×
        petit::Image bag_panel(1280, 720, 3);
        bag_panel.fill_bgr(51, 78, 69);
        bag_panel.fill_rect_bgr({780, 15, 480, 690}, 205, 226, 232);
        bag_panel.fill_rect_bgr({1203, 25, 22, 20}, 60, 55, 50);
        EXPECT_FALSE(petit::is_photo_mode_open(bag_panel.view(), mapper));
    }

    // 8d. 跨 tick 限流熔断：连续喂入 5 次持续拍照帧（每次间隔超过冷却），最多触发 3 次即熔断停手
    {
        petit::CoordMapper mapper(1280, 720);
        const petit::Image photo = build_realistic_photo_frame(1280, 720);
        V8Clock clk;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clk);
        V8Frames frames([&]() { return petit::Result<petit::Image>::success(photo.clone()); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::PhotoModeDismissBudget budget{};
        budget.max_attempts = 3;
        budget.cooldown_s = 2.0;
        int fired = 0;
        for (int i = 0; i < 5; ++i) {
            if (petit::dismiss_photo_mode_if_open(ctx, photo.view(), &stick, &budget)) {
                ++fired;
            }
            clk.sleep_s(3.0);
        }
        EXPECT_EQ(fired, 3);
        EXPECT_TRUE(budget.exhausted_logged);
    }
}

// 9. 服务器资源 1080p 多层覆盖解析、1920x1080 锚点归一化与 1.5x 高清模板原尺寸直通测试。
PETIT_TEST(ServerResource1080pMultiLayerOverlayAndTemplateParity) {
    namespace fs = std::filesystem;
    const fs::path base_res = fs::path(PETIT_REPO_RESOURCE_DIR);
    const fs::path pi_root = base_res.parent_path();
    const fs::path hd_res = pi_root / "resource_1080p";
    EXPECT_TRUE(fs::is_directory(hd_res));

    const auto resolver = petit::ResourceResolver::from_pi_resource_json(
        pi_root, R"({"name":"hd_1080p","path":["./resource","./resource_1080p"]})");
    EXPECT_EQ(resolver.overlay_resource_roots().size(), 1u);

    // 图像与锚点优先命中顶层 resource_1080p，模型自动回退底层 resource！
    const auto cast_img = resolver.resolve_image("fishing/rod_action_icon.png");
    EXPECT_TRUE(cast_img.has_value());
    EXPECT_NEAR(resolver.resolve_image_scale_factor("fishing/rod_action_icon.png"), 720.0 / 1080.0, 1e-6);
    const auto loaded_cast = petit::load_png_file(*cast_img);
    EXPECT_TRUE(loaded_cast.ok());
    EXPECT_TRUE(loaded_cast.value.width() > 40 && loaded_cast.value.height() > 40);

    const auto fish_onnx = resolver.resolve_model("detect/fishing/fish_det.onnx");
    EXPECT_TRUE(fish_onnx.has_value());
    EXPECT_TRUE(fs::is_regular_file(*fish_onnx));

    const auto anchors_p = resolver.resolve_profile("default_anchors.json");
    EXPECT_TRUE(anchors_p.has_value());
    EXPECT_EQ(anchors_p->parent_path().parent_path().filename().string(), std::string("resource_1080p"));

    petit::CoordMapper mapper1080(1920, 1080);
    std::ifstream ifs(*anchors_p);
    const std::string json_txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_TRUE(mapper1080.apply_profile_json(json_txt).ok());
    EXPECT_NEAR(mapper1080.scale(), 1.5, 1e-6);
    EXPECT_NEAR(mapper1080.scale() * resolver.resolve_image_scale_factor("fishing/rod_action_icon.png"), 1.0, 1e-6);
    EXPECT_EQ(mapper1080.point("joystick_center").x, 399);
    EXPECT_EQ(mapper1080.point("joystick_center").y, 785);
    EXPECT_EQ(mapper1080.point("cast_button").x, 1704);
    EXPECT_EQ(mapper1080.point("cast_button").y, 819);

    petit::BiteDetector bite_hd;
    EXPECT_TRUE(bite_hd.load_from_resolver(resolver).ok());
}

// 10. 区域负荷开关防假阳性开启（草地条纹不得使关闭态胶囊误判 On）+ 1080p 大周期绿网格检测 + BPP 黑边剔除剪影 IoU 配准。
PETIT_TEST(RegionLoadSwitchNoFalseOnAndBppBlackBorderSilhouetteIoU) {
    petit::Image map_off(1280, 720, 3);
    map_off.fill_bgr(72, 148, 82);
    // 叠加周期绿线模拟地面条纹：即便地面有绿线，只要右上胶囊处于灰暗左圆钮关闭态，必须返回 Off 以便点击开启！
    for (int x = 120; x < 1180; x += 240) map_off.fill_rect_bgr({x, 90, 2, 560}, 55, 232, 165);
    for (int y = 110; y < 650; y += 210) map_off.fill_rect_bgr({100, y, 1060, 2}, 55, 232, 165);

    // 顶栏深色背景 + 「区域负荷显示」浅白文字笔画 (944,26,134,42)
    map_off.fill_rect_bgr({920, 18, 255, 56}, 36, 40, 44);
    for (int y = 34; y < 58; y += 3) {
        for (int x = 954; x < 1068; x += 2) {
            map_off.set_bgr(x, y, 232, 236, 238);
        }
    }
    // 关闭态胶囊 (1082,26,74,42)：暗灰底轨 + 左侧白色圆钮
    map_off.fill_rect_bgr({1084, 28, 70, 38}, 58, 62, 66);
    map_off.fill_rect_bgr({1090, 33, 24, 28}, 235, 238, 240);

    petit::Point sw_pt{};
    EXPECT_EQ(petit::nav::detect_region_load_switch(map_off.view(), &sw_pt),
              petit::nav::RegionLoadSwitchState::Off);

    // 开启态胶囊：暖黄绿高亮底轨 + 右侧白色圆钮
    petit::Image map_on = map_off.clone();
    map_on.fill_rect_bgr({1084, 28, 70, 38}, 52, 212, 156);
    map_on.fill_rect_bgr({1124, 33, 24, 28}, 242, 245, 246);
    EXPECT_EQ(petit::nav::detect_region_load_switch(map_on.view(), nullptr),
              petit::nav::RegionLoadSwitchState::On);

    // 1080p 最大缩放绿网格 (Tx=360px, Ty=314px > 旧上限 280px) 必须稳定检出
    petit::Image map_1080(1920, 1080, 3);
    map_1080.fill_bgr(72, 148, 82);
    for (int x = 220; x < 1760; x += 360) map_1080.fill_rect_bgr({x, 120, 2, 840}, 55, 232, 165);
    for (int y = 160; y < 960; y += 314) map_1080.fill_rect_bgr({180, y, 1580, 2}, 55, 232, 165);
    EXPECT_TRUE(petit::nav::has_green_chunk_grid_lines(map_1080.view()));

    // BPP 208x144 配准：四周带未扫到的纯黑边 (0,0,0) + 内部海水与不对称半岛陆地，严禁把黑边当陆地撑爆包围盒
    petit::nav::bpp::TerrainModel model{};
    model.cols = 208;
    model.rows = 144;
    model.terrain.assign(208u * 144u, 0);
    model.elevation.assign(208u * 144u, 0);
    model.cliff_mask.assign(208u * 144u, 0);
    model.walkable.assign(208u * 144u, 0);
    for (int r = 24; r < 114; ++r) {
        for (int c = 30; c < 150; ++c) {
            if (r < 54 && c > 115) continue; // 东北角内凹海湾提供非对称剪影锚点
            model.terrain[static_cast<std::size_t>(r) * 208u + static_cast<std::size_t>(c)] = 3;
            model.walkable[static_cast<std::size_t>(r) * 208u + static_cast<std::size_t>(c)] = 1;
        }
    }
    // 构造 scale=4.0, origin=(60, 40) 的全景图，并在四周留 50px 纯黑外框
    petit::Image pano(1000, 700, 3, 0); // 默认全黑 (0,0,0)
    pano.fill_rect_bgr({50, 35, 880, 610}, 150, 82, 28); // 有效扫描区深海蓝
    for (int r = 24; r < 114; ++r) {
        for (int c = 30; c < 150; ++c) {
            if (r < 54 && c > 115) continue;
            pano.fill_rect_bgr({60 + c * 4, 40 + r * 4, 4, 4}, 65, 162, 74);
        }
    }
    const auto mapped = petit::nav::bpp::estimate_pano_grid_mapping(pano.view(), model);
    EXPECT_TRUE(mapped.ok());
    EXPECT_NEAR(mapped.value.scale_x, 4.0, 0.15);
    EXPECT_NEAR(mapped.value.scale_y, 4.0, 0.15);
    EXPECT_NEAR(mapped.value.origin_px_x, 60.0, 6.0);
    EXPECT_NEAR(mapped.value.origin_px_y, 40.0, 6.0);
}

// 11. 13x9 (208x144) 全岛非均匀俯仰分段绿网格正方形拉正 + DryLand/SeaCatchingArea/DeepOcean 三类地物晶格锁定逐格 1:1 对齐（零 24 格南移）。
PETIT_TEST(PiecewiseChunkMeshRectifyAnd3ClassFullCache1To1Alignment) {
    // 复现 Uid_102863335 2_10000031 梨子星：DryLand row=[16..115], SeaCatchingArea (ShallowWater) row=[27..139] 向南多出 24 格！
    petit::nav::bpp::TerrainModel model{};
    model.cols = 208;
    model.rows = 144;
    model.terrain.assign(208u * 144u, static_cast<int>(petit::nav::bpp::TerrainClass::DeepOcean));
    model.elevation.assign(208u * 144u, 0);
    model.cliff_mask.assign(208u * 144u, 0);
    model.walkable.assign(208u * 144u, 0);

    for (int r = 27; r <= 139; ++r) {
        for (int c = 9; c <= 194; ++c) {
            if (r < 48 && c > 168) continue; // 东北角不对称海湾
            model.terrain[static_cast<std::size_t>(r) * 208u + static_cast<std::size_t>(c)] =
                static_cast<int>(petit::nav::bpp::TerrainClass::ShallowWater);
        }
    }
    for (int r = 16; r <= 115; ++r) {
        for (int c = 15; c <= 191; ++c) {
            if (r < 44 && c > 162) continue;
            model.terrain[static_cast<std::size_t>(r) * 208u + static_cast<std::size_t>(c)] =
                static_cast<int>(petit::nav::bpp::TerrainClass::Grass);
            model.walkable[static_cast<std::size_t>(r) * 208u + static_cast<std::size_t>(c)] = 1;
        }
    }

    // 构造含非均匀俯仰压缩（北端 chunk 高 58px、南端 chunk 高 68px，水平 chunk 宽恒为 64px = 16*4px）且带外海余量的原始拼接图
    constexpr int kCellPx = 4;
    constexpr int kChunkX = 16 * kCellPx; // 64 px
    const int margin_x = 28;
    const int margin_y = 24;
    std::vector<double> true_x_lines(14, 0.0);
    for (int i = 0; i <= 13; ++i) true_x_lines[static_cast<std::size_t>(i)] = margin_x + i * kChunkX;
    std::vector<double> true_y_lines(10, 0.0);
    true_y_lines[0] = margin_y;
    for (int j = 0; j < 9; ++j) {
        // 北窄南宽（58..66 px），模拟 M 图透视残留非均匀行距
        const double step_y = 58.0 + static_cast<double>(j) * 1.0;
        true_y_lines[static_cast<std::size_t>(j + 1)] = true_y_lines[static_cast<std::size_t>(j)] + step_y;
    }

    const int raw_w = static_cast<int>(std::lround(true_x_lines.back())) + 24;
    const int raw_h = static_cast<int>(std::lround(true_y_lines.back())) + 20;
    petit::Image raw_pano(raw_w, raw_h, 3);
    raw_pano.fill_bgr(148, 86, 24); // DeepOcean (H≈105)

    for (int y = 0; y < raw_h; ++y) {
        // 反查当前像素对应的真实世界格 row_f
        double row_f = -1.0;
        if (y >= true_y_lines.front() && y < true_y_lines.back()) {
            for (int j = 0; j < 9; ++j) {
                if (y >= true_y_lines[static_cast<std::size_t>(j)] &&
                    y < true_y_lines[static_cast<std::size_t>(j + 1)]) {
                    const double f = (static_cast<double>(y) - true_y_lines[static_cast<std::size_t>(j)]) /
                                     (true_y_lines[static_cast<std::size_t>(j + 1)] - true_y_lines[static_cast<std::size_t>(j)]);
                    row_f = j * 16.0 + f * 16.0;
                    break;
                }
            }
        }
        const int r = static_cast<int>(std::floor(row_f));
        if (r < 0 || r >= 144) continue;
        for (int x = 0; x < raw_w; ++x) {
            const double col_f = (static_cast<double>(x) - margin_x) / static_cast<double>(kCellPx);
            const int c = static_cast<int>(std::floor(col_f));
            if (c < 0 || c >= 208) continue;
            const int cls = model.at(c, r);
            if (cls == static_cast<int>(petit::nav::bpp::TerrainClass::Grass)) {
                raw_pano.set_bgr(x, y, 64, 156, 82); // 干草坪 (R>B, H≈55)
            } else if (cls == static_cast<int>(petit::nav::bpp::TerrainClass::ShallowWater)) {
                raw_pano.set_bgr(x, y, 140, 188, 22); // SeaCatchingArea 翠绿浅滩水 (B>>R, H≈81)
            }
        }
    }

    // 绘制「区域负荷显示」16x16 绿色区块网格线（覆盖陆地与浅海/海面）
    for (double xl : true_x_lines) {
        const int ix = static_cast<int>(std::lround(xl));
        raw_pano.fill_rect_bgr({ix, 8, 2, raw_h - 16}, 55, 232, 165);
    }
    for (double yl : true_y_lines) {
        const int iy = static_cast<int>(std::lround(yl));
        raw_pano.fill_rect_bgr({8, iy, raw_w - 16, 2}, 55, 232, 165);
    }

    const auto rect = petit::nav::rectify_pano_by_chunk_grid(raw_pano.view(), 32.0);
    EXPECT_TRUE(rect.grid_detected);
    EXPECT_NEAR(rect.tile_size_px, static_cast<double>(kCellPx), 0.12);
    EXPECT_TRUE(rect.chunks_x >= 12);
    EXPECT_TRUE(rect.chunks_y >= 8);

    petit::nav::bpp::ChunkLatticeHint hint{};
    hint.valid = rect.grid_detected;
    hint.tile_size_px = rect.tile_size_px;
    hint.phase_x_px = rect.phase_x_px;
    hint.phase_y_px = rect.phase_y_px;

    const auto mapped = petit::nav::bpp::estimate_pano_grid_mapping(rect.rectified_bgr.view(), model, hint);
    EXPECT_TRUE(mapped.ok());
    EXPECT_TRUE(mapped.value.chunk_locked);
    EXPECT_NEAR(mapped.value.anisotropy, 0.0, 1e-6);
    EXPECT_NEAR(mapped.value.tile_size_px, rect.tile_size_px, 1e-6);
    // 干陆地与包含南端 24 格赶海浅滩的外轮廓 IoU 必须双双 >= 0.94，逐格对齐误差 < 0.6 格！
    EXPECT_TRUE(mapped.value.iou_non_deep >= 0.94);
    EXPECT_TRUE(mapped.value.iou_dry_land >= 0.94);
    EXPECT_NEAR(mapped.value.origin_px_x, rect.phase_x_px, rect.tile_size_px * 0.6);
    EXPECT_NEAR(mapped.value.origin_px_y, rect.phase_y_px, rect.tile_size_px * 0.6);
}

// 12. 3D 主世界左侧被 phone_apps (x=95) 截断的「查看备忘录 -> 备忘录」绝不误触发手机菜单开关死循环，且真实关手机等待滑出动画不二次反点。
PETIT_TEST(MainWorldCroppedMemoAndSlideOutNeverTriggerPhoneMenuLoop) {
    petit::CoordMapper mapper(1280, 720, petit::Insets{});

    // 12a. 复现 maafw.log 16:32:52.175 实机帧：海面在左侧 + 左侧高亮反光/FPS 悬浮条 +
    // OCR 读出 [{"box":[95,168,111,31],"text":"录暂无追踪"}, {"box":[95,211,71,32],"text":"备忘录"}]。
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        V8Frames frames([&]() {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(60, 145, 78);
            // 故意让左侧面板区域带高亮沙滩反光，强制穿过像素预门控直达 is_phone_menu_open
            img.fill_rect_bgr({126, 135, 455, 440}, 228, 232, 236);
            return petit::Result<petit::Image>::success(std::move(img));
        });
        int memo_case = 0;
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("phone_apps")) {
                if (memo_case == 0) {
                    return {{"录暂无追踪", {95, 168, 111, 31}, 0.9997},
                            {"备忘录", {95, 211, 71, 32}, 0.9999}};
                }
                // 即使玩家正在追踪含 App 名的任务（无「暂无追踪」），左边界截断「备忘录」仍否决手机菜单
                return {{"完成1次星订单", {95, 168, 132, 31}, 0.998},
                        {"备忘录", {95, 211, 71, 32}, 0.999}};
            }
            if (roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {920, 36, 72, 24}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        memo_case = 0;
        const auto r0 = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_FALSE(r0.was_blocked);
        EXPECT_TRUE(r0.recovered);
        EXPECT_TRUE(tb.clicks.empty());

        memo_case = 1;
        const auto r1 = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_FALSE(r1.was_blocked);
        EXPECT_TRUE(r1.recovered);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 12b. 手机菜单真实打开且点击 (83,71) 后需 0.65s 滑出动画才完全消失 -> 仅点击 1 次，绝不在 +0.42s 二次点击重开！
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        bool phone_open = true;
        double close_finish_at = -1.0;
        auto is_currently_open = [&]() {
            if (!tb.clicks.empty() && tb.clicks.back() == (petit::Point{83, 71})) {
                if (close_finish_at < 0.0) {
                    close_finish_at = clock.now_s() + 0.65; // 模拟 650ms 滑出过渡动画
                }
                if (clock.now_s() >= close_finish_at) {
                    phone_open = false;
                }
            }
            return phone_open;
        };

        V8Frames frames([&]() {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(60, 145, 78);
            if (is_currently_open()) {
                img.fill_rect_bgr({126, 135, 455, 440}, 235, 240, 245);
            }
            return petit::Result<petit::Image>::success(std::move(img));
        });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("phone_apps") && is_currently_open()) {
                return {{"星海唤舟", {271, 235, 68, 20}, 0.99},
                        {"活动中心", {377, 234, 70, 20}, 0.99},
                        {"络米足迹", {484, 235, 69, 20}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_FALSE(phone_open);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{83, 71}));
    }
}

// 13. 宽干沙滩 + 近岸斑驳青绿浅滩（深海已退至画外 has_ocean_edt=false，复现 s122 卡沙滩）：
//     - 站在干沙滩 (!on_tidal_flat) 时，必须把旁侧浅滩并入 ocean.mask_small 产生向海侧切入浅滩的导航力；
//     - 一旦角色踏入浅滩 (on_tidal_flat=true)，浅滩保持可通行不阻塞前方路线。
PETIT_TEST(DryBeachMergesOffscreenDeepOceanShoalToGuideIntoTidalFlat) {
    petit::CoordMapper mapper(1280, 720);

    // 13a. 角色站在中右侧暖灰干沙滩 BGR=(138, 154, 168)，左侧 (x=0..320, y=0..400) 为触边湿润青绿浅滩 BGR=(122, 146, 86)，视野内 0 深海像素
    {
        petit::Image dry_beach(1280, 720, 3);
        dry_beach.fill_bgr(138, 154, 168); // 干沙滩
        dry_beach.fill_rect_bgr({0, 0, 320, 400}, 122, 146, 86); // 左侧近岸湿翠绿浅滩 (S≈105, B-R=36, G-R=60)

        const petit::CoastalSceneSegment sc = petit::segment_coastal_scene(dry_beach.view(), nullptr, &mapper);
        EXPECT_NEAR(sc.raw_deep_ocean_ratio, 0.0, 1e-6);
        EXPECT_FALSE(sc.on_tidal_flat);
        EXPECT_TRUE(sc.tidal_ratio >= 0.08);
        // 即使深海在画外 (has_ocean_edt=false)，站在干沙滩上也必须借浅滩生成左海导航掩膜引导角色走入浅滩！
        EXPECT_TRUE(sc.ocean.ocean_ratio >= 0.08);
        EXPECT_TRUE(sc.used_tidal_fallback);
        EXPECT_EQ(petit::detect_ocean_side(sc.ocean.mask_small.view()), petit::OceanSide::Left);
        const auto plan = petit::plan_coastal_contour_2d(
            sc.ocean.mask_small.view(), petit::OceanSide::Left, sc.pier_mask_small.view(), 52.0);
        EXPECT_TRUE(plan.has_value());
        // 目标等高线必须向左侧浅滩拉近（bearing < 0 向左偏海切入浅滩）
        EXPECT_TRUE(plan->bearing_deg < 0.0);
    }

    // 13b. 角色已走入浅滩 (on_tidal_flat=true) 且外侧有深海：浅滩本身绝不并入障碍海面
    {
        petit::Image on_shoal(1280, 720, 3);
        on_shoal.fill_bgr(122, 146, 86); // 全屏涉水浅滩
        on_shoal.fill_rect_bgr({0, 0, 420, 440}, 156, 144, 19); // 外侧深海（避开左下摇杆 HUD 屏蔽区）

        const petit::CoastalSceneSegment sc2 = petit::segment_coastal_scene(on_shoal.view(), nullptr, &mapper);
        EXPECT_TRUE(sc2.on_tidal_flat);
        EXPECT_TRUE(sc2.raw_deep_ocean_ratio >= 0.08);
        // 脚下正前方浅滩 (640, 360) -> 320x180 (160, 90) 必须保持 0（非障碍水）
        EXPECT_EQ(sc2.ocean.mask_small.row(90)[160], std::uint8_t{0});
    }
}

// 14. PR #303 + PR #54 纯视觉 M 图角色定位与朝向解算（无 OCR 依赖：名牌白字黑边 + 角色立体小方块 + 三通道橙箭头朝向 + 离屏边缘白三角）。
PETIT_TEST(Pr303PureCvMapPlayerLocatorInViewHeadingAndOffscreenArrow) {
    auto draw_rotated_iso_arrow = [](petit::Image& img, double cx, double cy, double compass_deg) {
        const double rad = (compass_deg - 90.0) * (3.14159265358979323846 / 180.0);
        const double ux = std::cos(rad);
        const double uy = std::sin(rad);
        const double vx = -uy;
        const double vy = ux;
        for (int dy = -12; dy <= 12; ++dy) {
            for (int dx = -12; dx <= 12; ++dx) {
                const double t = dx * ux + dy * uy; // [-6..+10], tip at +10
                const double s = dx * vx + dy * vy;
                if (t >= -5.5 && t <= 10.0) {
                    const double half_w = 0.36 * (10.5 - t);
                    if (std::abs(s) <= half_w) {
                        const int px = static_cast<int>(std::lround(cx + dx));
                        const int py = static_cast<int>(std::lround(cy + dy));
                        if (px >= 0 && py >= 0 && px < img.width() && py < img.height()) {
                            img.set_bgr(px, py, 32, 134, 246);
                        }
                    }
                }
            }
        }
    };

    for (const double target_yaw : {0.0, 90.0, -135.0}) {
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(76, 128, 54);
        const petit::Rect plate{608, 300, 64, 18};
        stamp_floating_name_badge(frame, plate);
        // 棕褐色角色小方块位于名牌正下方 (640, 344)
        frame.fill_rect_bgr({632, 335, 16, 18}, 68, 128, 184);
        const double rad = (target_yaw - 90.0) * (3.14159265358979323846 / 180.0);
        draw_rotated_iso_arrow(frame, 640.0 + 21.0 * std::cos(rad), 344.0 + 21.0 * std::sin(rad), target_yaw);

        const auto loc = petit::nav::locate_map_player(frame.view());
        EXPECT_EQ(loc.state, petit::nav::MapPlayerLocateState::InView);
        EXPECT_TRUE(loc.primary.has_value());
        EXPECT_NEAR(loc.primary->player_pos.x, 640.0, 5.0);
        EXPECT_NEAR(loc.primary->player_pos.y, 344.0, 7.0);
        EXPECT_TRUE(loc.primary->orange_arrow.has_value());
        EXPECT_TRUE(std::abs(petit::nav::angle_diff_deg(
                        loc.primary->orange_arrow->compass_heading_deg, target_yaw)) <= 16.0);
    }

    // 纯视觉离屏边缘白三角 + 名牌（无 OCR 回调）
    petit::Image off_frame(1280, 720, 3);
    off_frame.fill_bgr(96, 62, 22);
    const petit::Rect edge_plate{1096, 340, 56, 18};
    stamp_floating_name_badge(off_frame, edge_plate);
    off_frame.fill_rect_bgr({1156, 341, 14, 16}, 26, 36, 28);
    for (int dx = 0; dx < 7; ++dx) {
        for (int dy = -(6 - dx); dy <= (6 - dx); ++dy) {
            off_frame.set_bgr(1159 + dx, 349 + dy, 246, 248, 250);
        }
    }
    const auto off_loc = petit::nav::locate_map_player(off_frame.view());
    EXPECT_EQ(off_loc.state, petit::nav::MapPlayerLocateState::OffScreen);
    EXPECT_TRUE(off_loc.primary.has_value());
    EXPECT_TRUE(off_loc.primary->white_arrow.has_value());
    EXPECT_TRUE(off_loc.primary->white_arrow->direction_vec.x > 0.7);
    const auto plan = petit::nav::plan_pan_direction(off_loc);
    EXPECT_EQ(plan.direction, std::string("east"));
}

// 15. 中央纯白广场无纹理扫图行 1D 绿色区块网格相位锁定：彻底消除半个区块 (+132px) 横向滑移与双绿线伪影。
PETIT_TEST(WhitePlazaGreenGridPhaseLockEliminatesHalfChunkRowSlip) {
    // 构造 640x360 世界画布：上下行有丰富地物纹理，中间带 (y=110..250) 中央大面积纯白广场无局部纹理，
    // 仅靠周期 T=128px 的 16x16 绿色区块网格线约束真实水平步长 dx=180px。
    petit::Image world(640, 360, 3);
    world.fill_bgr(72, 148, 86);
    // 中央无纹理纯白广场
    world.fill_rect_bgr({110, 90, 420, 180}, 216, 218, 220);
    // 东西两侧海岸特征块
    world.fill_rect_bgr({30, 40, 65, 280}, 152, 202, 222);
    world.fill_rect_bgr({545, 40, 65, 280}, 148, 198, 218);
    world.fill_rect_bgr({220, 24, 95, 46}, 122, 168, 196);
    world.fill_rect_bgr({260, 292, 110, 44}, 118, 162, 192);
    // 绘制周期 T=128px 绿色区块网格线
    for (int x = 64; x < 640; x += 128) {
        world.fill_rect_bgr({x, 0, 2, 360}, 52, 234, 162);
    }
    for (int y = 48; y < 360; y += 128) {
        world.fill_rect_bgr({0, y, 640, 2}, 52, 234, 162);
    }

    // 切出 3 列 x 2 行瓦片（每张 280x220，真实列步长恒为 180px，行步长 140px）
    std::vector<petit::nav::StitchTileInput> tiles;
    const int xs[3] = {0, 180, 360};
    const int ys[2] = {0, 140};
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 3; ++c) {
            tiles.push_back({world.crop({xs[c], ys[r], 280, 220}), c, r, std::nullopt});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = false;
    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    // 拼接总宽必须严丝合缝还原 640px（误差 <= 2px），绝不出现白广场滑移半个区块导致宽度缩水/膨胀！
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.width()), 640.0, 2.5);
    EXPECT_NEAR(static_cast<double>(res.value.stitch.panorama_bgr.height()), 360.0, 2.5);
}

// 16. PR #54 align_and_rectify_pano_to_cache 逐区块晶格锁定 + 0 格残差核验 + apply_exact_cache_nav_fusion 1:1 逐格融合。
PETIT_TEST(AlignAndRectifyPanoToCacheZeroCellResidualAndExactNavFusion) {
    using namespace petit::nav;
    bpp::CacheFusion fusion{};
    fusion.grid = bpp::WorldGrid{}; // 208x144 (13x9 chunks)
    const int gw = fusion.grid.width;
    const int gh = fusion.grid.height;
    for (std::size_t i = 0; i < bpp::kLayerCount; ++i) {
        fusion.layers.masks[i] = bpp::LayerMask::filled(gw, gh, false);
        fusion.layers.present[i] = true;
    }
    fusion.nav.width = gw;
    fusion.nav.height = gh;
    const std::size_t total = static_cast<std::size_t>(gw * gh);
    fusion.nav.heights.assign(total, std::numeric_limits<float>::quiet_NaN());
    fusion.nav.coverage.assign(total, 0.0f);
    fusion.nav.flags.assign(total, 0);

    // 构造非对称岛屿轮廓：干陆地 c∈[32..172], r∈[24..116] + 东北凸出半岛 + 内陆池塘 + 内陆 3D 房屋碰撞孔洞 + 东侧赶海浅滩
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const bool main_land = (c >= 32 && c < 168 && r >= 24 && r < 114);
            const bool ne_peninsula = (c >= 168 && c < 184 && r >= 28 && r < 64);
            const bool is_land = main_land || ne_peninsula;
            const bool is_beach = is_land && (c < 40 || c >= 164 || r < 30 || r >= 108);
            const bool is_pond = (c >= 84 && c < 98 && r >= 56 && r < 68);
            const bool is_house_hole = (c >= 116 && c < 126 && r >= 70 && r < 80);
            const bool is_shoal = (!is_land && c >= 168 && c < 188 && r >= 68 && r < 104);
            const auto idx = static_cast<std::size_t>(r * gw + c);
            if (is_land) {
                if (is_beach) {
                    fusion.layers.masks[static_cast<std::size_t>(bpp::Layer::Beach)].set(c, r, true);
                } else {
                    fusion.layers.masks[static_cast<std::size_t>(bpp::Layer::OpenArea)].set(c, r, true);
                }
                if (is_pond) {
                    fusion.layers.masks[static_cast<std::size_t>(bpp::Layer::Fishing)].set(c, r, true);
                } else if (!is_house_hole) {
                    fusion.nav.heights[idx] = 0.6f;
                    fusion.nav.coverage[idx] = 1.0f;
                }
            } else if (is_shoal) {
                fusion.layers.masks[static_cast<std::size_t>(bpp::Layer::SeaCatchingArea)].set(c, r, true);
                fusion.nav.heights[idx] = -0.30f;
                fusion.nav.coverage[idx] = 0.85f;
            }
        }
    }
    auto model_res = bpp::fuse_to_terrain_model(fusion.nav, fusion.layers, 16);
    EXPECT_TRUE(model_res.ok());
    fusion.model = std::move(model_res.value);

    // 渲染一张带 1 个外海偏置区块（左多 1 块、上多 1 块，共 15x11 块）且具有俯仰各向异性（cx_px=144, cy_px=128）的未拉正 M 图
    const int pad_left_chunks = 1;
    const int pad_top_chunks = 1;
    const int raw_cx = 15;
    const int raw_cy = 11;
    const int chunk_w_px = 144; // 9 px/cell
    const int chunk_h_px = 128; // 8 px/cell
    petit::Image unrect(raw_cx * chunk_w_px, raw_cy * chunk_h_px, 3);
    unrect.fill_bgr(96, 58, 18); // 外海深蓝

    for (int r = 0; r < gh; ++r) {
        const int py0 = ((r + pad_top_chunks * 16) * chunk_h_px) / 16;
        const int py1 = ((r + 1 + pad_top_chunks * 16) * chunk_h_px) / 16;
        for (int c = 0; c < gw; ++c) {
            const int px0 = ((c + pad_left_chunks * 16) * chunk_w_px) / 16;
            const int px1 = ((c + 1 + pad_left_chunks * 16) * chunk_w_px) / 16;
            const petit::Rect cell_rc{px0, py0, std::max(1, px1 - px0), std::max(1, py1 - py0)};
            if (fusion.layers.get(bpp::Layer::Fishing).at(c, r)) {
                unrect.fill_rect_bgr(cell_rc, 148, 126, 62);
            } else if (fusion.layers.get(bpp::Layer::Beach).at(c, r)) {
                unrect.fill_rect_bgr(cell_rc, 146, 204, 224);
            } else if (fusion.layers.get(bpp::Layer::OpenArea).at(c, r)) {
                unrect.fill_rect_bgr(cell_rc, 68, 152, 92);
            } else if (fusion.layers.get(bpp::Layer::SeaCatchingArea).at(c, r)) {
                unrect.fill_rect_bgr(cell_rc, 172, 164, 74); // 翡翠青绿浅水（不得混淆干陆地配准！）
            }
        }
    }
    // 叠加 16x16 荧光绿区块网格线
    for (int kx = 0; kx <= raw_cx; ++kx) {
        const int x = std::clamp(kx * chunk_w_px, 0, unrect.width() - 2);
        unrect.fill_rect_bgr({x, 0, 2, unrect.height()}, 45, 238, 158);
    }
    for (int ky = 0; ky <= raw_cy; ++ky) {
        const int y = std::clamp(ky * chunk_h_px, 0, unrect.height() - 2);
        unrect.fill_rect_bgr({0, y, unrect.width(), 2}, 45, 238, 158);
    }

    const auto aligned = bpp::align_and_rectify_pano_to_cache(unrect.view(), fusion, {}, /*target_cell_px=*/16);
    EXPECT_TRUE(aligned.ok());
    EXPECT_TRUE(aligned.value.aligned);
    EXPECT_EQ(aligned.value.chunks_x, 13);
    EXPECT_EQ(aligned.value.chunks_y, 9);
    EXPECT_EQ(aligned.value.residual_col_cells, 0);
    EXPECT_EQ(aligned.value.residual_row_cells, 0);
    EXPECT_TRUE(aligned.value.iou_island >= 0.94);
    EXPECT_EQ(aligned.value.rectified_bgr.width(), 208 * 16);
    EXPECT_EQ(aligned.value.rectified_bgr.height(), 144 * 16);

    // 验证 1:1 逐格融合：内陆 3D 房屋孔洞->Building，池塘->WaterDeep，可涉水浅滩->Walkable，且过滤可走草地上的 2D 伪建筑！
    GridData visual{};
    visual.width = gw;
    visual.height = gh;
    visual.tile_size_px = 16.0;
    visual.cells.assign(total, static_cast<std::uint8_t>(GridCellKind::Walkable));
    // 在完全可通行的草地 (60..66, 45..51) 注入一块 2D 误检伪建筑（NVDB coverage=1.0 -> 必须被过滤回 Walkable！）
    for (int r = 45; r < 51; ++r) {
        for (int c = 60; c < 66; ++c) {
            visual.set(c, r, GridCellKind::Building);
        }
    }
    visual.set(55, 55, GridCellKind::Trunk);

    GridData fused_grid = bpp::terrain_model_to_grid_data(fusion.model);
    bpp::apply_exact_cache_nav_fusion(fused_grid, fusion, &visual);
    EXPECT_EQ(fused_grid.get(120, 75), GridCellKind::Building);  // 内陆 NVDB 房屋孔洞封禁为 Building
    EXPECT_EQ(fused_grid.get(90, 60), GridCellKind::WaterDeep);  // Fishing 池塘封禁为 WaterDeep
    EXPECT_EQ(fused_grid.get(176, 80), GridCellKind::Walkable);  // SeaCatchingArea 浅滩放行为 Walkable
    EXPECT_EQ(fused_grid.get(62, 48), GridCellKind::Walkable);   // 无 NVDB 孔洞支撑的 2D 伪建筑被剔除
    EXPECT_EQ(fused_grid.get(55, 55), GridCellKind::Trunk);      // 真实视觉树干保留
}

// 17. SDK shared_prefs 登录 UID 解析、未烘焙矩形模板缓存剔除与 save_debug_tiles 配置解析。
PETIT_TEST(ActiveAccountUidXmlParsingUnbakedTemplateFilterAndSaveDebugTilesConfig) {
    const std::string xml =
        "<?xml version='1.0' encoding='utf-8' standalone='yes' ?>\n"
        "<map>\n"
        "    <string name=\"other_key\">999</string>\n"
        "    <string name=\"uid_for_jpush\">102863335</string>\n"
        "</map>\n";
    EXPECT_EQ(petit::nav::bpp::parse_uid_from_sdk_prefs_xml(xml), std::string("102863335"));

    // 模拟 2_10000032 未烘焙模板（Beach 铺满 190x138=26220 格，但 Navmesh 仅覆盖 3400 格 < 22%）
    petit::nav::bpp::CacheFusion unbaked{};
    unbaked.grid = petit::nav::bpp::WorldGrid{};
    for (std::size_t i = 0; i < petit::nav::bpp::kLayerCount; ++i) {
        unbaked.layers.masks[i] = petit::nav::bpp::LayerMask::filled(208, 144, false);
        unbaked.layers.present[i] = true;
    }
    unbaked.nav.width = 208;
    unbaked.nav.height = 144;
    unbaked.nav.heights.assign(208u * 144u, std::numeric_limits<float>::quiet_NaN());
    unbaked.nav.coverage.assign(208u * 144u, 0.0f);
    for (int r = 3; r < 141; ++r) {
        for (int c = 9; c < 199; ++c) {
            unbaked.layers.masks[static_cast<std::size_t>(petit::nav::bpp::Layer::Beach)].set(c, r, true);
        }
    }
    for (int r = 50; r < 100; ++r) {
        for (int c = 70; c < 138; ++c) {
            const auto idx = static_cast<std::size_t>(r * 208 + c);
            unbaked.nav.heights[idx] = 0.2f;
            unbaked.nav.coverage[idx] = 1.0f;
        }
    }
    EXPECT_TRUE(petit::nav::bpp::is_unbaked_template_fusion(unbaked));

    const auto init_cfg = petit::nav::IslandMapInitConfig::from_json(
        R"({"sweep_mode":"flat_grid","save_debug_tiles":true})");
    EXPECT_TRUE(init_cfg.save_debug_tiles);
    const auto upd_cfg = petit::nav::IslandMapUpdateConfig::from_json(
        R"({"save_debug_tiles":true})");
    EXPECT_TRUE(upd_cfg.save_debug_tiles);
}

// 18. 手机端非对称右侧 3.5x 半透明黑底渐变遮罩 + 径向暗角：22x12 控制网格中性明暗场反演 + 4 层拉普拉斯多频段无痕沙滩/浅滩融合。
PETIT_TEST(AsymmetricScrimVignetteMeshShadingAndMultibandSeamlessBeachStitch) {
    // 构造 930x470 连续自然纹理海岛画布：上半区黄沙滩，下半区翡翠浅滩，模拟真机 ~53% 水平/垂直重叠率。
    petit::Image world(930, 470, 3);
    for (int y = 0; y < 470; ++y) {
        std::uint8_t* row = world.row(y);
        const bool is_shoal = (y >= 310);
        const double base_b = is_shoal ? 172.0 : 148.0;
        const double base_g = is_shoal ? 168.0 : 204.0;
        const double base_r = is_shoal ? 78.0 : 224.0;
        for (int x = 0; x < 930; ++x) {
            const double ripple = 2.4 * std::sin(0.061 * x + 0.043 * y) +
                                  1.8 * std::cos(0.027 * x - 0.053 * y + 0.00018 * x * y);
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(base_b + ripple), 0L, 255L));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(base_g + ripple), 0L, 255L));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(base_r + ripple), 0L, 255L));
        }
    }
    for (int k = 0; k < 36; ++k) {
        const int rx = 24 + (k * 79 + k * k * 13) % 850;
        const int ry = (k % 4 == 0)   ? (20 + (k * 31) % 125)
                     : (k % 4 == 1)   ? (225 + (k * 23) % 52)
                     : (k % 4 == 2)   ? (318 + (k * 29) % 34)
                                      : (405 + (k * 19) % 36);
        world.fill_rect_bgr({rx, ry, 28 + (k % 3) * 8, 20 + (k % 2) * 8},
                            static_cast<std::uint8_t>(58 + (k * 11) % 55),
                            static_cast<std::uint8_t>(128 + (k * 7) % 48),
                            static_cast<std::uint8_t>(72 + (k * 13) % 58));
    }
    for (int x = 80; x < 930; x += 160) {
        world.fill_rect_bgr({x, 0, 2, 470}, 50, 232, 160);
    }
    for (int y = 64; y < 470; y += 160) {
        world.fill_rect_bgr({0, y, 930, 2}, 50, 232, 160);
    }

    // 切为 3 列 x 2 行瓦片（tw=480, th=320, dx=225, dy=150 -> ~53% 真机重叠率），施加径向暗角 + 右侧 x>=0.60 3.45x 黑底渐变遮罩！
    const int tw = 480, th = 320;
    const int xs[3] = {0, 225, 450};
    const int ys[2] = {0, 150};
    std::vector<petit::nav::StitchTileInput> tiles;
    for (int r = 0; r < 2; ++r) {
        for (int c = 0; c < 3; ++c) {
            petit::Image sub = world.crop({xs[c], ys[r], tw, th});
            for (int y = 0; y < th; ++y) {
                const double ny = (static_cast<double>(y) / (th - 1) - 0.5) * 2.0;
                std::uint8_t* row = sub.row(y);
                for (int x = 0; x < tw; ++x) {
                    const double xr = static_cast<double>(x) / (tw - 1);
                    const double nx = (xr - 0.42) * 1.6;
                    double atten = std::clamp(1.0 - 0.14 * (nx * nx + ny * ny), 0.55, 1.0);
                    if (xr > 0.60) {
                        const double t = std::clamp((xr - 0.60) / 0.40, 0.0, 1.0);
                        const double scrim = 1.0 - 0.71 * (t * t * (3.0 - 2.0 * t));
                        atten *= scrim;
                    }
                    for (int ch = 0; ch < 3; ++ch) {
                        row[x * 3 + ch] = static_cast<std::uint8_t>(
                            std::clamp(static_cast<int>(std::lround(row[x * 3 + ch] * atten)), 0, 255));
                    }
                }
            }
            tiles.push_back({std::move(sub), c, r, std::nullopt});
        }
    }

    petit::nav::FlatGridStitchConfig cfg{};
    cfg.apply_safe_crop = false;
    cfg.rectify_chunk_grid = false;
    cfg.repair_black_holes = true;
    const auto res = petit::nav::stitch_flat_grid_rows(tiles, cfg);
    EXPECT_TRUE(res.ok());
    const petit::Image& pano = res.value.stitch.panorama_bgr;
    EXPECT_NEAR(static_cast<double>(pano.width()), 930.0, 3.0);
    EXPECT_NEAR(static_cast<double>(pano.height()), 470.0, 3.0);

    // 检验沙滩带 (y=195) 与浅滩带 (y=380) 对比无暗角真值 world：跨水平/垂直重叠接缝无阶跃伪影，且右侧 3.45x 深遮罩区亮度完整反演恢复！
    auto check_row_seamless = [&](int y_check, double expected_sum) {
        double max_err_step = 0.0;
        double mean_abs_err = 0.0;
        int cnt = 0;
        double min_sum = 1e9;
        const std::uint8_t* row = pano.row(y_check);
        const std::uint8_t* wrow = world.row(y_check);
        const int max_x = std::min(pano.width(), world.width()) - 20;
        for (int x = 40; x + 4 < max_x; ++x) {
            const int d0 = ((x - 80) % 160 + 160) % 160;
            const int d1 = ((x + 4 - 80) % 160 + 160) % 160;
            if (d0 <= 6 || d0 >= 154 || d1 <= 6 || d1 >= 154) continue;
            const double s0 = row[x * 3 + 0] + row[x * 3 + 1] + row[x * 3 + 2];
            const double s1 = row[(x + 4) * 3 + 0] + row[(x + 4) * 3 + 1] + row[(x + 4) * 3 + 2];
            const double w0 = wrow[x * 3 + 0] + wrow[x * 3 + 1] + wrow[x * 3 + 2];
            const double w1 = wrow[(x + 4) * 3 + 0] + wrow[(x + 4) * 3 + 1] + wrow[(x + 4) * 3 + 2];
            const double e0 = (s0 - w0) / 3.0;
            const double e1 = (s1 - w1) / 3.0;
            max_err_step = std::max(max_err_step, std::abs(e1 - e0));
            mean_abs_err += std::abs(e0);
            min_sum = std::min(min_sum, s0);
            ++cnt;
        }
        mean_abs_err /= std::max(1, cnt);
        EXPECT_NEAR(max_err_step, 0.0, 8.0);
        EXPECT_NEAR(mean_abs_err, 0.0, 8.5);
        EXPECT_TRUE(min_sum >= expected_sum * 0.88);
    };
    check_row_seamless(195, 148.0 + 204.0 + 224.0);
    check_row_seamless(380, 172.0 + 168.0 + 78.0);
}

// Known tile coordinates, independent of the map stitcher. Render a sloped
// camera with unequal horizontal/vertical scale and a displaced player.
PETIT_TEST(MaxZoomGridProjectionOffCenterAndAmbiguity) {
    using namespace petit;
    using namespace petit::nav;
    IslandMeta m{};
    m.grid_w = 96;
    m.grid_h = 72;
    m.tile_size_px = 8;
    m.flat_max_zoom = true;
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
    Image frame(640, 360, 3);
    frame.fill_bgr(75, 125, 90);
    const Rect rc = FlatGridCropSpec{}.resolve_crop(frame.view());
    m.grid_projection = {rc.w, rc.h, 260.0, 0.00036, 144.0, 112.0};
    const double cx = rc.x + 260, cy = rc.y + (rc.h - 1) * 0.5;
    PlayerArrowHit hit{};
    hit.foot_px = {cx + 90, cy - 35};
    hit.centroid_px = hit.apex_px = hit.foot_px;
    const auto render = [&] {
        for (int y = rc.y; y < rc.bottom(); ++y) {
            for (int x = rc.x; x < rc.right(); ++x) {
                const double d = 1 + (y - cy) * 0.00036;
                const int u = static_cast<int>(8 * (48 + (x - cx) / 9.0 / d));
                const int v = static_cast<int>(8 * (36 + (y - cy) / 7.0 / d));
                auto p = pano.row(v) + u * 3;
                frame.set_bgr(x, y, p[0], p[1], p[2]);
            }
        }
    };
    render();
    const auto pos = project_map_hit_to_pano_px(frame.view(), hit, pano.view(), m);
    EXPECT_TRUE(pos.has_value());
    EXPECT_NEAR(pos->foot_px.x / 8, 48 + 10.0 / (1 - 35 * 0.00036), 0.3);
    EXPECT_NEAR(pos->foot_px.y / 8, 36 - 5.0 / (1 - 35 * 0.00036), 0.3);

    // Same 16:9 view at 1080p must land on the same grid cell. A previous
    // off-screen prediction may not force a match at a different location.
    const auto hd = resize(frame.view(), 1920, 1080, InterpMode::Bilinear);
    PlayerArrowHit hd_hit = hit;
    hd_hit.foot_px = {3 * hit.foot_px.x, 3 * hit.foot_px.y};
    hd_hit.centroid_px = hd_hit.apex_px = hd_hit.foot_px;
    const auto hd_pos =
        project_map_hit_to_pano_px(hd.view(), hd_hit, pano.view(), m, Vec2d{15, 15});
    EXPECT_TRUE(hd_pos.has_value());
    EXPECT_NEAR(hd_pos->foot_px.x, pos->foot_px.x, 2.5);
    EXPECT_NEAR(hd_pos->foot_px.y, pos->foot_px.y, 2.5);

    auto bad_hit = hit;
    bad_hit.foot_px.x = -8;
    EXPECT_FALSE(project_map_hit_to_pano_px(frame.view(), bad_hit, pano.view(), m).has_value());

    for (int y = 0; y < pano.height(); ++y) {
        for (int x = 0; x < pano.width(); ++x) {
            const int dx = x % 128, dy = y % 128;
            pano.set_bgr(x, y, 50 + dx, 70 + dy, dx < dy ? 170 : 55);
        }
    }
    render();
    EXPECT_FALSE(project_map_hit_to_pano_px(frame.view(), hit, pano.view(), m).has_value());
    frame.fill_bgr(145, 85, 38);
    EXPECT_FALSE(project_map_hit_to_pano_px(frame.view(), hit, pano.view(), m).has_value());
    EXPECT_FALSE(project_map_hit_to_pano_px(frame.view(), hit, ImageView{}, m).has_value());
}

// NAV-07：多人/异名严拒防锁他人、离屏本人非首项置首并传索引、单人 OCR 漏识与 global_orange_fallback 兼容且禁写持久化标定。
PETIT_TEST(Nav07IdentityMismatchRejectSingleOcrFallbackAndOffscreenIndex) {
    // (a) 显式异名冲突拒识：仅存在 "FriendAlpha"，请求 "SelfPlayer" 时三路定位均须拒识。
    {
        petit::Image frame(1600, 720, 3, 0);
        frame.fill_rect_bgr({160, 0, 1280, 720}, 78, 125, 48);
        const petit::Rect other_box{820, 230, 88, 18};
        stamp_floating_name_badge(frame, other_box);
        stamp_orange_arrow_triangle(frame, 864, 260, /*North=*/0);
        frame.fill_rect_bgr({856, 274, 16, 18}, 68, 128, 186);

        auto name_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::string {
            return "FriendAlpha";
        };
        auto full_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"FriendAlpha", other_box, 0.96}};
        };

        const auto ad = petit::nav::locate_player_adaptive(
            frame.view(), name_ocr, full_ocr, "SelfPlayer", "Home", 18.0);
        EXPECT_FALSE(ad.found);

        const auto mp = petit::nav::locate_map_player(
            frame.view(), "SelfPlayer", name_ocr, true, std::nullopt, "Home");
        EXPECT_FALSE(mp.primary.has_value());

        const auto det = petit::nav::detect_map_player_arrow(
            frame.view(), name_ocr, "SelfPlayer", 18.0);
        EXPECT_FALSE(det.has_value());
    }

    // (b) 多候选同屏无匹配拒识：2 个无名橙箭头请求 "SelfPlayer" 时全部拒识，绝不盲选。
    {
        petit::Image frame(1280, 720, 3, 0);
        frame.fill_bgr(78, 125, 48);
        stamp_orange_arrow_triangle(frame, 420, 300, /*North=*/0);
        stamp_orange_arrow_triangle(frame, 820, 320, /*East=*/1);
        auto empty_ocr = [](const petit::ImageView&, const petit::Rect&) -> std::string { return {}; };
        auto empty_full = [](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; };

        EXPECT_FALSE(petit::nav::locate_player_adaptive(
                         frame.view(), empty_ocr, empty_full, "SelfPlayer", "Home", 18.0)
                         .found);
        EXPECT_FALSE(petit::nav::locate_map_player(
                         frame.view(), "SelfPlayer", empty_ocr, true, std::nullopt, "Home")
                         .primary.has_value());
        EXPECT_FALSE(petit::nav::detect_map_player_arrow(
                         frame.view(), empty_ocr, "SelfPlayer", 18.0)
                         .has_value());
    }

    // (c) 【防雷回归】单人岛偶发 OCR 漏识 + global_orange_fallback 兼容：
    //     已设 self_player_name 但画面仅 1 个无名橙箭头且 OCR 空，须兼容返回并标 identity_confirmed=false。
    {
        petit::Image frame(1280, 720, 3, 0);
        frame.fill_bgr(78, 125, 48);
        stamp_orange_arrow_triangle(frame, 640, 320, /*North=*/0);
        auto empty_ocr = [](const petit::ImageView&, const petit::Rect&) -> std::string { return {}; };
        auto empty_full = [](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; };

        const auto ad = petit::nav::locate_player_adaptive(
            frame.view(), empty_ocr, empty_full, "SelfPlayer", "Home", 18.0);
        EXPECT_TRUE(ad.found);
        EXPECT_FALSE(ad.player.identity_confirmed);

        const auto mp = petit::nav::locate_map_player(
            frame.view(), "SelfPlayer", empty_ocr, true, std::nullopt, "Home");
        EXPECT_TRUE(mp.primary.has_value());
        EXPECT_EQ(mp.primary->source, std::string("global_orange_fallback"));
        EXPECT_FALSE(mp.primary->identity_confirmed);

        const auto det = petit::nav::detect_map_player_arrow(
            frame.view(), empty_ocr, "SelfPlayer", 18.0);
        EXPECT_TRUE(det.has_value());
        EXPECT_FALSE(det->identity_confirmed);
    }

    // (d) 离屏多玩家：东边他人 "FriendAlpha" 置信更高，西边本人 "SelfPlayer" 次位 ->
    //     必须将本人置首并设 identity_match_index=0，绝不顺他人方向滑屏；若仅他人离屏须拒滑。
    {
        petit::Image frame(1600, 720, 3, 0);
        frame.fill_rect_bgr({160, 0, 1280, 720}, 78, 125, 48);

        // 东边他人 "FriendAlpha ▶"
        const petit::Rect east_box{1246, 296, 58, 18};
        stamp_floating_name_badge(frame, east_box);
        frame.fill_rect_bgr({1307, 297, 12, 16}, 28, 38, 30);
        for (int dx = 0; dx < 6; ++dx) {
            for (int dy = -(5 - dx); dy <= (5 - dx); ++dy) {
                frame.set_bgr(1310 + dx, 305 + dy, 245, 248, 250);
            }
        }
        // 西边本人 "◀ SelfPlayer"
        const petit::Rect west_box{236, 296, 58, 18};
        stamp_floating_name_badge(frame, west_box);
        frame.fill_rect_bgr({221, 297, 12, 16}, 28, 38, 30);
        for (int dx = 0; dx < 6; ++dx) {
            for (int dy = -(5 - dx); dy <= (5 - dx); ++dy) {
                frame.set_bgr(230 - dx, 305 + dy, 245, 248, 250);
            }
        }

        auto both_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"FriendAlpha", east_box, 0.99}, {"SelfPlayer", west_box, 0.85}};
        };
        const auto res = petit::nav::locate_player_adaptive(
            frame.view(), {}, both_ocr, "SelfPlayer", "Home", 18.0);
        EXPECT_FALSE(res.found);
        EXPECT_TRUE(res.offscreen);
        EXPECT_TRUE(res.identity_match_index.has_value());
        EXPECT_EQ(*res.identity_match_index, std::size_t{0});
        EXPECT_FALSE(res.offscreen_hits.empty());
        EXPECT_EQ(res.offscreen_hits.front().matched_name, std::string("SelfPlayer"));
        EXPECT_TRUE(res.offscreen_hits.front().dir_xy.x < -0.5);

        // 仅存在他人离屏时，不得返回 offscreen=true 导致顺他人滑屏。
        auto only_other_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"FriendAlpha", east_box, 0.99}};
        };
        const auto res_other = petit::nav::locate_player_adaptive(
            frame.view(), {}, only_other_ocr, "SelfPlayer", "Home", 18.0);
        EXPECT_FALSE(res_other.found);
        EXPECT_FALSE(res_other.offscreen);
    }

    // (e) NavSession：已设 self_player_name 但单人 OCR 漏识（identity_confirmed=false）时，
    //     允许当轮定位引导，但严禁写入 calibration.json 污染持久化速度标定！
    {
        namespace fs = std::filesystem;
        const fs::path tmp_root = fs::temp_directory_path() / "petit_nav07_calib_guard";
        std::error_code ec;
        fs::remove_all(tmp_root, ec);
        const std::string island_id = "isle_nav07";
        const fs::path idir = petit::nav::island_dir_path(tmp_root, island_id).value;
        fs::create_directories(idir);

        petit::nav::GridData grid{};
        grid.width = 40;
        grid.height = 22;
        grid.tile_size_px = 32.0;
        grid.cells.assign(static_cast<std::size_t>(grid.width * grid.height),
                          static_cast<std::uint8_t>(petit::nav::GridCellKind::Walkable));
        petit::nav::IslandMeta meta{};
        meta.island_id = island_id;
        meta.display_name = "Home";
        meta.grid_w = grid.width;
        meta.grid_h = grid.height;
        meta.tile_size_px = 32.0;
        meta.pano_w = 1280;
        meta.pano_h = 720;
        petit::nav::CalibrationData calib{};
        calib.v_walk = 2.0;
        calib.arrow_foot_offset_px = 0.0;
        calib.speed_calibrated = false;
        calib.self_player_name = "SelfPlayer";

        EXPECT_TRUE(petit::nav::save_island_meta(idir / "pano_meta.json", meta).ok());
        EXPECT_TRUE(petit::nav::save_grid_bin(idir / "grid.bin", grid, true).ok());
        EXPECT_TRUE(petit::nav::save_calibration(idir / "calibration.json", calib).ok());
        EXPECT_TRUE(petit::nav::save_map_objects(idir / "objects.json", {}).ok());
        petit::nav::UserMapOverrides ov{};
        ov.island_id = island_id;
        EXPECT_TRUE(petit::nav::save_user_overrides(idir / "user_overrides.json", ov).ok());

        petit::Image nav07_pano(1280, 720, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = nav07_pano.row(y);
            for (int x = 0; x < 1280; ++x) {
                const double wave = 126.0 + 34.0 * std::sin(x * 0.043 + y * 0.029) +
                                    26.0 * std::cos(x * 0.089 - y * 0.067);
                const int r = static_cast<int>(std::clamp(wave - 14.0, 30.0, 198.0));
                const int g = static_cast<int>(std::clamp(wave + 16.0, 48.0, 224.0));
                const int b = static_cast<int>(std::clamp(wave - 6.0, 35.0, 208.0));
                row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::max(g, r + 12));
                row[x * 3 + 2] = static_cast<std::uint8_t>(r);
            }
        }
        // 叠印真实移动端大地图底部深灰栏（触发 is_map_overlay_frame），保持无 OCR 语义测单人箭头重定位。
        nav07_pano.fill_rect_bgr({0, 650, 1280, 70}, 59, 64, 65);
        EXPECT_TRUE(petit::nav::save_png_file(idir / "pano_rect.png", nav07_pano.view()).ok());

        auto make_arrow = [&](int cx, int cy) {
            petit::Image img = nav07_pano.clone();
            stamp_orange_arrow_triangle(img, cx, cy, /*East=*/1);
            return img;
        };

        class Nav07Touch final : public petit::ITouchBackend {
        public:
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        };
        class Nav07Frames final : public petit::IFrameSource {
        public:
            petit::Image cur;
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::success(cur.clone());
            }
        };

        V8Clock clk;
        Nav07Touch tb;
        petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        Nav07Frames frames;
        frames.cur = make_arrow(320, 320);

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        // 故意不提供 OCR（模拟单人偶发 OCR 漏识）

        petit::nav::NavSession session;
        petit::nav::NavSessionOptions opt{};
        opt.pi_root = tmp_root;
        opt.island_id = island_id;
        opt.allow_initial_map_open = true;
        EXPECT_TRUE(session.try_attach(ctx, "woodcutting", opt));

        // 模拟直走 2s 后在 (544, 320)（移动 7 格，远高于测速门槛），重定位应成功引导但不写 calibration.json。
        petit::nav::MotionCommand cmd{2.0, true, false, 0.0, 1.0, 0.0};
        (void)session.record_motion({}, {}, cmd);
        frames.cur = make_arrow(544, 320);
        EXPECT_TRUE(session.maybe_reprobe(ctx, false, false, /*force=*/true));
        EXPECT_FALSE(session.calibration().speed_calibrated);
        EXPECT_NEAR(session.calibration().v_walk, 2.0, 1e-6);

        fs::remove_all(tmp_root, ec);
    }
}

// 02-18：一级脱卡缺确认/无位移/重定位失败绝不假报成功；二级脱卡输入失败不跌入离线好友且须实证返航。
PETIT_TEST(Astra0218UnstuckTier1AndTier2RequireVerifiedOutcome) {
    enum class UiPage { WorldA, WorldB, PhoneMenu, Settings, ConfirmDlg, Friends, CodeInput, VisitConfirm, HomeReturn, HomeConfirm };

    class UnstuckTouch final : public petit::ITouchBackend {
    public:
        UiPage* page = nullptr;
        bool has_confirm = true;
        bool has_home = true;
        bool moved_after_confirm = true;
        int offline_clicks = 0;
        bool direct_top_return = false;
        int top_home_clicks = 0;
        int home_menu_opens = 0;

        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (!page) return true;
            if (*page == UiPage::WorldA && std::abs(x - 62) <= 20 && std::abs(y - 34) <= 20) {
                *page = UiPage::PhoneMenu;
                return true;
            }
            if (*page == UiPage::PhoneMenu) {
                if (std::abs(x - 200) <= 30 && std::abs(y - 653) <= 30) {
                    *page = UiPage::Settings;
                    return true;
                }
                if (std::abs(x - 300) <= 30 && std::abs(y - 300) <= 30) {
                    *page = UiPage::Friends;
                    return true;
                }
                if (std::abs(x - 600) <= 30 && std::abs(y - 300) <= 30) {
                    *page = UiPage::HomeConfirm;
                    return true;
                }
                if (std::abs(x - 83) <= 20 && std::abs(y - 71) <= 20) {
                    *page = UiPage::WorldA;
                    return true;
                }
            }
            if (*page == UiPage::Settings) {
                if (std::abs(x - 500) <= 30 && std::abs(y - 300) <= 30) {
                    if (has_confirm) *page = UiPage::ConfirmDlg;
                    return true;
                }
                if (std::abs(x - 1212) <= 20 && std::abs(y - 54) <= 20) {
                    *page = UiPage::WorldA;
                    return true;
                }
            }
            if (*page == UiPage::ConfirmDlg) {
                if (std::abs(x - 600) <= 30 && std::abs(y - 380) <= 30) {
                    *page = moved_after_confirm ? UiPage::WorldB : UiPage::WorldA;
                    return true;
                }
            }
            if (*page == UiPage::Friends) {
                if (std::abs(x - 400) <= 30 && std::abs(y - 250) <= 30) {
                    *page = UiPage::CodeInput;
                    return true;
                }
                if (std::abs(x - 400) <= 30 && std::abs(y - 400) <= 30) {
                    ++offline_clicks;
                    return true;
                }
            }
            if (*page == UiPage::CodeInput) {
                if (std::abs(x - 700) <= 30 && std::abs(y - 250) <= 30) {
                    *page = has_home ? UiPage::HomeReturn : UiPage::WorldA;
                    return true;
                }
            }
            if (*page == UiPage::HomeReturn && std::abs(x - 728) <= 20 && std::abs(y - 48) <= 20) {
                ++top_home_clicks;
                if (direct_top_return) *page = UiPage::WorldB;
                return true;
            }
            if (*page == UiPage::HomeReturn && std::abs(x - 62) <= 20 && std::abs(y - 34) <= 20) {
                ++home_menu_opens;
                *page = UiPage::PhoneMenu;
                return true;
            }
            if (*page == UiPage::HomeConfirm) {
                if (std::abs(x - 640) <= 30 && std::abs(y - 360) <= 30) {
                    *page = UiPage::WorldB;
                    return true;
                }
            }
            return true;
        }
    };

    class UnstuckOcr final : public petit::IOcrProvider {
    public:
        UiPage* page = nullptr;
        bool offer_home = false;
        bool show_top_home = false;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (!page) return {};
            auto in_roi = [&](int x, int y) {
                return x >= roi.x && x < roi.right() && y >= roi.y && y < roi.bottom();
            };
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int x, int y) {
                if (in_roi(x, y)) out.push_back({txt, {x - 20, y - 10, 40, 20}, 0.96});
            };
            switch (*page) {
                case UiPage::PhoneMenu:
                    add("友呼", 300, 300);
                    add("奇物商城", 200, 300);
                    add("设置", 200, 653);
                    if (offer_home) add("回家", 600, 300);
                    break;
                case UiPage::Settings:
                    add("设置", 100, 40);
                    add("脱离卡死", 500, 300);
                    break;
                case UiPage::ConfirmDlg:
                    add("确定", 600, 380);
                    break;
                case UiPage::Friends:
                    add("好友", 100, 40);
                    add("星空码", 400, 250);
                    add("好友A 2小时前", 400, 400);
                    break;
                case UiPage::CodeInput:
                    add("前往", 700, 250);
                    break;
                case UiPage::HomeConfirm:
                    add("确认", 640, 360);
                    break;
                case UiPage::HomeReturn:
                    if (show_top_home) add("回家", 728, 48);
                    break;
                case UiPage::WorldB:
                    add("活动中心", 880, 48);
                    break;
                default:
                    break;
            }
            return out;
        }
    };

    class UnstuckFrames final : public petit::IFrameSource {
    public:
        UiPage* page = nullptr;
        petit::Image world_a;
        petit::Image world_b;
        const int* lose_frames_after_top_click = nullptr;
        petit::Result<petit::Image> capture() override {
            if (lose_frames_after_top_click && *lose_frames_after_top_click > 0) {
                return petit::Result<petit::Image>::failure("return-home frame lost");
            }
            if (page && *page == UiPage::WorldB) return petit::Result<petit::Image>::success(world_b.clone());
            return petit::Result<petit::Image>::success(world_a.clone());
        }
    };

    class UnstuckTextInput final : public petit::IInputTextProvider {
    public:
        bool allow = true;
        int calls = 0;
        bool input_text(std::string_view) override {
            ++calls;
            return allow;
        }
    };

    petit::Image img_a(1280, 720, 3, 0);
    img_a.fill_bgr(40, 90, 50);
    petit::Image img_b(1280, 720, 3, 0);
    img_b.fill_bgr(200, 175, 110); // MAD 远高于 12.0

    // (a) 手机设置菜单「脱离卡死」已彻底移除：未启用拜访脱卡时不触发任何脱卡点击，绝不打开设置页。
    {
        UiPage page = UiPage::WorldA;
        V8Clock clk;
        UnstuckTouch tb;
        tb.page = &page;
        petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        UnstuckFrames frames;
        frames.page = &page;
        frames.world_a = img_a.clone();
        frames.world_b = img_b.clone();
        UnstuckOcr ocr;
        ocr.page = &page;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = false;
        petit::nav::UnstuckState st{};
        const auto r = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_FALSE(r.attempted);
        EXPECT_FALSE(r.recovered);
        EXPECT_EQ(r.tier_used, 0);
        EXPECT_TRUE(page == UiPage::WorldA);
    }

    // (c) 二级脱卡：显式配置 visit_star_code 但 text_input 缺失或失败 -> 绝不转点离线好友！
    {
        UiPage page = UiPage::WorldA;
        V8Clock clk;
        UnstuckTouch tb;
        tb.page = &page;
        petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        UnstuckFrames frames;
        frames.page = &page;
        frames.world_a = img_a.clone();
        frames.world_b = img_b.clone();
        UnstuckOcr ocr;
        ocr.page = &page;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.text_input = nullptr;

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = true;
        cfg.visit_star_code = "STAR999";
        cfg.cooldown_s = 0.0;
        petit::nav::UnstuckState st{};
        const auto r_no_input = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_FALSE(r_no_input.recovered);
        EXPECT_EQ(tb.offline_clicks, 0);

        UnstuckTextInput tin;
        tin.allow = false;
        ctx.text_input = &tin;
        page = UiPage::WorldA;
        const auto r_fail_input = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_FALSE(r_fail_input.recovered);
        EXPECT_EQ(tin.calls, 1);
        EXPECT_EQ(tb.offline_clicks, 0);
    }

    // (d) 二级脱卡：已出发拜访但找不到「回家」入口 -> 拒绝假报成功；有「回家」+ 确认返回原岛 -> 成功！
    {
        UiPage page = UiPage::WorldA;
        V8Clock clk;
        UnstuckTouch tb;
        tb.page = &page;
        tb.has_home = true;
        petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        UnstuckFrames frames;
        frames.page = &page;
        frames.world_a = img_a.clone();
        frames.world_b = img_b.clone();
        UnstuckOcr ocr;
        ocr.page = &page;
        ocr.offer_home = false; // 故意缺失「回家」按钮
        UnstuckTextInput tin;
        tin.allow = true;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.text_input = &tin;

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = true;
        cfg.visit_star_code = "STAR999";
        cfg.cooldown_s = 0.0;
        petit::nav::UnstuckState st{};
        const auto r_stranded = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_FALSE(r_stranded.recovered);

        // 放行「回家」与二次确认 -> 返航到 WorldB，实证脱卡成功！
        page = UiPage::WorldA;
        ocr.offer_home = true;
        const auto r_home_ok = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_TRUE(r_home_ok.recovered);
        EXPECT_EQ(r_home_ok.tier_used, 2);
    }
    // 顶栏点击回执不等于返航。无响应须转菜单；无弹窗直返须有画面证据；失帧不重用旧坐标。
    auto check_top_home = [&](bool direct_return, bool lose_frames) {
        UiPage page = UiPage::WorldA;
        V8Clock clk;
        UnstuckTouch tb;
        tb.page = &page;
        tb.direct_top_return = direct_return;
        petit::TouchGuard tg(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        UnstuckFrames frames;
        frames.page = &page;
        frames.world_a = img_a.clone();
        frames.world_b = img_b.clone();
        if (lose_frames) frames.lose_frames_after_top_click = &tb.top_home_clicks;
        UnstuckOcr ocr;
        ocr.page = &page;
        ocr.offer_home = true;
        ocr.show_top_home = true;
        UnstuckTextInput tin;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.text_input = &tin;

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = true;
        cfg.visit_star_code = "STAR999";
        cfg.cooldown_s = 0.0;
        petit::nav::UnstuckState st{};
        const auto result = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
        EXPECT_TRUE(result.attempted);
        EXPECT_EQ(tb.top_home_clicks, (direct_return || lose_frames) ? 1 : 3);
        EXPECT_EQ(tb.home_menu_opens, (direct_return || lose_frames) ? 0 : 1);
        EXPECT_EQ(result.recovered, !lose_frames);
        EXPECT_TRUE(page == (lose_frames ? UiPage::HomeReturn : UiPage::WorldB));
    };
    check_top_home(/*direct_return=*/false, /*lose_frames=*/false);
    check_top_home(/*direct_return=*/true, /*lose_frames=*/false);
    check_top_home(/*direct_return=*/false, /*lose_frames=*/true);

}

PETIT_TEST(DialogueChoiceRoiIsolationPillsActionExclusionAndNoHudShortcut) {
    // 1. CoordMapper ROI 隔离与自定义覆盖。
    {
        petit::CoordMapper m720(1280, 720);
        const petit::Rect choice = m720.roi("dialogue_choice");
        const petit::Rect hud = m720.roi("top_right_hud");
        EXPECT_EQ(choice, (petit::Rect{670, 128, 430, 382}));
        EXPECT_EQ(hud, (petit::Rect{830, 0, 450, 120}));
        EXPECT_TRUE(choice.y >= hud.bottom()); // 不切入右上 HUD
        EXPECT_TRUE(hud.x <= 845);             // 完整覆盖星海唤舟 [858,70]

        // 显式用户自定义 ROI 仍允许正常覆盖。
        const auto custom = m720.apply_profile_json(R"({
            "rois": {"dialogue_choice": {"anchor":"center_right","x":-580,"y":-200,"w":400,"h":320}}
        })");
        EXPECT_TRUE(custom.ok());
        EXPECT_EQ(m720.roi("dialogue_choice"), (petit::Rect{700, 160, 400, 320}));
    }

    auto draw_charcoal_rect = [](petit::Image& img, const petit::Rect& r) {
        img.fill_rect_bgr(r, 42, 46, 53);
        const int tw = std::max(8, r.w / 2);
        const int th = std::max(6, r.h / 3);
        img.fill_rect_bgr({r.x + (r.w - tw) / 2, r.y + (r.h - th) / 2, tw, th}, 238, 240, 244);
    };

    // 2. find_choice_pills 排除右下角动作圆钮与非横向/狭小暗斑（兼测 16:9 与 20:9）。
    {
        for (const auto& geom : std::array<std::pair<int, int>, 2>{{{1280, 720}, {2400, 1080}}}) {
            petit::CoordMapper mapper(geom.first, geom.second);
            const double s = mapper.scale();
            petit::Image img(geom.first, geom.second, 3);
            img.fill_bgr(70, 130, 82);

            // 右下角动作钮位置涂炭黑+白中心，均应被热区排除。
            for (const char* slot : {"cast_button", "sprint_button", "tool_wheel", "eat_button"}) {
                const petit::Point c = mapper.point(slot);
                const int hw = static_cast<int>(std::lround(46.0 * s));
                const int hh = static_cast<int>(std::lround(46.0 * s));
                draw_charcoal_rect(img, {c.x - hw, c.y - hh, hw * 2, hh * 2});
            }
            // ROI 内近方形圆钮 (w/h = 1.0 < 1.8) 与狭小暗斑 -> 均被几何约束拒绝。
            const petit::Rect choice = mapper.roi("dialogue_choice");
            const int sq = static_cast<int>(std::lround(60.0 * s));
            draw_charcoal_rect(img, {choice.x + static_cast<int>(std::lround(40.0 * s)),
                                     choice.y + static_cast<int>(std::lround(80.0 * s)), sq, sq});
            draw_charcoal_rect(img, {choice.x + static_cast<int>(std::lround(140.0 * s)),
                                     choice.y + static_cast<int>(std::lround(80.0 * s)),
                                     static_cast<int>(std::lround(56.0 * s)),
                                     static_cast<int>(std::lround(24.0 * s))});
            EXPECT_TRUE(petit::DialogueDetector::find_choice_pills(img.view(), mapper).empty());

            // 绘制合法横向对话胶囊 (w/h ≈ 4.8 >= 1.8) -> 精确检出 1 条。
            const petit::Rect valid_pill{
                choice.x + static_cast<int>(std::lround(40.0 * s)),
                choice.y + static_cast<int>(std::lround(190.0 * s)),
                static_cast<int>(std::lround(210.0 * s)),
                static_cast<int>(std::lround(44.0 * s)),
            };
            draw_charcoal_rect(img, valid_pill);
            const auto found = petit::DialogueDetector::find_choice_pills(img.view(), mapper);
            EXPECT_EQ(found.size(), std::size_t{1});
        }
    }

    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;
    auto make_world = []() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(70, 130, 82);
        return img;
    };
    const petit::Rect pill_top{700, 310, 210, 44};
    const petit::Rect pill_bot{700, 380, 210, 44};

    // 3a. 无奶油气泡 + 主世界右上 HUD 命中「星球建设」：绝不允许「星海唤舟」等危险词短路绕过主世界护栏！
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::Image img = make_world();
        draw_charcoal_rect(img, pill_top);
        V8Frames frames([&]() { return petit::Result<petit::Image>::success(img.clone()); });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) {
                return {{"星球建设", {1105, 70, 80, 22}, 0.99}, {"星海唤舟", {858, 70, 80, 22}, 0.99}};
            }
            return {{"星海唤舟", pill_top, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.actions_taken, 0);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3b. 无奶油气泡 + 路过 NPC 大世界交互胶囊（「对话」+ 友邻名）：直接放行不进恢复、0 点击。
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::Image img = make_world();
        draw_charcoal_rect(img, pill_top);
        draw_charcoal_rect(img, pill_bot);
        V8Frames frames([&]() { return petit::Result<petit::Image>::success(img.clone()); });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 360 && roi.bottom() > 310) return {{"对话", pill_top, 0.98}};
            if (roi.y < 430 && roi.bottom() > 380) return {{"小柴犬", pill_bot, 0.98}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3c. 纯 [pills ] 无奶油气泡且仅有噪点/吐司/危险词（无显式退出词）：绝不盲点底部块（0 点击）。
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::Image img = make_world();
        draw_charcoal_rect(img, pill_top);
        draw_charcoal_rect(img, pill_bot);
        V8Frames frames([&]() { return petit::Result<petit::Image>::success(img.clone()); });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 360 && roi.bottom() > 310) {
                return {{"P", pill_top, 0.95}, {"去打开界面", pill_top, 0.97}};
            }
            if (roi.y < 430 && roi.bottom() > 380) {
                return {{"品", pill_bot, 0.95}, {"种星月卡", pill_bot, 0.98}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_FALSE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3d. 纯 [pills ] 真实「呼叫救援 / 取消」：只 OCR 胶囊包围盒（不扫整框 dialogue_choice），精准点击「取消」。
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::Image rescue_img = make_world();
        draw_charcoal_rect(rescue_img, pill_top);
        draw_charcoal_rect(rescue_img, pill_bot);
        bool saw_full_choice_roi = false;
        V8Frames frames([&]() {
            return petit::Result<petit::Image>::success(tb.clicks.empty() ? rescue_img.clone() : make_world());
        });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("dialogue_choice")) {
                saw_full_choice_roi = true;
                return {};
            }
            if (tb.clicks.empty()) {
                if (roi.y < 360 && roi.bottom() > 310) return {{"呼叫救援", pill_top, 0.99}};
                if (roi.y < 430 && roi.bottom() > 380) return {{"取消", pill_bot, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_FALSE(saw_full_choice_roi);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], pill_bot.center());
    }

    // 3e. 奶油气泡下若选项区仅出现危险词/吐司/大世界交互/单字噪点：全部拦截，回退安全推进点 (640,620)。
    {
        V8Clock clock;
        V8Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::Image cream_img = make_world();
        cream_img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
        cream_img.fill_rect_bgr({420, 575, 160, 14}, 60, 75, 95);
        V8Frames frames([&]() {
            return petit::Result<petit::Image>::success(tb.clicks.empty() ? cream_img.clone() : make_world());
        });
        V8Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!tb.clicks.empty()) return {};
            const petit::Rect choice = mapper.roi("dialogue_choice");
            if (roi.x == choice.x && roi.y == choice.y) {
                return {
                    {"星球建设", {700, 180, 120, 32}, 0.99},
                    {"沐雪季", {700, 220, 100, 32}, 0.99},
                    {"去打开界面", {700, 260, 140, 32}, 0.99},
                    {"对话", {700, 300, 80, 32}, 0.99},
                    {"P", {700, 340, 40, 30}, 0.99},
                    {"一", {700, 380, 40, 30}, 0.99},
                };
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        const auto r = petit::recover_from_accidental_dialogue(ctx, &stick, 6.0, false);
        EXPECT_TRUE(r.was_blocked);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(tb.clicks.size(), std::size_t{1});
        EXPECT_EQ(tb.clicks[0], (petit::Point{640, 620}));
    }
}
