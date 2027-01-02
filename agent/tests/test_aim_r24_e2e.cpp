#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "aim_r24_test_support.hpp"
#include "petit/illuminant.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "tasks/fishing/aim/aim_r24_guards.hpp"
#include "tasks/fishing/core/fishing_core.hpp"

namespace {

using namespace petit;
using namespace petit::aim_test_support;

PETIT_TEST(R24_E2E_FirstLiveSnap_LocalCropPriority_AndNoNeighborHijackAfterMiss) {
    BobberHookResetGuard hook_guard;

    // Subcase A: 首帧局部裁窗命中非触边原鱼，不得触发全图 live_fish_detect_fn
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 320};
        int local_calls = 0;
        int full_calls = 0;
        Rect first_crop{};

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_solid_ai_bobber(Point{644, 322}, 0.96);
            });

        LocalFishDetectFn local_fn = [&](const ImageView&, const Rect& roi) {
            if (local_calls == 0) {
                first_crop = roi;
            }
            ++local_calls;
            FishShadow f{};
            f.cx = 642;
            f.cy = 321;
            f.score = 60.0;
            return std::vector<FishShadow>{f};
        };
        auto full_fn = [&](const ImageView&) {
            ++full_calls;
            FishShadow f{};
            f.cx = 642;
            f.cy = 321;
            f.score = 60.0;
            return std::vector<FishShadow>{f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive, local_fn);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);
        EXPECT_TRUE(local_calls >= 1);
        EXPECT_EQ(full_calls, 0);
        EXPECT_NEAR(static_cast<double>(first_crop.w), kAimR24FirstSnapWindowPx720, 2.0);
        EXPECT_NEAR(static_cast<double>(first_crop.h), kAimR24FirstSnapWindowPx720, 2.0);
    }

    // Subcase B: 首帧检鱼未命中（原鱼被白圈遮挡），后续仅 145px 外有邻鱼，
    // 依靠原锁锚点保护高置信实线直接 2 帧命中，不被邻鱼劫持触发 clamped。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{600, 320};
        int frame_idx = 0;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                if (frame_idx <= 1) {
                    return make_miss_ai_bobber(Point{612, 324});
                }
                return make_solid_ai_bobber(Point{612, 324}, 0.96);
            });

        auto full_fn = [&](const ImageView&) -> std::vector<FishShadow> {
            if (frame_idx <= 1) {
                return {};
            }
            FishShadow neighbor{};
            neighbor.cx = 745; // 距原锚 145px 的邻鱼
            neighbor.cy = 320;
            neighbor.score = 65.0;
            return {neighbor};
        };

        LambdaFrames frames([&](int) {
            ++frame_idx;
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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_FALSE(ar.clamped);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);
        EXPECT_TRUE(std::abs(ar.final_fish.x - target.x) <= 20);
    }
}

PETIT_TEST(R24_E2E_DraggedIntoRed_NearFishSinglePullbackRecoversHit) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point c = mapper.cast_stick_center();
    const Point feet{640, 460};
    const Point target{595, 361};
    int frame_idx = 0;
    bool saw_pullback_move = false;
    int max_stick_r_before_pullback = 0;

    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            if (frame_idx == 1) {
                return make_miss_ai_bobber(Point{600, 540});
            }
            if (frame_idx == 2) {
                return make_miss_ai_bobber(Point{599, 369});
            }
            if (!saw_pullback_move) {
                BobberHit none{};
                none.scale = 1.0;
                none.state = BobberState::None;
                return none;
            }
            return make_solid_ai_bobber(Point{597, 363}, 0.95);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = target.x;
        f.cy = target.y;
        f.score = 70.0;
        return std::vector<FishShadow>{f};
    };

    LambdaFrames frames([&](int) {
        ++frame_idx;
        clock.sleep_s(0.05);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);

        int last_r = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "move") {
                const int r = static_cast<int>(std::lround(
                    std::hypot(static_cast<double>(ev.x - c.x), static_cast<double>(ev.y - c.y))));
                if (r > max_stick_r_before_pullback) {
                    max_stick_r_before_pullback = r;
                }
                last_r = r;
            }
        }
        if (frame_idx >= 3 && max_stick_r_before_pullback >= 45 &&
            last_r <= static_cast<int>(std::lround(max_stick_r_before_pullback * 0.85))) {
            saw_pullback_move = true;
        }
        if (frame_idx >= 3 && !saw_pullback_move) {
            draw_filled_circle(img, c.x, c.y, 26, 25, 30, 235);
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
        ctx, target, 0.20, 3.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, feet);
    EXPECT_TRUE(saw_pullback_move);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_EQ(ar.status, AimCastStatus::HitCast);
}

