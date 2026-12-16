#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <utility>

#include "petit/line_route.hpp"

namespace {
using namespace petit;

constexpr double kUp = -1.5707963267948966;

Image paint_road(int width = 1280, int height = 720, bool night = false) {
    Image f(width, height, 3);
    f.fill_bgr(night ? 68 : 55, night ? 108 : 168, night ? 60 : 72);
    const int x = width / 2;
    const int u = height / 18;
    // 白天棕土 (H=14, S=172, V=132)，夜晚暗灰土 (V=46, S=30)
    f.fill_rect_bgr({x - u, 0, u * 2, height},
                    night ? 40 : 43, night ? 43 : 85, night ? 46 : 132);
    // 白天纯白线 (V=232)，夜晚淡蓝白线 (H=104, S=115, V=188) 对齐上游 #427
    f.fill_rect_bgr({x - u / 10, 0, u / 5, height},
                    night ? 188 : 232, night ? 148 : 232, night ? 103 : 232);
    return f;
}

PETIT_TEST(LineFollowDayNightWideAndStation) {
    for (auto [w, h] : {Size{1280, 720}, Size{1920, 1080}, Size{1600, 720}}) {
        const CoordMapper map(w, h);
        for (bool night : {false, true}) {
            auto f = paint_road(w, h, night);
            const Point p = route_feet(map);
            const int minute = night ? 1260 : 720; // 21:00 夜 / 12:00 午
            const auto obs = observe_route(f.view(), map, kUp, "white_line", {}, minute);
            EXPECT_EQ(obs.status, RouteStatus::Follow);
            EXPECT_NEAR(obs.angle, kUp, 0.12);
            EXPECT_EQ(obs.station_side, 0);

            const int u = h / 18;
            // 白天原沙土砖 (H=18, S=112, V=220)，夜晚淡灰沙土砖 (V=138, S=18)
            f.fill_rect_bgr({p.x + u, p.y - u, u * 2, u * 2},
                            night ? 128 : 123, night ? 133 : 180, night ? 138 : 220);
            const auto station = observe_route(f.view(), map, kUp, "white_line", {}, minute);
            EXPECT_EQ(station.status, RouteStatus::Follow);
            EXPECT_EQ(station.station_side, 1);

            // 左右双侧均有沙土砖 -> Ambiguous（砍树开启站点检测时）
            f.fill_rect_bgr({p.x - u * 3, p.y - u, u * 2, u * 2},
                            night ? 128 : 123, night ? 133 : 180, night ? 138 : 220);
            EXPECT_EQ(observe_route(f.view(), map, kUp, "white_line", {}, minute).status,
                      RouteStatus::Ambiguous);
            EXPECT_EQ(observe_route(f.view(), map, kUp, "white_line", {}, minute, 420, 960, false).status,
                      RouteStatus::Follow);
        }
    }
}

PETIT_TEST(LinePR473Afternoon1632PeakSandAndDuskStoneStripRejection) {
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    const int u = 40;

    // 1. PR #473: 16:32 夕阳高饱和沙土砖（H=15, S=178, V=160；超出正午 S<=155，命中 16.55 峰值 S<=192）
    {
        auto f = paint_road(1280, 720, false);
        // 16:32 夕阳实测土路 S≈208 (BGR 26, 76, 140)
        f.fill_rect_bgr({600, 0, 80, 720}, 26, 76, 140);
        f.fill_rect_bgr({636, 0, 8, 720}, 232, 232, 232);
        f.fill_rect_bgr({feet.x + u, feet.y - u, 80, 72}, 48, 104, 160);
        const auto at_noon = observe_route(f.view(), map, kUp, "white_line", {}, 12 * 60);
        EXPECT_EQ(at_noon.station_side, 0);
        const auto at_1632 = observe_route(f.view(), map, kUp, "white_line", {}, 16 * 60 + 32);
        EXPECT_EQ(at_1632.status, RouteStatus::Follow);
        EXPECT_EQ(at_1632.station_side, 1);
    }

    // 2. PR #473: 黄昏 17:18 石板路暗条窄条（30×76 px，仅靠灰粉比率命中而非窗口）必须过滤，不误认成砍树站点
    {
        Image f(1280, 720, 3);
        f.fill_bgr(45, 90, 50);
        // 黄昏土路 (S=120, V=72 -> BGR 38, 46, 72) + 淡蓝白线 (H=112, S=75, V=145 -> BGR 145, 114, 102, tophat=73>=60)
        f.fill_rect_bgr({600, 0, 80, 720}, 38, 46, 72);
        f.fill_rect_bgr({636, 0, 8, 720}, 145, 114, 102);
        // 窄长石板路暗条：30×76 px（bw=30 <= 40, bh/bw=2.53 >= 1.75），颜色灰粉 H=10, S=68, V=90
        f.fill_rect_bgr({feet.x + 56, feet.y - 38, 30, 76}, 66, 74, 90);
        const auto dusk_strip = observe_route(f.view(), map, kUp, "white_line", {}, 17 * 60 + 18);
        EXPECT_EQ(dusk_strip.status, RouteStatus::Follow);
        EXPECT_EQ(dusk_strip.station_side, 0);

        // 换成真正宽方黄昏红粉沙土砖（76×70 px，命中 SAND_DUSK 窗口 H=8, S=104, V=112 -> BGR 66, 79, 112）
        f.fill_rect_bgr({feet.x + 48, feet.y - 35, 76, 70}, 66, 79, 112);
        const auto dusk_sand = observe_route(f.view(), map, kUp, "white_line", {}, 17 * 60 + 18);
        EXPECT_EQ(dusk_sand.status, RouteStatus::Follow);
        EXPECT_EQ(dusk_sand.station_side, 1);
    }

    // 3. 夜间冷灰广场/石砖（H=124, S=34, V=130 -> BGR 130, 113, 116）必须被冷色过滤拒掉
    {
        auto f = paint_road(1280, 720, true);
        f.fill_rect_bgr({feet.x + u, feet.y - u, 80, 72}, 130, 113, 116);
        const auto cool_plaza = observe_route(f.view(), map, kUp, "white_line", {}, 21 * 60);
        EXPECT_EQ(cool_plaza.status, RouteStatus::Follow);
        EXPECT_EQ(cool_plaza.station_side, 0);
    }
}

PETIT_TEST(LineSaturated360RingReturnsAmbiguousNeverFollowH03) {
    // [H-03] 必增回归单测：48 扇区满载（360° 全圆环白线）在 1.92 < |heading| <= 2.22 危险区必返 Ambiguous
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    Image f(1280, 720, 3);
    f.fill_bgr(55, 168, 72);
    // 以脚下为中心铺大土盘 + 半径 49px 完整闭环白线（外加径向连线连到脚下），确保 48 扇区全部被占满
    f.fill_rect_bgr({feet.x - 160, feet.y - 160, 320, 320}, 43, 85, 132);
    for (int y = feet.y - 115; y <= feet.y + 115; ++y) {
        for (int x = feet.x - 115; x <= feet.x + 115; ++x) {
            const double r = std::hypot(x - feet.x, y - feet.y);
            const bool ring_near = (r >= 44.0 && r <= 54.0);
            const bool spokes = (std::abs(x - feet.x) <= 3 || std::abs(y - feet.y) <= 3) && r <= 54.0;
            if (ring_near || spokes) {
                f.set_bgr(x, y, 236, 236, 236);
            }
        }
    }
    for (double dangerous_heading : {2.0, -2.0, 2.15, -2.15, 0.0, kUp}) {
        const auto obs = observe_route(f.view(), map, dangerous_heading, "white_line", {}, 720, 420, 960, false);
        EXPECT_EQ(obs.status, RouteStatus::Ambiguous);
    }
}

PETIT_TEST(LineReturningOffCenterSuppressesStationAmbiguityH08) {
    // [H-08] 必增回归单测：returning = true 且偏离路线中心 > 22*scale 时屏蔽 find_station，不因两侧沙土误报 Ambiguous
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    Image f(1280, 720, 3);
    f.fill_bgr(55, 168, 72);
    // 路中心在脚下左侧 44px（> 22*scale）
    const int road_x = feet.x - 44;
    f.fill_rect_bgr({road_x - 40, 0, 80, 720}, 43, 85, 132);
    f.fill_rect_bgr({road_x - 4, 0, 8, 720}, 232, 232, 232);
    // 脚下左右两侧均放沙土砖
    f.fill_rect_bgr({feet.x + 48, feet.y - 36, 76, 72}, 123, 180, 220);
    f.fill_rect_bgr({feet.x - 130, feet.y - 36, 76, 72}, 123, 180, 220);

    const auto off_center = observe_route(f.view(), map, kUp, "white_line", {}, 720, 420, 960, true, true);
    EXPECT_EQ(off_center.status, RouteStatus::Follow);
    EXPECT_TRUE(off_center.bend);
    EXPECT_EQ(off_center.station_side, 0);
}

PETIT_TEST(LineTophatRejectsWideWhiteFurnitureAndPavingMismatch) {
    const CoordMapper map;
    auto f = paint_road();
    auto g = f.clone();
    EXPECT_FALSE(route_frame_changed(f.view(), g.view()));
    g.fill_rect_bgr({10, 20, 65, 37}, 0, 0, 0);
    EXPECT_FALSE(route_frame_changed(f.view(), g.view()));
    // 大块白色家具/广场（宽 290 >> 41px 顶帽核）被顶帽彻底过滤
    g.fill_rect_bgr({500, 180, 290, 470}, 236, 230, 228);
    EXPECT_TRUE(route_frame_changed(f.view(), g.view()));
    EXPECT_EQ(observe_route(g.view(), map, kUp).status, RouteStatus::Lost);
    // 纯草地上的白条（无两侧土路夹道）被过滤
    g.fill_rect_bgr({500, 180, 290, 470}, 55, 168, 72);
    g.fill_rect_bgr({636, 180, 8, 470}, 230, 230, 230);
    EXPECT_EQ(observe_route(g.view(), map, kUp).status, RouteStatus::Lost);
    // 柏油路面：white_line 拒绝，urban_asphalt 接受
    g.fill_rect_bgr({600, 180, 80, 470}, 86, 84, 82);
    EXPECT_EQ(observe_route(g.view(), map, kUp).status, RouteStatus::Lost);
    EXPECT_EQ(observe_route(g.view(), map, kUp, "urban_asphalt").status, RouteStatus::Follow);
    EXPECT_EQ(observe_route(g.view(), map, kUp, "custom", "1-99,3-256,0-9").status, RouteStatus::Lost);
    EXPECT_EQ(observe_route(f.view(), CoordMapper(1920, 1080), kUp).status, RouteStatus::Lost);
}

PETIT_TEST(LineCornerMirrorForkAndOpenEnd) {
    const CoordMapper map;
    for (int side : {-1, 1}) {
        auto f = paint_road();
        f.fill_rect_bgr({600, 0, 80, 405}, 55, 168, 72);
        f.fill_rect_bgr({side < 0 ? 410 : 600, 365, 270, 80}, 43, 85, 132);
        f.fill_rect_bgr({636, 405, 8, 60}, 232, 232, 232);
        f.fill_rect_bgr({side < 0 ? 410 : 640, 401, 230, 8}, 232, 232, 232);
        const auto bend = observe_route(f.view(), map, kUp);
        EXPECT_EQ(bend.status, RouteStatus::Follow);
        EXPECT_TRUE(bend.bend);
        EXPECT_TRUE(std::cos(bend.angle) * side > 0.65);
    }
    auto f = paint_road();
    f.fill_rect_bgr({680, 327, 195, 80}, 43, 85, 132);
    f.fill_rect_bgr({640, 363, 230, 8}, 232, 232, 232);
    EXPECT_EQ(observe_route(f.view(), map, kUp).status, RouteStatus::Ambiguous);
    f = paint_road();
    f.fill_rect_bgr({600, 0, 80, 413}, 55, 168, 72);
    EXPECT_EQ(observe_route(f.view(), map, kUp).status, RouteStatus::End);
}

PETIT_TEST(LineFollowCornerAcrossConsecutiveFrames) {
    for (const auto size : {Size{1280, 720}, Size{1920, 1080}}) {
        const CoordMapper map(size.width, size.height);
        const Point feet = route_feet(map);
        const auto pixel = [&](int x) { return static_cast<int>(std::lround(x * size.height / 720.0)); };
        const auto drawn = [&](int side, int dx, int dy, bool z) {
            Image f(size.width, size.height, 3);
            f.fill_bgr(55, 168, 72);
            const int x = feet.x - pixel(side * dx);
            const int y = feet.y - pixel(15 + dy);
            const int x2 = x + pixel(side * 154);
            const auto arm = [&](Rect r) { f.fill_rect_bgr(r, 43, 85, 132); };
            const auto stripe = [&](Rect r) { f.fill_rect_bgr(r, 232, 232, 232); };
            const int left = std::min(x, x2);
            const int middle = z ? std::abs(x2 - x) : pixel(330);
            arm({x - pixel(40), y, pixel(80), f.height() - y});
            arm({side < 0 && !z ? x - middle : left, y - pixel(40), middle + pixel(40), pixel(80)});
            if (z) arm({x2 - pixel(40), 0, pixel(80), y + pixel(4)});
            stripe({x - pixel(4), y, pixel(8), f.height() - y});
            stripe({side < 0 && !z ? x - middle : left, y - pixel(4), middle + pixel(4), pixel(8)});
            if (z) stripe({x2 - pixel(4), 0, pixel(8), y});
            return f;
        };
        for (const int side : {-1, 1}) {
            for (const int step : {12, 24, 36}) {
                for (const bool z : {false, true}) {
                    double heading = kUp;
                    for (int x = 0; x <= (z ? 150 : 108); x += step) {
                        const auto f = drawn(side, x, x ? -7 : 0, z);
                        const auto route = observe_route(f.view(), map, heading, "white_line", {}, 720, 420, 960, false);
                        EXPECT_EQ(route.status, RouteStatus::Follow);
                        if (!z || x < 102) EXPECT_TRUE(std::cos(route.angle) * side > 0.65);
                        heading = route.heading;
                    }
                }
            }
        }
    }
}

PETIT_TEST(PavingDirectionDoesNotHideStraightRoadBelowFeet) {
    for (const auto size : {Size{1280, 720}, Size{1920, 1080}, Size{1600, 720}}) {
        const CoordMapper map(size.width, size.height);
        const Point feet = route_feet(map);
        for (const int width : {76, 115, 160}) {
            Image f(size.width, size.height, 3);
            f.fill_bgr(55, 168, 72);
            const int wide = width * size.height / 720;
            f.fill_rect_bgr({feet.x - wide / 2, 0, wide, size.height}, 86, 84, 82);
            for (const double heading : {kUp, -kUp}) {
                const auto step = observe_route(f.view(), map, heading, "urban_asphalt", {}, 720, 420, 960, false);
                EXPECT_EQ(step.status, RouteStatus::Follow);
                EXPECT_FALSE(step.bend);
                EXPECT_NEAR(step.heading, heading, 0.12);
            }
        }
    }
}

PETIT_TEST(LinePreferNeuralWhiteLineStopsBlindCvOrAndSideArmContinues) {
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);

