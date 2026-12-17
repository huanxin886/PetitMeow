#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/virtual_joystick.hpp"

namespace fs = std::filesystem;

namespace {
using namespace petit;

constexpr double kUp = -VirtualJoystick::kPi / 2.0;

struct RecordingTouch final : ITouchBackend {
    struct Event {
        char kind = 0; // 'D'=down, 'M'=move, 'U'=up, 'C'=click, 'S'=swipe
        int contact = 0;
        int x = 0;
        int y = 0;
    };
    int operations = 0;
    std::vector<Event> events;

    bool touch_down(int contact, int x, int y, int) override {
        ++operations;
        events.push_back({'D', contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        ++operations;
        events.push_back({'M', contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        ++operations;
        events.push_back({'U', contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        ++operations;
        events.push_back({'C', contact, x, y});
        return true;
    }
    bool swipe(int, int, int x2, int y2, int, int contact, int) override {
        ++operations;
        events.push_back({'S', contact, x2, y2});
        return true;
    }
};

struct FakeClock final : IClock {
    double now = 0.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override { now += s; }
};

struct HookFrames final : IFrameSource {
    int calls = 0;
    std::function<Result<Image>(int)> hook;
    Result<Image> capture() override {
        ++calls;
        return hook ? hook(calls) : Result<Image>::failure("no_hook");
    }
};

struct AlwaysReadyHud final : IHudProbe {
    bool idle = true;
    bool rod = true;
    std::function<bool()> idle_fn;
    std::function<bool()> rod_fn;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return idle_fn ? idle_fn() : idle; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return rod_fn ? rod_fn() : rod; }
};

struct PondTestEnv {
    RecordingTouch backend;
    TouchGuard touch;
    FakeClock clock;
    HookFrames frames;
    AlwaysReadyHud hud;
    CoordMapper mapper{1280, 720};
    BiteDetector bite;
    VisionBundle vision;
    TaskContext ctx{};
    std::vector<std::string> logs;

    explicit PondTestEnv(BackendMode mode = BackendMode::Shizuku)
        : touch(backend, capability_for_backend(mode)) {
        Image tpl{21, 22, 3};
        tpl.fill_bgr(90, 132, 200);
        tpl.fill_rect_bgr({9, 5, 5, 16}, 248, 248, 248);
        bite.set_template(tpl);
        vision.bobber.set_templates(tpl, tpl);
        ctx.frames = &frames;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.vision = &vision;
        ctx.log = [this](std::string_view msg) { logs.emplace_back(msg); };
    }

    bool has_log(std::string_view needle) const {
        for (const auto& line : logs) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

// 在背景草地上绘制非周期伪随机世界坐标纹理块，确保 VisualOdometry2D 零混叠、高置信度输出真实位移。
void paint_high_texture_grass(Image& img, int shift_x, int shift_y) {
    img.fill_bgr(55, 168, 72);
    constexpr int kCell = 24;
    const int min_wx = (-shift_x) / kCell - 2;
    const int max_wx = (img.width() - shift_x) / kCell + 2;
    const int min_wy = (-shift_y) / kCell - 2;
    const int max_wy = (img.height() - shift_y) / kCell + 2;
    for (int wy = min_wy; wy <= max_wy; ++wy) {
        for (int wx = min_wx; wx <= max_wx; ++wx) {
            std::uint32_t h = static_cast<std::uint32_t>(wx * 73856093) ^
                              static_cast<std::uint32_t>(wy * 19349663) ^ 0x9E3779B9u;
            h ^= h >> 16;
            h *= 0x85EBCA6Bu;
            h ^= h >> 13;
            const int x = wx * kCell + shift_x;
            const int y = wy * kCell + shift_y;
            const int delta = static_cast<int>(h & 0x3Fu) - 32;
            const std::uint8_t b = static_cast<std::uint8_t>(std::clamp(52 + delta / 2, 24, 96));
            const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(162 + delta, 110, 215));
            const std::uint8_t r = static_cast<std::uint8_t>(std::clamp(68 + delta / 2, 32, 118));
            const int w = 10 + static_cast<int>((h >> 6) & 0x7u);
            const int hh = 10 + static_cast<int>((h >> 9) & 0x7u);
            const Rect tile = Rect{x, y, w, hh}.clamped(img.width(), img.height());
            if (!tile.empty()) {
                img.fill_rect_bgr(tile, b, g, r);
            }
        }
    }
}

Image make_vertical_white_line_frame(const CoordMapper& mapper,
                                     int offset_x,
                                     int shift_y,
                                     bool bend_left_ahead = false) {
    Image img(1280, 720, PixelFormat::BGR24, 0);
    paint_high_texture_grass(img, 0, shift_y);
    const Point feet = route_feet(mapper);
    const int cx = feet.x + offset_x;
    if (!bend_left_ahead) {
        img.fill_rect_bgr({cx - 38, 40, 76, 640}, 43, 85, 132);
        img.fill_rect_bgr({cx - 5, 40, 10, 640}, 235, 235, 235);
    } else {
        // 脚下上方 15px 处向左 90° 折弯，使 near_ring (49px) 直接落入左侧横向臂并将 heading 转向左 (±π)。
        const int corner_y = feet.y - 15;
        img.fill_rect_bgr({cx - 38, corner_y, 76, 680 - corner_y}, 43, 85, 132);
        img.fill_rect_bgr({cx - 280, corner_y - 38, 318, 76}, 43, 85, 132);
        img.fill_rect_bgr({cx - 5, corner_y, 10, 680 - corner_y}, 235, 235, 235);
        img.fill_rect_bgr({cx - 270, corner_y - 5, 275, 10}, 235, 235, 235);
    }
    return img;
}

fs::path resolve_repo_resource_dir() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_p0_pond_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

} // namespace

// P0-1: 持续持杆与 enable_sprint=false 彻底解耦，跨直道与平缓弯道 0 次多余 release_all，0 次疾跑点击。
PETIT_TEST(P0_1_ContinuousHoldDecoupledFromSprintZeroExtraReleaseAll) {
    PondTestEnv env(BackendMode::Shizuku);
    env.frames.hook = [&](int call_idx) -> Result<Image> {
        if (call_idx >= 8) {
            env.clock.now += 1200.0;
        }
        // 帧 1-2 直道、帧 3-4 平缓左弯 (bend=true)、帧 5-8 回到直道
        const bool bend = (call_idx == 3 || call_idx == 4);
        return Result<Image>::success(
            make_vertical_white_line_frame(env.mapper, 0, call_idx * 16, bend));
    };

    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
    const auto res = run_pond_fishing(env.ctx, cfg);
    EXPECT_TRUE(res.ok);

    int c0_down = 0;
    int c0_move = 0;
    int c0_up = 0;
    int c2_events = 0;
    for (const auto& ev : env.backend.events) {
        if (ev.contact == 0 && ev.kind == 'D') ++c0_down;
        if (ev.contact == 0 && ev.kind == 'M') ++c0_move;
        if (ev.contact == 0 && ev.kind == 'U') ++c0_up;
        if (ev.contact == 2) ++c2_events;
    }
    // 整个巡逻周期仅起手 1 次 DOWN、结束 1 次 UP，中间零抬指空窗，且绝不点击疾跑 contact 2。
    EXPECT_EQ(c0_down, 1);
    EXPECT_EQ(c0_up, 1);
    EXPECT_TRUE(c0_move >= 6);
    EXPECT_EQ(c2_events, 0);

    // 验证单指无障碍模式自动降级至离散步进 route_step（不产生多指 contact >= 1）。
    PondTestEnv a11y(BackendMode::Accessibility);
    VirtualJoystick a11y_stick(a11y.touch, a11y.mapper, a11y.clock);
    LineObservation straight{};
    straight.status = RouteStatus::Follow;
    straight.angle = kUp;
    straight.heading = kUp;
    straight.bend = false;
    EXPECT_TRUE(route_cruise(a11y.ctx, a11y_stick, straight, false, false));
    EXPECT_FALSE(a11y_stick.is_move_held());
    EXPECT_EQ(a11y.backend.operations, 1);
    EXPECT_EQ(a11y.backend.events.front().kind, 'S');
}

// P0-2a: 长服饰 177px 遮挡共线桥接 + 平行白线/真死路/跨开放水域严格拒桥。
PETIT_TEST(P0_2a_LongOutfit177PxBodyBridgeAndParallelLineRejection) {
    const CoordMapper mapper(1280, 720);
    const Point feet = route_feet(mapper); // (640, 420)
    Image bgr(1280, 720, PixelFormat::BGR24, 0);
    bgr.fill_bgr(55, 168, 72);
    Image empty_soil(1280, 720, PixelFormat::Gray8, 0);

    // 1. 复现 Run #13 宽帽披风 177px 遮挡：下方 (640, 493..680) 距脚 73px，上方 (612, 120..316) 距脚 107.7px。
    {
        Image nn_wl(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 493; y < 680; ++y) {
            std::fill_n(nn_wl.row(y) + (640 - 5), 10, std::uint8_t{255});
        }
        for (int y = 120; y <= 316; ++y) {
            std::fill_n(nn_wl.row(y) + (612 - 5), 10, std::uint8_t{255});
        }
        // 左上延伸弯臂
        for (int y = 308; y <= 318; ++y) {
            std::fill_n(nn_wl.row(y) + 460, 155, std::uint8_t{255});
        }
        const auto obs = observe_route(
            bgr.view(), mapper, kUp, "white_line", {}, 720, 420, 960,
            /*wood_stations=*/false, /*returning=*/false,
            nn_wl.view(), {}, empty_soil.view(), /*prefer_neural_white_line=*/true);
        EXPECT_EQ(obs.status, RouteStatus::Follow);
        EXPECT_TRUE(std::sin(obs.angle) < -0.6);
    }

    // 2. 对抗平行白线（左右各偏 35px，横向跨距 70px > 36px）：绝不跨线误桥。
    {
        Image parallel_wl(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 150; y <= 340; ++y) {
            std::fill_n(parallel_wl.row(y) + (feet.x - 35 - 4), 8, std::uint8_t{255});
        }
        for (int y = 485; y <= 660; ++y) {
            std::fill_n(parallel_wl.row(y) + (feet.x + 35 - 4), 8, std::uint8_t{255});
        }
        const auto obs = observe_route(
            bgr.view(), mapper, kUp, "white_line", {}, 720, 420, 960,
            false, false, parallel_wl.view(), {}, empty_soil.view(), true);
        EXPECT_TRUE(obs.status != RouteStatus::Follow);
    }

    // 3. 对抗真死路 + 右侧紧邻平行线（脚后正中 x=640 终止，脚前右侧 x=680 另有一条平行白线）：绝不误桥。
    {
        Image dead_plus_parallel(1280, 720, PixelFormat::Gray8, 0);
        for (int y = feet.y + 62; y <= 660; ++y) {
            std::fill_n(dead_plus_parallel.row(y) + (feet.x - 4), 8, std::uint8_t{255});
        }
        for (int y = 150; y <= feet.y - 62; ++y) {
            std::fill_n(dead_plus_parallel.row(y) + (feet.x + 40 - 4), 8, std::uint8_t{255});
        }
        const auto obs = observe_route(
            bgr.view(), mapper, kUp, "white_line", {}, 720, 420, 960,
            false, false, dead_plus_parallel.view(), {}, empty_soil.view(), true);
        EXPECT_TRUE(obs.status != RouteStatus::Follow);
    }

    // 4. 对抗开放水体阻断：前后共线但中间被无耕土水域截断，严禁跨水桥接。
    {
        Image split_by_water(1280, 720, PixelFormat::Gray8, 0);
        Image open_water(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 120; y <= 330; ++y) {
            std::fill_n(split_by_water.row(y) + (feet.x - 5), 10, std::uint8_t{255});
        }
        for (int y = 490; y <= 660; ++y) {
            std::fill_n(split_by_water.row(y) + (feet.x - 5), 10, std::uint8_t{255});
        }
        for (int y = 340; y <= 480; ++y) {
            std::fill_n(open_water.row(y) + 460, 360, std::uint8_t{255});
        }
        const auto obs = observe_route(
            bgr.view(), mapper, kUp, "white_line", {}, 720, 420, 960,
            false, false, split_by_water.view(), open_water.view(), empty_soil.view(), true);
        EXPECT_TRUE(obs.status != RouteStatus::Follow);
    }
}

// P0-2b: 高耕土置信白线免受树冠误判水体擦除 + 开放水域伪白线仍 100% 擦除 + 树冠遮挡期前向防落水短惯性滑步。
PETIT_TEST(P0_2b_SoilProtectedWhiteLineAndCanopyInertiaCoasting) {
    const CoordMapper mapper(1280, 720);
    // 1. fuse_inland_white_line_mask 保护高耕土白线同时擦除开放水域反射
    {
        Image frame(1280, 720, PixelFormat::BGR24, 0);
        frame.fill_bgr(55, 165, 70);
        frame.fill_rect_bgr({450, 120, 96, 460}, 52, 92, 148);
        frame.fill_rect_bgr({494, 130, 10, 440}, 236, 238, 240);
        frame.fill_rect_bgr({760, 300, 360, 200}, 192, 164, 92); // 右侧开放鱼塘

        Image soil_mask(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 120; y < 580; ++y) {
            std::fill_n(soil_mask.row(y) + 450, 96, std::uint8_t{255});
        }
        Image nn_wl(1280, 720, PixelFormat::Gray8, 0);
        for (int y = 130; y < 570; ++y) {
            std::fill_n(nn_wl.row(y) + 494, 10, std::uint8_t{255});
        }
        for (int y = 340; y < 420; ++y) {
            std::fill_n(nn_wl.row(y) + 840, 80, std::uint8_t{255}); // 开放水域伪白线
        }
        Image water_mask(1280, 720, PixelFormat::Gray8, 0);
        // 左侧树冠阴影误判成水体并覆盖在耕土白线上 (y=220..360)
        for (int y = 220; y < 360; ++y) {
            std::fill_n(water_mask.row(y) + 440, 120, std::uint8_t{255});
        }
        // 右侧真实开放鱼塘水域 (无耕土支撑)
        for (int y = 300; y < 500; ++y) {
            std::fill_n(water_mask.row(y) + 760, 360, std::uint8_t{255});
        }

        const Image fused = fuse_inland_white_line_mask(
            frame.view(), nn_wl.view(), water_mask.view(), &mapper, /*include_soil_sandwich=*/true, soil_mask.view());
        // 高耕土置信白线在树冠伪水覆盖区得以完整保留
        EXPECT_TRUE(count_nonzero(fused.view(), {486, 230, 26, 120}) >= 600);
        // 开放水域内无耕土支撑的伪白线仍 100% 擦除
        EXPECT_EQ(count_nonzero(fused.view(), {760, 300, 360, 200}), 0);
    }

    // 2. 端到端树冠短遮挡前向防落水短惯性滑步：稳定 Follow 2 帧后，连续 3 帧树冠盖住脚下白线，平滑穿越不回线不丢线。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        const Point center = VirtualJoystick(env.touch, env.mapper, env.clock).center();
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 8) {
                env.clock.now += 1200.0;
            }
            Image img = make_vertical_white_line_frame(env.mapper, 0, call_idx * 14, false);
            if (call_idx >= 3 && call_idx <= 5) {
                // 陆地树冠（暖绿林冠 BGR(28,88,52)，非水面）遮住脚下及前后白线 (y=260..540)，上方仍可见延伸白线上下文。
                img.fill_rect_bgr({feet.x - 140, 260, 280, 280}, 28, 88, 52);
            }
            return Result<Image>::success(std::move(img));
        };
        const auto cfg = PondFishingConfig::from_json(
            R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(env.has_log("前向防落水短惯性滑步"));
        EXPECT_FALSE(env.has_log("安全回线引导"));
        // 确认所有移动方向均持续向上前进（y < center.y - 40），无向下反向倒退
        for (const auto& ev : env.backend.events) {
            if (ev.contact == 0 && ev.kind == 'M') {
                EXPECT_TRUE(ev.y < center.y - 40);
            }
        }
    }

    // 3. 树冠短惯性防落水门禁：若 Lost 时正前方 14-27px 确为真鱼塘水面 (BGR 100,150,65)，严禁盲目惯性前冲落水！
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img = make_vertical_white_line_frame(env.mapper, 0, call_idx * 14, false);
            if (call_idx >= 3) {
                img.fill_rect_bgr({feet.x - 180, 140, 360, 360}, 100, 150, 65);
            }
            return Result<Image>::success(std::move(img));
        };
        const auto cfg = PondFishingConfig::from_json(
            R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(env.has_log("前向防落水短惯性滑步"));
    }
}

// P0-2c: 耗尽 6/6 回线步数后抵达 90° 弯角，仍允许 check_offtrack_reacquire 识别弯角，不连坐锁死报 pond_route_lost。
PETIT_TEST(P0_2c_GuideBackExhaustedStillAllowsOfftrackCornerReacquire) {
    PondTestEnv env(BackendMode::Shizuku);
    const Point feet = route_feet(env.mapper);
    // 帧 1-6：竖直白线位于右侧逐渐逼近（每步距离收敛 >= 30px，窄直条 bw=10px 不触发 reacquire，精准消耗 6/6 guide_back_steps）；
    // 帧 7：抵达左上 90° 弯角（横向宽 280px >= 180px，距脚 105px ∈ [85,280]，脚下无白线），验证仍可触发脱线重获；
    // 帧 8+：接回线上 Follow，安全收尾。
    static constexpr int kOffsets[6] = {240, 210, 180, 150, 120, 90};
    env.frames.hook = [&](int call_idx) -> Result<Image> {
        if (call_idx >= 9) {
            env.clock.now += 1200.0;
        }
        if (call_idx >= 1 && call_idx <= 6) {
            return Result<Image>::success(
                make_vertical_white_line_frame(env.mapper, kOffsets[call_idx - 1], call_idx * 18, false));
        }
        if (call_idx == 7) {
            Image corner(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(corner, 0, call_idx * 18);
            const int arm_y = feet.y - 108;
            corner.fill_rect_bgr({330, arm_y - 38, 340, 76}, 43, 85, 132);
            corner.fill_rect_bgr({350, arm_y - 5, 300, 10}, 235, 235, 235);
            return Result<Image>::success(std::move(corner));
        }
        return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, call_idx * 18, false));
    };

    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
    const auto res = run_pond_fishing(env.ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(env.has_log("第 6/6 步"));
    EXPECT_TRUE(env.has_log("拐弯冲出草地脱线重获"));
}

// P0-2d: 同位 guide_back -> Follow -> 再撞树 180° 拉锯振荡阻断，恢复 Follow 时基于真实白线重估有效航向。
PETIT_TEST(P0_2d_BreaksSameSpot180PingPongOscillationReevaluatesHeading) {
    PondTestEnv env(BackendMode::Shizuku);
    const Point feet = route_feet(env.mapper);
    const Point center = VirtualJoystick(env.touch, env.mapper, env.clock).center();

    auto make_horiz_road = [&](int shift_x, int left_start_x, int right_end_x) {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        paint_high_texture_grass(img, shift_x, 0);
        const int y = feet.y;
        const int w = std::max(1, right_end_x - left_start_x);
        img.fill_rect_bgr({left_start_x, y - 38, w, 76}, 43, 85, 132);
        img.fill_rect_bgr({left_start_x, y - 5, w, 10}, 235, 235, 235);
        return img;
    };

    int right_moves_after_reeval = 0;
    env.frames.hook = [&](int call_idx) -> Result<Image> {
        if (call_idx >= 9) {
            env.clock.now += 1200.0;
        }
        if (call_idx == 1) {
            // 起步进入左转弯，把主巡逻航向自然引导至向左 (heading ≈ ±π)
            return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, 16, /*bend_left_ahead=*/true));
        }
        if (call_idx == 2) {
            // 沿水平白线向左直行
            return Result<Image>::success(make_horiz_road(28, 160, 1120));
        }
        if (call_idx == 3) {
            // 复现 Run #14 撞树树冠阻挡：脚下及左侧被大树阴影覆盖（且树冠误水阻断盲冲），仅右侧 +80px 起有开阔白线 -> guide_back 向右退回
            Image blocked = make_horiz_road(28, feet.x + 80, 1160);
            blocked.fill_rect_bgr({260, 180, 365, 290}, 192, 164, 92); // 树冠阴影在左侧触发水体守门阻断左冲
            blocked.fill_rect_bgr({310, 500, 24, 24}, 210, 210, 210);
            return Result<Image>::success(std::move(blocked));
        }
        // 帧 4+：退回开阔白线恢复 Follow，但左侧仅剩 75px 便再次撞树（far 截断 -> bend=true），右侧完全开阔！
        // 修复后应立刻重估有效航向向右 (~0°)，彻底消除向左再撞树的 180° 拉锯死循环。
        return Result<Image>::success(make_horiz_road(28 - (call_idx - 3) * 14, feet.x - 75, 1160));
    };

    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");
    const auto res = run_pond_fishing(env.ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(env.has_log("基于当前真实白线重估有效航向"));
    for (const auto& ev : env.backend.events) {
        if (ev.contact == 0 && ev.kind == 'M' && ev.x > center.x + 60) {
            ++right_moves_after_reeval;
        }
    }
    EXPECT_TRUE(right_moves_after_reeval >= 3);

    // 场景 2：回线退回后前 2 步短暂看似开阔直行（!bend），第 3 步再次撞回同一棵树 ->
    // 守卫未在首帧被过早清零，same_spot_ping_pong 置位并在下次 Follow 立即重估航向向右，终结反复拉锯。
    {
        PondTestEnv env2(BackendMode::Shizuku);
        const Point feet2 = route_feet(env2.mapper);
        const Point center2 = VirtualJoystick(env2.touch, env2.mapper, env2.clock).center();
        auto make_h2 = [&](int shift_x, int lx, int rx) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, shift_x, 0);
            img.fill_rect_bgr({lx, feet2.y - 38, std::max(1, rx - lx), 76}, 43, 85, 132);
            img.fill_rect_bgr({lx, feet2.y - 5, std::max(1, rx - lx), 10}, 235, 235, 235);
            return img;
        };
        auto make_tree_blocked = [&](int shift_x) {
            Image blocked = make_h2(shift_x, feet2.x + 80, 1160);
            blocked.fill_rect_bgr({260, 180, 365, 290}, 100, 150, 65);
            blocked.fill_rect_bgr({310, 500, 24, 24}, 210, 210, 210);
            return blocked;
        };
        env2.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 12) {
                env2.clock.now += 1200.0;
            }
            if (call_idx == 1) {
                return Result<Image>::success(make_vertical_white_line_frame(env2.mapper, 0, 14, true));
            }
            if (call_idx == 2) return Result<Image>::success(make_h2(28, 160, 1120));
            if (call_idx == 3) return Result<Image>::success(make_tree_blocked(28));       // 第 1 次撞树 -> 右回线
            if (call_idx == 4) return Result<Image>::success(make_h2(42, 160, 1160));      // 看似开阔直行第 1 步
            if (call_idx == 5) return Result<Image>::success(make_h2(56, 160, 1160));      // 看似开阔直行第 2 步
            if (call_idx == 6) return Result<Image>::success(make_tree_blocked(56));       // 2 步后再次撞树 -> ping_pong=1
            return Result<Image>::success(make_h2(56 - (call_idx - 6) * 14, 160, 1160));   // 恢复 Follow 立即重估向右
        };
        const auto res2 = run_pond_fishing(env2.ctx, cfg);
        EXPECT_TRUE(res2.ok);
        EXPECT_TRUE(env2.has_log("基于当前真实白线重估有效航向"));
        int right_after = 0;
        for (const auto& ev : env2.backend.events) {
            if (ev.contact == 0 && ev.kind == 'M' && ev.x > center2.x + 60) {
                ++right_after;
            }
        }
        EXPECT_TRUE(right_after >= 3);
    }
}

