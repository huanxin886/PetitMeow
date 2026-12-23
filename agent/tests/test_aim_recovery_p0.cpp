#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "aim_r24_test_support.hpp"

namespace {

using namespace petit;
using namespace petit::aim_test_support;

PETIT_TEST(P0_3_StartupKnobRedRescue_AndDraggedRedRetractGuard) {
    BobberHookResetGuard hook_guard;

    // Subcase A: 起手 stick=(0,0) 红球 -> 3 段微斜坡拖动至目标方向 68px，红球消退后接续命中松手
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point c = mapper.cast_stick_center();
        const Point feet{640, 389};
        const Point target{440, 389};
        bool saw_rescue_move = false;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.scale = 1.0;
                bh.ai_used = false;
                if (!saw_rescue_move) {
                    bh.state = BobberState::None;
                } else {
                    bh.state = BobberState::Hit;
                    bh.center = target;
                    bh.ring_cov = 0.85;
                    bh.ring_transitions = 2;
                }
                return bh;
            });

        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            int move_cnt = 0;
            for (const auto& ev : touch.events) {
                if (ev.contact == 0 && ev.op == "move") ++move_cnt;
            }
            if (move_cnt >= 3) {
                img.fill_bgr(155, 100, 25);
                saw_rescue_move = true;
                for (int y = target.y - 24; y <= target.y + 24; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = target.x - 36; x <= target.x + 36; ++x) {
                        const double ex = static_cast<double>(x - target.x) / 26.0;
                        const double ey = static_cast<double>(y - target.y) / 14.0;
                        const double r2 = ex * ex + ey * ey;
                        if (r2 >= 0.72 && r2 <= 1.28) {
                            row[x * 3 + 0] = 252;
                            row[x * 3 + 1] = 252;
                            row[x * 3 + 2] = 252;
                        }
                    }
                }
            } else {
                img.fill_bgr(165, 195, 210);
                draw_filled_circle(img, c.x, c.y, 28, 25, 30, 235);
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
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, feet);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_EQ(ar.status, AimCastStatus::HitCast);

        std::vector<TouchEvent> moves;
        for (const auto& ev : touch.events) {
            if (ev.contact == 0 && ev.op == "move") moves.push_back(ev);
        }
        EXPECT_TRUE(moves.size() >= 3u);
        EXPECT_NEAR(static_cast<double>(moves[2].x - c.x), -68.0, 2.0);
        EXPECT_NEAR(static_cast<double>(moves[2].y - c.y), 0.0, 2.0);
    }

    // Subcase B: 起手红球 3 段微斜坡挽救后 0.28s 仍红 -> 快速中止返回 CastRejected
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point c = mapper.cast_stick_center();
        const Point feet{640, 389};
        const Point target{440, 389};
        petit::detail::set_bobber_detect_test_hook(
            [](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.state = BobberState::None;
                return bh;
            });

        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(165, 195, 210);
            draw_filled_circle(img, c.x, c.y, 28, 25, 30, 235);
            return img;
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const double t0 = clock.now_s();
        const auto ar = aim_and_cast_reticle_guarded(
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, feet);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        EXPECT_EQ(ar.status, AimCastStatus::CastRejected);
        EXPECT_TRUE((clock.now_s() - t0) < 1.1);
    }

    // Subcase C: reticle_ever_seen=true 拖杆撞弱红（red_px < 500）且松手未回 idle -> 补足 >=0.90s 后单次收竿成功
    {
        FakeClock clock;
        RecordingTouch touch;
        touch.clock = &clock;
        TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VisionBundle vb;
        vb.bobber.set_templates({}, make_minimal_miss_tpl());

        const Point c = mapper.cast_stick_center();
        const Point feet{640, 389};
        const Point target{820, 340};
        int fidx = 0;
        double release_ts = -1.0;

        petit::detail::set_bobber_detect_test_hook(
            [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
                BobberHit bh{};
                bh.scale = 1.0;
                bh.ai_used = true;
                if (fidx <= 1) {
                    bh.state = BobberState::Miss;
                    bh.center = Point{620, 340};
                    bh.ai_label = ReticleClass::Miss;
                    bh.ai_confidence = 0.90;
                    bh.ai_probs = {0.02, 0.90, 0.05, 0.03};
                } else {
                    bh.state = BobberState::None;
                }
                return bh;
            });

        LambdaHudProbe hud([&]() {
            for (const auto& ev : touch.events) {
                if (ev.op == "up" && release_ts < 0.0) release_ts = ev.ts;
                if ((ev.op == "click" || ev.op == "down") && release_ts >= 0.0 &&
                    (ev.ts - release_ts) >= 0.85) {
                    return true;
                }
            }
            return false;
        });

        LambdaFrames frames([&](int) {
            ++fidx;
            clock.sleep_s(0.05);
            Image img(1280, 720, 3);
            img.fill_bgr(165, 195, 210);
            if (fidx >= 2) {
                draw_filled_circle(img, c.x, c.y, 12, 25, 30, 235);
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
            ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {}, {},
            std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, feet);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        EXPECT_EQ(ar.status, AimCastStatus::CastRejected);

        double up_t = -1.0;
        double first_retract_t = -1.0;
        int retract_cnt = 0;
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && up_t < 0.0) {
                up_t = ev.ts;
                continue;
            }
            if (up_t > 0.0 && (ev.op == "click" || ev.op == "down")) {
                ++retract_cnt;
                if (first_retract_t < 0.0) first_retract_t = ev.ts;
            }
        }
        EXPECT_TRUE(up_t > 0.0);
        EXPECT_EQ(retract_cnt, 1);
        EXPECT_TRUE((first_retract_t - up_t) >= 0.85);
    }
}