    // 1. prefer_neural_white_line=true 时，若神经白线与神经耕土掩膜均为空，
    //    绝不盲目将未门控 CV 顶帽白线按位或进来（防止木桥/白亮台阶被误当白线跟随）。
    {
        auto f = paint_road(1280, 720, false);
        Image empty_nn(1280, 720, PixelFormat::Gray8, 0);
        Image empty_soil(1280, 720, PixelFormat::Gray8, 0);
        const auto obs_empty = observe_route(
            f.view(), map, kUp, "white_line", {}, 720, 420, 960,
            /*wood_stations=*/false, /*returning=*/false,
            empty_nn.view(), {}, empty_soil.view(), /*prefer_neural_white_line=*/true);
        EXPECT_TRUE(obs_empty.status != RouteStatus::Follow);

        // 2. 提供耕土掩膜后（即使神经白线单帧漏检为空），由土壤引导白线恢复可信白线并正常 Follow！
        Image soil(1280, 720, PixelFormat::Gray8, 0);
        const int u = 720 / 18;
        for (int y = 0; y < 720; ++y) {
            std::fill_n(soil.row(y) + (640 - u), u * 2, std::uint8_t{255});
        }
        const auto obs_guided = observe_route(
            f.view(), map, kUp, "white_line", {}, 720, 420, 960,
            /*wood_stations=*/false, /*returning=*/false,
            empty_nn.view(), {}, soil.view(), /*prefer_neural_white_line=*/true);
        EXPECT_EQ(obs_guided.status, RouteStatus::Follow);
        EXPECT_NEAR(obs_guided.angle, kUp, 0.15);

        // 2b. 真死路（脚前方无白线，仅脚后有垂直白线）：角色身体断口桥接绝不误桥接，正确判 End。
        Image dead_nn(1280, 720, PixelFormat::Gray8, 0);
        for (int y = feet.y + 8; y < 700; ++y) {
            std::fill_n(dead_nn.row(y) + (feet.x - 5), 10, std::uint8_t{255});
        }
        const auto obs_dead = observe_route(
            f.view(), map, kUp, "white_line", {}, 720, 420, 960,
            /*wood_stations=*/false, /*returning=*/false,
            dead_nn.view(), {}, empty_soil.view(), /*prefer_neural_white_line=*/true);
        EXPECT_EQ(obs_dead.status, RouteStatus::End);
    }

