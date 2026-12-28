#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "aim_r24_test_support.hpp"
#include "petit/food_vision.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/services/eat_service.hpp"
#include "tasks/fishing/aim/aim_r24_guards.hpp"

namespace {

using namespace petit;
using namespace petit::aim_test_support;

// Run 82 测试 1：clamped / dashed / 超时退出均沿原 contact 0 分段单调靠近 cancel_pt，
// 确认 cancel_pt 红球帧后才 up(0)，恢复 is_idle_hud 时 0 次调用收竿。
PETIT_TEST(Run82_CancelDragToRedZone_ClampedDashedTimeout_ZeroRetract) {
    BobberHookResetGuard hook_guard;

    enum class ExitKind { Clamped, Dashed, Timeout };
    for (ExitKind kind : {ExitKind::Clamped, ExitKind::Dashed, ExitKind::Timeout}) {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        const Point cancel_pt = mapper.point("cast_cancel");
        EXPECT_EQ(cancel_pt, (Point{1136, 360}));
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target =
            (kind == ExitKind::Clamped) ? Point{640, 120}
            : (kind == ExitKind::Timeout) ? Point{670, 320}
                                          : Point{640, 320};
        const Point bob_pt =
            (kind == ExitKind::Clamped) ? Point{640, 500}
            : (kind == ExitKind::Timeout) ? Point{640, 320}
                                          : Point{644, 322};
        bool reached_cancel_pt = false;
        int cancel_red_frames_drawn = 0;
        double cancel_red_ts = -1.0;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_miss_ai_bobber(bob_pt);
            });

        auto live_fish = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 72.0;
            return std::vector<FishShadow>{f};
        };

        LambdaHudProbe hud([&]() {
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "up") return true;
            }
            return false;
        });

        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(155, 110, 40);
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move" &&
                    std::hypot(static_cast<double>(ev.x - cancel_pt.x),
                               static_cast<double>(ev.y - cancel_pt.y)) <= 6.0) {
                    reached_cancel_pt = true;
                }
            }
            if (reached_cancel_pt) {
                ++cancel_red_frames_drawn;
                // 第 2 帧再亮出 cancel_pt 红球，验证 Step C 确在等到红球帧之后才抬指
                if (cancel_red_frames_drawn >= 2) {
                    draw_filled_circle(img, cancel_pt.x, cancel_pt.y, 26, 25, 30, 235);
                    if (cancel_red_ts < 0.0) cancel_red_ts = clock.now_s();
                }
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;

        const double timeout_s = (kind == ExitKind::Timeout) ? 0.32 : 2.8;
        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, timeout_s, true, true, OceanSide::None, false, {},
            live_fish, std::nullopt, CastStrategy::V040Adaptive);

        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_EQ(guard.active_count(), 0);
        if (kind == ExitKind::Clamped) {
            EXPECT_EQ(ar.status, AimCastStatus::Clamped);
            EXPECT_TRUE(ar.clamped);
        } else if (kind == ExitKind::Dashed) {
            EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
            EXPECT_TRUE(ar.dashed_aborted);
        } else {
            EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
            EXPECT_FALSE(ar.dashed_aborted);
        }

        // 核验：存在 >=3 段单调逼近 cancel_pt 的 contact=0 拖拽，在红球确认帧之后才 up(0)，且 up 后 0 次收竿
        std::vector<TouchEvent> pre_up_moves;
        double up_ts = -1.0;
        int post_up_taps = 0;
        for (const auto& ev : touch.events) {
            EXPECT_EQ(ev.contact, 0);
            if (up_ts < 0.0) {
                if (ev.op == "move") pre_up_moves.push_back(ev);
                if (ev.op == "up") up_ts = ev.ts;
            } else if (ev.op == "click" || ev.op == "down") {
                ++post_up_taps;
            }
        }
        EXPECT_TRUE(reached_cancel_pt);
        EXPECT_TRUE(cancel_red_ts > 0.0);
        EXPECT_TRUE(up_ts >= cancel_red_ts);
        EXPECT_EQ(post_up_taps, 0);
        EXPECT_TRUE(pre_up_moves.size() >= 3u);
        const std::size_t n = pre_up_moves.size();
        const double d0 = std::hypot(pre_up_moves[n - 3].x - cancel_pt.x, pre_up_moves[n - 3].y - cancel_pt.y);
        const double d1 = std::hypot(pre_up_moves[n - 2].x - cancel_pt.x, pre_up_moves[n - 2].y - cancel_pt.y);
        const double d2 = std::hypot(pre_up_moves[n - 1].x - cancel_pt.x, pre_up_moves[n - 1].y - cancel_pt.y);
        EXPECT_TRUE(d0 > d1);
        EXPECT_TRUE(d1 > d2);
        EXPECT_TRUE(d2 <= 2.0);
    }
}

// Run 82 测试 2：never_saw_reticle 严禁向上拖滑（防抬镜看天），直接 up(0)
PETIT_TEST(Run82_NeverSawReticle_ForbidsUpwardDrag_DirectLift) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.state = BobberState::None;
            return bh;
        });

    LambdaHudProbe hud([]() { return true; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.06);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 240}, 0.20, 0.18, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_EQ(guard.active_count(), 0);

    int move_cnt = 0;
    int up_cnt = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "move") ++move_cnt;
        if (ev.op == "up") ++up_cnt;
    }
    EXPECT_EQ(move_cnt, 0);
    EXPECT_EQ(up_cnt, 1);
}

// Run 82 测试 3：强红球（>=500px）免拖直抬 vs 边缘弱红球（<500px）仍拖入 cancel_pt 确认后抬指
PETIT_TEST(Run82_StrongKnobRedExemptVsWeakEdgeRedDragToCancel) {
    BobberHookResetGuard hook_guard;

    // Subcase A: 强红球 (r=28 -> ~2463px >= 500px) -> 0 次拖拽直接 up(0)
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        const Point c = mapper.cast_stick_center();
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        petit::detail::set_bobber_detect_test_hook(
            [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.state = BobberState::None;
                return bh;
            });

        LambdaHudProbe hud([]() { return true; });
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(155, 110, 40);
            draw_filled_circle(img, c.x, c.y, 28, 25, 30, 235);
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 260}, 0.26, 2.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        int move_cnt = 0;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") ++move_cnt;
        }
        EXPECT_EQ(move_cnt, 0);
    }

    // Subcase B: 边缘弱红球 (r=12 -> ~450px < 500px) -> 必须拖入 cancel_pt 并确认 cancel_pt 红球后抬指，0 收竿
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        const Point c = mapper.cast_stick_center();
        const Point cancel_pt = mapper.point("cast_cancel");
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        int fidx = 0;
        bool reached_cancel = false;
        double cancel_red_ts = -1.0;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                if (fidx <= 1) {
                    return make_miss_ai_bobber(Point{640, 320});
                }
                BobberHit none{};
                none.state = BobberState::None;
                return none;
            });

        LambdaHudProbe hud([&]() {
            for (const auto& ev : touch.events) {
                if (ev.op == "up") return true;
            }
            return false;
        });

        LambdaFrames frames([&](int) {
            ++fidx;
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(155, 110, 40);
            for (const auto& ev : touch.events) {
                if (ev.op == "move" &&
                    std::hypot(ev.x - cancel_pt.x, ev.y - cancel_pt.y) <= 6.0) {
                    reached_cancel = true;
                }
            }
            if (fidx >= 2) {
                draw_filled_circle(img, c.x, c.y, 12, 25, 30, 235);
            }
            if (reached_cancel) {
                draw_filled_circle(img, cancel_pt.x, cancel_pt.y, 26, 25, 30, 235);
                if (cancel_red_ts < 0.0) cancel_red_ts = clock.now_s();
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 320}, 0.26, 2.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        EXPECT_TRUE(reached_cancel);
        EXPECT_TRUE(cancel_red_ts > 0.0);

        double up_ts = -1.0;
        int post_up_taps = 0;
        for (const auto& ev : touch.events) {
            if (up_ts < 0.0) {
                if (ev.op == "up") up_ts = ev.ts;
            } else if (ev.op == "click" || ev.op == "down") {
                ++post_up_taps;
            }
        }
        EXPECT_TRUE(up_ts >= cancel_red_ts);
        EXPECT_EQ(post_up_taps, 0);
    }
}

// Run 82 测试 4：拖入取消后仍 !is_idle_hud 时，补足 >=0.90s 触发单次收竿兜底
PETIT_TEST(Run82_CancelStillNotIdle_Waits900msAndSingleRetractFallback) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cancel_pt = mapper.point("cast_cancel");
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{640, 320});
        });

    double first_up_ts = -1.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && first_up_ts < 0.0) first_up_ts = ev.ts;
            if (first_up_ts >= 0.0 && (ev.op == "click" || ev.op == "down") &&
                (ev.ts - first_up_ts) >= 0.88) {
                return true;
            }
        }
        return false;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move" && std::hypot(ev.x - cancel_pt.x, ev.y - cancel_pt.y) <= 6.0) {
                draw_filled_circle(img, cancel_pt.x, cancel_pt.y, 26, 25, 30, 235);
                break;
            }
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 320}, 0.20, 0.45, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
    EXPECT_EQ(guard.active_count(), 0);

    double up_ts = -1.0;
    double retract_ts = -1.0;
    int retract_cnt = 0;
    for (const auto& ev : touch.events) {
        if (up_ts < 0.0) {
            if (ev.op == "up") up_ts = ev.ts;
        } else if (ev.op == "click" || ev.op == "down") {
            ++retract_cnt;
            if (retract_ts < 0.0) retract_ts = ev.ts;
        }
    }
    EXPECT_TRUE(up_ts > 0.0);
    EXPECT_EQ(retract_cnt, 1);
    EXPECT_TRUE((retract_ts - up_ts) >= 0.90 - 1e-6);
}