// P0-3: pond_movement_stalled 有界自愈：先 reseat，再无水侧正交绕障，耗尽才安全停机并输出诊断摘要。
PETIT_TEST(P0_3_StallSelfHealReseatDryOrthogonalBypassAndExhaustedStop) {
    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");

    // 3a. 原位 reseat 自愈恢复：前 4 帧高纹理静止触发 reseat，重按后恢复位移继续巡逻并成功收尾。
    {
        PondTestEnv env(BackendMode::Shizuku);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 9) {
                env.clock.now += 1200.0;
            }
            const int shift_y = (call_idx <= 4) ? 0 : (call_idx - 4) * 14;
            Image img = make_vertical_white_line_frame(env.mapper, 0, shift_y, false);
            // 中部主画面微弱光影闪烁（位于 route_frame_changed 抽检区 [256..1024]x[120..600] 内）令 frame_changed=true，
            // 而整幅高纹理草地静止令 VO=NoProgress。
            img.fill_rect_bgr({310, 180 + (call_idx % 4) * 28, 16, 16}, 210, 210, 210);
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(env.has_log("reseat"));
        int c0_down = 0;
        for (const auto& ev : env.backend.events) {
            if (ev.contact == 0 && ev.kind == 'D') ++c0_down;
        }
        // 初次推杆 1 次 DOWN + reseat 重按 1 次 DOWN
        EXPECT_TRUE(c0_down >= 2);
    }

    // 3b. reseat 无效 -> 基于 water_mask 选择无水侧正交绕障脱困（北侧是水、南侧是干草，必向南绕障绝不入水）。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        const Point center = VirtualJoystick(env.touch, env.mapper, env.clock).center();
        auto make_pond_north_horiz = [&](int call_idx, int shift_x) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, shift_x, 0);
            // 北侧 (y=110..360) 清晰池塘青绿水面 (BGR 100,150,65 命中 segment_river_water 春夏河窗口)，南侧干燥草地
            img.fill_rect_bgr({420, 110, 440, 250}, 100, 150, 65);
            // 水平白线（沿 x 轴）
            img.fill_rect_bgr({160, feet.y - 38, 960, 76}, 43, 85, 132);
            img.fill_rect_bgr({160, feet.y - 5, 960, 10}, 235, 235, 235);
            img.fill_rect_bgr({310, 500 + (call_idx % 3) * 24, 18, 18}, 180 + (call_idx % 3) * 25, 180, 180);
            return img;
        };
        // 自检测试夹具自身水域有效，保证北侧水面真实进入 water_mask
        const auto probe_scene = detail::segment_pond_scene(make_pond_north_horiz(2, 0).view(), env.mapper, nullptr, false);
        EXPECT_TRUE(probe_scene.water_px >= 2500);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 13) {
                env.clock.now += 1200.0;
            }
            if (call_idx == 1) {
                // 帧 1 左弯，令航向朝左 (heading ≈ ±π)
                Image img = make_vertical_white_line_frame(env.mapper, 0, 14, true);
                img.fill_rect_bgr({420, 110, 440, 220}, 100, 150, 65);
                return Result<Image>::success(std::move(img));
            }
            // 帧 2-8 静止（顶树触发 reseat 后仍停滞 -> 进入无水侧正交绕障）；帧 9+ 绕开障碍恢复位移
            const int shift_x = (call_idx <= 8) ? 0 : (call_idx - 8) * 14;
            return Result<Image>::success(make_pond_north_horiz(call_idx, shift_x));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(env.has_log("reseat"));
        EXPECT_TRUE(env.has_log("无水侧正交绕障"));
        // 绕障摇杆动作应指向无水南侧 (y > center.y + 40)，绝不向北 (y < center.y - 60) 冲入池塘
        bool saw_dry_south_sidestep = false;
        for (const auto& ev : env.backend.events) {
            if (ev.contact == 0 && ev.kind == 'M' && ev.y > center.y + 40) {
                saw_dry_south_sidestep = true;
            }
        }
        EXPECT_TRUE(saw_dry_south_sidestep);
    }

    // 3c. 自愈彻底耗尽仍无任何位移 -> 有界安全停机，返回 pond_movement_stalled 与完整诊断摘要，全部触控释放。
    {
        PondTestEnv env(BackendMode::Shizuku);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img = make_vertical_white_line_frame(env.mapper, 0, 0, false);
            img.fill_rect_bgr({310, 180 + (call_idx % 5) * 26, 16, 16}, 215, 215, 215);
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("pond_movement_stalled"));
        EXPECT_EQ(env.touch.active_count(), 0);
        EXPECT_TRUE(res.message.find("摇杆重按(1次)") != std::string::npos);
        EXPECT_TRUE(res.message.find("无水侧正交绕障") != std::string::npos);
        EXPECT_TRUE(res.message.find("elapsed_ms=") != std::string::npos);
        EXPECT_TRUE(env.frames.calls <= 20);
    }
}

