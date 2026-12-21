#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

using namespace petit;
using namespace petit::nav;

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                      \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" << #cond \
                      << ")\n";                                                                \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_EQ(a, b)                                                                        \
    do {                                                                                       \
        const auto _a = (a);                                                                   \
        const auto _b = (b);                                                                   \
        if (!(_a == _b)) {                                                                     \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" << #a      \
                      << ", " << #b << ") got " << _a << " vs " << _b << "\n";                 \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                 \
    do {                                                                                       \
        const double _a = static_cast<double>(a);                                              \
        const double _b = static_cast<double>(b);                                              \
        if (std::abs(_a - _b) > (eps)) {                                                       \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" << #a    \
                      << ", " << #b << ", " << (eps) << ") got " << _a << " vs " << _b << "\n";\
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

class FakeClock final : public IClock {
public:
    double now_s() const override { return t_; }
    void sleep_s(double s) override { t_ += std::max(0.0, s); }
    double t_ = 100.0;
};

class NullTouchBackend final : public ITouchBackend {
public:
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class DummyFrames final : public IFrameSource {
public:
    Result<Image> capture() override {
        Image img(1280, 720, 3);
        return Result<Image>{std::move(img), ""};
    }
};

// 合成 1280x720 俯视「土路-白线-土路」+ 可选右侧断开/遮挡/沙土砍树点图像。
Image make_side_scene(int road_x0,
                      int road_x1,
                      int road_y,
                      bool with_tile_above,
                      int tile_x,
                      bool with_right_occluder) {
    Image img(1280, 720, 3);
    // 草地背景（偏绿：BGR = (70, 145, 75)）
    for (int y = 0; y < 720; ++y) {
        uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            row[x * 3 + 0] = 70;
            row[x * 3 + 1] = 145;
            row[x * 3 + 2] = 75;
        }
    }
    // 耕种土路带（低饱和暖棕 BGR = (82, 108, 134)），中心 y=road_y，半宽 34px
    const int ry0 = std::max(0, road_y - 34);
    const int ry1 = std::min(720, road_y + 34);
    for (int y = ry0; y < ry1; ++y) {
        uint8_t* row = img.row(y);
        for (int x = std::max(0, road_x0); x < std::min(1280, road_x1); ++x) {
            row[x * 3 + 0] = 82;
            row[x * 3 + 1] = 108;
            row[x * 3 + 2] = 134;
        }
    }
    // 中心绿茵场白线（半宽 3px，高 L 低色度：BGR = (232, 235, 238)）
    for (int y = std::max(0, road_y - 3); y <= std::min(719, road_y + 3); ++y) {
        uint8_t* row = img.row(y);
        for (int x = std::max(0, road_x0); x < std::min(1280, road_x1); ++x) {
            row[x * 3 + 0] = 232;
            row[x * 3 + 1] = 235;
            row[x * 3 + 2] = 238;
        }
    }
    // 可选：上方一行沙土砍树点（距离白线约 67px，暖亮沙土 BGR = (128, 168, 198)）
    if (with_tile_above) {
        const int ty0 = std::max(0, road_y - 102);
        const int ty1 = std::min(720, road_y - 38);
        const int tx0 = std::max(0, tile_x - 36);
        const int tx1 = std::min(1280, tile_x + 36);
        for (int y = ty0; y < ty1; ++y) {
            uint8_t* row = img.row(y);
            for (int x = tx0; x < tx1; ++x) {
                row[x * 3 + 0] = 128;
                row[x * 3 + 1] = 168;
                row[x * 3 + 2] = 198;
            }
        }
    }
    // 可选：在 road_x1 右侧 4px 外放一块 36px 宽的高纹理棋盘遮挡物（>= 3 个 8px 分桶）
    if (with_right_occluder) {
        const int ox0 = std::min(1279, road_x1 + 4);
        const int ox1 = std::min(1280, ox0 + 36);
        for (int y = std::max(0, road_y - 35); y < std::min(720, road_y + 35); ++y) {
            uint8_t* row = img.row(y);
            for (int x = ox0; x < ox1; ++x) {
                const uint8_t v = (((x + y) & 1) != 0) ? 220 : 25;
                row[x * 3 + 0] = v;
                row[x * 3 + 1] = v;
                row[x * 3 + 2] = v;
            }
        }
    }
    return img;
}

void test_yaw_sensitivity_and_unwrap() {
    // 1. unwrap_yaw_step_deg 跨越 +-45° 4 重折叠边界（skew = -camera_yaw mod 90）
    EXPECT_NEAR(unwrap_yaw_step_deg(-40.0, 35.0, +100), 15.0, 1e-6);
    EXPECT_NEAR(unwrap_yaw_step_deg(40.0, -35.0, -100), -15.0, 1e-6);
    EXPECT_NEAR(unwrap_yaw_step_deg(10.0, 14.0, +100), -4.0, 1e-6);

    // 2. YawSensitivity 在线学习 + 1.45x DPI 突跳重置
    YawSensitivity cal;
    EXPECT_TRUE(!cal.px_per_deg().has_value());
    EXPECT_TRUE(cal.record(172, 10.0).has_value());
    EXPECT_TRUE(cal.px_per_deg().has_value());
    EXPECT_NEAR(*cal.px_per_deg(), 17.2, 1e-6);
    EXPECT_TRUE(cal.record(172, 10.0).has_value());
    // 突变为 2.5x 高灵敏度（ppd = 6.88）：比值 17.2 / 6.88 = 2.5 > 1.45 -> 自动清空旧样本重置
    EXPECT_TRUE(cal.record(103, 15.0).has_value());
    EXPECT_NEAR(*cal.px_per_deg(), 103.0 / 15.0, 0.05);

    // 3. looks_like_corner_180_overshoot
    // 右转 +1 过冲成 180°：旧来路在前方延伸，后方无路，脚下仅反向侧（左侧）有新分支
    EXPECT_TRUE(looks_like_corner_180_overshoot(200.0, 20.0, true, false, +1));
    // 正常右转 +90° 到位：脚下在预期回退侧（右侧）有旧来路 -> 非过冲
    EXPECT_TRUE(!looks_like_corner_180_overshoot(200.0, 20.0, false, true, +1));
    // 前方无路 -> 非过冲
    EXPECT_TRUE(!looks_like_corner_180_overshoot(20.0, 200.0, true, false, +1));
}

void test_turn_quarter_closed_loop_multi_sensitivity() {
    // 覆盖 0.5x (34.4), 1.0x (17.2), 1.8x (9.55), 2.5x (6.88), 5.0x (3.44) 五档灵敏度，含 k=+1 / -1 / +2
    const double ppds[] = {34.4, 17.2, 9.55, 6.88, 3.44};
    const int ks[] = {+1, -1, +2};
    for (int k : ks) {
        for (double ppd : ppds) {
            FakeClock clock;
            NullTouchBackend backend;
            TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
            DummyFrames frames;
            CoordMapper mapper(1280, 720, Insets{});
            TaskContext ctx{};
            ctx.clock = &clock;
            ctx.touch = &touch;
            ctx.frames = &frames;
            ctx.mapper = &mapper;
            VirtualJoystick joy(touch, mapper, clock);
            YawSensitivity cal;

            double camera_yaw_deg = 8.0; // skew = -camera_yaw_deg mod 90
            auto skew_fn = [&](const ImageView&) -> std::optional<double> {
                double s = std::fmod(-camera_yaw_deg + 45.0, 90.0);
                if (s < 0.0) s += 90.0;
                return s - 45.0;
            };
            auto drag_fn = [&](int dx) -> bool {
                camera_yaw_deg += static_cast<double>(dx) / ppd;
                return true;
            };
            const auto final_skew = turn_quarter_closed_loop(
                ctx, joy, k, cal, skew_fn, drag_fn, /*pitch_restore=*/false);
            EXPECT_TRUE(final_skew.has_value());
            EXPECT_NEAR(camera_yaw_deg, static_cast<double>(k) * 90.0, 8.0);
            EXPECT_TRUE(cal.px_per_deg().has_value());
        }
    }

    // 缺测（skew_fn 返回 nullopt）开环回退仍能完成转向且不崩溃
    {
        FakeClock clock;
        NullTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        DummyFrames frames;
        CoordMapper mapper(1280, 720, Insets{});
        TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &touch;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        VirtualJoystick joy(touch, mapper, clock);
        YawSensitivity cal(17.2);
        int dragged_dx = 0;
        auto null_skew = [](const ImageView&) -> std::optional<double> { return std::nullopt; };
        auto drag_fn = [&](int dx) -> bool {
            dragged_dx += dx;
            return true;
        };
        const auto res = turn_quarter_closed_loop(
            ctx, joy, -1, cal, null_skew, drag_fn, /*pitch_restore=*/false);
        EXPECT_TRUE(!res.has_value());
        EXPECT_NEAR(dragged_dx, -static_cast<int>(std::lround(90.0 * 17.2)), 2);
    }
}

void test_side_shift_and_leg_track_decisions() {
    // 1. side_tile_shift: 向右走（direction=+1）时地砖左移 -40px -> 缩放至路行约 -40 * (100 / pitch_at(383))
    const std::vector<std::pair<double, double>> prev_tiles{{300.0, 383.0}, {920.0, 383.0}};
    const std::vector<std::pair<double, double>> cur_tiles{{260.0, 383.0}, {880.0, 383.0}};
    const auto ts = side_tile_shift(prev_tiles, cur_tiles, +1);
    EXPECT_TRUE(ts.has_value());
    if (ts.has_value()) {
        EXPECT_NEAR(*ts, -40.0 * (kSidePitchRoad / side_pitch_at(383.0)), 1.5);
    }

    // 2. side_ground_shift: 合成两帧水平左移 24px 的纹理场景，应测出 dx < 0 且置信度 > 0
    Image f0 = make_side_scene(120, 1180, 450, /*with_tile_above=*/true, 340, false);
    Image f1 = make_side_scene(96, 1156, 450, /*with_tile_above=*/true, 316, false);
    const SideGroundShift gs = side_ground_shift(f0.view(), f1.view());
    EXPECT_TRUE(gs.confidence > 0.0);
    EXPECT_TRUE(gs.dx < -10.0);

    // 3. SideLegTrack::stop_at / target / veto 状态转移
    SideLegTrack tr(+1);
    SideSight sg{};
    SideRoad r{};
    r.y = kSideOy;
    r.k = 0.0;
    r.left = SideRoadEnd{40.0, "edge", "", std::nullopt};
    r.right = SideRoadEnd{900.0, "stop", "up", 900.0};
    sg.road = r;
    sg.tiles.push_back(SideTile{760.0, kSideOy - kSideTileDy, 70, "full", +1, 0.9});
    (void)tr.observe(sg, 1);
    (void)tr.observe(sg, 2); // 连续见两次确认拐角与地砖
    const SideEndRec* stop = tr.stop_at();
    EXPECT_TRUE(stop != nullptr);
    if (stop != nullptr) {
        EXPECT_EQ(stop->kind, std::string("up"));
        SideTileRec* tgt = tr.target(stop, kSideBackPx);
        EXPECT_TRUE(tgt != nullptr);
        tr.veto(*stop);
        EXPECT_TRUE(tr.stop_at() == nullptr);
    }
}

void test_side_vision_and_subpixel_end_occ3() {
    // 1. 开放路尽头在多个亚像素/边界偏移下保持 "stop"（PR #1061 occ >= 3）
    for (int x1 = 940; x1 <= 955; ++x1) {
        Image img = make_side_scene(200, x1, 450, /*with_tile_above=*/true, 760, /*with_right_occluder=*/false);
        const SideSight sg = see_side_frame(img.view());
        EXPECT_TRUE(sg.road.has_value());
        if (sg.road.has_value()) {
            EXPECT_EQ(sg.road->right.reason, std::string("stop"));
            EXPECT_TRUE(sg.road->right.x.has_value());
        }
        EXPECT_TRUE(!sg.tiles.empty());
    }

    // 2. 真实 36px 高纹理遮挡物跨 >= 3 个 8px 桶仍判为 "hidden"
    Image occ_img = make_side_scene(200, 944, 450, /*with_tile_above=*/false, 0, /*with_right_occluder=*/true);
    const SideSight occ_sg = see_side_frame(occ_img.view());
    EXPECT_TRUE(occ_sg.road.has_value());
    if (occ_sg.road.has_value()) {
        EXPECT_EQ(occ_sg.road->right.reason, std::string("hidden"));
    }
}

void test_side_leg_track_long_straight_and_reconnect_reset() {
    // 1. PR #1038：超长 96 格（9600 px > 原 6000 px 上限）直线树墙正常推进，无 leg_too_long
    SideLegTrack tr(+1);
    for (int step = 1; step <= 48; ++step) {
        tr.moved(200.0); // 48 * 200 = 9600 px (96 cells)
        SideSight sg{};
        SideRoad r{};
        r.y = kSideOy;
        r.k = 0.0;
        r.left = SideRoadEnd{40.0, "edge", "", std::nullopt};
        r.right = SideRoadEnd{1240.0, "edge", "", std::nullopt};
        sg.road = r;
        (void)tr.observe(sg, step);
    }
    EXPECT_NEAR(tr.walked(), 9600.0, 1e-6);
    EXPECT_TRUE(tr.stop_at() == nullptr);

    // 2. PR #1061：SideRouteState::reset_on_network_recovered() 清空 pending_turn 等所有旧段状态，但保留 yaw_cal
    SideRouteState st(+1);
    (void)st.yaw_cal.record(172, 10.0);
    SideEndRec corner_rec{};
    corner_rec.u = 9600.0;
    corner_rec.kind = "up";
    corner_rec.seen = 3;
    st.pending_turn = SidePendingTurn{tr, corner_rec, -1};
    st.turn_bad = 2;
    st.turn_d = 45.0;
    st.no_road = 3;
    st.last_skew = 5.5;
    st.yaw_flips = 2;
    st.last_rail = 30.0;
    st.stuck = 2;
    st.align_tries = 3;
    st.corner_tries = 2;
    st.end_waits = 2;
    st.walk_mark_base = 5000.0;

    st.reset_on_network_recovered();
    EXPECT_TRUE(!st.pending_turn.has_value());
    EXPECT_EQ(st.turn_bad, 0);
    EXPECT_NEAR(st.turn_d, 0.0, 1e-6);
    EXPECT_EQ(st.no_road, 0);
    EXPECT_TRUE(!st.last_skew.has_value());
    EXPECT_EQ(st.yaw_flips, 0);
    EXPECT_NEAR(st.last_rail, 0.0, 1e-6);
    EXPECT_EQ(st.stuck, 0);
    EXPECT_EQ(st.align_tries, 0);
    EXPECT_EQ(st.corner_tries, 0);
    EXPECT_EQ(st.end_waits, 0);
    EXPECT_NEAR(st.walk_mark_base, 0.0, 1e-6);
    EXPECT_NEAR(st.track.walked(), 0.0, 1e-6);
    // 会话级灵敏度标定必须保留！
    EXPECT_TRUE(st.yaw_cal.px_per_deg().has_value());
    EXPECT_NEAR(*st.yaw_cal.px_per_deg(), 17.2, 1e-6);
}

void test_config_side_walk_and_sun_hours_tolerance() {
    // side 模式解析 line_walk / tree_side，且容忍无效 sunrise/sunset（对齐 PR #763）
    const auto cfg_side = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"white_line","line_walk":"side","tree_side":"right","sunrise":"bad","sunset":"bad"})");
    EXPECT_TRUE(cfg_side.valid);
    EXPECT_EQ(cfg_side.line_walk, std::string("side"));
    EXPECT_EQ(cfg_side.tree_side, std::string("right"));

    // forward 模式仍严格校验 sunrise/sunset
    const auto cfg_fwd_bad = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"white_line","line_walk":"forward","sunrise":"bad","sunset":"16:00"})");
    EXPECT_TRUE(!cfg_fwd_bad.valid);

    // 非法 line_walk / tree_side 明确判为无效
    const auto cfg_bad_walk = AutoWoodcuttingConfig::from_json(
        R"({"route_style":"white_line","line_walk":"diagonal"})");
    EXPECT_TRUE(!cfg_bad_walk.valid);
}

} // namespace

int main() {
    test_yaw_sensitivity_and_unwrap();
    test_turn_quarter_closed_loop_multi_sensitivity();
    test_side_shift_and_leg_track_decisions();
    test_side_vision_and_subpixel_end_occ3();
    test_side_leg_track_long_straight_and_reconnect_reset();
    test_config_side_walk_and_sun_hours_tolerance();

    if (g_failures > 0) {
        std::cerr << "test_woodcut_side_and_yaw FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "test_woodcut_side_and_yaw PASSED\n";
    return 0;
}