PETIT_TEST(R24_E2E_ReelOrdinaryFish_FasterConfirmAndCadence_PreservesFirstHoldGuard) {
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    IlluminantCache illum;
    BiteDetector bite;
    VisionBundle vb;

    Image calm(1280, 720, 3);
    calm.fill_bgr(110, 95, 75);

    const double t0 = clock.now_s();
    LambdaHudProbe hud([&]() { return (clock.now_s() - t0) >= 1.10; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.018);
        Image img = calm.clone();
        const double elapsed = clock.now_s() - t0;
        if (elapsed >= 0.105 && elapsed < 1.10) {
            draw_yellow_ripple_button(img);
        }
        return img;
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.bite = &bite;
    ctx.vision = &vb;

    FixedFishingConfig cfg{};
    cfg.cast_strategy = CastStrategy::V040Adaptive;
    cfg.reel_timeout_s = 4.0;
    cfg.idle_confirm_min_s = 1.00;
    cfg.ocr_catch_name = false;

    const ReelResult rr = run_reel_loop(ctx, cfg, illum, calm.view());
    EXPECT_EQ(rr.outcome, ReelOutcome::Caught);

    double first_down = -1.0;
    double first_up = -1.0;
    double second_down = -1.0;
    for (const auto& ev : touch.events) {
        if (ev.contact != 0) continue;
        if (ev.op == "down") {
            if (first_down < 0.0) {
                first_down = ev.ts;
            } else if (second_down < 0.0) {
                second_down = ev.ts;
            }
        } else if (ev.op == "up" && first_down >= 0.0 && first_up < 0.0) {
            first_up = ev.ts;
        }
    }
    EXPECT_TRUE(first_down >= 0.0);
    EXPECT_TRUE(first_up > first_down);
    EXPECT_TRUE((first_up - first_down) >= 0.065);
    EXPECT_TRUE(second_down >= 0.0);
    EXPECT_TRUE((second_down - t0) < 0.21);
    EXPECT_TRUE(rr.pulse_taps >= 7);
}

PETIT_TEST(R27_FirstLiveSnap_CameraZoomShiftFallback_AndOriginGuardReset) {
    BobberHookResetGuard hook_guard;

    // 1. 单元测试：镜头平移 190px 的真鱼被平移兜底档采纳；遮挡原锚（<=45px）时默认拒绝，空水虚线确认后放行。
    {
        const Point pred_pt{722, 318};
        const Point bob_far{797, 308};
        const Point bob_occl{730, 320};
        FishShadow shifted_fish{};
        shifted_fish.cx = 532;
        shifted_fish.cy = 322;
        shifted_fish.score = 72.0;

        EXPECT_FALSE(select_first_live_snap_fish({shifted_fish}, pred_pt, bob_far, false, true, 1.0).has_value());
        const auto accepted = select_first_live_snap_camera_shift_fish(
            {shifted_fish}, pred_pt, bob_far, false, true, 1.0);
        EXPECT_TRUE(accepted.has_value());
        EXPECT_EQ(accepted->cx, 532);
        EXPECT_FALSE(select_first_live_snap_camera_shift_fish(
                         {shifted_fish}, pred_pt, bob_occl, false, true, 1.0)
                         .has_value());
        const auto shifted_after_miss = select_first_live_snap_camera_shift_fish(
            {shifted_fish}, pred_pt, bob_occl, false, true, 1.0, /*allow_when_near_pred=*/true);
        EXPECT_TRUE(shifted_after_miss.has_value());
        EXPECT_EQ(shifted_after_miss->cx, 532);
        EXPECT_FALSE(select_first_live_snap_camera_shift_fish(
                         {shifted_fish}, pred_pt, bob_occl, true, false, 1.0, /*allow_when_near_pred=*/true)
                         .has_value());

        FishShadow closer_other{};
        closer_other.cx = 582;
        closer_other.cy = 320;
        closer_other.score = 68.0;
        const auto tracked_first = select_first_live_snap_camera_shift_fish(
            {shifted_fish, closer_other}, pred_pt, bob_far, false, true, 1.0);
        EXPECT_TRUE(tracked_first.has_value());
        EXPECT_EQ(tracked_first->cx, 532);
    }

    // 2. 端到端测试：进瞄镜头拉远平移 190px 后重标定至 (532,322) 并命中放竿。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point pre_zoom_target{722, 318};
        const Point post_zoom_fish{532, 322};
        bool jumped_toward_shifted = false;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "move" && ev.x < mapper.cast_stick_center().x - 20) {
                        jumped_toward_shifted = true;
                    }
                }
                if (!jumped_toward_shifted) {
                    return make_miss_ai_bobber(Point{797, 308});
                }
                return make_solid_ai_bobber(Point{536, 324}, 0.97);
            });

        LocalFishDetectFn local_fn = [&](const ImageView&, const Rect& roi) {
            if (post_zoom_fish.x >= roi.x && post_zoom_fish.x < roi.right() &&
                post_zoom_fish.y >= roi.y && post_zoom_fish.y < roi.bottom()) {
                FishShadow f{};
                f.cx = post_zoom_fish.x;
                f.cy = post_zoom_fish.y;
                f.score = 72.0;
                return std::vector<FishShadow>{f};
            }
            return std::vector<FishShadow>{};
        };
        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = post_zoom_fish.x;
            f.cy = post_zoom_fish.y;
            f.score = 72.0;
            return std::vector<FishShadow>{f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, pre_zoom_target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive, local_fn);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);
        EXPECT_TRUE(jumped_toward_shifted);
        EXPECT_TRUE(std::abs(ar.final_fish.x - post_zoom_fish.x) <= 10);
    }
}

PETIT_TEST(R27_SolidEdgeRelease_RequiresCenterNudgeBeforeWideSolidLock) {
    BobberHookResetGuard hook_guard;

    // 1. 56px 擦边亮 99% 实线 -> 必须至少 1 次向鱼心收心微调再 2 帧确认放竿。
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point target{640, 340};
    int move_count = 0;

    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            int cur_moves = 0;
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move") {
                    ++cur_moves;
                }
            }
            move_count = cur_moves;
            if (cur_moves == 0) {
                return make_solid_ai_bobber(Point{584, 340}, 0.99);
            }
            return make_solid_ai_bobber(Point{632, 340}, 0.99);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = target.x;
        f.cy = target.y;
        f.score = 75.0;
        return std::vector<FishShadow>{f};
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_EQ(ar.status, AimCastStatus::HitCast);
    EXPECT_TRUE(move_count >= 1);
    EXPECT_TRUE(std::abs(ar.final_bobber.x - target.x) <= 20);

    // 2. 80px 大偏心擦边实线：第 1 次微调收至 56px 后继续第 2 次微调至 22px，在 verify_max_passes=7 内完成 2 帧确认放竿。
    {
        FakeClock clock2;
        RecordingTouch touch2;
        touch2.clock = &clock2;
        TouchGuard guard2(touch2, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper2(1280, 720);
        VisionBundle vb2;
        vb2.bobber.set_templates({}, make_minimal_miss_tpl());

        int moves2 = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int cur = 0;
                for (const auto& ev : touch2.events) {
                    if (ev.contact == 0 && ev.op == "move") {
                        ++cur;
                    }
                }
                moves2 = cur;
                if (cur == 0) return make_solid_ai_bobber(Point{560, 340}, 0.99);
                if (cur == 1) return make_solid_ai_bobber(Point{584, 340}, 0.99);
                return make_solid_ai_bobber(Point{618, 340}, 0.99);
            });

        LambdaFrames frames2([&](int) {
            clock2.sleep_s(0.04);
            Image img(1280, 720, 3);
            img.fill_bgr(155, 110, 40);
            return img;
        });

        TaskContext ctx2{};
        ctx2.frames = &frames2;
        ctx2.touch = &guard2;
        ctx2.clock = &clock2;
        ctx2.mapper = &mapper2;
        ctx2.vision = &vb2;

        const auto ar2 = aim_and_cast_reticle_guarded(
            ctx2, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar2.hit_fish);
        EXPECT_EQ(ar2.status, AimCastStatus::HitCast);
        EXPECT_TRUE(moves2 >= 2);
        EXPECT_TRUE(std::abs(ar2.final_bobber.x - target.x) <= 25);
    }
}