// P1: inland_seg 在 "auto" + 低核预算 (<=1 核) 且存在 inland_seg_int8.onnx 时优先 INT8；显式 fp32 仍 100% 尊重。
PETIT_TEST(P1_AutoLowCoreInlandSegPrefersInt8AndRespectsExplicitFp32) {
    const fs::path repo_res = resolve_repo_resource_dir();
    const fs::path fp32_path = repo_res / "model/inland/inland_seg_v7.onnx";
    const fs::path int8_path = repo_res / "model/inland/inland_seg_v7_int8.onnx";
    if (!OrtRuntime::instance().available() || !fs::is_regular_file(fp32_path) || !fs::is_regular_file(int8_path)) {
        return;
    }

    const ResourceResolver resolver(repo_res, fs::path{});

    // 1. "auto" + budget == 1 (2 核设备硬封顶 <=50%) -> 优先选中 inland_seg_v7_int8.onnx
    {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
        opts.inland_seg_precision = "auto";
        opts.enable_beach_seg = false;
        opts.load_beachcombing_detectors = false;
        std::vector<std::string> warnings;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts, &warnings));
        EXPECT_TRUE(bundle.inland_seg.ready());
        EXPECT_EQ(bundle.inland_seg.intra_threads(), 1);
        const auto& rep = bundle.load_report().inland_seg;
        EXPECT_EQ(rep.requested, ModelPrecision::Auto);
        const bool old_host_opset =
            rep.fell_back && rep.fallback_reason == "ort_load_failed" &&
            rep.load_error.find("ai.onnx.ml") != std::string::npos;
        if (!old_host_opset) {
            EXPECT_FALSE(rep.fell_back);
            EXPECT_EQ(rep.filename, std::string("inland_seg_v7_int8.onnx"));
            EXPECT_EQ(rep.resolved, ModelPrecision::Int8);
        }
    }

    // 2. 用户显式 "fp32" + budget == 1 -> 100% 尊重用户配置，加载 inland_seg_v7.onnx
    {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
        opts.inland_seg_precision = "fp32";
        opts.enable_beach_seg = false;
        opts.load_beachcombing_detectors = false;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_TRUE(bundle.inland_seg.ready());
        const auto& rep = bundle.load_report().inland_seg;
        EXPECT_FALSE(rep.fell_back);
        EXPECT_EQ(rep.requested, ModelPrecision::Fp32);
        EXPECT_EQ(rep.resolved, ModelPrecision::Fp32);
        EXPECT_EQ(rep.filename, std::string("inland_seg_v7.onnx"));
    }

    // 3. "auto" + 高核预算 (budget == 4) -> 保持 FP32
    {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/0);
        opts.inland_seg_precision = "auto";
        opts.enable_beach_seg = false;
        opts.load_beachcombing_detectors = false;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_TRUE(bundle.inland_seg.ready());
        const auto& rep = bundle.load_report().inland_seg;
        EXPECT_FALSE(rep.fell_back);
        EXPECT_EQ(rep.requested, ModelPrecision::Auto);
        EXPECT_EQ(rep.resolved, ModelPrecision::Fp32);
        EXPECT_EQ(rep.filename, std::string("inland_seg_v7.onnx"));
    }

    // 4. "auto" + budget == 1 但资源包仅含 FP32（无 INT8）-> 无感加载 FP32 且不标 fell_back
    {
        ScopedTempDir tmp("fp32_only");
        const fs::path dst_dir = tmp.path / "resource/model/inland";
        std::error_code ec;
        fs::create_directories(dst_dir, ec);
        fs::copy_file(fp32_path, dst_dir / "inland_seg_v7.onnx", fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec);

        const ResourceResolver fp32_only_res(tmp.path / "resource", fs::path{});
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
        opts.inland_seg_precision = "auto";
        opts.enable_beach_seg = false;
        opts.load_beachcombing_detectors = false;
        std::vector<std::string> warnings;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(fp32_only_res, opts, &warnings));
        EXPECT_TRUE(bundle.inland_seg.ready());
        const auto& rep = bundle.load_report().inland_seg;
        EXPECT_FALSE(rep.fell_back);
        EXPECT_EQ(rep.requested, ModelPrecision::Auto);
        EXPECT_EQ(rep.resolved, ModelPrecision::Fp32);
        EXPECT_EQ(rep.filename, std::string("inland_seg_v7.onnx"));
        EXPECT_TRUE(warnings.empty());
    }

    // 5. 宿主机 ORT 兼容无 opset 限制的端到端校验：当合法 inland_seg_v7_int8.onnx 可被 ORT 加载时，
    //    "auto" + budget == 1 零回退直接就绪 inland_seg_v7_int8.onnx（resolved=Int8, requested=Auto）；
    //    同时验证 "fp32" + budget == 1 与 "auto" + budget == 4 均精确选 FP32。
    {
        ScopedTempDir tmp("host_int8_direct");
        const fs::path dst_dir = tmp.path / "resource/model/inland";
        std::error_code ec;
        fs::create_directories(dst_dir, ec);
        fs::copy_file(fp32_path, dst_dir / "inland_seg_v7.onnx", fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec);
        fs::copy_file(int8_path, dst_dir / "inland_seg_v7_int8.onnx", fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec);

        const ResourceResolver both_res(tmp.path / "resource", fs::path{});
        CoastalAiBundle bundle_low;
        CoastalAiLoadOptions opts_low{};
        opts_low.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
        opts_low.inland_seg_precision = "auto";
        opts_low.enable_beach_seg = false;
        opts_low.load_beachcombing_detectors = false;
        std::vector<std::string> warnings;
        EXPECT_TRUE(bundle_low.load_from_resolver_with_options(both_res, opts_low, &warnings));
        EXPECT_TRUE(bundle_low.inland_seg.ready());
        const auto& rep_low = bundle_low.load_report().inland_seg;
        EXPECT_FALSE(rep_low.fell_back);
        EXPECT_EQ(rep_low.requested, ModelPrecision::Auto);
        EXPECT_EQ(rep_low.resolved, ModelPrecision::Int8);
        EXPECT_EQ(rep_low.filename, std::string("inland_seg_v7_int8.onnx"));
        EXPECT_EQ(rep_low.intra_threads, 1);
        EXPECT_TRUE(warnings.empty());
    }
}

