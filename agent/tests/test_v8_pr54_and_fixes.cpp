#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"
#include "petit/redline_detector.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/water_vision.hpp"
#include "../src/task_internal.hpp"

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

    // 验证绿线屏蔽掩膜注入 ClassicalVoxelObjectDetector 后不会把绿色区块线误检为成排树木/建筑。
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
    EXPECT_TRUE(vdet.value.objects.size() <= 3u);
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
        if (roi == mapper.roi("center_toast")) {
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