PETIT_TEST(R28_RightHudRedBobberFilter_AndEdgeSaturatedHotThreshold) {
    BobberHookResetGuard hook_guard;

    // 1. 右侧 HUD 鱼竿红漂误检跳变至 (1160,416)（>300px）必须被过滤，不污染 prev_bobber。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 280};
        int call_idx = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                ++call_idx;
                if (call_idx == 1) {
                    return make_miss_ai_bobber(Point{600, 310});
                }
                if (call_idx == 2) {
                    BobberHit bad{};
                    bad.state = BobberState::Red;
                    bad.center = Point{1160, 416};
                    bad.score = 0.94;
                    bad.ai_used = true;
                    bad.ai_label = ReticleClass::Red;
                    bad.ai_confidence = 0.94;
                    bad.ai_probs[static_cast<std::size_t>(ReticleClass::Red)] = 0.94;
                    return bad;
                }
                return make_solid_ai_bobber(Point{638, 282}, 0.98);
            });

        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 72.0;
            return std::vector<FishShadow>{f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);
        EXPECT_FALSE(ar.clamped);
    }

    // 2. 红线验证（单鱼顶边上限铁律 Run 28/78）：
    //    摇杆顶死边界（stick=114px）且纯纵向距鱼 64px（>62px 且 |dy|=64>45）时：
    //    - 默认 solid_edge_saturated_max_dist_720=62px 必须因 !nudge_edge_saturated 门控拒绝放行（不得被 solid_protected_on_origin <=68 绕过）；
    //    - 热覆写 solid_edge_saturated_max_dist_720=70px 后放行，并精确记录 initial_bobber / initial_fish。
    auto run_pegged_64px = [&](const PondHotTuningProfile* hot_override) {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 260};
        int tick = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                ++tick;
                if (tick == 1) {
                    return make_miss_ai_bobber(Point{640, 500});
                }
                return make_solid_ai_bobber(Point{640, 324}, 0.98);
            });

        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 75.0;
            return std::vector<FishShadow>{f};
        };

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

        ScopedPondHotTuningProfile hot_guard(hot_override);
        return aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 2.5, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
    };

    const auto strict_res = run_pegged_64px(nullptr);
    EXPECT_FALSE(strict_res.cast_released);

    PondHotTuningProfile wide_hot{};
    wide_hot.solid_edge_saturated_max_dist_720 = 70.0;
    const auto hot_res = run_pegged_64px(&wide_hot);
    EXPECT_TRUE(hot_res.cast_released);
    EXPECT_TRUE(hot_res.hit_fish);
    EXPECT_TRUE(hot_res.initial_bobber.has_value());
    EXPECT_EQ(hot_res.initial_bobber->x, 640);
    EXPECT_EQ(hot_res.initial_bobber->y, 500);
    EXPECT_TRUE(hot_res.initial_fish.has_value());
    EXPECT_EQ(hot_res.initial_fish->x, 640);
    EXPECT_EQ(hot_res.initial_fish->y, 260);
}

PETIT_TEST(ShiftLeft_OuterSolidSeed_RequiresDistinctRenderFrameAndSolidLabel) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point target{640, 320};
    const double t0 = clock.now_s();
    int bob_calls = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++bob_calls;
            if (bob_calls == 2) {
                BobberHit none_like = make_solid_ai_bobber(Point{642, 321}, 0.92);
                none_like.ai_label = ReticleClass::None;
                none_like.ai_probs = {0.92, 0.26, 0.05, 0.0};
                none_like.ring_cov = 0.56;
                none_like.ring_transitions = 4;
                return none_like;
            }
            return make_solid_ai_bobber(Point{642, 321}, 0.95);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = 640;
        f.cy = 320;
        f.score = 60.0;
        return std::vector<FishShadow>{f};
    };

    int cap_calls = 0;
    LambdaFrames frames([&](int) {
        ++cap_calls;
        clock.sleep_s(0.005);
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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, target, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(cap_calls >= 3);
    EXPECT_TRUE((clock.now_s() - t0) >= 0.20 + 0.036);
}

PETIT_TEST(Run85_MultiFishSchool_HighConfSolidOccludedReleasesWithoutHijack) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point target_a{640, 320};
    const Point neighbor_b{770, 310};
    bool jumped = false;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move" && ev.x < mapper.cast_stick_center().x - 15) {
                    jumped = true;
                }
            }
            if (!jumped) {
                return make_miss_ai_bobber(Point{720, 420});
            }
            // 落点压中真鱼 A 亮 92% 实线（p_miss=0.04），真鱼 A 被亮圈遮挡
            BobberHit h = make_solid_ai_bobber(Point{642, 322}, 0.92);
            h.ai_probs = {0.04, 0.04, 0.92, 0.0};
            return h;
        });

    auto detect_fish = [&](const ImageView&) {
        std::vector<FishShadow> out;
        if (!jumped) {
            FishShadow fa{};
            fa.cx = target_a.x;
            fa.cy = target_a.y;
            fa.score = 76.0;
            out.push_back(fa);
        }
        // 落点后仅邻鱼 B（距落点 128px）仍可见，绝不得劫持目标拖飞实线落点
        FishShadow fb{};
        fb.cx = neighbor_b.x;
        fb.cy = neighbor_b.y;
        fb.score = 74.0;
        out.push_back(fb);
        return out;
    };
    LocalFishDetectFn local_fn = [&](const ImageView& img, const Rect& roi) {
        std::vector<FishShadow> out;
        for (const auto& f : detect_fish(img)) {
            if (f.cx >= roi.x && f.cx < roi.right() && f.cy >= roi.y && f.cy < roi.bottom()) {
                out.push_back(f);
            }
        }
        return out;
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, target_a, 0.20, 3.0, true, true, OceanSide::None, false, {},
        detect_fish, std::nullopt, CastStrategy::V040Adaptive, local_fn);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_EQ(ar.status, AimCastStatus::HitCast);
    EXPECT_TRUE(std::abs(ar.final_bobber.x - 642) <= 10);
}

PETIT_TEST(Run88_VerticalDyExceeds24px_PerformsCenterNudgeBeforeRelease) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point fish_pt{640, 280};
    bool nudged_up = false;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move" && ev.y < mapper.cast_stick_center().y - 5) {
                    nudged_up = true;
                }
            }
            // 初始落点在鱼正下方 dy=+36px（|dy|=36 > 24px），虽 hypot=36<=44 且 96% 实线，
            // 必须先向上纵向微调压近鱼心（dy=+6px）再 2 帧确认松手。
            const Point pos = nudged_up ? Point{640, 286} : Point{640, 316};
            BobberHit h = make_solid_ai_bobber(pos, 0.96);
            h.ai_probs = {0.02, 0.02, 0.96, 0.0};
            return h;
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = fish_pt.x;
        f.cy = fish_pt.y;
        f.score = 78.0;
        return std::vector<FishShadow>{f};
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, fish_pt, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(nudged_up);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(std::abs(ar.final_bobber.y - fish_pt.y) <= 12);
}