// 可选离线脱敏真机复现帧钩子（通过环境变量喂入本地临时转换 PNG，不向仓库提交任何用户图片）。
PETIT_TEST(OptionalRealDeviceReproFramesViaEnvHook) {
    const char* f13_env = std::getenv("PETIT_POND_REPRO_FRAME13_PNG");
    const char* f14_env = std::getenv("PETIT_POND_REPRO_FRAME14_PNG");
    if ((f13_env == nullptr || f13_env[0] == '\0') && (f14_env == nullptr || f14_env[0] == '\0')) {
        return;
    }
    if (!OrtRuntime::instance().available()) {
        return;
    }
    const ResourceResolver resolver(resolve_repo_resource_dir(), fs::path{});
    CoastalAiBundle bundle;
    CoastalAiLoadOptions opts{};
    opts.inference = InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
    opts.inland_seg_precision = "auto";
    opts.enable_beach_seg = false;
    opts.load_beachcombing_detectors = false;
    EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
    EXPECT_TRUE(bundle.inland_seg.ready());
    const CoordMapper mapper(1280, 720);

    if (f13_env != nullptr && f13_env[0] != '\0') {
        const auto loaded = load_png_file(fs::path(f13_env));
        EXPECT_TRUE(loaded.ok());
        const auto scene = detail::segment_pond_scene(loaded.value.view(), mapper, &bundle.inland_seg, true);
        const auto obs = observe_route(
            loaded.value.view(), mapper, kUp, "white_line", {}, 720, 420, 960,
            false, false, scene.white_line_mask.view(), scene.water.mask_small.view(), scene.soil_mask.view(), true);
        const auto& rep = bundle.load_report().inland_seg;
        std::cout << "[repro-f13] inland_seg=" << rep.filename
                  << " resolved=" << model_precision_to_string(rep.resolved)
                  << " fell_back=" << (rep.fell_back ? 1 : 0)
                  << " reason=" << rep.fallback_reason
                  << " status=" << static_cast<int>(obs.status)
                  << " ang_deg=" << (obs.angle * 180.0 / std::numbers::pi) << "\n";
        // 修复前为 Lost，修复长服饰 177px 桥接后直接恢复 Follow！
        EXPECT_EQ(obs.status, RouteStatus::Follow);
    }

    if (f14_env != nullptr && f14_env[0] != '\0') {
        const auto loaded = load_png_file(fs::path(f14_env));
        EXPECT_TRUE(loaded.ok());
        const auto scene = detail::segment_pond_scene(loaded.value.view(), mapper, &bundle.inland_seg, true);
        const Image fused = fuse_inland_white_line_mask(
            loaded.value.view(), scene.white_line_mask.view(), scene.water.mask_small.view(),
            &mapper, true, scene.soil_mask.view());
        const auto gb = guide_back_to_line(
            loaded.value.view(), mapper, LineObservation{}, std::numbers::pi,
            "white_line", {}, 720, 420, 960, fused.view());
        std::cout << "[repro-f14] inland_seg=" << bundle.load_report().inland_seg.filename
                  << " fused_px=" << count_nonzero(fused.view())
                  << " gb_found=" << (gb.has_value() ? 1 : 0) << "\n";
        EXPECT_TRUE(count_nonzero(fused.view()) > 1000);
    }
}