// Run 82 测试 5：should_stop() 时立即 up(0)，绝不拖滑至 cancel_pt
PETIT_TEST(Run82_ShouldStop_ImmediateLiftNoDrag) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    bool stop_now = false;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            stop_now = true;
            return make_miss_ai_bobber(Point{640, 320});
        });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.04);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.is_stopping = [&]() { return stop_now; };

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 320}, 0.20, 3.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_EQ(ar.status, AimCastStatus::Stopped);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_EQ(guard.active_count(), 0);

    int move_cnt = 0;
    int up_cnt = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "move") ++move_cnt;
        if (ev.op == "up") ++up_cnt;
    }
    EXPECT_EQ(move_cnt, 0);
    EXPECT_EQ(up_cnt, 1);
}

// Phase 3 测试 A：解锁全屏抛竿拖拽（突破 114px 视觉外圈，允许 >200px 拖拽）同时严守左侧 x>=500 安全线与 r<=420。
PETIT_TEST(Phase3_FullScreenDrag_Exceeds114pxAndClampsLeftSafeBoundary500) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 浮漂随触控左移平滑跟随，但目标极远 (160, 360) 驱动摇杆左拉突破 114px 并触碰 420px / x>=500 护栏。
    int cur_bob_x = 640;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            if (!touch.events.empty()) {
                for (auto it = touch.events.rbegin(); it != touch.events.rend(); ++it) {
                    if (it->op == "move") {
                        cur_bob_x = std::max(260, 640 + (it->x - cast_pt.x));
                        break;
                    }
                }
            }
            return make_miss_ai_bobber(Point{cur_bob_x, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 120;
        f.cy = 360;
        f.score = 78.0;
        return std::vector<FishShadow>{f};
    };
    LambdaHudProbe hud([]() { return true; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.04);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    (void)aim_and_cast_reticle_guarded(
        ctx, Point{120, 360}, 0.20, 1.5, true, true, OceanSide::None, false, {},
        live_fish, std::nullopt, CastStrategy::V040Adaptive);

    double max_r = 0.0;
    int min_x = 9999;
    for (const auto& ev : touch.events) {
        if (ev.op == "move") {
            max_r = std::max(max_r, std::hypot(ev.x - cast_pt.x, ev.y - cast_pt.y));
            min_x = std::min(min_x, ev.x);
        }
    }
    EXPECT_TRUE(max_r > 200.0);
    EXPECT_TRUE(max_r <= 425.0);
    EXPECT_TRUE(min_x >= 500);
    EXPECT_EQ(guard.active_count(), 0);
}

// Phase 3 测试 B：鱼塘透传 player_feet=(640,440) 且浮漂在北水 (640,220) 时，取消必须沿背水方向下拉回南岸，
// 严禁继续往北水 (1136,360) 甩空竿，在 cast_pt 确认红球后零收竿极速退出。
PETIT_TEST(Phase3_PondDryShoreCancel_PullsSouthOntoLandInsteadOfNorthWater) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 水域在北 (y < 410)，南岸陆地在 y >= 410。
    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 102; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{640, 220});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 220;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    bool saw_south_cancel_drag = false;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "move" && ev.y >= cast_pt.y + 100) {
                saw_south_cancel_drag = true;
            }
        }
        if (saw_south_cancel_drag) {
            // 视觉摇杆红球始终位于 cast_pt 周边（模拟实机蓝球变红球）
            draw_filled_circle(img, cast_pt.x, cast_pt.y + 95, 24, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 220}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 440});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(saw_south_cancel_drag);
    EXPECT_EQ(guard.active_count(), 0);

    // 验证抬指前最后一记拖拽方向向下（y > cast_pt.y），绝未上拖至北水 (1136, 360)，且抬指后 0 次收竿。
    int last_pre_up_y = -1;
    bool seen_up = false;
    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (!seen_up) {
            if (ev.op == "move") last_pre_up_y = ev.y;
            if (ev.op == "up") seen_up = true;
        } else if (ev.op == "click" || ev.op == "down") {
            ++post_up_taps;
        }
    }
    EXPECT_TRUE(last_pre_up_y > cast_pt.y + 100);
    EXPECT_EQ(post_up_taps, 0);
}

// Run 86 测试 1：摇杆外缘红球（圆心偏 122px、外缘 148px）完整检出，且动态干岸取消时若已处强红球态不反向拖回水面
PETIT_TEST(Run86_OuterKnobRedAt148px_DetectedAndPreCancelSkipsDragIntoWater) {
    BobberHookResetGuard hook_guard;
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();

    // 1. 单元测试：红球中心在 (cast_pt.x - 122, cast_pt.y - 6)，外缘达 148px（旧 128px 半径截半漏检）
    {
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        draw_filled_circle(img, cast_pt.x - 122, cast_pt.y - 6, 26, 25, 30, 235);
        const auto chk = BobberDetector::detect_cast_knob_red_invalid(img.view(), mapper, cast_pt);
        EXPECT_TRUE(chk.is_red_invalid);
        EXPECT_TRUE(chk.red_pixels_720 >= 1500.0);
    }

    // 2. 端到端测试：取消瞬间摇杆外缘已亮强红球 -> skip_drag 原位抬指（不向南回拖入水），0 次收竿
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        bool cancel_phase_red = false;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_miss_ai_bobber(Point{640, 260});
            });

        auto live_fish = [&](const ImageView&) {
            FishShadow f{};
            f.cx = 640;
            f.cy = 260;
            f.score = 72.0;
            return std::vector<FishShadow>{f};
        };

        LambdaHudProbe hud([&]() {
            for (const auto& ev : touch.events) {
                if (ev.op == "up") return true;
            }
            return false;
        });

        const double t0 = clock.now_s();
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(155, 110, 40);
            if ((clock.now_s() - t0) >= 0.45) {
                cancel_phase_red = true;
                draw_filled_circle(img, cast_pt.x - 122, cast_pt.y - 6, 26, 25, 30, 235);
            }
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 260}, 0.20, 0.28, true, true, OceanSide::None, false, {},
            live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 460});
        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_TRUE(cancel_phase_red);

        // 验证未触发向南拖入水（所有 move 均未进入 y > cast_pt.y + 80）
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                EXPECT_TRUE(ev.y <= cast_pt.y + 80);
            }
        }
    }
}

// Run 86 测试 2：首跳滑行跨薄墙 1 帧瞬红后 60ms 复检脱红回水 -> 不误中止，继续稳定命中放竿
PETIT_TEST(Run86_TransientInFlightWallCrossRed_DebouncesAndContinuesAiming) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    bool jumped = false;
    int red_frames_drawn = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move") jumped = true;
            }
            if (!jumped) return make_miss_ai_bobber(Point{760, 420});
            BobberHit h = make_solid_ai_bobber(Point{642, 322}, 0.94);
            h.ai_probs = {0.03, 0.03, 0.94, 0.0};
            return h;
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 320;
        f.score = 78.0;
        return std::vector<FishShadow>{f};
    };

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.04);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        // 首跳后仅 1 帧瞬红（模拟滑过薄隔板），60ms 后复检帧恢复正常水面
        if (jumped && red_frames_drawn == 0) {
            ++red_frames_drawn;
            draw_filled_circle(img, cast_pt.x - 30, cast_pt.y - 60, 26, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 320}, 0.20, 2.5, true, true, OceanSide::None, false, {},
        live_fish, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_EQ(red_frames_drawn, 1);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_EQ(ar.status, AimCastStatus::HitCast);
}

// Run 86 测试 3：好友互动总结标题 ROI 完整包络实测 1280x720 左上标题 (138, 68, 225, 38)
PETIT_TEST(Run86_FriendSummaryTitleRoi_CoversMeasuredTopLeftTitle) {
    CoordMapper mapper(1280, 720);
    const Rect roi = mapper.map_roi(kFriendSummaryTitleRoiSpec);
    EXPECT_TRUE(roi.x <= 138);
    EXPECT_TRUE(roi.y <= 68);
    EXPECT_TRUE(roi.right() >= 138 + 225);
    EXPECT_TRUE(roi.bottom() >= 68 + 38);
}

// Run 90 测试 1：浮漂靠近左岸 (380,300)、角色在右侧东岸 (660,440) 时，
// 8 向干岸扫描必须优先拉往近距左岸高余量区，绝不向右侧撞死 x=1279 屏缘，且全程坐标严守 <=1267/<=707。
PETIT_TEST(Run90_PondDryCancel_PrefersNearLeftBankAndRespectsRightEdgeMargin) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 水域在 x ∈ [320, 680)（320x180 掩膜对应 x ∈ [80, 170)），左岸 x < 320 仅距浮漂 (380,300) 60px。
    Image water_mask(320, 180, 1, 0);
    for (int y = 20; y < 160; ++y) {
        std::fill_n(water_mask.row(y) + 80, 90, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{380, 300});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 380;
        f.cy = 300;
        f.score = 76.0;
        return std::vector<FishShadow>{f};
    };

    bool saw_left_drag = false;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move" && ev.x <= cast_pt.x - 100) {
                saw_left_drag = true;
            }
        }
        if (saw_left_drag) {
            draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{380, 300}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{660, 440});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(saw_left_drag);
    EXPECT_EQ(guard.active_count(), 0);

    int max_x = 0;
    int max_y = 0;
    int post_up_taps = 0;
    bool seen_up = false;
    for (const auto& ev : touch.events) {
        if (!seen_up) {
            if (ev.op == "move") {
                max_x = std::max(max_x, ev.x);
                max_y = std::max(max_y, ev.y);
            }
            if (ev.op == "up") seen_up = true;
        } else if (ev.op == "click" || ev.op == "down") {
            ++post_up_taps;
        }
    }
    EXPECT_TRUE(max_x <= 1267);
    EXPECT_TRUE(max_y <= 707);
    EXPECT_EQ(post_up_taps, 0);
}