PETIT_TEST(Run90_VerifyMissRelocate_CapsJumpResetsToPreventMultiFishPingPong) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point fish_a{445, 270};
    const Point fish_b{595, 285};
    int cur_bob_x = 450;
    int bob_calls = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++bob_calls;
            for (auto it = touch.events.rbegin(); it != touch.events.rend(); ++it) {
                if (it->op == "move") {
                    cur_bob_x = std::clamp(520 + (it->x - cast_pt.x), 420, 620);
                    break;
                }
            }
            // 奇数帧 Solid、偶数帧在 verify 内闪成 Miss，模拟双鱼交替遮挡诱发 verify-Miss 重锚。
            if (bob_calls % 2 == 1) {
                BobberHit h = make_solid_ai_bobber(Point{cur_bob_x, 280}, 0.78);
                h.ai_probs = {0.10, 0.12, 0.78, 0.0};
                return h;
            }
            return make_miss_ai_bobber(Point{cur_bob_x, 280});
        });

    auto full_fn = [&](const ImageView&) {
        // 永远只暴露离当前浮漂更远的那条鱼（距离 ~145px），考验是否会被无限来回重锚 Ping-Pong。
        FishShadow f{};
        const Point far_fish = (std::abs(cur_bob_x - fish_a.x) < std::abs(cur_bob_x - fish_b.x)) ? fish_b : fish_a;
        f.cx = far_fish.x;
        f.cy = far_fish.y;
        f.score = 80.0;
        return std::vector<FishShadow>{f};
    };

    LambdaHudProbe hud([]() { return true; });
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.04);
        Image img(1280, 720, 3);
        img.fill_bgr(155, 110, 40);
        return img;
    });

    int jump_logs = 0;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.vision = &vb;
    ctx.log = [&](std::string_view line) {
        if (line.find("0.3.7直达首跳") != std::string_view::npos) {
            ++jump_logs;
        }
    };

    (void)aim_and_cast_reticle_guarded(
        ctx, fish_a, 0.20, 1.4, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    // 初始至多 1 次首跳 + 跨鱼重锚至多允许 1 次首跳重置（<=2 次），绝不无限 Ping-Pong。
    EXPECT_TRUE(jump_logs <= 2);
}

PETIT_TEST(Run91_LiveVisibleFish80pxAway_NeverBypassedByOriginPredict) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.cast_stick_center();
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    // 复现 Run 90 r=91：开瞄原锚在 (530,420)，切鱼后真实可见鱼影稳停在 (547,349)（距浮漂 80px、|dy|=77px），
    // 即使 96% Solid 且原点锚接近浮漂，严禁直接松手放空竿，必须向上微调逼近真鱼 (547,349) 后再放竿。
    const Point live_fish_pt{547, 349};
    bool nudged_up = false;
    int fish_calls = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move" && ev.y < cast_pt.y - 10) {
                    nudged_up = true;
                }
            }
            const Point pos = nudged_up ? Point{545, 355} : Point{526, 426};
            BobberHit h = make_solid_ai_bobber(pos, 0.96);
            h.ai_probs = {0.02, 0.02, 0.96, 0.0};
            return h;
        });

    auto full_fn = [&](const ImageView&) {
        ++fish_calls;
        FishShadow f{};
        // 首帧报原锚 (530,420) 建立 origin_guard，后续帧报真实可见鱼影 (547,349)
        if (fish_calls <= 1) {
            f.cx = 530;
            f.cy = 420;
        } else {
            f.cx = live_fish_pt.x;
            f.cy = live_fish_pt.y;
        }
        f.score = 88.0;
        return std::vector<FishShadow>{f};
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, Point{530, 420}, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(nudged_up);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(std::abs(ar.final_bobber.y - live_fish_pt.y) <= 20);
}

// Run 94 回归 1：1 次微调后浮漂仍偏在鱼影下方 >24px（如 r=45 dy=+28、r=55 dy=+32、r=92 dy=+29），
// 不得被 high_conf_solid_fast_release 或 v_nudge==1 分支直接放行，必须继续触发第 2 次上抬微调居中后再松手。
PETIT_TEST(Run94_OneNudgeBelowFishDyOver24_TriggersSecondUpwardNudge) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point fish_pt{780, 240};
    int verify_nudge_moves = 0;
    int last_seen_move_idx = 0;
    int tick = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++tick;
            if (tick == 1) {
                return make_miss_ai_bobber(Point{780, 460});
            }
            // 统计首跳结束后的收心微调次数
            int cur_moves = 0;
            for (const auto& ev : touch.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (tick == 2) {
                last_seen_move_idx = cur_moves;
                return make_solid_ai_bobber(Point{760, 290}, 0.99);
            }
            if (cur_moves > last_seen_move_idx) {
                ++verify_nudge_moves;
                last_seen_move_idx = cur_moves;
            }
            // 未微调前 dy=+50px；第 1 次微调真实上移 20px 后仍偏下 dy=+30px (dist=36px <= 46px)；第 2 次微调抬至 dy=+4px。
            if (verify_nudge_moves == 0) {
                return make_solid_ai_bobber(Point{760, 290}, 0.99);
            }
            if (verify_nudge_moves == 1) {
                return make_solid_ai_bobber(Point{760, 270}, 0.99);
            }
            return make_solid_ai_bobber(Point{778, 244}, 0.99);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = fish_pt.x;
        f.cy = fish_pt.y;
        f.score = 88.0;
        return std::vector<FishShadow>{f};
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, fish_pt, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(verify_nudge_moves >= 2);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE((ar.final_bobber.y - fish_pt.y) <= 24);
}

// Run 94 回归 2：单鱼进瞄缩放平移（如 r=86 旧锚 (726,354) -> 现鱼 (661,284)，浮漂 (715,325) 距旧锚 34px、距现鱼 68px），
// 不得误抹空 nearby 触发假「鱼群」遮挡空水松手，必须保留现鱼并微调拉到现鱼处再松手。
PETIT_TEST(Run94_SingleFishZoomShift_PreservesNearbyAndNudgesInsteadOfSchoolRelease) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point pre_zoom_fish{726, 354};
    const Point settled_fish{661, 284};
    int tick = 0;
    bool nudged_to_settled = false;
    int jump_moves = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++tick;
            if (tick == 1) {
                return make_miss_ai_bobber(Point{898, 524});
            }
            int cur_moves = 0;
            for (const auto& ev : touch.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (tick == 2) {
                jump_moves = cur_moves;
                return make_solid_ai_bobber(Point{715, 325}, 0.98);
            }
            if (cur_moves > jump_moves) {
                nudged_to_settled = true;
                return make_solid_ai_bobber(Point{666, 288}, 0.98);
            }
            return make_solid_ai_bobber(Point{715, 325}, 0.98);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        if (tick <= 1) {
            f.cx = pre_zoom_fish.x;
            f.cy = pre_zoom_fish.y;
        } else {
            f.cx = settled_fish.x;
            f.cy = settled_fish.y;
        }
        f.score = 87.0;
        return std::vector<FishShadow>{f};
    };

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

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, pre_zoom_fish, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(nudged_to_settled);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(std::hypot(static_cast<double>(ar.final_bobber.x - settled_fish.x),
                           static_cast<double>(ar.final_bobber.y - settled_fish.y)) <= 20.0);
}