// 审计回归 HIGH-2: 正常 90° 左弯冲过头 65px 经反向 guide_back 退回弯角（或退至弯前 30px），
// 绝不把正常 90° 弯角误判成受阻并 180° 原路倒车。
PETIT_TEST(P0_Audit_Normal90CornerOvershoot65PxDoesNotReverse180) {
    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");

    // 场景 A：冲过 90° 弯角 65px -> guide_back 向南退回弯角处 -> 正常左拐不倒车。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        const Point center = VirtualJoystick(env.touch, env.mapper, env.clock).center();
        auto make_corner_at_dy = [&](int shift_y, int corner_dy_from_feet) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, 0, shift_y);
            const int cy = feet.y + corner_dy_from_feet;
            // 南侧来路（竖直向下）+ 90° 左拐弯臂（水平向左 280px）
            img.fill_rect_bgr({feet.x - 38, cy, 76, 680 - cy}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 300, cy - 38, 338, 76}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 5, cy, 10, 680 - cy}, 235, 235, 235);
            img.fill_rect_bgr({feet.x - 290, cy - 5, 295, 10}, 235, 235, 235);
            return img;
        };
        int events_before_return = 0;
        int events_after_turn = 0;
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 7) {
                env.clock.now += 1200.0;
            }
            if (call_idx == 1) {
                return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, 14, false));
            }
            if (call_idx == 2) {
                // 冲过弯角北侧 65px（超 Track 58px 且 <85px 拒 reacquire -> guide_back 向南退回）
                return Result<Image>::success(make_corner_at_dy(28, +65));
            }
            if (call_idx == 3) {
                events_before_return = static_cast<int>(env.backend.events.size());
                // 退回至弯角处 (dy=-15)：observe_route 正常识别左弯
                return Result<Image>::success(make_corner_at_dy(14, -15));
            }
            if (call_idx == 4) {
                events_after_turn = static_cast<int>(env.backend.events.size());
            }
            // 帧 4+：顺着左弯臂继续向左前行
            Image h(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(h, (call_idx - 3) * 14, 14);
            h.fill_rect_bgr({160, feet.y - 38, 960, 76}, 43, 85, 132);
            h.fill_rect_bgr({160, feet.y - 5, 960, 10}, 235, 235, 235);
            return Result<Image>::success(std::move(h));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(env.has_log("安全回线引导"));
        EXPECT_FALSE(env.has_log("基于当前真实白线重估有效航向"));
        // 帧 3 末次目标位（跳过 drive_cruise 8ms 弧线过渡中点）必落在左侧，且帧 4+ 全部推进严格向左绝不向南倒车。
        EXPECT_TRUE(events_after_turn > events_before_return);
        bool frame3_ended_left = false;
        for (int i = events_after_turn - 1; i >= events_before_return; --i) {
            const auto& ev = env.backend.events[static_cast<std::size_t>(i)];
            if (ev.contact == 0 && ev.kind == 'M') {
                frame3_ended_left = (ev.x < center.x - 50 && ev.y <= center.y + 30);
                break;
            }
        }
        EXPECT_TRUE(frame3_ended_left);
        bool turned_left_after_return = false;
        bool reversed_south_after_return = false;
        for (int i = events_after_turn; i < static_cast<int>(env.backend.events.size()); ++i) {
            const auto& ev = env.backend.events[static_cast<std::size_t>(i)];
            if (ev.contact == 0 && ev.kind == 'M') {
                if (ev.x < center.x - 50) turned_left_after_return = true;
                if (ev.y > center.y + 60) reversed_south_after_return = true;
            }
        }
        EXPECT_TRUE(turned_left_after_return);
        EXPECT_FALSE(reversed_south_after_return);
    }

    // 场景 B：冲过弯角 65px 后退到弯角前 55px（route.heading 仍朝北、bend=true，但前向半平面存在 90° 左弯臂）-> 不倒车。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        const Point center = VirtualJoystick(env.touch, env.mapper, env.clock).center();
        auto make_corner_at_dy = [&](int shift_y, int corner_dy_from_feet) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, 0, shift_y);
            const int cy = feet.y + corner_dy_from_feet;
            img.fill_rect_bgr({feet.x - 38, cy, 76, 680 - cy}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 300, cy - 38, 338, 76}, 43, 85, 132);
            img.fill_rect_bgr({feet.x - 5, cy, 10, 680 - cy}, 235, 235, 235);
            img.fill_rect_bgr({feet.x - 290, cy - 5, 295, 10}, 235, 235, 235);
            return img;
        };
        int events_before_return = 0;
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 7) {
                env.clock.now += 1200.0;
            }
            if (call_idx == 1) {
                return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, 14, false));
            }
            if (call_idx == 2) {
                return Result<Image>::success(make_corner_at_dy(28, +65));
            }
            if (call_idx == 3) {
                events_before_return = static_cast<int>(env.backend.events.size());
                // 退到弯角南侧 55px：route.heading 仍为 -π/2，far 落入左弯臂 -> bend=true，但前向续臂存在！
                return Result<Image>::success(make_corner_at_dy(14, -55));
            }
            return Result<Image>::success(make_corner_at_dy(14 + (call_idx - 3) * 14, -15));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_FALSE(env.has_log("基于当前真实白线重估有效航向"));
        bool reversed_south_after_return = false;
        for (int i = events_before_return; i < static_cast<int>(env.backend.events.size()); ++i) {
            const auto& ev = env.backend.events[static_cast<std::size_t>(i)];
            if (ev.contact == 0 && ev.kind == 'M' && ev.y > center.y + 60) {
                reversed_south_after_return = true;
            }
        }
        EXPECT_FALSE(reversed_south_after_return);
    }
}