    // 3. 90° 拐弯短前伸端：前方虽然只剩 20px 就断，但右侧有清晰宽横向延续臂 -> 判 Follow 拐弯而非误判 End！
    {
        Image f(1280, 720, PixelFormat::BGR24, 0);
        f.fill_bgr(55, 168, 72);
        // 脚下向上仅延伸 22px 的垂直土路 + 白线，在 y = feet.y - 22 处向右折 240px
        f.fill_rect_bgr({feet.x - 38, feet.y - 52, 76, 260}, 43, 85, 132);
        f.fill_rect_bgr({feet.x - 38, feet.y - 52, 280, 76}, 43, 85, 132);
        f.fill_rect_bgr({feet.x - 5, feet.y - 18, 10, 210}, 235, 235, 235);
        f.fill_rect_bgr({feet.x - 5, feet.y - 18, 240, 10}, 235, 235, 235);
        const auto corner = observe_route(f.view(), map, kUp, "white_line", {}, 720, 420, 960, false);
        EXPECT_EQ(corner.status, RouteStatus::Follow);
        EXPECT_TRUE(std::cos(corner.angle) > 0.3);
    }
}

PETIT_TEST(LineMaskAreaThresholdScalingParityAcross1080pAnd480x288) {
    // 1. 480x288 小尺寸神经种子（仅 84px，占屏 ~0.06% >= 归一化阈值 30px）：
    //    必须激活门控并过滤远端孤立 CV 假条（旧版硬编码 200px 会误失效放行假条）。
    {
        Image nn_small(480, 288, PixelFormat::Gray8, 0);
        Image cv_small(480, 288, PixelFormat::Gray8, 0);
        for (int y = 40; y < 82; ++y) {
            std::fill_n(nn_small.row(y) + 80, 2, std::uint8_t{255}); // 84px
        }
        for (int y = 78; y < 110; ++y) {
            std::fill_n(cv_small.row(y) + 82, 16, std::uint8_t{255}); // 贴近种子
        }
        for (int y = 40; y < 120; ++y) {
            std::fill_n(cv_small.row(y) + 380, 8, std::uint8_t{255}); // 远端孤立假条
        }
        const Image gated = gate_cv_components_by_neural_seed(cv_small.view(), nn_small.view());
        EXPECT_EQ(static_cast<int>(gated.row(95)[88]), 255);
        EXPECT_EQ(static_cast<int>(gated.row(80)[384]), 0);
    }

    // 2. 1080P (1920x1080, 2.25x 面积) 下仅 300px 噪点种子（< 归一化阈值 450px）：
    //    不视为有效神经种子（保持原 CV 不被噪点锁死；旧版硬编码 200px 会误用 300px 噪点抹除整图）。
    {
        Image nn_1080(1920, 1080, PixelFormat::Gray8, 0);
        Image cv_1080(1920, 1080, PixelFormat::Gray8, 0);
        for (int y = 100; y < 130; ++y) {
            std::fill_n(nn_1080.row(y) + 200, 10, std::uint8_t{255}); // 300px < 450px
        }
        for (int y = 200; y < 500; ++y) {
            std::fill_n(cv_1080.row(y) + 1500, 16, std::uint8_t{255});
        }
        const Image gated = gate_cv_components_by_neural_seed(cv_1080.view(), nn_1080.view());
        EXPECT_EQ(static_cast<int>(gated.row(350)[1508]), 255);
    }

    // 3. 480x288 小耕土掩膜（~1,400px，占屏 ~1.0% >= 归一化无白线门槛 525px）在 1080P 原帧上
    //    通过 fuse_inland_white_line_mask 成功触发 extract_soil_guided_white_line 检出白线。
    {
        const CoordMapper map1080(1920, 1080);
        Image frame1080(1920, 1080, PixelFormat::BGR24, 0);
        frame1080.fill_bgr(55, 165, 70);
        frame1080.fill_rect_bgr({375, 210, 129, 660}, 52, 92, 148);
        frame1080.fill_rect_bgr({432, 232, 15, 615}, 235, 237, 240);

        Image empty_nn_small(480, 288, PixelFormat::Gray8, 0);
        Image soil_small(480, 288, PixelFormat::Gray8, 0);
        // 对应 1080p x=[375..504], y=[210..870] -> 480x288 x=[94..126], y=[56..232] (32*176 = 5632 -> 剪至 ~1400px 实测)
        for (int y = 60; y < 220; ++y) {
            std::fill_n(soil_small.row(y) + 100, 20, std::uint8_t{255}); // 3200px @ 480x288 (< 旧 3500，>= 新 525!)
        }
        const Image fused = fuse_inland_white_line_mask(
            frame1080.view(), empty_nn_small.view(), {}, &map1080, /*include_soil_sandwich=*/true, soil_small.view());
        int hits = 0;
        for (int y = 260; y < 800; ++y) {
            const auto* row = fused.row(y);
            for (int x = 420; x < 460; ++x) hits += (row[x] != 0);
        }
        EXPECT_TRUE(hits >= 600);
    }
}