// Run 96 回归：摇杆在屏幕中段远未顶边时，第 1 次微调遇到 1 帧未渲染位移 (<4px) 且浮漂仍在鱼下方 dy=+46px (dist=58px)，
// 不得误判 nudge_edge_saturated 绕过 below_dy_ok 直接空竿放行，必须继续第 2 次上抬微调居中后松手（复现 r=96）。
PETIT_TEST(Run96_MidStickUnmovedFirstNudge_DoesNotFalseTriggerEdgeSatBypassingBelowDy) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point fish_pt{789, 254};
    int verify_nudge_moves = 0;
    int last_seen_move_idx = 0;
    int tick = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++tick;
            if (tick == 1) {
                return make_miss_ai_bobber(Point{836, 335});
            }
            int cur_moves = 0;
            for (const auto& ev : touch.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (tick == 2) {
                last_seen_move_idx = cur_moves;
                return make_solid_ai_bobber(Point{754, 300}, 0.99);
            }
            if (cur_moves > last_seen_move_idx) {
                ++verify_nudge_moves;
                last_seen_move_idx = cur_moves;
            }
            // 第 1 次微调后仍未渲染出位移（保持 (754,300), dy=+46px, dist=58px）；第 2 次微调才拉到鱼心 (785,258)。
            if (verify_nudge_moves < 2) {
                return make_solid_ai_bobber(Point{754, 300}, 0.99);
            }
            return make_solid_ai_bobber(Point{785, 258}, 0.99);
        });

    auto full_fn = [&](const ImageView&) {
        FishShadow f{};
        f.cx = fish_pt.x;
        f.cy = fish_pt.y;
        f.score = 88.0;
        return std::vector<FishShadow>{f};
    };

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
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, fish_pt, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(verify_nudge_moves >= 2);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE((ar.final_bobber.y - fish_pt.y) <= 24);
}

// Run 100 回归：游鱼触发 dynamic_or_reloc (core_release_r_720=36px) 且 1 微调后仍偏下 dy=+30px (dist=30px <= 36px)，
// 不得经 core_release_r_720 分支绕过 below_dy_ok 直接空竿松手（复现 Run 100 r=51 与盲审 A P2#1）。
PETIT_TEST(Run100_DynamicCoreRelease_BlocksBelowDyOver24AndTriggersSecondNudge) {
    BobberHookResetGuard hook_guard;
    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    int verify_nudge_moves = 0;
    int last_seen_move_idx = 0;
    int tick = 0;
    Point cur_fish{760, 240};
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++tick;
            if (tick == 1) {
                return make_miss_ai_bobber(Point{760, 450});
            }
            int cur_moves = 0;
            for (const auto& ev : touch.events) {
                if (ev.op == "move") ++cur_moves;
            }
            if (tick == 2) {
                last_seen_move_idx = cur_moves;
                return make_solid_ai_bobber(Point{cur_fish.x, cur_fish.y + 46}, 0.98);
            }
            if (cur_moves > last_seen_move_idx) {
                ++verify_nudge_moves;
                last_seen_move_idx = cur_moves;
            }
            if (verify_nudge_moves == 0) {
                return make_solid_ai_bobber(Point{cur_fish.x, cur_fish.y + 46}, 0.98);
            }
            if (verify_nudge_moves == 1) {
                // 1 微调后 dist=30px <= core_release_r_720(36px) 但 dy=+30px > 24px，必须继续第 2 次上抬微调。
                return make_solid_ai_bobber(Point{cur_fish.x, cur_fish.y + 30}, 0.98);
            }
            return make_solid_ai_bobber(Point{cur_fish.x, cur_fish.y + 6}, 0.98);
        });

    auto full_fn = [&](const ImageView&) {
        // 每帧推进 2px（~40px/s >= 20px/s）激活 dynamic_or_reloc。
        cur_fish.x += 2;
        FishShadow f{};
        f.cx = cur_fish.x;
        f.cy = cur_fish.y;
        f.score = 88.0;
        return std::vector<FishShadow>{f};
    };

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
    ctx.vision = &vb;

    const auto ar = aim_and_cast_reticle_guarded(
        ctx, cur_fish, 0.20, 2.5, true, true, OceanSide::None, false, {},
        full_fn, std::nullopt, CastStrategy::V040Adaptive);
    EXPECT_TRUE(verify_nudge_moves >= 2);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE((ar.final_bobber.y - ar.final_fish.y) <= 24);
}