// Run 90 测试 2：鱼塘动态取消主方向拉完 3 帧未变红（red_ok=0）时，自动切往次优高余量干岸方向二次拉红并零收竿退出。
PETIT_TEST(Run90_PondDryCancel_PrimaryNoRedTriggersSecondaryDryFallback) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 南岸与西岸均干地，主方向选南岸 (base_ang)，但故意令南岸帧不出红球，仅在二次切向西岸/左上高余量方向后亮红。
    Image water_mask(320, 180, 1, 0);
    for (int y = 10; y < 105; ++y) {
        std::fill_n(water_mask.row(y) + 120, 195, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{640, 260});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 260;
        f.score = 75.0;
        return std::vector<FishShadow>{f};
    };

    bool saw_secondary_west_drag = false;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move" && ev.x <= cast_pt.x - 100) {
                saw_secondary_west_drag = true;
            }
        }
        if (saw_secondary_west_drag) {
            draw_filled_circle(img, cast_pt.x - 90, cast_pt.y - 20, 25, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 260}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 440});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(saw_secondary_west_drag);

    bool seen_up = false;
    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "up") seen_up = true;
        else if (seen_up && (ev.op == "click" || ev.op == "down")) ++post_up_taps;
    }
    EXPECT_EQ(post_up_taps, 0);
}

// Run 91 测试：存在水陆掩膜且左上全为开阔水面、仅南岸为干地时，即使主方向未亮红，
// 绝不允许盲目合成指向左上开阔水面 (-280,-140) 的二次拖拽（防 r=18 误抛入水）。
PETIT_TEST(Run91_PondDryCancel_NeverSynthesizesOpenWaterFallbackWhenMaskExists) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 整片上方/左方全为水域 (y < 140 对应 720p y < 560)，仅最南边 y >= 560 为干地。
    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 140; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{440, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 440;
        f.cy = 360;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 360}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 560});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    // 验证所有取消拖拽均未向左上开阔水面 (x < cast_pt.x - 100 && y < cast_pt.y - 80) 盲拖。
    for (const auto& ev : touch.events) {
        if (ev.op == "move") {
            EXPECT_FALSE(ev.x < cast_pt.x - 100 && ev.y < cast_pt.y - 80);
        }
    }
}

// Run 92 测试：鱼塘干岸取消首帧瞬红后若次帧转白（r=63 墙角边界抖动），严禁单帧早抬，必须连续 2 帧红球才抬指。
PETIT_TEST(Run92_PondDryCancel_RequiresTwoConsecutiveRedFramesBeforeLift) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 102; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{640, 220});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 220;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    int post_drag_polls = 0;
    double second_consec_red_ts = -1.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        bool dragged_south = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "move" && ev.y >= cast_pt.y + 100) dragged_south = true;
        }
        if (dragged_south) {
            ++post_drag_polls;
            // 第 1 帧瞬红、第 2 帧转白（重置连续计数），第 3/4 帧连续稳定变红
            if (post_drag_polls == 1 || post_drag_polls >= 3) {
                draw_filled_circle(img, cast_pt.x, cast_pt.y + 95, 24, 25, 30, 235);
                if (post_drag_polls == 4 && second_consec_red_ts < 0.0) {
                    second_consec_red_ts = clock.now_s();
                }
            }
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 220}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 440});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(post_drag_polls >= 4);
    EXPECT_TRUE(second_consec_red_ts > 0.0);

    double up_ts = -1.0;
    for (const auto& ev : touch.events) {
        if (ev.op == "up") {
            up_ts = ev.ts;
            break;
        }
    }
    EXPECT_TRUE(up_ts >= second_consec_red_ts);
}

// Run 93 测试 1：鱼塘动态干岸取消期间，target_pt 周边（如右上 HUD/红装饰）出现红像素绝不得被误判为红球早抬，
// 仅以 cast_pt 摇杆盘周围真实红球为准（复现 Run 92 r=46#1 假阳性）。
PETIT_TEST(Run93_PondDryCancel_IgnoresRedPixelsAtTargetPtAndConfirmsOnlyAtCastPt) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 仅西岸干地，拖杆会向左拉至 x ≈ cast_pt.x - 300..390（距 cast_pt > 280px）
    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 180; ++y) {
        std::fill_n(water_mask.row(y) + 140, 180, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{700, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 700;
        f.cy = 360;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    int post_west_polls = 0;
    double cast_pt_red_ts = -1.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        Point last_move{0, 0};
        bool dragged_west = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                last_move = Point{ev.x, ev.y};
                if (ev.x <= cast_pt.x - 240) dragged_west = true;
            }
        }
        if (dragged_west) {
            ++post_west_polls;
            // 在远端 target_pt 放一大块红装饰（若误扫 target_pt 第 2 帧就会提前抬手），
            // 而 cast_pt 摇杆盘直到第 4 帧才真正变红。
            draw_filled_circle(img, last_move.x, last_move.y, 28, 25, 30, 235);
            if (post_west_polls >= 3) {
                draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
                if (post_west_polls == 4 && cast_pt_red_ts < 0.0) {
                    cast_pt_red_ts = clock.now_s();
                }
            }
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{700, 360}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{520, 360});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(post_west_polls >= 4);
    EXPECT_TRUE(cast_pt_red_ts > 0.0);

    double up_ts = -1.0;
    for (const auto& ev : touch.events) {
        if (ev.op == "up") {
            up_ts = ev.ts;
            break;
        }
    }
    EXPECT_TRUE(up_ts >= cast_pt_red_ts);
}

// Run 93 测试 2：右侧水面取消时必须以 cast_pt 为基准给足 >=280px 绝对干岸拉杆行程，
// 避开右下屏幕死角，避免半途停在水面中央（复现 Run 92 r=105/r=117）。
PETIT_TEST(Run93_PondDryCancel_FullStrokePullFromCastOriginAvoidsShortStopAndCornerClip) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 右侧全水，左侧 (x < 560 -> mask x < 140) 为干岸，南侧边缘也干地但会被右下屏幕裁边。
    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 145; ++y) {
        std::fill_n(water_mask.row(y) + 140, 180, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{720, 340});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 720;
        f.cy = 340;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    double max_west_pull = 0.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                max_west_pull = std::max(max_west_pull, static_cast<double>(cast_pt.x - ev.x));
            }
        }
        if (max_west_pull >= 280.0) {
            draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{720, 340}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{540, 360});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(max_west_pull >= 280.0);
}

// Run 96 测试：鱼塘动态干岸取消需连续 3 帧红球才抬手；若第 1/2 帧短暂变红但第 3 帧回弹转白，绝不得早抬（防 r=55/r=38/r=29 落水）。
PETIT_TEST(Run96_PondDryCancel_RequiresThreeConsecutiveRedFramesAgainstBounce) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 180; ++y) {
        std::fill_n(water_mask.row(y) + 140, 180, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{700, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 700;
        f.cy = 360;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    int post_west_polls = 0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        bool dragged_west = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "move" && ev.x <= cast_pt.x - 240) dragged_west = true;
        }
        if (dragged_west) {
            ++post_west_polls;
            // 第 1/2 帧变红、第 3 帧回弹转白，绝不得在第 2 帧早抬；第 4 帧起连红后才允许结束。
            if (post_west_polls == 1 || post_west_polls == 2 || post_west_polls >= 4) {
                draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
            }
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{700, 360}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{520, 360});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(post_west_polls >= 5);
}

// Run 100 回归 1：存在正交备选干岸（西岸 + 北岸）时，西岸第 3 帧单帧回弹转白、第 4–6 帧恢复连红，
// 必须在 7 帧窗口内于原方向确认取消，绝不因 5 帧窗口过窄误切至北向备选（复现盲审 B P2#3 与 Run 99 极限 5/5）。
PETIT_TEST(Run100_PondDryCancel_SingleDirectionBounceRecoversWithoutFallbackSwitch) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 西侧 (x < 560 -> mask x < 140) 与北侧 (y < 200 -> mask y < 50) 均为干岸，产生正交 extra_cancel_pts。
    Image water_mask(320, 180, 1, 0);
    for (int y = 50; y < 180; ++y) {
        std::fill_n(water_mask.row(y) + 140, 180, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{700, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 700;
        f.cy = 360;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    int post_west_polls = 0;
    bool switched_north = false;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        bool dragged_west = false;
        bool lifted = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                if (ev.x <= cast_pt.x - 240) dragged_west = true;
                if (ev.y <= cast_pt.y - 180) switched_north = true;
            } else if (ev.op == "up") {
                lifted = true;
            }
        }
        if (dragged_west && !switched_north && !lifted) {
            ++post_west_polls;
            if (post_west_polls == 1 || post_west_polls == 2 || post_west_polls >= 4) {
                draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
            }
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{700, 360}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{520, 360});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_FALSE(switched_north);
    EXPECT_EQ(post_west_polls, 6);
}

// Run 100 回归 2：双池窄石桥（上池 y<340 为水、340..420 为石桥干岸、y>420 又入下池水），
// 取消拉杆应落定在石桥中段而非 360px 猛拉跨桥甩入下池（复现 Run 100 r=85#1）。
PETIT_TEST(Run100_PondDryCancel_NarrowBridgeDoesNotOvershootIntoOppositePond) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 上池 (mask y < 85 -> fy < 340) 为水，石桥 (85 <= y <= 105 -> 340..420) 为干岸，下池 (y > 105 -> fy > 420) 为水。
    Image water_mask(320, 180, 1, 255);
    for (int y = 85; y <= 105; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{0});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{640, 260});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 260;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    double max_south_pull = 0.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                max_south_pull = std::max(max_south_pull, static_cast<double>(ev.y - cast_pt.y));
            }
        }
        if (max_south_pull >= 90.0 && max_south_pull <= 165.0) {
            draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 260}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 380});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(max_south_pull >= 90.0 && max_south_pull <= 165.0);
}