PETIT_TEST(R23_ZeroDetect_3StepNudge_AndSkipRepressWhenCastDropped) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point feet{640, 389};
    const Point target{860, 310};
    double first_up_ts = -1.0;

    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            BobberHit bh{};
            bh.scale = 1.0;
            bh.state = BobberState::None;
            return bh;
        });

    LambdaHudProbe hud([&]() {
        for (const auto& ev : touch.events) {
            if (ev.op == "up" && first_up_ts < 0.0) first_up_ts = ev.ts;
            if ((ev.op == "click" || ev.op == "down") && first_up_ts >= 0.0 &&
                (ev.ts - first_up_ts) >= 0.85) {
                return true;
            }
        }
        return false;
    });

    LambdaFrames frames([&](int) {
        clock.sleep_s(0.08);
        Image img(1280, 720, 3);
        img.fill_bgr(165, 195, 210);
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
        ctx, target, 0.20, 3.0, true, true, OceanSide::None, false, {}, {},
        std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, feet);

    EXPECT_EQ(ar.status, AimCastStatus::Cancelled);
    EXPECT_FALSE(ar.cast_released);

    int moves_before_first_up = 0;
    double up_t = -1.0;
    int repress_down_cnt = 0;
    int retract_after_settle_cnt = 0;
    for (const auto& ev : touch.events) {
        if (up_t < 0.0) {
            if (ev.op == "move") ++moves_before_first_up;
            if (ev.op == "up") up_t = ev.ts;
        } else {
            if ((ev.op == "down" || ev.op == "click") && (ev.ts - up_t) < 0.50) {
                ++repress_down_cnt;
            }
            if ((ev.op == "down" || ev.op == "click") && (ev.ts - up_t) >= 0.85) {
                ++retract_after_settle_cnt;
            }
        }
    }
    EXPECT_EQ(moves_before_first_up, 3);
    EXPECT_EQ(repress_down_cnt, 0);
    EXPECT_EQ(retract_after_settle_cnt, 1);
}

// Run 78 红线端到端验证：进瞄镜头平移 >240px 时，is_inner_shore_near_feet 必须返回 false，
// 严禁借旧脚位误放 85px 远水偏抛。
PETIT_TEST(Redline_Run78_InnerShoreRejectsOversizedCameraPanE2E) {
    BobberHookResetGuard hook_guard;

    FakeClock clock;
    RecordingTouch touch;
    touch.clock = &clock;
    TouchGuard guard(touch, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VisionBundle vb;
    vb.bobber.set_templates({}, make_minimal_miss_tpl());

    const Point pre_aim_target{920, 320};
    const Point pre_aim_feet{640, 380};
    const Point post_aim_fish{620, 320};
    const Point far_bobber{705, 320}; // 距 post_aim_fish 85px (>76px 且 <=98px)

    int tick = 0;
    petit::detail::set_bobber_detect_test_hook(
        [&](const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*) {
            ++tick;
            if (tick == 1) {
                return make_miss_ai_bobber(Point{960, 320});
            }
            return make_solid_ai_bobber(far_bobber, 0.99);
        });

    auto live_fish = [&](const ImageView&) {
        FishShadow f{};
        f.cx = post_aim_fish.x;
        f.cy = post_aim_fish.y;
        f.score = 75.0;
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
        ctx, pre_aim_target, 0.20, 1.5, true, true, OceanSide::None, false, {},
        live_fish, std::nullopt, CastStrategy::V040Adaptive, {}, {}, true, pre_aim_feet);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_FALSE(ar.hit_fish);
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
    std::cout << "[test_aim_recovery_p0] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
