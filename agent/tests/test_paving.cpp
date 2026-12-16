#include "test_framework.hpp"

#include <array>
#include <string_view>

#include "petit/paving.hpp"

namespace {
using namespace petit;

struct Material {
    std::string_view name;
    std::array<std::uint8_t, 3> bgr;
};

// 对齐上游 PR #470 (df9c0fb5) 4 种内置路面白天/黄昏实机标定色：
// - urban_asphalt: 中性暗炭黑 V=86 (<=104), S=12
// - retro_street: 砖红 H=176 (跨 0°), S=134, V=168, G-R=-86, B-R=-76
// - square_stone: 暖米黄 H=24, S=68, V=184, G-R=-10, B-R=-50
// - fan_stone: 冷青灰扇纹砖 H=98, S=44, V=182, G-R=+18, B-R=+30（修正旧版暖红相反色相）
constexpr Material kAsphaltDay{"urban_asphalt", {86, 84, 82}};
constexpr Material kAsphaltGolden{"urban_asphalt", {118, 92, 128}};
constexpr Material kAsphaltNight{"urban_asphalt", {106, 62, 48}};
constexpr Material kRetroDay{"retro_street", {92, 82, 168}};
constexpr Material kRetroNight{"retro_street", {116, 86, 118}};
constexpr Material kSquareDay{"square_stone", {134, 174, 184}};
constexpr Material kSquareNight{"square_stone", {138, 92, 58}};
constexpr Material kFanCool{"fan_stone", {182, 170, 152}};
constexpr Material kFanLavender{"fan_stone", {176, 152, 166}};

void paint(Image& frame, Rect box, Material m) {
    const auto [b, g, r] = m.bgr;
    frame.fill_rect_bgr(box, b, g, r);
}

Image day_grass(int width = 1280, int height = 720) {
    Image frame(width, height, PixelFormat::BGR24);
    frame.fill_bgr(55, 168, 72); // 晴朗草地：H~55, G-B=113, V=168 -> DayDusk
    return frame;
}

Image night_grass(int width = 1280, int height = 720) {
    Image frame(width, height, PixelFormat::BGR24);
    frame.fill_bgr(68, 108, 60); // 夜间月光草地：H~64, B-R=+8, S=113 -> Night
    return frame;
}

PETIT_TEST(paving_pr470_all_presets_day_and_night_calibrated) {
    for (auto material : {kAsphaltDay, kAsphaltGolden, kRetroDay, kSquareDay, kFanCool, kFanLavender}) {
        auto frame = day_grass(1280, 720);
        const int x = 640;
        paint(frame, {x - 38, 90, 76, 520}, material);
        Image road;
        const Image line = detect_paving(frame.view(), {x, 495}, material.name, {}, &road);
        EXPECT_EQ(line.width(), frame.width());
        EXPECT_EQ(line.height(), frame.height());
        EXPECT_EQ(line.channels(), 1);
        EXPECT_TRUE(count_nonzero(line.view(), {x - 10, 180, 21, 225}) > 500);
        EXPECT_EQ(count_nonzero(line.view(), {x + 26, 180, 24, 225}), 0);
        EXPECT_EQ(road.row(360)[x + 25], 255);
        EXPECT_EQ(road.row(360)[x + 48], 0);
    }

    // 夜间月光材质（urban_asphalt / retro_street / square_stone）
    for (auto material : {kAsphaltNight, kRetroNight, kSquareNight}) {
        auto frame = night_grass(1280, 720);
        EXPECT_EQ(detect_ambient_lighting_mode(frame.view()), AmbientLighting::Night);
        paint(frame, {602, 90, 76, 520}, material);
        const Image line = detect_paving(frame.view(), {640, 495}, material.name);
        EXPECT_TRUE(count_nonzero(line.view(), {630, 180, 21, 225}) > 500);
    }
}

PETIT_TEST(paving_pr470_fan_stone_rejects_wrong_warm_orange_and_asphalt_rejects_snow_and_dark_river) {
    // [C-03] 修正 fan_stone 色相：旧版暖红橙 (125,135,184) 不再命中 fan_stone
    auto frame = day_grass(1280, 720);
    frame.fill_rect_bgr({602, 90, 76, 520}, 125, 135, 184);
    EXPECT_EQ(count_nonzero(detect_paving(frame.view(), {640, 495}, "fan_stone").view()), 0);

    // [C-03] PR #470 (df9c0fb5) 雪原黄昏锚点 + 白雪抑制 + 暗绿河水抑制
    Image snow_dusk(1280, 720, PixelFormat::BGR24);
    snow_dusk.fill_bgr(178, 162, 166); // 雪原黄昏浅淡蓝白雪：V=178, S=23, B-R=+12, B-G=+16
    EXPECT_EQ(detect_ambient_lighting_mode(snow_dusk.view()), AmbientLighting::DayDusk);
    // 若脚下本身是白雪，urban_asphalt 绝不误认成路面
    EXPECT_EQ(count_nonzero(detect_paving(snow_dusk.view(), {640, 495}, "urban_asphalt").view()), 0);
    // 雪原中铺真实深炭黑柏油路（核心 V<=104），仅识别路面且不向两侧白雪泄漏
    paint(snow_dusk, {602, 90, 76, 520}, kAsphaltDay);
    Image snow_road;
    const Image snow_line = detect_paving(snow_dusk.view(), {640, 495}, "urban_asphalt", {}, &snow_road);
    EXPECT_TRUE(count_nonzero(snow_line.view(), {630, 180, 21, 225}) > 450);
    EXPECT_EQ(snow_road.row(360)[540], 0);
    EXPECT_EQ(snow_road.row(360)[740], 0);

    // 暗绿河水 (V=58, H~65, G-R=+12) 低于正午橄榄炭黑 v_min=80，urban_asphalt 必须拒绝
    auto river = day_grass(1280, 720);
    river.fill_rect_bgr({602, 90, 76, 520}, 44, 58, 46);
    EXPECT_EQ(count_nonzero(detect_paving(river.view(), {640, 495}, "urban_asphalt").view()), 0);
}

PETIT_TEST(paving_pr470_border_ranges_attach_near_core_only) {
    // 柏油路两侧路缘/边线仅在核心附近附着，远处的同色边线不独立成路
    auto frame = day_grass(1280, 720);
    paint(frame, {614, 90, 52, 520}, kAsphaltDay);
    // 黄金时段亮粉紫内边线（严格命中 urban_asphalt border_ranges[1]：H=167, S=47, V=190, G-R=-35, B-R=-20, B-G=+15；超核心 V<=158 上限）
    frame.fill_rect_bgr({604, 90, 10, 520}, 170, 155, 190);
    frame.fill_rect_bgr({666, 90, 10, 520}, 170, 155, 190);
    Image road;
    const Image line = detect_paving(frame.view(), {640, 495}, "urban_asphalt", {}, &road);
    EXPECT_TRUE(count_nonzero(line.view(), {630, 180, 21, 225}) > 450);
    EXPECT_EQ(road.row(360)[608], 255);
    EXPECT_EQ(road.row(360)[670], 255);
}

PETIT_TEST(paving_mixed_transition_and_right_angle_are_connected) {
    for (const int sign : {-1, 1}) {
        auto frame = day_grass(1280, 720);
        paint(frame, {607, 234, 66, 396}, kAsphaltDay);
        paint(frame, {607, 234, 66, 144}, kRetroDay);
        paint(frame, {sign < 0 ? 367 : 607, 234, 306, 66}, kSquareDay);
        const auto line = detect_paving(frame.view(), {640, 522}, "multi_road");
        EXPECT_EQ(connected_components(line.view()).size(), 1U);
        EXPECT_TRUE(count_nonzero(line.view(), {sign < 0 ? 400 : 775, 255, 102, 27}) > 150);
        EXPECT_TRUE(count_nonzero(line.view(), {625, 438, 33, 90}) > 150);
    }
}

PETIT_TEST(paving_1080p_and_720p_have_zero_morphological_drift_L03) {
    // [L-03] 统一 720P 归一化尺度：相同物理宽度的路面与宽广场在 720P 和 1080P 表现完全一致
    for (auto [w, h] : {std::pair{1280, 720}, std::pair{1920, 1080}}) {
        const double s = static_cast<double>(h) / 720.0;
        const int cx = w / 2;
        const int fy = static_cast<int>(std::lround(495 * s));
        auto road_frame = day_grass(w, h);
        paint(road_frame,
              {cx - static_cast<int>(std::lround(40 * s)), static_cast<int>(std::lround(90 * s)),
               static_cast<int>(std::lround(80 * s)), static_cast<int>(std::lround(520 * s))},
              kSquareDay);
        const Image road_line = detect_paving(road_frame.view(), {cx, fy}, "square_stone");
        EXPECT_TRUE(count_nonzero(road_line.view(),
                                  {cx - static_cast<int>(std::lround(10 * s)),
                                   static_cast<int>(std::lround(180 * s)),
                                   static_cast<int>(std::lround(21 * s)),
                                   static_cast<int>(std::lround(225 * s))}) >
                    static_cast<int>(std::lround(450 * s * s)));

        // 176×176@720P (> 56*3=168px) 宽广场在 720P 和 1080P 必须同样被拒，绝不因 1080P +11% 漂移放行！
        auto plaza = day_grass(w, h);
        const int pw = static_cast<int>(std::lround(176 * s));
        paint(plaza, {cx - pw / 2, fy - pw / 2, pw, pw}, kSquareDay);
        EXPECT_EQ(count_nonzero(detect_paving(plaza.view(), {cx, fy}, "square_stone").view()), 0);
    }
}

PETIT_TEST(paving_custom_hsv_supports_red_wrap_and_spaces_M03) {
    // [M-03] 支持 H 跨 0° 红区回绕（如 166-12）与组/逗号旁空格，同时严格拒绝非法 S/V 倒置与越界
    EXPECT_TRUE(valid_paving_config("custom", " 166 - 12 , 80 - 200 , 60 - 240 ; 100-140, 170-255, 140-230 "));
    EXPECT_TRUE(valid_paving_config("custom", "179-0,0-255,0-255"));
    EXPECT_FALSE(valid_paving_config("custom", ""));
    EXPECT_FALSE(valid_paving_config("custom", "0-179,100-50,0-255")); // S 倒置必拒
    EXPECT_FALSE(valid_paving_config("custom", "0-179,0-255,200-100")); // V 倒置必拒
    EXPECT_FALSE(valid_paving_config("custom", "0-179,0-256,0-1"));
    EXPECT_FALSE(valid_paving_config("custom", "0-180,0-255,0-1"));
    EXPECT_FALSE(valid_paving_config("custom", "0-1,0-1,0-1;"));
    EXPECT_FALSE(valid_paving_config("wood"));

    auto frame = day_grass(1280, 720);
    // 红色砖（H=176）与橙红砖（H=6）分别落在 166-12 回绕区两端
    frame.fill_rect_bgr({606, 90, 68, 260}, 92, 82, 168);   // H~176
    frame.fill_rect_bgr({606, 350, 68, 260}, 70, 96, 178);  // H~7
    const Image line = detect_paving(frame.view(), {640, 495}, "custom", " 166-12, 80-200, 60-240 ");
    EXPECT_EQ(connected_components(line.view()).size(), 1U);
    EXPECT_TRUE(count_nonzero(line.view(), {630, 180, 21, 225}) > 450);
}

PETIT_TEST(paving_rejects_gap_equidistant_and_clears_stale_surface) {
    auto frame = day_grass(1280, 720);
    paint(frame, {610, 72, 60, 195}, kRetroDay);
    paint(frame, {610, 330, 60, 324}, kRetroDay);
    const auto line = detect_paving(frame.view(), {640, 525}, kRetroDay.name);
    EXPECT_EQ(connected_components(line.view()).size(), 1U);
    EXPECT_EQ(count_nonzero(line.view(), {0, 0, frame.width(), 330}), 0);

    auto eq = day_grass(1280, 720);
    paint(eq, {592, 165, 36, 450}, kAsphaltDay);
    paint(eq, {655, 165, 36, 450}, kAsphaltDay);
    Image stale;
    EXPECT_EQ(count_nonzero(detect_paving(eq.view(), {640, 495}, kAsphaltDay.name, {}, &stale).view()), 0);
    EXPECT_TRUE(stale.empty());
}

PETIT_TEST(paving_issue19_narrow_urban_asphalt_character_occlusion_bridges_cleanly) {
    // 回归 (Issue #19): 一格宽城市柏油路在 16:9 (1280x720) 与小米 14 20:9 宽屏 (1600x720 / 2670x1200) 下，
    // 角色身体遮挡脚下上方路幅（两侧仅剩极窄边条）时，仍须共线桥接保持单连通中轴，不向左上角走偏。
    for (auto [w, h] : {std::pair{1280, 720}, std::pair{1600, 720}, std::pair{2670, 1200}}) {
        const double s = static_cast<double>(h) / 720.0;
        const int cx = w / 2;
        const int fy = static_cast<int>(std::lround(495 * s));
        auto frame = day_grass(w, h);
        const int road_w = static_cast<int>(std::lround(58 * s));
        paint(frame,
              {cx - road_w / 2, static_cast<int>(std::lround(90 * s)), road_w, static_cast<int>(std::lround(520 * s))},
              kAsphaltDay);
        // 角色装扮（亮白浅蓝服饰）遮挡脚下正上方 44x74@720P 区域，旧版形态学开运算会将窄路直接腰斩。
        const int body_w = static_cast<int>(std::lround(44 * s));
        const int body_h = static_cast<int>(std::lround(74 * s));
        frame.fill_rect_bgr({cx - body_w / 2, fy - static_cast<int>(std::lround(78 * s)), body_w, body_h},
                            235, 225, 215);
        // 左上角亮色路缘干扰条（不与主路连通）
        frame.fill_rect_bgr({cx - static_cast<int>(std::lround(120 * s)), static_cast<int>(std::lround(260 * s)),
                             static_cast<int>(std::lround(24 * s)), static_cast<int>(std::lround(110 * s))},
                            220, 220, 220);

        const Image line = detect_paving(frame.view(), {cx, fy}, kAsphaltDay.name);
        EXPECT_EQ(connected_components(line.view()).size(), 1U);
        const Rect ahead_band{cx - static_cast<int>(std::lround(14 * s)),
                              fy - static_cast<int>(std::lround(220 * s)),
                              static_cast<int>(std::lround(29 * s)),
                              static_cast<int>(std::lround(120 * s))};
        EXPECT_TRUE(count_nonzero(line.view(), ahead_band) > static_cast<int>(std::lround(180 * s * s)));
        const Rect left_drift_band{0, static_cast<int>(std::lround(180 * s)),
                                   cx - static_cast<int>(std::lround(36 * s)),
                                   static_cast<int>(std::lround(320 * s))};
        EXPECT_EQ(count_nonzero(line.view(), left_drift_band), 0);
    }
}

PETIT_TEST(paving_issue19_narrow_urban_asphalt_white_center_dash_bridges_single_line) {
    // 回归 (Issue #19): 一格宽城市柏油路带 9px 白色中线/接缝时，闭合核应将其弥合为单连通中心线。
    auto frame = day_grass(1280, 720);
    const int cx = 640;
    paint(frame, {cx - 30, 90, 60, 520}, kAsphaltDay);
    frame.fill_rect_bgr({cx - 4, 110, 9, 480}, 238, 238, 238);
    const Image line = detect_paving(frame.view(), {cx, 495}, kAsphaltDay.name);
    EXPECT_EQ(connected_components(line.view()).size(), 1U);
    EXPECT_TRUE(count_nonzero(line.view(), {cx - 10, 180, 21, 225}) > 450);
}

} // namespace