// Run 100 回归 3：水在左侧且底部 HUD 带 (y >= 620) 被掩膜标为 0（非水），真干岸在右侧脚下 (x >= 600)，
// 取消拉杆必须优先拉向右侧脚岸（不把底部 HUD 误认干岸并向南甩入深水，复现 Run 100 r=4/r=45/r=69）。
PETIT_TEST(Run100_PondDryCancel_IgnoresBottomHudMaskAsFakeDryShore) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 左侧 (mask x < 150 -> fx < 600) 为深水，右侧 (x >= 150) 为真实脚岸；底栏 HUD 带 (mask y >= 156 -> fy >= 624) 为 0。
    Image water_mask(320, 180, 1, 0);
    for (int y = 0; y < 156; ++y) {
        std::fill_n(water_mask.row(y), 150, std::uint8_t{255});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{500, 440});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 500;
        f.cy = 440;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    bool dragged_east_first = false;
    bool dragged_pure_south_before_east = false;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                if (ev.x >= cast_pt.x + 80) {
                    dragged_east_first = true;
                } else if (!dragged_east_first && ev.y >= cast_pt.y + 120 && std::abs(ev.x - cast_pt.x) < 40) {
                    dragged_pure_south_before_east = true;
                }
            }
        }
        if (dragged_east_first) {
            draw_filled_circle(img, cast_pt.x - 95, cast_pt.y, 24, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{500, 440}, 0.20, 0.32, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{660, 450});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(dragged_east_first);
    EXPECT_FALSE(dragged_pure_south_before_east);
}

// Run 108 回归：抬指后若空闲 HUD 在 ~0.46s 渐显完成，Step D 必须在快检窗内立即退出，
// 严禁因快检窗过短误坠 0.90s 兜底盲睡，且 0 次触发收竿点击。
PETIT_TEST(Run108_CancelIdleRestoredAt460ms_ExitsBefore900msFallback) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.state = BobberState::None;
            return bh;
        });

    double up_ts = -1.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
        }
        return up_ts >= 0.0 && (clock.now_s() - up_ts) >= 0.46;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.005);
        Image img(1280, 720, 3);
        img.fill_bgr(165, 195, 210);
        draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 389}, 0.20, 2.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 389});
    EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
    EXPECT_TRUE(up_ts > 0.0);
    const double post_up_elapsed = clock.now_s() - up_ts;
    EXPECT_TRUE(post_up_elapsed >= 0.46);
    EXPECT_TRUE(post_up_elapsed < 0.65);

    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
            ++post_up_taps;
        }
    }
    EXPECT_EQ(post_up_taps, 0);
}

// Run 112 回归：already_invalid && skip_drag_to_cancel（起手红球原地取消，鱼钩从未入水）时，
// 若空闲 HUD 延迟至 ~0.85s 才恢复，Step D 必须继续纯空闲轮询退出，严禁误点 cast_button 触发 1.7s 收竿/复抛。
PETIT_TEST(Run112_AlreadyInvalidRedKnob_ExtendsIdlePollAndNeverBlindRetracts) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.state = BobberState::None;
            return bh;
        });

    double up_ts = -1.0;
    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
        }
        return up_ts >= 0.0 && (clock.now_s() - up_ts) >= 0.85;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.005);
        Image img(1280, 720, 3);
        img.fill_bgr(165, 195, 210);
        draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 389}, 0.20, 2.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 389});
    EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
    EXPECT_TRUE(up_ts > 0.0);
    const double post_up_elapsed = clock.now_s() - up_ts;
    EXPECT_TRUE(post_up_elapsed >= 0.85);
    EXPECT_TRUE(post_up_elapsed < 1.10);

    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
            ++post_up_taps;
        }
    }
    EXPECT_EQ(post_up_taps, 0);
}

// Run 115 回归：保水左侧右缘行程受限（+131px 达不到右岸）但水陆掩膜北侧 260px 处存在真实干岸时，
// 二次备选拖拽必须能向已验证北侧真干岸拉满行程触发红球速退，避免全队右缘顶边失败坠入 3.4s 落水收竿。
PETIT_TEST(Run115_PondRightEdgeClippedCancel_FindsVerifiedNorthDryBank) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 水陆掩膜（320x180 对应 1280x720）：
    // - 浮漂在 (440, 380)，右岸在 x >= 620（距浮漂 180px，+131px 右缘行程够不到）；
    // - 北侧石岸在 y <= 112（对应 mask y <= 28，距浮漂 268px，向北有 >400px 充足行程！）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 155; x < 320; ++x) water_mask.ptr(x, y)[0] = 0; // 右侧干岸
    }
    for (int y = 0; y <= 28; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{0}); // 北侧真干岸
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{440, 380});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 440;
        f.cy = 380;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    // 仅当触控移到北侧长行程干岸区（y < cast_pt.y - 220）时才在 cast_pt 亮强红球；右缘拉杆始终不红。
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_y = ev.y;
        }
        if (last_y < cast_pt.y - 220) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 380}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 380});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool pulled_to_verified_north_dry = false;
    for (const auto& ev : touch.events) {
        if (ev.op == "move" && ev.y < cast_pt.y - 220) {
            pulled_to_verified_north_dry = true;
            break;
        }
    }
    EXPECT_TRUE(pulled_to_verified_north_dry);
}

// Run 116 回归：右缘存在多条不可达近岸射线（东/东北/东南均被 +131px 右缘截断）占满 2 个备选槽位时，
// 远岸已验证北侧真干岸仍必须排入 extra_cancel_pts 首位执行拉红速退，绝不能被不可达近岸射线挤掉。
PETIT_TEST(Run116_PondRightEdgeClippedCancel_MultipleUnreachableNearRaysStillKeepsVerifiedFarDry) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 水陆掩膜（320x180 对应 1280x720）：
    // - 浮漂在 (440, 380)，右岸在 x >= 596（距浮漂 156px，使东/东北/东南 3 条近岸射线全入 cands 且全不可达）；
    // - 底部干岸在 y >= 556（距浮漂 176px，使南侧射线也因下缘 +120px 行程不足不可达）；
    // - 北侧石岸在 y <= 112（距浮漂 268px，唯一具备充足行程的已验证远岸真干岸）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 149; x < 320; ++x) water_mask.ptr(x, y)[0] = 0; // 东/东北/东南近岸干岸（均不可达）
    }
    for (int y = 139; y < 180; ++y) {
        for (int x = 105; x < 320; ++x) water_mask.ptr(x, y)[0] = 0; // 南/东南近岸干岸（右下角行程受限，西南为开阔池水）
    }
    for (int y = 0; y <= 28; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{0}); // 北侧已验证远岸真干岸（唯一可达）
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{440, 380});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 440;
        f.cy = 380;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_y = ev.y;
        }
        if (last_y < cast_pt.y - 220) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 380}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 380});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool pulled_to_verified_north_dry = false;
    for (const auto& ev : touch.events) {
        if (ev.op == "move" && ev.y < cast_pt.y - 220) {
            pulled_to_verified_north_dry = true;
            break;
        }
    }
    EXPECT_TRUE(pulled_to_verified_north_dry);
}

// Run 121 回归：浮漂偏南（bob.y=461）导致北侧真干岸距浮漂 ~410px（>380px 旧上限）且右缘受限时，
// 远岸已验证扫描（224..460px）必须命中北侧真干岸并拉满行程触发红球速退，消灭 3.2s 落水收竿。
PETIT_TEST(Run121_PondRightEdgeClippedCancel_FindsVerifiedFarNorthDryAt410px) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 水陆掩膜（320x180 对应 1280x720）：
    // - 浮漂在 (407, 461)，右岸在 x >= 600（距浮漂 193px，+131px 右缘行程够不到）；
    // - 北侧石岸在 y <= 52（对应 mask y <= 13，距浮漂 409px，>380px 且 <=460px）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 150; x < 320; ++x) water_mask.ptr(x, y)[0] = 0;
    }
    for (int y = 0; y <= 13; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{0});
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{407, 461});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 407;
        f.cy = 461;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_y = ev.y;
        }
        if (last_y < cast_pt.y - 300) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{407, 461}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 461});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool pulled_to_far_north_dry = false;
    for (const auto& ev : touch.events) {
        if (ev.op == "move" && ev.y < cast_pt.y - 300) {
            pulled_to_far_north_dry = true;
            break;
        }
    }
    EXPECT_TRUE(pulled_to_far_north_dry);
}

// Run 123 回归测试：顶边鱼仅有 1 条近岸北向射线自报 reaches_dry 却因镜偏未出红球时，
// 仍须补扫异向 224..460px 已验证远干岸并成功兜底出红，避免 3.2s 落水收竿。
PETIT_TEST(Run123_SingleNearDryMiss_FallsBackToOrthogonalVerifiedFarDry) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 浮漂在 (393, 207)（Run 123 r=245 真实坐标），北侧 y <= 24 (mask y <= 6) 有 1 条近岸干岸（183px），
    // 右岸在 x >= 600 (mask x >= 150，右缘行程截断)，南侧 y >= 540 (mask y >= 135，距浮漂 333px) 为远岸真干岸。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y <= 6; ++y) std::fill_n(water_mask.row(y), 320, std::uint8_t{0});
    for (int y = 0; y < 180; ++y) {
        for (int x = 150; x < 320; ++x) water_mask.ptr(x, y)[0] = 0;
    }
    for (int y = 135; y < 180; ++y) std::fill_n(water_mask.row(y), 320, std::uint8_t{0});

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{393, 207});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 393;
        f.cy = 207;
        f.score = 86.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    // 模拟北向近岸拖拽未触发红球，仅当拖向南侧远干岸（y > cast_pt.y + 120）时亮出红球。
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_y = ev.y;
        }
        if (last_y > cast_pt.y + 120) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{393, 207}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 420});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool pulled_to_far_south_dry = false;
    for (const auto& ev : touch.events) {
        if (ev.op == "move" && ev.y > cast_pt.y + 120) {
            pulled_to_far_south_dry = true;
            break;
        }
    }
    EXPECT_TRUE(pulled_to_far_south_dry);
}

