#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "aim_r24_test_support.hpp"
#include "petit/food_vision.hpp"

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