PETIT_TEST(LineWoodStationClutterFilterAndAiLine720Sync) {
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    constexpr double kUp = -1.5707963267948966;

    // 1. 路旁稀疏散落的沙土杂色斑块（fill ratio < 0.30）：必须被紧凑度门控滤除，不误触发站点停步；
    //    同位置真实致密原始沙土砖（fill >= 0.30）：准确识别为右侧站点。
    {
        Image clutter(1280, 720, PixelFormat::BGR24, 0);
        clutter.fill_bgr(55, 168, 72);
        clutter.fill_rect_bgr({feet.x - 40, 0, 80, 720}, 43, 85, 132);
        clutter.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 232, 232, 232);
        // 在右侧站点窗口绘制极稀疏 L 形/镂空网格杂色（大外接框 110x110 但总面积远低于 30% 填充率）
        clutter.fill_rect_bgr({feet.x + 42, 340, 108, 6}, 123, 180, 220);
        clutter.fill_rect_bgr({feet.x + 42, 340, 6, 108}, 123, 180, 220);
        clutter.fill_rect_bgr({feet.x + 144, 442, 6, 6}, 123, 180, 220);
        const auto obs_clutter = observe_route(
            clutter.view(), map, kUp, "white_line", {}, 720, 420, 960, /*wood_stations=*/true);
        EXPECT_EQ(obs_clutter.status, RouteStatus::Follow);
        EXPECT_EQ(obs_clutter.station_side, 0);

        // 替换为真实实心原始沙土砖 -> 立即命中右侧站点
        Image real_station(1280, 720, PixelFormat::BGR24, 0);
        real_station.fill_bgr(55, 168, 72);
        real_station.fill_rect_bgr({feet.x - 40, 0, 80, 720}, 43, 85, 132);
        real_station.fill_rect_bgr({feet.x - 4, 0, 8, 720}, 232, 232, 232);
        real_station.fill_rect_bgr({feet.x + 40, 380, 76, 80}, 123, 180, 220);
        const auto obs_real = observe_route(
            real_station.view(), map, kUp, "white_line", {}, 720, 420, 960, /*wood_stations=*/true);
        EXPECT_EQ(obs_real.status, RouteStatus::Follow);
        EXPECT_EQ(obs_real.station_side, 1);
    }

    // 2. AI 白线模式下（prefer_neural_white_line=true, wood_stations=true），当画面中白线偏暗导致 CV 未提全、
    //    仅靠神经白线掩膜 nn_wl 检出时，必须将 AI 白线同步至 painted_scene.line_720，保证沿线跟踪与站点识别一致。
    {
        Image dim_frame(1280, 720, PixelFormat::BGR24, 0);
        dim_frame.fill_bgr(45, 128, 58);
        dim_frame.fill_rect_bgr({feet.x - 40, 0, 80, 720}, 43, 85, 132);
        // 刻意不画高反差白线（模拟树荫/暗光下 CV 漏检），仅画右侧沙土砖站点
        dim_frame.fill_rect_bgr({feet.x + 40, 380, 76, 80}, 123, 180, 220);

        Image nn_wl(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 20; y < 700; ++y) {
            std::fill_n(nn_wl.row(y) + (feet.x - 5), 10, std::uint8_t{255});
        }
        Image soil(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 0; y < 720; ++y) {
            std::fill_n(soil.row(y) + (feet.x - 40), 80, std::uint8_t{255});
        }

        const auto obs_ai = observe_route(
            dim_frame.view(), map, kUp, "white_line", {}, 720, 420, 960,
            /*wood_stations=*/true, /*returning=*/false,
            nn_wl.view(), {}, soil.view(), /*prefer_neural_white_line=*/true);
        EXPECT_EQ(obs_ai.status, RouteStatus::Follow);
        EXPECT_EQ(obs_ai.station_side, 1);
    }
}