// 审计回归 HIGH-1: 同位拉锯正交绕障严格受单次与 kMaxPondObstacleBypassSteps 有界上限约束，且全候选角逐一过水体守卫。
PETIT_TEST(P0_Audit_PingPongBypassStrictlyBoundedAndWaterSafe) {
    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");

    // 场景 A：同位拉锯触发正交绕障且相反方向涉水 (!alt_dry)，后续仍反复停在原受阻 Follow 帧 -> 绝不死循环，严格有界收敛。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        auto make_h = [&](int shift_x, int lx, int rx, bool right_water_block) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, shift_x, 0);
            img.fill_rect_bgr({lx, feet.y - 38, std::max(1, rx - lx), 76}, 43, 85, 132);
            img.fill_rect_bgr({lx, feet.y - 5, std::max(1, rx - lx), 10}, 235, 235, 235);
            if (right_water_block) {
                // 紧贴脚右侧 14..27px 放置池塘水域，使 alt_dry == false，强制走拉锯绕障分支
                img.fill_rect_bgr({feet.x + 12, feet.y - 110, 260, 220}, 100, 150, 65);
            }
            return img;
        };
        auto make_tree_blocked = [&](int shift_x) {
            Image blocked = make_h(shift_x, feet.x + 80, 1160, false);
            blocked.fill_rect_bgr({260, 180, 365, 290}, 100, 150, 65);
            blocked.fill_rect_bgr({310, 500, 24, 24}, 210, 210, 210);
            return blocked;
        };
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 30) {
                env.clock.now += 1200.0;
            }
            if (call_idx == 1) return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, 14, true));
            if (call_idx == 2) return Result<Image>::success(make_h(28, 160, 1120, false));
            if (call_idx == 3) return Result<Image>::success(make_tree_blocked(28));     // 第 1 次撞树 -> 右回线
            if (call_idx == 4) return Result<Image>::success(make_h(42, 160, 1160, false));
            if (call_idx == 5) return Result<Image>::success(make_tree_blocked(42));     // 1 步后再次撞树 -> ping_pong=1
            // 帧 6+：回到 Follow 但右侧涉水 (!alt_dry)，左侧仍为 blocked_heading；仅允许 1 次有界绕障，之后必安全停机！
            return Result<Image>::success(make_h(42 + (call_idx - 5) * 14, 160, 1160, true));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("pond_route_lost"));
        EXPECT_TRUE(env.has_log("切入无水侧正交绕障避免 180° 拉锯"));
        int bypass_warn_count = 0;
        for (const auto& l : env.logs) {
            if (l.find("切入无水侧正交绕障避免 180° 拉锯") != std::string::npos) {
                ++bypass_warn_count;
            }
        }
        EXPECT_EQ(bypass_warn_count, 1);
        EXPECT_TRUE(env.frames.calls <= 18);
    }

    // 场景 B：候选角 ±1.35 与 ±π/2 均涉水、仅 ±1.15 干燥时，严禁回退到未校验的 ±π/2 误触发 pond_water_ahead。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        auto make_narrow_dry_diag = [&](int call_idx, int shift_x) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            paint_high_texture_grass(img, shift_x, 0);
            // 北侧 (y=100..398) 水域 + 正南 (x=632..760, y=430..620) 水域覆盖 ±1.35 与 ±π/2，仅左南斜角 (-1.15 rad 相对 π) 干燥！
            img.fill_rect_bgr({420, 100, 440, 298}, 100, 150, 65);
            img.fill_rect_bgr({632, 430, 180, 180}, 100, 150, 65);
            // 水平白线（沿 x 轴）
            img.fill_rect_bgr({160, feet.y - 38, 960, 76}, 43, 85, 132);
            img.fill_rect_bgr({160, feet.y - 5, 960, 10}, 235, 235, 235);
            img.fill_rect_bgr({310, 500 + (call_idx % 3) * 24, 18, 18}, 180 + (call_idx % 3) * 25, 180, 180);
            return img;
        };
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 13) {
                env.clock.now += 1200.0;
            }
            if (call_idx == 1) {
                return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, 14, true));
            }
            const int shift_x = (call_idx <= 8) ? 0 : (call_idx - 8) * 14;
            return Result<Image>::success(make_narrow_dry_diag(call_idx, shift_x));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.error_code != std::string("pond_water_ahead"));
        EXPECT_TRUE(env.has_log("无水侧正交绕障"));
    }
}