// Run 124 回归测试：保水右侧深水浮漂取消时，西侧 260px 外为窄隔堤（其后 x<540 紧邻另一池塘）；
// 远干岸扫描必须定位至隔堤中段，严禁 +120px 跨堤拖入邻塘水面导致 red_ok=0。
PETIT_TEST(Run124_FarDryCancel_StopsAtNarrowDikeMidpointWithoutOvershoot) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 320x180 水陆掩膜（对应 1280x720）：
    // - 右侧大塘 x>=692 (mx>=173) 为水，左侧邻塘 x<=548 (mx<=137) 为水，中间窄白线隔堤 x=552..688 (mx=138..172) 为干地。
    // - 浮漂在 (960, 340)（距隔堤右缘 272px > 220px，仅能由 far_dry 扫描命中）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 138; x <= 172; ++x) water_mask.ptr(x, y)[0] = 0;
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{960, 340});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 960;
        f.cy = 340;
        f.score = 86.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    // 仅当左拉距离落在隔堤中段范围（不跨堤冲过头）时亮出红球。
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_x = cast_pt.x;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_x = ev.x;
        }
        const int pull_left = cast_pt.x - last_x;
        if (pull_left >= 180 && pull_left <= 340) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{960, 340}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 340});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool landed_on_dike_midpoint = false;
    for (const auto& ev : touch.events) {
        const int pull_left = cast_pt.x - ev.x;
        if (ev.op == "move" && pull_left >= 180 && pull_left <= 340) {
            landed_on_dike_midpoint = true;
            break;
        }
    }
    EXPECT_TRUE(landed_on_dike_midpoint);
}

// Run 127 回归测试：浮漂距窄白线隔堤上的脚位仅 90px（两侧皆水域），主取消点与远距点均跨堤未变红时，
// 必须自动回落至精确脚位/脚向短距包络点命中红球并零落水退出，杜绝 3.4s 落水收竿。
PETIT_TEST(Run127_NarrowDikeCancel_LandsOnPlayerFeetWithoutOvershoot) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 窄白线隔堤在 x=612..668 (mx=153..167)，两侧均为水域；浮漂在 (730, 340)，脚位在 (640, 340)（仅距 90px）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 153; x <= 167; ++x) water_mask.ptr(x, y)[0] = 0;
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{730, 340});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 730;
        f.cy = 340;
        f.score = 84.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    // 仅当左拉距离精准落在窄堤区间 [45..135]px（不跨堤冲入西侧邻塘）时亮出红球。
    bool saw_narrow_dike_red = false;
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_x = cast_pt.x;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") last_x = ev.x;
        }
        const int pull_left = cast_pt.x - last_x;
        if (pull_left >= 45 && pull_left <= 135) {
            saw_narrow_dike_red = true;
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{730, 340}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 340});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(saw_narrow_dike_red);
}

// Run 138 r=67 回归：起手红球拉杆挽救移动摇杆后砖角早停并跳过干岸拖拽，若抬指后意外落水导致完整 1.15s 轮询后
// 仍未恢复空闲 HUD，必须触发单次安全收竿而非把鱼线遗留水中触发 12 帧「未知界面遮挡」熔断。
PETIT_TEST(Run138_KnobRedRescueAccidentalCast_RetractsAfterFullIdlePollTimeout) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.state = BobberState::None;
            return bh;
        });

    double up_ts = -1.0;
    LambdaHudProbe hud([&]() {
        bool retracted = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
            if (up_ts >= 0.0 && ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
                retracted = true;
            }
        }
        return retracted;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.005);
        Image img(1280, 720, 3);
        img.fill_bgr(165, 195, 210);
        draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{440, 389}, 0.20, 2.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 389});
    EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
    EXPECT_TRUE(up_ts > 0.0);

    int post_up_taps = 0;
    double first_retract_ts = -1.0;
    for (const auto& ev : touch.events) {
        if (ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
            ++post_up_taps;
            if (first_retract_ts < 0.0) first_retract_ts = ev.ts;
        }
    }
    EXPECT_TRUE(post_up_taps >= 1);
    EXPECT_TRUE(first_retract_ts - up_ts >= 1.15);
}

// Run 142 回归：右缘存在 3 条低分不可达近岸射线（东/东北/东南均被 +131px 右缘截断），
// 同时存在 1 条分数略高但完全未截断的近岸可达干岸（西北 180px，位于 cands 内但不在 far_dry）；
// extra_cancel_pts 必须优先排入未截断可达射线，绝不能被两条右缘截断射线占满槽位后挤掉。
PETIT_TEST(Run142_PondRightEdgeClippedCancel_PrioritizesUnclippedNearDryOverClippedRays) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 浮漂在 (520, 380)，脚位 (640, 380)：
    // - 东/东北/东南（x>=580，dry_dist~60px）均因右缘 +131px 截断而不可达（低 score）；
    // - 西北/北岸（y<=200，dry_dist~180px <= 220px）在 cands 内且完全未截断可达（reaches_dry=true），
    //   而远岸 224..460px 无其他干岸（仅北/西北岸本身），若两条右缘截断射线占满 2 槽就会挤掉可达北岸。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 145; x < 320; ++x) water_mask.ptr(x, y)[0] = 0; // 右侧近岸 x>=580（不可达）
    }
    for (int y = 0; y <= 50; ++y) {
        std::fill_n(water_mask.row(y), 320, std::uint8_t{0}); // 北侧近岸 y<=200（可达，dry_dist~180px）
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{520, 380});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 520;
        f.cy = 380;
        f.score = 72.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_x = cast_pt.x;
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                last_x = ev.x;
                last_y = ev.y;
            }
        }
        if (last_y < cast_pt.y - 180 && last_x < 1220) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{520, 380}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 380});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);

    bool pulled_to_unclipped_north = false;
    for (const auto& ev : touch.events) {
        if (ev.op == "move" && ev.y < cast_pt.y - 180 && ev.x < 1220) {
            pulled_to_unclipped_north = true;
            break;
        }
    }
    EXPECT_TRUE(pulled_to_unclipped_north);
}

// R20 回归 1：直达首跳将摇杆拉入圆盘物理饱和区（r>=180px）但未触及屏幕四边时，
// 取消抛竿必须切回 cast_pt + (player_feet - initial_bobber)/k 绝对不变量精准落回脚底干堤，
// 杜绝以饱和 orig_ax/orig_ay 为锚点导致所有取消点滞留北水区（R16 L21197 / R19 L12086）。
PETIT_TEST(R20_SaturatedMidScreenStickCancel_UsesCastPtInvariantToReachDryFeet) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 窄白线隔堤在 x=612..668，两侧均为水池（复现多塘环境）；首跳拉高至北水饱和（r>300 但不顶 drag_y0）。
    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 153; x <= 167; ++x) water_mask.ptr(x, y)[0] = 0;
    }

    int detect_calls = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++detect_calls;
            // 首帧浮漂在 (880, 420)，首跳大幅上拉后浮漂仅饱和移至 (700, 220)
            return make_miss_ai_bobber(detect_calls <= 1 ? Point{880, 420} : Point{700, 220});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 180;
        f.score = 84.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up") return true;
        }
        return false;
    });

    // 仅当触点落回以 cast_pt 为基准的脚底干堤区间 (cast_pt.x - 240 ± 70, cast_pt.y ± 70) 时亮红球，
    // 滞留北水区 (y < cast_pt.y - 110) 绝不亮红。
    bool hit_cast_pt_invariant_feet = false;
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.02);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        int last_x = cast_pt.x;
        int last_y = cast_pt.y;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") {
                last_x = ev.x;
                last_y = ev.y;
            }
        }
        const int pull_left = cast_pt.x - last_x;
        const int pull_dy = std::abs(last_y - cast_pt.y);
        if (pull_left >= 170 && pull_left <= 330 && pull_dy <= 70) {
            hit_cast_pt_invariant_feet = true;
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 180}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 420});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(hit_cast_pt_invariant_feet);
}

// R20 回归 2：干岸取消未能确认红球 (red_ok=0) 抬指后，若抛竿挥杆过渡窗 (<0.35s) 偶发单帧假 is_idle_hud()，
// 严禁误判取消成功遗留鱼线入水（复现 R20 L7075），必须等待完整窗口并触发兜底收竿。
PETIT_TEST(R20_RedNotConfirmedTransientIdleAt150ms_DoesNotAbortRetract) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    Image water_mask(320, 180, 1, 255);
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 120; ++x) water_mask.ptr(x, y)[0] = 0;
    }

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_miss_ai_bobber(Point{760, 360});
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 760;
        f.cy = 360;
        f.score = 84.0;
        return std::vector<FishShadow>{f};
    };

    double up_ts = -1.0;
    LambdaHudProbe hud([&]() {
        bool retracted = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
            if (up_ts >= 0.0 && ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
                retracted = true;
            }
        }
        if (retracted) return true;
        // 复现 R20 L7075：抬指后 0.06..0.22s 挥杆过渡帧瞬时误报空闲，随后进入真实抛竿等咬态（非空闲）。
        return up_ts >= 0.0 && (clock.now_s() - up_ts) < 0.22;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.01);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40); // 全程无红球 -> red_ok=0
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{760, 360}, 0.20, 0.35, true, true, OceanSide::None, false, water_mask.view(),
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, Point{640, 360});
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(up_ts > 0.0);

    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (ev.ts > up_ts && (ev.op == "click" || ev.op == "down")) {
            ++post_up_taps;
        }
    }
    EXPECT_TRUE(post_up_taps >= 1);
}