PETIT_TEST(PR1533_E2E_StaleTargetEarlyStopsBeforeTimeoutAndMicroProbesNearPoint) {
    BobberHookResetGuard hook_guard;

    // Case A: 过期目标（鱼影不再重检）且浮标持续响应移动（非限幅锁死）：
    // IndependentReticle 8s 超时下须在 ~4.0s 触发 #1533 提前止损 target_lost，不空耗满 8s。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        int tick_a = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                // 浮标围绕目标左右对称 ±35px 摆动（moved=70px>=7px 防 motion_clamp，stick_x 保持在中心附近不触屏缘，
                // 且 offset=35px<=40px 不触发偏移停滞），精确验证 #1533 4.0s 过期目标 target_lost 提前止损。
                const int jitter_x = ((tick_a++ % 2) == 0) ? 35 : -35;
                return make_miss_ai_bobber(Point{560 + jitter_x, 340});
            });
        auto empty_fish = [](const ImageView&) -> std::vector<FishShadow> { return {}; };
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.10);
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

        aim_internal::reset_last_aim_diag_snapshot();
        const double t0 = clock.now_s();
        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{560, 340}, 0.20, /*timeout_s=*/8.0, true, false, OceanSide::None, false, {},
            empty_fish, std::nullopt, CastStrategy::IndependentReticle);
        const double elapsed = clock.now_s() - t0;
        const auto diag = aim_internal::get_last_aim_diag_snapshot();

        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_TRUE(elapsed >= 3.8 && elapsed < 6.5);
        EXPECT_TRUE(diag.invoked);
        EXPECT_TRUE(diag.early_stopped);
        EXPECT_FALSE(diag.timed_out);
        EXPECT_EQ(diag.cancel_reason, std::string("target_lost"));
    }

    // Case B: 过期目标落点就在旧坐标附近 (<=12px)：>=2.5s 后启动有界六向微扫（发出 >=6 次扫动），
    // 未转实线即提前取消为 target_lost，不再在 dist<=12px 处原地空等到 8s 超时。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point cast_c = mapper.cast_stick_center();
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int bx = 600;
                int by = 320;
                for (auto it = touch.events.rbegin(); it != touch.events.rend(); ++it) {
                    if (it->contact == 0 && it->op == "move") {
                        bx = 600 + std::clamp(it->x - cast_c.x, -10, 10);
                        by = 320 + std::clamp(it->y - cast_c.y, -10, 10);
                        break;
                    }
                }
                return make_miss_ai_bobber(Point{bx, by});
            });
        auto empty_fish = [](const ImageView&) -> std::vector<FishShadow> { return {}; };
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.10);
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

        aim_internal::reset_last_aim_diag_snapshot();
        const double t0 = clock.now_s();
        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{600, 320}, 0.20, /*timeout_s=*/8.0, true, false, OceanSide::None, false, {},
            empty_fish, std::nullopt, CastStrategy::IndependentReticle);
        const double elapsed = clock.now_s() - t0;
        const auto diag = aim_internal::get_last_aim_diag_snapshot();

        int aim_moves = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "move") {
                ++aim_moves;
            }
        }
        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_TRUE(elapsed < 6.0);
        EXPECT_TRUE(aim_moves >= 6);
        EXPECT_TRUE(diag.early_stopped);
        EXPECT_EQ(diag.cancel_reason, std::string("target_lost"));
    }

    // Case C: 鱼影持续新鲜可见，但落点距目标始终停滞在 >40px（55px 左右往复无 >=10px 收敛）：
    // 8s 超时下须在 ~4.5s 触发 #1533 偏移停滞提前止损 out_of_range（clamped=true），不空耗满 8s。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        int tick_c = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                const int dx = ((tick_c++ % 2) == 0) ? 55 : -55;
                return make_miss_ai_bobber(Point{560 + dx, 340});
            });
        auto fresh_fish = [](const ImageView&) -> std::vector<FishShadow> {
            FishShadow f{};
            f.cx = 560;
            f.cy = 340;
            f.score = 80.0;
            return {f};
        };
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.10);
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

        aim_internal::reset_last_aim_diag_snapshot();
        const double t0 = clock.now_s();
        const auto ar = aim_and_cast_reticle_guarded(
            ctx, Point{560, 340}, 0.20, /*timeout_s=*/8.0, true, false, OceanSide::None, false, {},
            fresh_fish, std::nullopt, CastStrategy::IndependentReticle);
        const double elapsed = clock.now_s() - t0;
        const auto diag = aim_internal::get_last_aim_diag_snapshot();

        EXPECT_FALSE(ar.cast_released);
        EXPECT_TRUE(ar.clamped);
        EXPECT_TRUE(elapsed >= 4.2 && elapsed < 6.8);
        EXPECT_TRUE(diag.early_stopped);
        EXPECT_EQ(diag.cancel_reason, std::string("out_of_range"));
    }
}

namespace {

class DynamicFishYoloEngine final : public IFishInferenceEngine {
public:
    std::function<std::vector<FishDetection>()> provider;

    bool is_loaded() const override { return true; }
    Result<RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
        const auto boxes = provider ? provider() : std::vector<FishDetection>{};
        RawYoloTensor t{};
        t.dim0 = 1;
        t.dim1 = 6;
        t.dim2 = static_cast<int>(boxes.size());
        t.data.assign(static_cast<std::size_t>(t.dim1 * std::max(1, t.dim2)), 0.0f);
        // 1280x720 -> 640x640 letterbox: scale = 0.5, pad_x = 0, pad_y = 140
        const double scale = static_cast<double>(input_w) / 1280.0;
        const double pad_y = (static_cast<double>(input_h) - 720.0 * scale) * 0.5;
        for (int i = 0; i < t.dim2; ++i) {
            const auto& b = boxes[static_cast<std::size_t>(i)];
            const float cx = static_cast<float>((b.x1 + b.x2) * 0.5 * scale);
            const float cy = static_cast<float>((b.y1 + b.y2) * 0.5 * scale + pad_y);
            const float bw = static_cast<float>((b.x2 - b.x1) * scale);
            const float bh = static_cast<float>((b.y2 - b.y1) * scale);
            t.data[static_cast<std::size_t>(0 * t.dim2 + i)] = cx;
            t.data[static_cast<std::size_t>(1 * t.dim2 + i)] = cy;
            t.data[static_cast<std::size_t>(2 * t.dim2 + i)] = bw;
            t.data[static_cast<std::size_t>(3 * t.dim2 + i)] = bh;
            t.data[static_cast<std::size_t>(4 * t.dim2 + i)] = static_cast<float>(b.score);
            t.data[static_cast<std::size_t>(5 * t.dim2 + i)] = 0.0f;
        }
        return Result<RawYoloTensor>::success(std::move(t));
    }
};

Image make_river_scene_frame() {
    Image img(1280, 720, 3);
    img.fill_bgr(55, 168, 72);
    // 右侧河水区，保证 segment_river_water 检出河面且不触发海岸沙地误拒
    img.fill_rect_bgr({520, 120, 560, 360}, 100, 150, 65);
    return img;
}

} // namespace