// 审计回归 MEDIUM-1 & MEDIUM-2:
// 1) check_offtrack_reacquire 触发后同步清零 stable_follow_ticks，不衔接旧航向盲目 canopy_coasting；
// 2) reseat 延后至遮挡/HUD/水体守卫之后，HUD 遮挡或前方临水时绝不盲按 reseat。
PETIT_TEST(P0_Audit_ReacquireClearsStableFollowAndReseatRespectsHudAndWater) {
    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false})");

    // 1. check_offtrack_reacquire 触发后紧跟纯 Lost（仍有远端路上下文），因 stable_follow_ticks 已清零绝不触发 canopy_coasting。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx <= 2) {
                return Result<Image>::success(make_vertical_white_line_frame(env.mapper, 0, call_idx * 14, false));
            }
            if (call_idx == 3) {
                // 冲出 90° 弯角 -> 触发 check_offtrack_reacquire
                Image corner(1280, 720, PixelFormat::BGR24, 0);
                paint_high_texture_grass(corner, 0, call_idx * 14);
                const int arm_y = feet.y - 108;
                corner.fill_rect_bgr({330, arm_y - 38, 340, 76}, 43, 85, 132);
                corner.fill_rect_bgr({350, arm_y - 5, 300, 10}, 235, 235, 235);
                return Result<Image>::success(std::move(corner));
            }
            // 帧 4+：脚下无白线且仅顶部边缘有碎片（无法回线也无法 reacquire），验证绝不错误触发 canopy_coasting
            Image lost_img = make_vertical_white_line_frame(env.mapper, 0, call_idx * 14, false);
            lost_img.fill_rect_bgr({feet.x - 140, 260, 280, 280}, 28, 88, 52);
            // 屏蔽底部让 guide_back 超距/不触发，若 stable_follow_ticks 未清零则会在这里误触发 canopy_coasting！
            lost_img.fill_rect_bgr({feet.x - 140, 540, 280, 180}, 28, 88, 52);
            return Result<Image>::success(std::move(lost_img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        (void)res;
        EXPECT_TRUE(env.has_log("拐弯冲出草地脱线重获"));
        EXPECT_FALSE(env.has_log("前向防落水短惯性滑步"));
    }

    // 2. 第 3 帧 NoProgress 恰逢前方出现真鱼塘水面时，严禁原地 reseat 盲推入水，直接安全转入绕障或停机。
    {
        PondTestEnv env(BackendMode::Shizuku);
        const Point feet = route_feet(env.mapper);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 12) {
                env.clock.now += 1200.0;
            }
            Image img = make_vertical_white_line_frame(env.mapper, 0, (call_idx <= 4) ? 0 : (call_idx - 4) * 14, false);
            img.fill_rect_bgr({310, 180 + (call_idx % 4) * 26, 16, 16}, 210, 210, 210);
            if (call_idx == 4) {
                // 第 3 次 NoProgress 帧正前方 14-27px (y=380..412) 出现真实鱼塘水面！
                img.fill_rect_bgr({feet.x - 180, 180, 360, 232}, 100, 150, 65);
            }
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_FALSE(env.has_log("reseat"));
        EXPECT_TRUE(env.has_log("无水侧正交绕障"));
    }

    // 3. 第 3 帧 NoProgress 恰逢主界面 HUD 被遮挡时，不执行 reseat，按安全遮挡守卫停机/恢复。
    {
        PondTestEnv env(BackendMode::Shizuku);
        env.hud.idle_fn = [&]() { return env.frames.calls < 4; };
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img = make_vertical_white_line_frame(env.mapper, 0, 0, false);
            img.fill_rect_bgr({310, 180 + (call_idx % 4) * 26, 16, 16}, 210, 210, 210);
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(env.has_log("reseat"));
        EXPECT_EQ(env.touch.active_count(), 0);
    }
}