// 回归：retract_line_if_active_detailed 严格区分 AlreadyIdle / RetractedToIdle / RetractFailed / Aborted，
// 消除旧 bool 返回值吞掉收杆失败导致谎报成功的歧义。
PETIT_TEST(PondNonIdleRetract_DetailedOutcomeDistinguishesIdleRetractedFailedAborted) {
    CoordMapper mapper(1280, 720);
    Image ref(1280, 720, 3);
    ref.fill_bgr(55, 168, 72);

    // 1. 参考帧已空闲 -> AlreadyIdle，零触控
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return true; });
        LambdaFrames frames([&](int) { return ref.clone(); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.0), RetractLineOutcome::AlreadyIdle);
        EXPECT_EQ(touch.events.size(), std::size_t{0});
    }

    // 2. settle_s > 0 期间恢复空闲 -> AlreadyIdle（0 触控），且 out_live_frame 刷新为实时帧
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        const double start_t = clock.now_s();
        LambdaHudProbe hud([&]() { return (clock.now_s() - start_t) >= 0.10; });
        Image settled_img(1280, 720, 3);
        settled_img.fill_bgr(11, 22, 33);
        LambdaFrames frames([&](int) { return settled_img.clone(); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        Image out_live;
        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.12, &out_live, 2),
                  RetractLineOutcome::AlreadyIdle);
        EXPECT_EQ(touch.events.size(), std::size_t{0});
        EXPECT_FALSE(out_live.empty());
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[0]), 11);
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[1]), 22);
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[2]), 33);
    }

    // 3. 非空闲且点击 cast_button 后恢复空闲 -> RetractedToIdle，且 out_live_frame 刷新为收杆后实时帧
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        auto tapped = [&]() {
            for (const auto& ev : touch.events) {
                if (ev.op == "down" || ev.op == "click") return true;
            }
            return false;
        };
        LambdaHudProbe hud([&]() { return tapped(); });
        LambdaFrames frames([&](int) {
            Image img(1280, 720, 3);
            if (tapped()) {
                img.fill_bgr(44, 55, 66);
            } else {
                img.fill_bgr(55, 168, 72);
            }
            return img;
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        Image out_live;
        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.0, &out_live, 2),
                  RetractLineOutcome::RetractedToIdle);
        EXPECT_TRUE(!touch.events.empty());
        EXPECT_FALSE(out_live.empty());
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[0]), 44);
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[1]), 55);
        EXPECT_EQ(static_cast<int>(out_live.ptr(10, 10)[2]), 66);
    }

    // 4. 非空闲且全部尝试后仍未恢复空闲 -> RetractFailed（且旧 bool 封装不再返回 true）
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) { return ref.clone(); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.0, nullptr, 2),
                  RetractLineOutcome::RetractFailed);
        EXPECT_FALSE(retract_if_line_still_active(ctx, ref.view(), 0.0, nullptr, 1));
    }

    // 5. 复核抓帧失败（live.ok()==false）-> Aborted，零触控
    {
        struct FailingFrames final : IFrameSource {
            Result<Image> capture() override { return Result<Image>::failure("capture_err"); }
        } failing_frames;
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        TaskContext ctx{};
        ctx.frames = &failing_frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.0), RetractLineOutcome::Aborted);
        EXPECT_EQ(touch.events.size(), std::size_t{0});
    }

    // 6. 已请求停止 -> Aborted，零触控
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        LambdaHudProbe hud([]() { return false; });
        LambdaFrames frames([&](int) { return ref.clone(); });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = []() { return true; };

        EXPECT_EQ(retract_line_if_active_detailed(ctx, ref.view(), 0.0), RetractLineOutcome::Aborted);
        EXPECT_EQ(touch.events.size(), std::size_t{0});
    }
}

// 回归：饱和与非饱和摇杆窄桥取消点经过屏边 clamp 后，ach_delta_720 必须按真实 (tx, ty) 计算（含非单位 scale / k_est / 斜向）。
PETIT_TEST(PondNonIdleRetract_ClampedBridgeAchDeltaUsesClampedPoint) {
    const Point cast_pt{1136, 576};
    const Point init_bob{700, 360};
    const Point final_bob{640, 360};
    const double ux = 1.0;
    const double uy = 0.0;
    const double scale = 1.0;
    const double k_est = 1.0;
    // 目标桥面中点在 final_bob + 280px = x=920 -> raw_tx = 1136 + (920 - 700) = 1356（超出右屏界 drag_x1=1260）
    const double unclamped = compute_clamped_bridge_ach_delta_720(
        true, true, cast_pt, init_bob, final_bob, cast_pt.x, cast_pt.y, 1356, cast_pt.y, ux, uy, scale, k_est);
    EXPECT_NEAR(unclamped, 280.0, 1e-6);

    const double clamped = compute_clamped_bridge_ach_delta_720(
        true, true, cast_pt, init_bob, final_bob, cast_pt.x, cast_pt.y, 1260, cast_pt.y, ux, uy, scale, k_est);
    // 截断至 x=1260 后，实际预期浮漂落点 est_bx = 700 + (1260 - 1136) = 824，距 final_bob(640) 仅 184px（少 96px）
    EXPECT_NEAR(clamped, 184.0, 1e-6);
    EXPECT_TRUE(clamped < unclamped - 90.0);

    // 1080p 非单位 scale=1.5、k_est=1.25、斜向 (ux=0.6, uy=-0.8)：
    const Point cast_1080{1704, 864};
    const Point init_1080{1050, 540};
    const Point fin_1080{960, 620};
    const double ox = 0.6;
    const double oy = -0.8;
    const double s1080 = 1.5;
    const double k125 = 1.25;
    // 未截断目标：沿斜向推进 200*1.5 = 300px -> bx=960+180=1140, by=620-240=380
    // raw_tx = 1704 + (1140-1050)/1.25 = 1776, raw_ty = 864 + (380-540)/1.25 = 736
    const double sat_oblique_unclamped = compute_clamped_bridge_ach_delta_720(
        true, true, cast_1080, init_1080, fin_1080, 1600, 800, 1776, 736, ox, oy, s1080, k125);
    EXPECT_NEAR(sat_oblique_unclamped, 200.0 / k125, 1e-6);
    // 截断 y 至 800（少拉 64px）后：est_by = 540 + (800-864)*1.25 = 460 -> 投影减少 64*0.8/1.5 = 34.1333
    const double sat_oblique_clamped = compute_clamped_bridge_ach_delta_720(
        true, true, cast_1080, init_1080, fin_1080, 1600, 800, 1776, 800, ox, oy, s1080, k125);
    EXPECT_NEAR(sat_oblique_clamped, (200.0 / k125) - (64.0 * 0.8 / s1080), 1e-6);

    // 非饱和分支 (!stick_saturated_from_origin)：以 (cur_ax, cur_ay) 为原点投影并除以 scale
    const double unsat_oblique = compute_clamped_bridge_ach_delta_720(
        false, true, cast_1080, init_1080, fin_1080, 1600, 800, 1690, 680, ox, oy, s1080, k125);
    // ((90)*0.6 + (-120)*(-0.8)) / 1.5 = (54 + 96) / 1.5 = 100.0
    EXPECT_NEAR(unsat_oblique, 100.0, 1e-6);
}