PETIT_TEST(PR1532_1534_E2E_RiverTimeoutRetryRetargetsAndDropsPreAimRecenter) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates(make_minimal_miss_tpl(), make_minimal_miss_tpl());

    auto engine = std::make_shared<DynamicFishYoloEngine>();
    FishDetector fish_det(engine);

    // 鱼影位于右侧河面 (760, 260)，距脚下 <= 195px（无需靠岸步进）；
    // 第一次瞄准期间保持 Miss（位置微移至 (790, 255)）直至纯超时取消，
    // 随后 #1532 重目标单次重试命中 Hit 并进入抛竿，且全程抛竿前无多余水平转镜居中。
    int cast_downs = 0;
    int pre_first_cast_horiz_cam_drags = 0;
    bool first_aim_started = false;
    Point active_fish{760, 260};

    engine->provider = [&]() -> std::vector<FishDetection> {
        if (cast_downs == 1) {
            active_fish = Point{790, 255};
        }
        return {{active_fish.x - 24.0, active_fish.y - 16.0,
                 active_fish.x + 24.0, active_fish.y + 16.0, 0.95, 0}};
    };

    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            // 统计接触点 0（抛竿按钮）按下次数
            int downs = 0;
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "down") ++downs;
            }
            if (!first_aim_started && downs >= 1) {
                first_aim_started = true;
                // 检查首竿按下前是否出现大角度水平转镜（contact 1 dx >= 40px；pitch 锁俯视仅为 dy）
                int c1_down_x = 0;
                bool c1_down = false;
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "down") break;
                    if (ev.contact == 1 && ev.op == "down") {
                        c1_down = true;
                        c1_down_x = ev.x;
                    } else if (ev.contact == 1 && ev.op == "move" && c1_down) {
                        if (std::abs(ev.x - c1_down_x) >= 40) {
                            ++pre_first_cast_horiz_cam_drags;
                            c1_down = false;
                        }
                    } else if (ev.contact == 1 && ev.op == "up") {
                        c1_down = false;
                    }
                }
            }
            cast_downs = downs;
            if (downs <= 1) {
                // 首竿维持距鱼 35px 的 Miss（>28px 避免 v040 虚线早退，<=40px 避免偏移停滞早退），干净触发纯超时。
                return make_miss_ai_bobber(Point{active_fish.x - 35, active_fish.y});
            }
            // 第 2 竿（超时单次重试）立刻实线命中
            return make_solid_ai_bobber(active_fish, 0.97);
        });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.08);
        return make_river_scene_frame();
    });
    LambdaHudProbe hud([&]() { return true; });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.fish_detector = &fish_det;
    ctx.hud_probe = &hud;

    PatrolFishingConfig rcfg = PatrolFishingConfig::from_json(
        R"({"max_catches":1,"patrol_minutes":0.18,"use_onnx":true,"use_map":false,"use_cached_map":false,"auto_eat":false})");
    rcfg.bite_timeout_s = 0.25;
    rcfg.cast_strategy = CastStrategy::V040Adaptive;

    const auto rres = run_river_fishing(ctx, rcfg);
    EXPECT_TRUE(rres.ok);
    EXPECT_EQ(pre_first_cast_horiz_cam_drags, 0); // #1534 drop pre-aim recenter
    EXPECT_TRUE(cast_downs >= 2);                 // #1532 首次纯超时后同鱼单次重试
    EXPECT_TRUE(rres.casts_attempted >= 1);       // 重试命中后真实完成抛竿
}

PETIT_TEST(PR1534_E2E_RiverZeroCastEscapeSkipsApproachAfterRepeatedApproachLoss) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates(make_minimal_miss_tpl(), make_minimal_miss_tpl());

    auto engine = std::make_shared<DynamicFishYoloEngine>();
    FishDetector fish_det(engine);

    // 远距河鱼 (760, 150) 距脚下 ~295px (>195px 触发靠岸)：
    // 前两次在巡逻两帧确认时可见，一旦进入靠岸走步（左摇杆有步进且尚未开始任何抛竿）就模拟消失导致 approach 失目标；
    // 连续两次靠岸失目标触发 #1534 8s 探索 + force_direct_cast，第 3 次确认跳过靠岸直接原位瞄准并完成抛竿！
    int left_walk_downs_during_approach = 0;
    int confirm_cycles = 0;
    int visible_streak = 0;
    bool in_approach_hide = false;
    bool saw_escape_log = false;

    const Point far_fish{760, 150};
    engine->provider = [&]() -> std::vector<FishDetection> {
        if (confirm_cycles < 2 && in_approach_hide) {
            return {};
        }
        ++visible_streak;
        if (confirm_cycles < 2 && visible_streak >= 2) {
            // 两帧确认后进入靠岸期立即隐藏鱼影，触发 approach_fish_in_topdown_view 丢鱼
            in_approach_hide = true;
        }
        return {{far_fish.x - 24.0, far_fish.y - 16.0,
                 far_fish.x + 24.0, far_fish.y + 16.0, 0.95, 0}};
    };

    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            return make_solid_ai_bobber(far_fish, 0.97);
        });

    LambdaFrames frames([&](int idx) {
        clock.sleep_s(0.10);
        // 角色站立在南侧草岸 (640,420)，北侧河面位于 y∈[90,260]；交替草地明暗提供真实地面光流，
        // 允许 approach 真正完成步进并检测鱼影消失。
        Image img(1280, 720, 3);
        if ((idx % 2) == 0) {
            img.fill_bgr(55, 168, 72);
        } else {
            img.fill_bgr(43, 150, 60);
        }
        img.fill_rect_bgr({480, 90, 620, 170}, 100, 150, 65);
        return img;
    });
    LambdaHudProbe hud([&]() { return true; });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.fish_detector = &fish_det;
    ctx.hud_probe = &hud;
    ctx.log = [&](std::string_view line) {
        if (line.find("河岸靠鱼后目标鱼影消失") != std::string_view::npos) {
            ++confirm_cycles;
            visible_streak = 0;
            in_approach_hide = false;
            ++left_walk_downs_during_approach;
        }
        if (line.find("本竿跳过靠岸，在当前站位直接瞄准抛竿") != std::string_view::npos) {
            saw_escape_log = true;
        }
    };

    PatrolFishingConfig rcfg = PatrolFishingConfig::from_json(
        R"({"max_catches":1,"patrol_minutes":0.45,"use_onnx":true,"use_map":false,"use_cached_map":false,"auto_eat":false})");
    rcfg.bite_timeout_s = 0.25;
    rcfg.cast_strategy = CastStrategy::V040Adaptive;

    const auto rres = run_river_fishing(ctx, rcfg);
    EXPECT_TRUE(rres.ok);
    EXPECT_EQ(left_walk_downs_during_approach, 2);
    EXPECT_TRUE(saw_escape_log);
    EXPECT_TRUE(rres.casts_attempted >= 1);
}

PETIT_TEST(TurboV4ColdGainCap_DoesNotPolluteSharedSessionGainPrior) {
    BobberHookResetGuard hook_guard;
    petit::detail::reset_v037_session_gain_prior();

    // 1. 在 SixPond_TurboCastV4 作用域（cold_gain_prior_cap=0.75）下完成一次低 ky 命中抛竿。
    {
        PondHotTuningProfile turbo_hot = active_pond_hot_tuning();
        turbo_hot.cold_gain_prior_cap = 0.75;
        ScopedPondHotTuningProfile scope(&turbo_hot);

        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 220};
        int move_count = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int cur = 0;
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "move") ++cur;
                }
                move_count = cur;
                if (cur == 0) return make_miss_ai_bobber(Point{640, 340});
                return make_solid_ai_bobber(target, 0.99);
            });

        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 88.0;
            return std::vector<FishShadow>{f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(move_count >= 1);
    }

    // 2. 切回普通白线鱼塘（cold_gain_prior_cap=0.0）：首跳必须沿用冷启动默认增益（~1.72），
    //    绝不可被上一次 Turbo V4 写入低 ky 先验导致首跳纵向偏移翻倍过冲。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 240};
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int cur = 0;
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "move") ++cur;
                }
                if (cur == 0) return make_miss_ai_bobber(Point{640, 340});
                return make_solid_ai_bobber(target, 0.99);
            });

        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 88.0;
            return std::vector<FishShadow>{f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        // 统计本竿首跳完成后的最终摇杆纵向位移（平滑拖杆由多段 move 组成，取最远落点）
        Point down_pt{};
        bool has_down = false;
        int min_stick_dy = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact != 0) continue;
            if (ev.op == "down" && !has_down) {
                down_pt = {ev.x, ev.y};
                has_down = true;
            } else if (ev.op == "move" && has_down) {
                min_stick_dy = std::min(min_stick_dy, ev.y - down_pt.y);
            }
        }
        EXPECT_TRUE(has_down);
        // 目标 dy=-100px：冷启动 ky=1.72 对应首跳 stick_dy≈-56px；若被 0.75 先验污染会飙到 <=-105px。
        EXPECT_TRUE(min_stick_dy < -25 && min_stick_dy > -85);
    }

    petit::detail::reset_v037_session_gain_prior();
}