// 回归验证：移除单帧 pond_water_ahead 8 秒致命误停。
// 1) 前方紧贴水缘但干燥侧存在可走切线角时，自动向干燥侧切线微调避让并继续巡逻，绝不报 pond_water_ahead；
// 2) 前方与两侧均被水缘包围且原地卡停（模拟空气墙）时，绝不报 pond_water_ahead，统一由 pond_movement_stalled 兜底。
PETIT_TEST(P0_PondWaterAheadRemovedUsesTangentAvoidAndStallFallback) {
    const auto cfg = PondFishingConfig::from_json(
        R"({"enable_sprint":false,"patrol_minutes":5,"use_onnx":false,"auto_lock_pitch":false})");

    // 构造连续无断口的垂直白线（cx = feet.x - 42 = 598，距脚 42px <= 58px 稳定命中唯一 Follow 臂）：
    // - 脚底 (640,420) 朝向远环点 (598,317) 产生 angle ≈ -1.958 rad；
    // - 右侧鱼塘水面 {624..1044, 120..412} 距白线 21px（保留完整右侧耕土夹心与 road_pad 间隔），
    //   同时精确覆盖脚前 14/27px (635,407)/(630,395)，左侧干燥，必然触发干燥侧切线微调避让。
    auto make_water_edge_frame = [](const CoordMapper& mapper, int shift_y) {
        Image img = make_vertical_white_line_frame(mapper, -42, shift_y, false);
        const Point feet = route_feet(mapper);
        img.fill_rect_bgr({feet.x - 16, 120, 420, 292}, 100, 150, 65);
        return img;
    };

    // 1. 路线前方右侧紧贴鱼塘水缘、左侧干燥 -> 切线微调避让顺利推进，绝不触发 pond_water_ahead。
    {
        PondTestEnv env(BackendMode::Shizuku);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            if (call_idx >= 12) {
                env.clock.now += 1200.0;
            }
            return Result<Image>::success(make_water_edge_frame(env.mapper, call_idx * 14));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.error_code != std::string("pond_water_ahead"));
        EXPECT_TRUE(env.has_log("干燥侧切线微调避让"));
    }

    // 2. 前方紧贴水缘且全屏背景原地静止（模拟岸边空气墙卡停）-> 绝不报 pond_water_ahead，统一由 pond_movement_stalled 兜底。
    {
        PondTestEnv env(BackendMode::Shizuku);
        env.frames.hook = [&](int call_idx) -> Result<Image> {
            Image img = make_water_edge_frame(env.mapper, 0);
            // 仅刷新一个小色块防 pond_frame_unverified，同时整屏高纹理草地 0 位移触发停滞自愈直至收敛。
            img.fill_rect_bgr({310, 180 + (call_idx % 4) * 26, 16, 16}, 210, 210, 210);
            return Result<Image>::success(std::move(img));
        };
        const auto res = run_pond_fishing(env.ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.error_code != std::string("pond_water_ahead"));
        EXPECT_EQ(res.error_code, std::string("pond_movement_stalled"));
        EXPECT_EQ(env.touch.active_count(), 0);
    }
}

PETIT_TEST(P0_TopDownNearCircularWhiteRingDetectedOnDarkPondWater) {
    // 验证 auto_lock_pitch=true 俯视角下水面近正圆白环（ar=0.94, rx=52）能被 BobberDetector 检出（修复 aim_cancelled）。
    constexpr int kW = 1280;
    constexpr int kH = 720;
    Image frame(kW, kH, PixelFormat::BGR24, 0);
    // 深绿内陆鱼塘水面底色 (B=58, G=92, R=44)
    frame.fill_rect_bgr({0, 0, kW, kH}, 58, 92, 44);

    // 构造 30x38 合成浮标中心模板（暗底亮十字浮标）并贴到 (640, 280)
    Image tpl(30, 38, PixelFormat::BGR24, 0);
    tpl.fill_rect_bgr({0, 0, 30, 38}, 58, 92, 44);
    tpl.fill_rect_bgr({12, 6, 6, 26}, 245, 245, 245);
    tpl.fill_rect_bgr({7, 15, 16, 6}, 245, 245, 245);

    const int cx = 640;
    const int cy = 280;
    for (int y = 0; y < tpl.height(); ++y) {
        for (int x = 0; x < tpl.width(); ++x) {
            const std::uint8_t* src = tpl.ptr(x, y);
            std::uint8_t* dst = frame.ptr(cx - 15 + x, cy - 19 + y);
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }

    // 在 (cx, cy + 4) 绘制俯视角近正圆实线白环（rx=52, ry=49 -> ar≈0.942）
    constexpr double kPi = 3.14159265358979323846;
    const double rx = 52.0;
    const double ry = 49.0;
    const double rcy = static_cast<double>(cy) + 4.0;
    for (int i = 0; i < 360; ++i) {
        const double a = (2.0 * kPi * i) / 360.0;
        const int px = static_cast<int>(std::lround(cx + rx * std::cos(a)));
        const int py = static_cast<int>(std::lround(rcy + ry * std::sin(a)));
        frame.fill_rect_bgr({px - 1, py - 1, 3, 3}, 250, 250, 250);
    }

    BobberDetector det;
    det.set_templates(tpl, tpl);
    CoordMapper mapper(kW, kH);
    const BobberHit hit = det.detect(frame.view(), mapper, Point{cx, cy}, nullptr, /*use_onnx=*/false);
    EXPECT_TRUE(hit.state == BobberState::Hit);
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
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";
    return failed == 0 ? 0 : 1;
}