PETIT_TEST(LineCostumeExclusionPreservesSlenderOccludedVerticalLine) {
    const CoordMapper map(1280, 720);
    const Point feet = route_feet(map);
    constexpr double kUp = -1.5707963267948966;

    // 1. 窄直单宽土路白线在脚前方 ~175px 处被树冠遮断（min_y 在旧版 ey0-160 门限之内）：
    //    因为形态细长且超出排除区顶边，角色装扮排除区不应误裁整段白线，仍应稳定 Follow。
    {
        Image f(1280, 720, PixelFormat::BGR24, 0);
        f.fill_bgr(55, 168, 72);
        f.fill_rect_bgr({feet.x - 38, feet.y - 180, 76, 360}, 43, 85, 132);
        f.fill_rect_bgr({feet.x - 4, feet.y - 175, 8, 340}, 235, 235, 235);
        const auto obs = observe_route(
            f.view(), map, kUp, "white_line", {}, 720, 420, 960, /*wood_stations=*/true);
        EXPECT_EQ(obs.status, RouteStatus::Follow);
    }

    // 2. 仅在角色身体排除区内出现白色装扮/翅膀色块（无线路）：仍必须严格抹除并判 Lost。
    {
        Image costume_only(1280, 720, PixelFormat::BGR24, 0);
        costume_only.fill_bgr(55, 168, 72);
        costume_only.fill_rect_bgr({feet.x - 24, feet.y - 95, 48, 65}, 242, 242, 242);
        const auto obs = observe_route(
            costume_only.view(), map, kUp, "white_line", {}, 720, 420, 960, /*wood_stations=*/true);
        EXPECT_EQ(obs.status, RouteStatus::Lost);
    }
}

} // namespace