PETIT_TEST(SaturatedStickDoesNotCollapseSessionKyAndOuterRingCompensatesLongJump) {
    BobberHookResetGuard hook_guard;
    petit::detail::reset_v037_session_gain_prior();

    // 1. 远距饱和长拖（d0=260px，首跳推杆 norm > 152px 物理摇杆线性区）完成 HitCast 后，
    //    即使端到端有效斜率因饱和偏低，严禁写入 g_v037_session_gain，
    //    同时验证长距首跳触发外圈软饱和补偿（> 纯线性首跳推杆量）。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 120};
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int moves = 0;
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "move") ++moves;
                }
                if (moves == 0) return make_miss_ai_bobber(Point{640, 380});
                return make_solid_ai_bobber(target, 0.99);
            });
        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 90.0;
            return std::vector<FishShadow>{f};
        };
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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        Point down_pt{};
        bool has_down = false;
        int min_dy = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact != 0) continue;
            if (ev.op == "down" && !has_down) {
                down_pt = {ev.x, ev.y};
                has_down = true;
            } else if (ev.op == "move" && has_down) {
                min_dy = std::min(min_dy, ev.y - down_pt.y);
            }
        }
        // dy=-260px、冷启动 ky≈1.273、85% 阻尼线性首跳应落于饱和区（<= -165px > 152px 线性区上限）。
        EXPECT_TRUE(min_dy <= -165);
    }

    // 2. 紧接一竿 100px 短距：绝不可被上一竿饱和长拖拉崩 ky 导致猛推过冲（应保持在线性区间 -45..-85px）。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{640, 240};
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                int moves = 0;
                for (const auto& ev : touch.events) {
                    if (ev.contact == 0 && ev.op == "move") ++moves;
                }
                if (moves == 0) return make_miss_ai_bobber(Point{640, 340});
                return make_solid_ai_bobber(target, 0.99);
            });
        auto full_fn = [&](const ImageView&) {
            FishShadow f{};
            f.cx = target.x;
            f.cy = target.y;
            f.score = 90.0;
            return std::vector<FishShadow>{f};
        };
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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        Point down_pt{};
        bool has_down = false;
        int min_dy = 0;
        for (const auto& ev : touch.events) {
            if (ev.contact != 0) continue;
            if (ev.op == "down" && !has_down) {
                down_pt = {ev.x, ev.y};
                has_down = true;
            } else if (ev.op == "move" && has_down) {
                min_dy = std::min(min_dy, ev.y - down_pt.y);
            }
        }
        EXPECT_TRUE(min_dy <= -45 && min_dy >= -85);
    }

    petit::detail::reset_v037_session_gain_prior();
}

PETIT_TEST(PR47_E2E_CoastalLowerLeftGuard_RetryOnceNoNudgeAndHitCap) {
    BobberHookResetGuard hook_guard;

    // Subcase A: 海岸左下目标首帧可见、随后失锁且远处 180px 存在邻鱼 ->
    // 仅原地重看 1 帧（不移动摇杆、不跳锁邻鱼），第 2 帧仍失锁立即取消撤竿。
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{340, 560}; // 左下象限 (x<640, y>420)
        int full_calls = 0;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_miss_ai_bobber(Point{360, 555});
            });

        auto full_fn = [&](const ImageView&) -> std::vector<FishShadow> {
            ++full_calls;
            FishShadow neighbor{};
            neighbor.cx = 530; // 距左下目标 190px，超过 145px 护栏上限
            neighbor.cy = 560;
            neighbor.score = 80.0;
            return {neighbor};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::Left, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, std::nullopt,
            /*coastal_patrol=*/true);
        EXPECT_FALSE(ar.hit_fish);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
        // 失锁后仅原地重看 1 帧并在第 2 次失锁即撤竿（full_calls 严格 == 2），且不得向邻鱼推杆！
        EXPECT_EQ(full_calls, 2);
        EXPECT_TRUE(std::abs(ar.final_fish.x - target.x) <= 5);
    }

    // Subcase B: 海岸左下目标在 y=645（放宽至 y<=665 可见）实线偏心 52px（<=95px 上限）->
    // 禁止居中微调（零 move 触控事件），直接双帧确认松手命中！
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{340, 645};
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                // 浮标在目标右侧 52px（<=95px），实线高置信
                return make_solid_ai_bobber(Point{392, 645}, 0.96);
            });

        auto full_fn = [&](const ImageView&) -> std::vector<FishShadow> {
            FishShadow f{};
            f.cx = 340;
            f.cy = 645;
            f.score = 75.0;
            return {f};
        };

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

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::Left, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, std::nullopt,
            /*coastal_patrol=*/true);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);
        int move_count = 0;
        for (const auto& ev : touch.events) {
            if (ev.op == "move") ++move_count;
        }
        EXPECT_EQ(move_count, 0); // 海岸左下护栏严格禁止实线居中微调！
    }

    // Subcase C: 实线落点距锁定左下目标 115px（>95px 上限）即使高置信实线也严禁松手误钓邻鱼！
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point target{300, 560};
        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                return make_solid_ai_bobber(Point{415, 560}, 0.98); // 距目标 115px > 95px
            });

        auto full_fn = [&](const ImageView&) -> std::vector<FishShadow> {
            FishShadow locked{};
            locked.cx = 300;
            locked.cy = 560;
            locked.score = 75.0;
            FishShadow neighbor{};
            neighbor.cx = 415;
            neighbor.cy = 560;
            neighbor.score = 90.0;
            return {locked, neighbor};
        };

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
        ctx.vision = &vb;

        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 1.0, true, true, OceanSide::Left, false, {},
            full_fn, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, std::nullopt,
            /*coastal_patrol=*/true);
        EXPECT_FALSE(ar.hit_fish);
        EXPECT_FALSE(ar.cast_released);
    }

    petit::detail::reset_v037_session_gain_prior();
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
    std::cout << "[test_aim_r24_e2e] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