// 回归：即便 cancel_red_confirmed=true（强红球原地取消），抬指跑满空闲轮询预算仍非空闲且末帧呈强正向活跃垂钓 HUD 时，
// 必须触发兜底收竿（不再被 !cancel_red_confirmed 屏蔽）；且收杆失败时日志必须诚实报告 idle=0。
PETIT_TEST(PondNonIdleRetract_CancelRedConfirmedTimeoutStillRetractsActiveFishingHud) {
    BobberHookResetGuard hook_guard;
    static constexpr const char* kRodCastNormalHex =
        "1f82811e82811d80821d7c811c7b811d73781f696e1f676e1f676e1e676f1f68711f69731f6a731f6a741f6a741f69741f69731f69731f69731f69741f68731f68731f68731e66711b6b77197382197482187382187282187281187180187180"
        "1e7f801e7f801d7f801c7b7f1e6e731f686d1f696e1f6a701f6a711f69711f69721f69721f69731f69731f69731f69731f68731f69721f68721f68721f68721f67711f67721f67721e66711b687418728118718118718118718019717f197180"
        "1d7c7f1d7c7f1d7d7f1f6f7220696d206b70206b70206a711f69711f68711f68711f68721f68721f68721f68721f68721f68721f67721f67711f67711f67711f67711f67711f67711f66711e656f1a697518718018718018717f18707f18707e"
        "1d7a7e1c7a7e1e7174206a6d206b6f206a701f6a701f69701f68701f68701f67701f68701f67701f67701f67701f67711f67711e67701f67701f67701f67701e67701f66701e66701e66701e65701d636e1a6a7718707f186f7e186f7d186f7d"
        "1c787c1c757920686c216b6e206b6e206a6e1f696f1f686f1f68701f67701f67701f67701f67701f67701f67701f67701f67701e67701f67701e66701e66701e66701e656f1e65701e646f1e646e1e636f1c616d186c7b176e7d176e7c176e7c"
        "1c757b1e6a6e20696c206a6e206a6e1f686e1f686e20686f20676f1f676f497f815687871f666f1f666f1e666f1e666f1f67701e66701e666f1e666f1e656f1e656e1e646e1e646f1e636e1d636d1d636e1d616c1a636f196f7d196e7c176d7b"
        "1c71771f6569206a6d20696d20686d1f676d20676d1f676e20676e317074aebfb484a49c1e656d1e656e1e656e1e656e1e656e1e656e1e656e20656d29686f26676e1e646d21656f1d636d1d636c1d636c1d626c1c5e68186876176d7b176c7a"
        "1d6c701f656920696d20696d20676c20676c20676d20676d286a6f9dada42e6b701f646c1e656c1e646d1e646d1e646d21656e58868785a29e85a29c7b9e9a7fa19c8ca59e2d6b721d636d1d626c1d626c1d626c1c5e681b616d176c7a176c79"
        "1e676b1f656920676c21686c21676c20676c20666c20666c3e7678769a961f646c1e646c1e646c1e646c2a686f6f95928aa39c52818321646c28686e43787b7097935e87873c74791d626c1d616c1d616b1d616b1c5e691b5d68176977176b78"
        "1f64671f656820666a20676b20676b20676c20666b20656b21656b7f9e9a8fa9a27397947c9c9597aca391a7a144797c1f636c2e6b708ba59fdad8cb7a98933c72771d616b1d616b1d606b1d606b1d606a1d606a1c5e681b5c66186471166a77"
        "1f636520666820666a20656920666a20656a1f656a1f64691e636a1e636929676d407679326d7221636a1e626b22646c809f9aa1b1aeaabbb23d74771d626b1d616a1d616a1d606a1d606a1d606a1d60691d60691c5e671c5b6519616c166a76"
        "1f62642064672065692064681f64681f64681f64681e63681e62691e62681d62681d62691d61691d6269366f72bdc5b9dedecf5e87871f626a22646b1e616a1e61691d60691d60691d60681d5f691d5f681d5f681c5e671c5b641a5e68166975"
        "1f61631f63662064681f63671f63671f63681e63681e63681e62681e61681d61681d61681d61683f7376bcc6baa5b3ab4f7e7f1d60681d60681d606825646b1d60681c5f681c5f681d5f681c5f681c5f671c5f671c5e661b5b631a5d66166874"
        "1e60621f61651f63661f63661f62661e61661e62671e62671e61681d61671d60671d60672f696eccd2c4ebe8d8648b8a1d60681d60681c5f681d5f6823636a1c5f671c5f671d5f671c5f671c5e661c5e661c5e661c5e661b5962195d67166773"
        "1e60621e60631f62651f61651f62651e61661e61661e61661e60661d5f661d5f661f60668ea29be0dfcd9eb0a61e5f671d5f671d5f671c5f671c5f671d60671c5f661c5f661c5f661c5e661c5e651c5e661c5e651b5c641b5961185e68166772"
        "1e61631e5f611f61651e60641e60651d60641d60651e60651d5f651d5f651d5f65638a8ab7c1b8839d9729656a1d5f661d5f661c5f661d5f661c5f661c5e661c5e661c5e661c5e651c5e651c5d651c5d651c5d651b5b631b586017616b166671"
        "1d63651e5e601e60631e60641e5f641e5f641d5f641d5f641d5f641d5f65246266d2d7c9ebe7d77195911c5e641c5e651c5e651c5e651c5e651c5e651c5d651c5d651c5d651c5d651c5d641c5c641c5c641c5c641b5a611a586116646e166570"
        "1b67681d5d601d5e601e60631e60641d5f641d5f641d5f641d5f641d5e645e8886ebe7d7e2dece2964691c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5c641b5c641c5c641c5b641c5b631c5b631a5860195b6415646f15646f"
        "1a6a6c1e5d5f1d5d5e1d5d601e60631e5f631d5f631d5e631d5d631d5d64a0b3a8ebe7d7a4b5ac1d5d641c5c631c5d641c5d641c5d631c5c641c5c641c5c641c5b641c5c641c5b631c5b631b5b631c5b631b5a611a575e17606915646e15646e"
        "196c6f1c5f621d5d5e1d5c5e1d5d601d5f621d5e621d5d621c5c621c5c62b3c0b3eae7d75f86841c5c621c5b621c5c631c5c631c5b621b5b631c5b631c5b631c5b631c5b631c5b621b5a611b5b621c5b621b575f195a6215636d15636d15636d"
        "186a6d1866681e5e601d5f601c5b5d1d5f611d5e611d5c611c5c611c5b612e65694d78781c5b611c5b611c5b611c5b621c5b621b5b611c5c621e5c631c5b621c5b621b5b611b59601a575d1b5a601a585e1a575e15616915636c15626b15626c"
        "18696c18686b1b62641e5e601c5b5d1d5e5f1c5d601c5c601c5b611c5b611c5b601b5b601c5b611c5b611c5b611b5b611b5b611c5b611c5b611f5c621c5b611b5a611b5a611b5a601b585f1a575d1a565c175c6415626b15626b15616b15616b"
        "18686a18676a1766691b5b5e1c5a5c1c5b5d1c5c5f1c5b601c5b601c5a601c5a601c5b601c5b601c5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b59601b585e1a565c1a565b19585f15616a15616b15616a15616a15606a"
        "17666a1766691766691763661b5a5d1c585b1c5a5d1c5b5f1c5a5f1c5a5f1b5a5f1c5a601b595f1b5a5f1b595f1b59601c5a601b595f1b5a601b59601b59601b59601b585e1a555b1a565b19575d155f6815606a15616a156069156069156069"
        "176668176568176568166468176367195c5e1b575a1c585c1b595e1b595e1b595e1b595e1b595e1b595e1b595e1b595f1b595f1b585f1b585f1b585f1b585f1b575d1a555b1a545a19585e155f68156069156069156069155f68155f68155f68"
        "176667176467166467166467166468166367175e621a575b1b565b1b575d1b585c1b575d1b585e1b585d1b585d1b575d1b585e1b575d1b585e1b575d1a555c1a545a1a545a18585e155f67155f68155f68145f67145f68145e67145e67145f66"
        "176666176466166366166367166367166267166266166167175b6119575c1a555a1b565b1b565b1b575c1b565c1b565c1b575b1b565b1a555a1a54591a545919565c165b62145f67155f67145f67145f67145f67145e67145e66145e66145e66"
        "176465166365166365166266166266166266196367176167156066155f66155e64165b6018585d19575c19555a19555919555919565a18575c175960155d64145f67145f66145f66145e66145e66145e66145e66145e66145e65145d65145d65"
        "166265166264166165166165166165166065166065166065155f65155f64155f65155e65155f65145f65145e65145e66155f66145e66145e66145e65145e66145e66145e66145e66145e65145e65145e65145d65145d65145d65145d65145d65"
        "166163166163166164166064156064155f64155f64155f65155e65155e64155e64155e65145e64155e65145e64155e65145e64145e65145e65145e65145e65145e65145d64145e65145d65145d64145d65145d65145d64145d64145c64145d64"
        "156063156063156063166063155f63155e63155e63155e63155e63145d63155d63155e64155e64145d64145e63145d65155e64175f65155e64145d64145d64145d64145d64145d64145d64145d64145d63145c63145c63145c63145c63145c63"
        "155f62155f63155f63155f63155e63155e63155d63155d63145d63145d63145d63145d63145d63145d63145d63145d63145d63145d63155d63145d63145d64145d63145d63145d63145c63145c63145c63145c63145c63145c63145c63145c63";
    auto paste_cast_rod = [&](Image& img, const CoordMapper& m) {
        auto nib = [](char c) -> std::uint8_t {
            if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<std::uint8_t>(c - 'a' + 10);
            if (c >= 'A' && c <= 'F') return static_cast<std::uint8_t>(c - 'A' + 10);
            return 0;
        };
        const Rect dst = HudIconTinyClassifier::slot_roi(img.view(), m, HudIconSlot::CastButton);
        for (int y = 0; y < dst.h; ++y) {
            const int sy = (y * 32) / dst.h;
            std::uint8_t* row = img.row(dst.y + y);
            for (int x = 0; x < dst.w; ++x) {
                const int sx = (x * 32) / dst.w;
                const std::size_t off = static_cast<std::size_t>((sy * 32 + sx) * 6);
                std::uint8_t* d = row + (dst.x + x) * 3;
                d[0] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 4]) << 4) | nib(kRodCastNormalHex[off + 5]));
                d[1] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 2]) << 4) | nib(kRodCastNormalHex[off + 3]));
                d[2] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 0]) << 4) | nib(kRodCastNormalHex[off + 1]));
            }
        }
    };

    for (bool retract_succeeds : {true, false}) {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        const Point cast_pt = mapper.cast_stick_center();
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        petit::detail::set_bobber_detect_test_hook(
            [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.state = BobberState::None;
                return bh;
            });

        double up_ts = -1.0;
        auto post_up_taps = [&]() {
            int cnt = 0;
            for (const auto& ev : touch.events) {
                if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
                if (up_ts >= 0.0 && ev.ts > up_ts && (ev.op == "down" || ev.op == "click")) {
                    ++cnt;
                }
            }
            return cnt;
        };

        LambdaHudProbe hud([&]() {
            const int taps = post_up_taps();
            return retract_succeeds && (taps >= 1);
        });

        // 抬指前在 cast_pt 亮强红球且 BobberState::None（触发 already_invalid=1 + skip_drag=1 + 0 位移原地取消）；
        // 抬指后呈现真实强正向抛竿待咬 HUD（CastButton=RodCastNormal + 无工具轮 + 空冲刺/空跳跃）。
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(198, 216, 190);
            bool lifted = false;
            for (const auto& ev : touch.events) {
                if (ev.op == "up") {
                    lifted = true;
                    break;
                }
            }
            if (!lifted) {
                draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
            } else {
                paste_cast_rod(img, mapper);
            }
            return img;
        });

        std::vector<std::string> logs;
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 260}, 0.26, 2.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        int move_cnt = 0;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") ++move_cnt;
        }
        EXPECT_EQ(move_cnt, 0);
        EXPECT_TRUE(post_up_taps() >= 1);

        const std::string expected_idle_tag = retract_succeeds ? " idle=1 " : " idle=0 ";
        bool found_cancel_diag = false;
        for (const auto& line : logs) {
            if (line.find("[AIM] cancel_cast ") != std::string::npos &&
                line.find("already_invalid=1 skip_drag=1") != std::string::npos &&
                line.find(" act_fish=1 ") != std::string::npos &&
                line.find(expected_idle_tag) != std::string::npos) {
                found_cancel_diag = true;
                break;
            }
        }
        EXPECT_TRUE(found_cancel_diag);
    }
}

// 反例回归（保住 512a3979 护栏）：强红球原地取消（red_knob_no_cast && !stick_displaced，0 位移直抬）后，
// 若画面仅有顶角双暖色矩形 + 无工具轮（无弯竿图标、无咬钩图标，模拟工具轮偶发漏检），严禁误点 cast_button 反甩空竿！
PETIT_TEST(PondNonIdleRetract_CancelRedConfirmedWeakCornerOnlyNeverRetracts) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    petit::detail::set_bobber_detect_test_hook(
        [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.state = BobberState::None;
            return bh;
        });

    LambdaHudProbe hud([]() { return false; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(55, 168, 72);
        // 仅绘制顶角双暖色，无弯竿、无咬钩 -> 弱签名 is_active_fishing_hud_signature=true 但 is_positive_active_fishing_hud=false
        img.fill_rect_bgr(Rect{48, 24, 30, 40}, 80, 180, 220);
        img.fill_rect_bgr(Rect{1192, 28, 44, 38}, 60, 150, 210);
        bool lifted = false;
        for (const auto& ev : touch.events) {
            if (ev.op == "up") {
                lifted = true;
                break;
            }
        }
        if (!lifted) {
            draw_filled_circle(img, cast_pt.x, cast_pt.y, 28, 25, 30, 235);
        }
        return img;
    });

    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{640, 260}, 0.26, 2.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(ar.invalid_knob_early_abort);

    double up_ts = -1.0;
    int move_cnt = 0;
    int post_up_taps = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "move") ++move_cnt;
        if (ev.op == "up" && up_ts < 0.0) up_ts = ev.ts;
        if (up_ts >= 0.0 && ev.ts > up_ts && (ev.op == "down" || ev.op == "click")) {
            ++post_up_taps;
        }
    }
    EXPECT_EQ(move_cnt, 0);
    EXPECT_TRUE(up_ts > 0.0);
    EXPECT_EQ(post_up_taps, 0);
    bool saw_zero_act_fish = false;
    for (const auto& line : logs) {
        if (line.find("[AIM] cancel_cast ") != std::string::npos &&
            line.find("already_invalid=1 skip_drag=1") != std::string::npos &&
            line.find(" act_fish=0 ") != std::string::npos) {
            saw_zero_act_fish = true;
            break;
        }
    }
    EXPECT_TRUE(saw_zero_act_fish);
}

// 瞄准阶段视觉 2 帧防抖与 1 帧 OCR 立即触发 + 结构化触发源诊断日志回归测试。
PETIT_TEST(AimVisualStaminaTwoFrameDebounceAndOcrImmediate) {
    BobberHookResetGuard hook_guard;
    CoordMapper mapper(1280, 720);

    // 合成高对比度低体力吐司模板（深炭底 + 亮白字符）
    Image toast_tpl(48, 22, 3);
    toast_tpl.fill_bgr(55, 55, 55);
    toast_tpl.fill_rect_bgr({8, 6, 6, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({20, 6, 8, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({34, 6, 6, 10}, 240, 240, 240);

    auto draw_hollow_orange_zero = [&](Image& img) {
        const Rect hz = mapper.bottom_anchored_roi("hunger_zero", 0);
        const int cx = hz.x + hz.w / 2;
        const int cy = hz.y + hz.h / 2;
        for (int dy = -8; dy <= 8; ++dy) {
            for (int dx = -5; dx <= 5; ++dx) {
                if (std::abs(dx) < 4 && std::abs(dy) < 6) continue;
                const int px = cx + dx;
                const int py = cy + dy;
                if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                    img.set_bgr(px, py, 20, 110, 245);
                }
            }
        }
    };
    auto stamp_toast = [&](Image& img) {
        const Rect strip = mapper.roi("low_stamina_strip");
        img.fill_rect_bgr(strip, 55, 55, 55);
        const Rect troi = mapper.roi("low_stamina_toast");
        const int ox = troi.x + 120;
        const int oy = troi.y + 20;
        for (int y = 0; y < toast_tpl.height(); ++y) {
            for (int x = 0; x < toast_tpl.width(); ++x) {
                const auto* p = toast_tpl.ptr(x, y);
                img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
            }
        }
    };
    auto stamp_center_toast_pill = [&](Image& img) {
        const Rect r = mapper.roi("center_toast");
        const int x0 = r.x + 80;
        const int y0 = r.y + 20;
        img.fill_rect_bgr({x0, y0, 220, 28}, 52, 52, 52);
        for (int gx = 0; gx < 6; ++gx) {
            img.fill_rect_bgr({x0 + 36 + gx * 24, y0 + 6, 8, 16}, 242, 242, 242);
        }
    };
    auto has_full_diag_log = [&](const std::vector<std::string>& logs, std::string_view expected_trigger) {
        const std::string tok = "trigger=" + std::string(expected_trigger);
        for (const auto& line : logs) {
            if (line.find(tok) != std::string::npos &&
                line.find("zero_score=") != std::string::npos &&
                line.find("zero_geom_ok=") != std::string::npos &&
                line.find("toast_score=") != std::string::npos &&
                line.find("slot_visible=") != std::string::npos &&
                line.find("food_configured=") != std::string::npos &&
                line.find("eat_pt=(") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    // 1. 单帧纯视觉 hunger_zero 与单帧纯视觉 low_stamina_toast（第 2 帧恢复正常）均不得中断瞄准。
    for (const bool flash_zero : {true, false}) {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        FoodVision food;
        food.set_no_stamina_template(toast_tpl);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 320};
        int frame_no = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return (frame_no <= 1) ? make_miss_ai_bobber({620, 320}) : make_solid_ai_bobber(target, 0.96);
            });
        LambdaFrames frames([&](int idx) {
            frame_no = idx;
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(145, 115, 55);
            if (idx == 1) {
                if (flash_zero) draw_hollow_orange_zero(img);
                else stamp_toast(img);
            }
            return img;
        });
        LambdaHudProbe hud([]() { return true; });
        auto live_fish = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 80.0;
            return std::vector<FishShadow>{f};
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.food = &food;

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.18, 1.5, true, true, OceanSide::None, false, {},
            live_fish, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_FALSE(ar.stamina_exhausted);
        EXPECT_TRUE(ar.status != AimCastStatus::StaminaExhausted);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_FALSE(petit::services::last_aim_stamina_abort_record().valid());
    }

    // 2. 连续 2 帧纯视觉 hunger_zero / low_stamina_toast 正常触发 stamina_exhausted，并记录结构化触发源与全量诊断日志。
    for (const bool two_frame_zero : {true, false}) {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        FoodVision food;
        food.set_no_stamina_template(toast_tpl);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        int frames_seen = 0;
        petit::detail::set_bobber_detect_test_hook(
            [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_miss_ai_bobber({620, 320});
            });
        LambdaFrames frames([&](int idx) {
            frames_seen = idx;
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(145, 115, 55);
            if (two_frame_zero) draw_hollow_orange_zero(img);
            else stamp_toast(img);
            return img;
        });
        LambdaHudProbe hud([]() { return true; });
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.food = &food;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 320}, 0.18, 1.5, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.stamina_exhausted);
        EXPECT_EQ(ar.status, AimCastStatus::StaminaExhausted);
        EXPECT_EQ(frames_seen, 2);

        const auto rec = petit::services::last_aim_stamina_abort_record();
        const auto expected_src = two_frame_zero
                                      ? petit::services::EatTriggerSource::AimHungerZero
                                      : petit::services::EatTriggerSource::AimLowStaminaToast;
        EXPECT_TRUE(rec.valid());
        EXPECT_TRUE(rec.trigger == expected_src);
        EXPECT_EQ(rec.eat_pt, mapper.bottom_anchored_point("eat_button"));
        if (two_frame_zero) {
            EXPECT_TRUE(rec.zero_geom_ok);
            EXPECT_TRUE(rec.zero_score >= FoodVision::kZeroMaskCcThreshold);
        } else {
            EXPECT_TRUE(rec.toast_score >= FoodVision::kLowStaminaToastCcThreshold);
        }
        EXPECT_TRUE(has_full_diag_log(logs, petit::services::eat_trigger_source_code(expected_src)));
    }

    // 3. OCR 低体力提示 1 帧立即生效（无需等 2 帧），触发源为 aim_ocr_no_stamina。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        FoodVision food;
        food.set_no_stamina_template(toast_tpl);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        struct NoStaminaOcr final : IOcrProvider {
            std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
                return {{"没有力气了", {540, 210, 180, 32}, 0.97}};
            }
        } ocr;

        int frames_seen = 0;
        petit::detail::set_bobber_detect_test_hook(
            [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.state = BobberState::Red;
                bh.center = {640, 320};
                bh.scale = 1.0;
                return bh;
            });
        LambdaFrames frames([&](int idx) {
            frames_seen = idx;
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(145, 115, 55);
            stamp_center_toast_pill(img);
            return img;
        });
        LambdaHudProbe hud([]() { return true; });
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.food = &food;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{640, 320}, 0.18, 1.5, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.stamina_exhausted);
        EXPECT_EQ(ar.status, AimCastStatus::StaminaExhausted);
        EXPECT_EQ(frames_seen, 1);

        const auto rec = petit::services::last_aim_stamina_abort_record();
        EXPECT_TRUE(rec.valid());
        EXPECT_TRUE(rec.trigger == petit::services::EatTriggerSource::AimOcrNoStamina);
        EXPECT_TRUE(has_full_diag_log(logs, "aim_ocr_no_stamina"));
    }
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_aim_cancel_r82] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
