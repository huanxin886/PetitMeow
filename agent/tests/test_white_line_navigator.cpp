#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/corner_turn_gate.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                  \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::cerr << "[FAIL] " << __LINE__ << ": " << (msg) << "\n";                  \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

struct LightingProfile {
    const char* name;
    double scale_b;
    double scale_g;
    double scale_r;
};

// 生成含「草地 + 暗棕路缘 + 白线 + 路边花丛」的四时段合成场景（720P 缩略 480x270）
petit::Image make_flower_bed_scene(const LightingProfile& lp, int shift_y = 0) {
    constexpr int w = 480;
    constexpr int h = 270;
    petit::Image img(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            // 基准白天草地 BGR=(82, 148, 72) + 轻微棋盘纹理供 VO 特征匹配
            const int tex = (((x + y + shift_y) / 12) % 2 == 0) ? 6 : -6;
            double b = 82.0 + tex;
            double g = 148.0 + tex;
            double r = 72.0 + tex;

            // 竖直道路中心 x=240：路缘带宽 ±12px，白线芯 ±3px
            const int dx = std::abs(x - 240);
            if (y >= 45 && y <= 245) {
                if (dx <= 3) {
                    b = 235.0; g = 238.0; r = 240.0;
                } else if (dx <= 12) {
                    b = 70.0; g = 82.0; r = 98.0;
                }
            }
            // 两侧彩色花丛干扰（x=212, x=268）
            if (((x - 212) * (x - 212) + ((y + shift_y) % 24 - 12) * ((y + shift_y) % 24 - 12)) <= 20) {
                b = 210.0; g = 110.0; r = 195.0; // 紫花
            }
            if (((x - 268) * (x - 268) + ((y + shift_y) % 24 - 12) * ((y + shift_y) % 24 - 12)) <= 20) {
                b = 85.0; g = 220.0; r = 235.0; // 黄花
            }

            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(b * lp.scale_b)), 0, 255));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(g * lp.scale_g)), 0, 255));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(r * lp.scale_r)), 0, 255));
        }
    }
    return img;
}

void test_all_four_time_of_day_ridge_detection() {
    const LightingProfile profiles[4] = {
        {"早晨(暖金)", 0.78, 0.96, 1.12},
        {"白天(标准)", 1.00, 1.00, 1.00},
        {"黄昏(橙红)", 0.62, 0.78, 1.15},
        {"晚上(冷蓝)", 0.68, 0.50, 0.42},
    };

    for (const auto& lp : profiles) {
        const auto img = make_flower_bed_scene(lp);
        const auto mask = petit::nav::extract_adaptive_white_line_ridge(img.view());
        CHECK(!mask.empty(), std::string(lp.name) + ": ridge mask should not be empty");

        int on_line = 0;
        int off_line = 0;
        for (int y = 55; y <= 235; ++y) {
            const std::uint8_t* row = mask.row(y);
            for (int x = 180; x <= 300; ++x) {
                if (row[x] == 0) continue;
                if (std::abs(x - 240) <= 5) {
                    ++on_line;
                } else {
                    ++off_line;
                }
            }
        }
        CHECK(on_line >= 400, std::string(lp.name) + ": white line recall too low (" + std::to_string(on_line) + ")");
        CHECK(off_line * 4 <= on_line, std::string(lp.name) + ": flower false positives too high (" + std::to_string(off_line) + " vs " + std::to_string(on_line) + ")");
    }
}

void test_sliding_window_stall_guard_night_and_day() {
    const LightingProfile night{"晚上(冷蓝)", 0.68, 0.50, 0.42};
    petit::nav::StallGuardConfig cfg{};
    cfg.min_window_s = 1.5;
    cfg.stall_confirm_s = 2.0;
    cfg.min_disp_px_720 = 4.0;
    cfg.max_recovery_attempts = 1;

    petit::nav::SlidingWindowStallGuard guard(cfg);
    const auto f0 = make_flower_bed_scene(night, 0);
    const auto f_moved = make_flower_bed_scene(night, 18);

    // 1. 夜晚持续移动不应误报受阻
    CHECK(guard.update(f0.view(), 0.0, 1.0) == petit::nav::StallCheckResult::Ok, "t=0 anchor");
    CHECK(!guard.last_window_completed() && !guard.last_window_progressed(), "t=0 anchor is not a completed window");
    CHECK(guard.update(f0.view(), 0.5, 1.0) == petit::nav::StallCheckResult::Ok, "t=0.5 before min_window_s");
    CHECK(!guard.last_window_completed() && !guard.last_window_progressed(), "t=0.5 incomplete window");
    CHECK(guard.update(f_moved.view(), 1.6, 1.0) == petit::nav::StallCheckResult::Ok, "night moving should stay Ok");
    CHECK(guard.last_window_completed() && guard.last_window_progressed(), "moving window confirms real progress");

    // 2. 真静止超过 stall_confirm_s 先触发 NeedRecovery，再触发 ConfirmedStalled；
    //    同拍二次调用 (elapsed_s=0) 绝不可标记为 completed/progressed（防 P1-29 误清 Exhausted）。
    guard.reset();
    CHECK(guard.recovery_attempts() == 0, "F02a reset clears recovery_attempts_ to 0");
    CHECK(guard.update(f0.view(), 10.0, 1.0) == petit::nav::StallCheckResult::Ok, "reset anchor");
    CHECK(guard.update(f0.view(), 11.6, 1.0) == petit::nav::StallCheckResult::Ok, "before confirm");
    CHECK(guard.last_window_completed() && !guard.last_window_progressed(), "stalled window does not confirm progress");
    CHECK(guard.update(f0.view(), 12.2, 1.0) == petit::nav::StallCheckResult::NeedRecovery, "first stall triggers recovery");
    CHECK(guard.recovery_attempts() == 1, "NeedRecovery increments recovery_attempts_");
    CHECK(guard.update(f0.view(), 12.2, 1.0) == petit::nav::StallCheckResult::Ok, "same-tick re-entry returns Ok");
    CHECK(!guard.last_window_completed() && !guard.last_window_progressed(),
          "P1-29 same-tick re-entry (elapsed_s=0) must NOT report completed progress");
    CHECK(guard.update(f0.view(), 14.5, 1.0) == petit::nav::StallCheckResult::ConfirmedStalled, "second stall confirms");

    // 3. F02a 回归：reset() 必须同步清零 recovery_attempts_，后续新一轮静止可重新获得 NeedRecovery 机会。
    guard.reset();
    CHECK(guard.recovery_attempts() == 0, "F02a reset after ConfirmedStalled resets recovery_attempts_");
    CHECK(guard.update(f0.view(), 20.0, 1.0) == petit::nav::StallCheckResult::Ok, "post-reset anchor");
    CHECK(guard.update(f0.view(), 22.2, 1.0) == petit::nav::StallCheckResult::NeedRecovery,
          "F02a fresh stall after reset triggers NeedRecovery before ConfirmedStalled");
}

void test_sliding_window_stall_guard_snow_and_periodic_tiles_no_false_stall() {
    auto make_blank_snow = [](bool cold, int seed, bool with_rocks) {
        petit::Image img(640, 360, 3, 0);
        const int bb = cold ? 246 : 249;
        const int bg = cold ? 222 : 245;
        const int br = cold ? 204 : 242;
        for (int y = 0; y < 360; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = 0; x < 640; ++x) {
                const int n = static_cast<int>(((x * 37 + y * 91 + seed * 131) & 3) - 1);
                int b = bb + n, g = bg + n, r = br + n;
                if (with_rocks) {
                    const int rocks[3][3] = {{180, 95, 16}, {490, 105, 18}, {460, 240, 16}};
                    for (const auto& rk : rocks) {
                        const int dx = x - rk[0], dy = y - rk[1];
                        if (dx * dx + dy * dy <= rk[2] * rk[2]) {
                            b -= 52; g -= 48; r -= 42;
                        }
                    }
                }
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(b, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(r, 0, 255));
            }
        }
        return img;
    };

    petit::nav::StallGuardConfig cfg{};
    cfg.min_window_s = 1.5;
    cfg.stall_confirm_s = 2.0;
    cfg.min_disp_px_720 = 4.0;
    cfg.max_recovery_attempts = 1;
    petit::nav::SlidingWindowStallGuard guard(cfg);

    // 1. 纯白与冷蓝雪地连续行走 >6s（远超 stall_confirm_s）：绝不误报 NeedRecovery 或 ConfirmedStalled
    CHECK(guard.update(make_blank_snow(true, 1, false).view(), 0.0, 0.5) == petit::nav::StallCheckResult::Ok,
          "snow t=0 anchor");
    for (int k = 1; k <= 4; ++k) {
        const auto res = guard.update(make_blank_snow(true, 1 + k, false).view(), 1.6 * k, 0.5);
        CHECK(res == petit::nav::StallCheckResult::Ok, "blank cold snow must never false-stall");
        CHECK(guard.recovery_attempts() == 0, "blank cold snow must keep recovery_attempts=0");
    }

    // 2. 穿越纯雪地后岩石地标滚入视野：对照冻结原始锚帧立刻确认推进
    const auto enter_res = guard.update(make_blank_snow(true, 9, true).view(), 8.0, 0.5);
    CHECK(enter_res == petit::nav::StallCheckResult::Ok, "snow landmark entry stays Ok");
    CHECK(guard.last_window_completed() && guard.last_window_progressed(),
          "frozen anchor detects progress as soon as rocks enter frame");

    // 3. 无远景严格周期地砖每拍恰好移动 1 整格 (32px @ 360p = 64px @ 720p)：绝不误判卡死
    auto make_periodic_tiles = [](int shift_x, int seed) {
        petit::Image img(640, 360, 3, 0);
        for (int y = 0; y < 360; ++y) {
            std::uint8_t* row = img.row(y);
            const int v = y % 32;
            for (int x = 0; x < 640; ++x) {
                const int u = ((x - shift_x) % 32 + 32) % 32;
                const bool grout = (u < 2 || v < 2);
                const int n = static_cast<int>(((x * 19 + y * 53 + seed * 97) & 3) - 1);
                const int base = grout ? 198 : 230;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(base + n, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(base - 6 + n, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(base - 12 + n, 0, 255));
            }
        }
        return img;
    };
    guard.reset();
    CHECK(guard.update(make_periodic_tiles(0, 1).view(), 0.0, 0.5) == petit::nav::StallCheckResult::Ok,
          "periodic tile anchor");
    for (int k = 1; k <= 4; ++k) {
        const auto res = guard.update(make_periodic_tiles(k * 32, 1 + k).view(), 1.6 * k, 0.5);
        CHECK(res == petit::nav::StallCheckResult::Ok, "strict periodic tile shift must never false-stall");
    }
}

void test_state5_dead_end_blocks_opposite_pingpong_turn() {
    struct FakeClock final : public petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct TrackCameraTouch final : public petit::ITouchBackend {
        int cam_contact = -1;
        int cam_start_x = 0;
        int cam_last_x = 0;
        int right_cam_drags = 0;
        int left_cam_drags = 0;
        bool touch_down(int c, int x, int, int = 1) override {
            if (x >= 500) {
                cam_contact = c;
                cam_start_x = x;
                cam_last_x = x;
            }
            return true;
        }
        bool touch_move(int c, int x, int, int = 1) override {
            if (c == cam_contact) cam_last_x = x;
            return true;
        }
        bool touch_up(int c) override {
            if (c == cam_contact) {
                const int dx = cam_last_x - cam_start_x;
                // drag_camera_yaw_calibrated: 正向偏角 (+90° 右转) 对应正向 dx > +40，负向偏角 (-90° 左转) 对应 dx < -40
                if (dx > 40) ++right_cam_drags;
                else if (dx < -40) ++left_cam_drags;
                cam_contact = -1;
            }
            return true;
        }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        std::function<petit::Image(int)> fn;
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(fn(idx++));
        }
    };

    auto make_scene_720 = [](int mode, int seq) {
        // mode 0: 竖直直道白线 (x=640, y=140..540)
        // mode 1: 右转直角拐角（无前臂，右臂 x=640..940 @ y=415，身后短尾 y=435..520）
        // mode 2: 状态 5 反向左臂诱饵（无前臂/无右臂/无后臂，左侧悬空横臂 x=340..530 @ y=415，强制触发 Lost 并落入状态 5）
        petit::Image img(1280, 720, 3, 0);
        img.fill_bgr(55, 168, 72);
        // 每帧轻移四角纹理块保证 route_frame_changed=true（不影响白线区域）
        const int shift = (seq % 4) * 20;
        img.fill_rect_bgr({120 + shift, 120, 48, 48}, 115, 95, 72);
        img.fill_rect_bgr({1040 - shift, 120, 48, 48}, 92, 122, 84);
        if (mode == 0) {
            img.fill_rect_bgr({622, 140, 36, 400}, 43, 85, 132);
            img.fill_rect_bgr({636, 140, 8, 400}, 238, 238, 238);
        } else if (mode == 1) {
            img.fill_rect_bgr({622, 425, 36, 100}, 43, 85, 132);
            img.fill_rect_bgr({636, 425, 8, 100}, 238, 238, 238);
            img.fill_rect_bgr({640, 397, 300, 36}, 43, 85, 132);
            img.fill_rect_bgr({640, 411, 300, 8}, 238, 238, 238);
        } else {
            // 位于脚底水平略偏下 (y=432, 相对 feet 约 -95°)，避开状态 2b 的 [-75°, +75°] 前向锥补角，
            // 确保落入状态 5 且 snap.left_px 远大于 corner_arm_min_px，直接验证状态 5 防反向乒乓保护。
            img.fill_rect_bgr({340, 418, 190, 36}, 43, 85, 132);
            img.fill_rect_bgr({340, 432, 190, 8}, 238, 238, 238);
        }
        return img;
    };

    FakeClock clk;
    TrackCameraTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;
    ScriptFrames frames{};
    int post_turn_confirm_frames = 0;
    frames.fn = [&](int seq) {
        if (seq == 0) return make_scene_720(0, seq);
        if (touch_be.right_cam_drags == 0) return make_scene_720(1, seq);
        // 首次右转 90° 后 rotate_camera_to_vertical 内的 1 帧闭环复核返回已对正的直道，
        // 随后主循环立即可见左侧反向横臂诱饵，精确压测状态 5 防乒乓拦截。
        if (post_turn_confirm_frames++ == 0) return make_scene_720(0, seq);
        return make_scene_720(2, seq);
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
    ctx.is_stopping = [&]() { return frames.idx >= 25; };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "白线单测";
    cfg.line_detector = "cv";
    cfg.dead_end_mode = "stop";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.max_total_minutes = 1.0;
    cfg.opposite_bounce_lock_s = 3.0;

    petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
    const auto stats = nav.run();

    CHECK(stats.forward_steps >= 1, "should advance at least 1 straight step before corner");
    CHECK(stats.corner_turns == 1, "state 5 must block opposite ping-pong turn after right corner (corner_turns=" +
                                       std::to_string(stats.corner_turns) + ")");
    CHECK(touch_be.right_cam_drags >= 1, "expected initial right 90 deg camera drag");
    CHECK(touch_be.left_cam_drags == 0, "state 5 must not emit opposite left ping-pong camera drag");
    CHECK(guard.active_count() == 0, "all touch contacts must be released on exit");
    bool saw_left_turn_log = false;
    for (const auto& l : logs) {
        if (l.find("左转 90°") != std::string::npos || l.find("宽角罗盘检测到斜向拐角白线") != std::string::npos) {
            saw_left_turn_log = true;
        }
    }
    CHECK(!saw_left_turn_log, "state 5 must not log opposite left/compass corner turn while bounce-locked");
    CHECK(stats.reason.find("巡线途中连续丢线") != std::string::npos,
          "expected clean state-5 lost exit after blocking ping-pong (reason=" + stats.reason + ")");
}

void test_corner_turn_gate_bounce_repeat_and_burst_limits() {
    // 1. choose_corner_turn_sign 对称与偏好消歧
    CHECK(petit::nav::choose_corner_turn_sign(10, 15, 24, 0) == 0, "below threshold => 0");
    CHECK(petit::nav::choose_corner_turn_sign(36, 10, 24, 0) == -1, "left only => -1");
    CHECK(petit::nav::choose_corner_turn_sign(10, 36, 24, 0) == 1, "right only => +1");
    CHECK(petit::nav::choose_corner_turn_sign(40, 50, 24, -1) == -1, "preferred left >= 60% of right => -1");
    CHECK(petit::nav::choose_corner_turn_sign(20, 50, 24, -1) == 1, "preferred left below threshold => +1");
    CHECK(petit::nav::choose_corner_turn_sign(24, 50, 24, -1) == 1, "preferred left < 60% of right => +1");

    // 2. WhiteLineNavigator 语义：时间 + 步数双条件反向乒乓锁 & 原地同点锁
    petit::nav::CornerTurnGateConfig wl_cfg{};
    wl_cfg.cooldown_s = 1.2;
    wl_cfg.opposite_bounce_lock_s = 2.8;
    wl_cfg.opposite_bounce_min_steps = 2;
    wl_cfg.repeat_spot_lock_s = 2.2;
    wl_cfg.repeat_spot_min_steps = 1;
    wl_cfg.post_turn_exit_steps = 2;
    wl_cfg.burst_reset_window_s = 0.0;
    petit::nav::CornerTurnGate wl_gate(wl_cfg);

    CHECK(!wl_gate.is_turn_blocked(1, 100.0, 5, true), "initial right turn allowed");
    wl_gate.record_turn(1, 100.0, 5, 90.0);
    CHECK(wl_gate.in_cooldown(100.5), "inside cooldown window");
    CHECK(wl_gate.is_bounce_blocked(-1, 101.0, 5), "opposite blocked by time & step");
    CHECK(wl_gate.is_bounce_blocked(-1, 103.5, 6), "opposite still blocked when steps < 2");
    CHECK(!wl_gate.is_bounce_blocked(-1, 103.5, 7), "opposite unblocked once time & step satisfied");
    CHECK(wl_gate.is_repeat_spot_blocked(1, 101.5, 5), "same-spot repeat blocked before stepping");
    CHECK(!wl_gate.is_repeat_spot_blocked(1, 101.5, 6), "repeat unblocked after advancing 1 step");
    wl_gate.consume_post_turn_step();
    wl_gate.consume_post_turn_step();
    CHECK(!wl_gate.in_cooldown(101.3), "cooldown expires after time and exit steps");

    // 3. 鱼塘语义：单弯连转上限、超时清零与直道衰减
    petit::nav::CornerTurnGateConfig pond_cfg{};
    pond_cfg.cooldown_s = 0.9;
    pond_cfg.opposite_bounce_lock_s = 4.0;
    pond_cfg.opposite_bounce_min_steps = 0;
    pond_cfg.repeat_spot_min_steps = 0;
    pond_cfg.post_turn_exit_steps = 3;
    pond_cfg.burst_reset_window_s = 4.2;
    pond_cfg.max_burst_steps = 2;
    pond_cfg.max_burst_deg = 135.0;
    petit::nav::CornerTurnGate pond_gate(pond_cfg);

    pond_gate.record_turn(1, 200.0, 0, 80.0);
    CHECK(!pond_gate.burst_exhausted(), "1st 80deg turn below burst cap");
    CHECK(pond_gate.is_bounce_blocked(-1, 203.0, 0), "pond opposite blocked < 4s");
    pond_gate.record_turn(1, 201.5, 0, 60.0);
    CHECK(pond_gate.burst_exhausted(), "2 turns / 140deg hits burst cap");
    pond_gate.reset_burst_with_cooldown(201.5, 1.0, 2);
    CHECK(!pond_gate.burst_exhausted() && pond_gate.post_turn_forward_steps == 2, "reset_burst clears cap and sets exit steps");
    pond_gate.on_straight_step(10.0);
    pond_gate.on_straight_step(10.0);
    CHECK(pond_gate.post_turn_forward_steps == 0, "straight steps drain post_turn_forward_steps");
    pond_gate.record_turn(-1, 210.0, 0, 90.0);
    pond_gate.expire_burst_if_stale(214.5);
    CHECK(pond_gate.last_turn_sign == 0 && pond_gate.burst_steps == 0, "stale window expires burst state");

    // 4. camera_control 线性标定曲线与小角死区
    CHECK(petit::nav::compute_linear_yaw_dx_720(8.0, 145.0, 1.05, 12.0, 165.0, 260.0) == 0.0,
          "small angle below deadzone returns 0");
    const double dx90 = petit::nav::compute_linear_yaw_dx_720(90.0, 145.0, 1.05, 12.0, 165.0, 260.0);
    CHECK(std::abs(dx90 - 239.5) < 1e-6, "linear 90 deg dx matches calibrated formula");
}

// 生成确保 route_frame_changed=true 的 720p 草地背景（多块移动纹理）
petit::Image make_moving_grass_720(int seq) {
    petit::Image img(1280, 720, 3, 0);
    img.fill_bgr(55, 168, 72);
    for (int k = 0; k < 4; ++k) {
        const int gy = 140 + ((k * 110 + seq * 34) % 400);
        img.fill_rect_bgr({300, gy, 56, 36}, 38, 128, 52);
        img.fill_rect_bgr({920, gy, 56, 36}, 38, 128, 52);
    }
    return img;
}

void test_step_forward_resume_invokes_step_progress_and_enforces_budget() {
    struct FakeClock final : public petit::IClock {
        double t = 10.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct DummyTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct VaryingFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(make_moving_grass_720(idx++));
        }
    };
    struct ResumeBudgetHooks final : public petit::nav::IWhiteLineTaskHooks {
        int progress_calls = 0;
        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            petit::nav::WhiteLineSnapshot snap{};
            snap.route.status = petit::RouteStatus::Ambiguous;
            snap.route.feet = {640, 457};
            snap.route.nearest = {640, 420};
            snap.route.angle = -1.5707963267948966;
            snap.route.heading = -1.5707963267948966;
            snap.up_px = 64; // 命中 State 2a -> step_forward_resume
            return snap;
        }
        petit::nav::WhiteLineHookResult on_step_progress(
            int, const petit::nav::WhiteLineSnapshot&) override {
            if (++progress_calls >= 3) {
                return {petit::nav::HookDecision::Abort, "无树步数预算耗尽"};
            }
            return {};
        }
    };

    FakeClock clk;
    DummyTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    VaryingFrames frames;
    ResumeBudgetHooks hooks;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.is_stopping = [&]() { return frames.idx >= 15; };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "白线续走预算单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.allow_corner_turns = true;
    cfg.use_stall_guard = false;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    const auto stats = nav.run();
    CHECK(hooks.progress_calls == 3, "step_forward_resume must invoke on_step_progress every step");
    CHECK(!stats.completed, "budget abort from step_forward_resume must stop navigator");
    CHECK(stats.forward_steps == 3, "expected exactly 3 forward steps before budget abort");
    CHECK(stats.reason == "无树步数预算耗尽", "unexpected abort reason: " + stats.reason);
    CHECK(guard.active_count() == 0, "all touch contacts released");
}

void test_prev_frame_consumed_once_on_lost_debounce_continue() {
    struct FakeClock final : public petit::IClock {
        double t = 20.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct DummyTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(make_moving_grass_720(idx++));
        }
    };
    struct MotionCountHooks final : public petit::nav::IWhiteLineTaskHooks {
        int obs_calls = 0;
        int motion_changed_calls = 0;
        petit::nav::WhiteLineHookResult on_frame_motion(
            const petit::ImageView&, const petit::ImageView&, bool changed, petit::VirtualJoystick&) override {
            if (changed) ++motion_changed_calls;
            return {};
        }
        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            petit::nav::WhiteLineSnapshot snap{};
            snap.route.feet = {640, 457};
            snap.route.nearest = {640, 420};
            snap.route.angle = -1.5707963267948966;
            snap.route.heading = -1.5707963267948966;
            // 第 0 帧 Follow 推 1 步生成 prev_frame；第 1~3 帧连续 Lost（前 2 帧防抖 continue，第 3 帧退出）
            snap.route.status = (obs_calls++ == 0) ? petit::RouteStatus::Follow : petit::RouteStatus::Lost;
            snap.up_px = (snap.route.status == petit::RouteStatus::Follow) ? 120 : 0;
            return snap;
        }
    };

    FakeClock clk;
    DummyTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    MotionCountHooks hooks;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "防抖消费单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.allow_corner_turns = false;
    cfg.use_stall_guard = false;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    (void)nav.run();
    CHECK(hooks.motion_changed_calls == 1,
          "prev_frame must be consumed once instead of re-checking on debounce continue (got=" +
              std::to_string(hooks.motion_changed_calls) + ")");
}

void test_corner_180_overshoot_triggers_90_deg_rollback() {
    struct FakeClock final : public petit::IClock {
        double t = 30.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct TrackCamTouch final : public petit::ITouchBackend {
        int cam_contact = -1;
        int cam_start_x = 0;
        int cam_last_x = 0;
        int right_drags = 0;
        int left_drags = 0;
        bool touch_down(int c, int x, int, int = 1) override {
            if (x >= 500) {
                cam_contact = c;
                cam_start_x = x;
                cam_last_x = x;
            }
            return true;
        }
        bool touch_move(int c, int x, int, int = 1) override {
            if (c == cam_contact) cam_last_x = x;
            return true;
        }
        bool touch_up(int c) override {
            if (c == cam_contact) {
                const int dx = cam_last_x - cam_start_x;
                if (dx > 40) ++right_drags;
                else if (dx < -40) ++left_drags;
                cam_contact = -1;
            }
            return true;
        }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        std::function<petit::Image(int)> fn;
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(fn(idx++));
        }
    };

    petit::CoordMapper mapper(1280, 720);
    const petit::Point feet = petit::route_feet(mapper);
    auto make_scene = [feet](int mode, int seq) {
        petit::Image img = make_moving_grass_720(seq);
        if (mode == 0) {
            // 正常竖直直道
            img.fill_rect_bgr({622, 140, 36, 400}, 43, 85, 132);
            img.fill_rect_bgr({636, 140, 8, 400}, 238, 238, 238);
        } else if (mode == 1) {
            // 右转直角拐角（无前臂，右臂长）
            img.fill_rect_bgr({622, feet.y, 36, 100}, 43, 85, 132);
            img.fill_rect_bgr({636, feet.y, 8, 100}, 238, 238, 238);
            img.fill_rect_bgr({640, feet.y - 24, 300, 36}, 43, 85, 132);
            img.fill_rect_bgr({640, feet.y - 10, 300, 8}, 238, 238, 238);
        } else {
            // 180° 过冲结构：脚底正前方是长直旧来路 (ahead >= 150)，身后无路 (behind < 150)，
            // 且原拐角腿出现在反侧（右侧转镜过冲 -> 左分支沿 feet.y 延伸 >= 55，右分支无）。
            img.fill_rect_bgr({622, 140, 36, feet.y - 125}, 43, 85, 132);
            img.fill_rect_bgr({636, 140, 8, feet.y - 125}, 238, 238, 238);
            img.fill_rect_bgr({400, feet.y - 18, 240, 36}, 43, 85, 132);
            img.fill_rect_bgr({400, feet.y - 4, 240, 8}, 238, 238, 238);
        }
        return img;
    };

    FakeClock clk;
    TrackCamTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    std::vector<std::string> logs;
    ScriptFrames frames{};
    frames.fn = [&](int seq) {
        if (seq == 0) return make_scene(0, seq);
        if (touch_be.right_drags == 0) return make_scene(1, seq);
        if (touch_be.left_drags == 0) return make_scene(2, seq); // 首拍右转后返回 180° 过冲画面
        return make_scene(0, seq);                                // 反向纠偏 -90° 后恢复正前直道
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "过冲回拉单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.max_steps = 2;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
    const auto stats = nav.run();
    CHECK(stats.completed, "navigator should complete after 180 overshoot rollback");
    CHECK(touch_be.right_drags >= 1, "expected initial +90 right camera drag");
    CHECK(touch_be.left_drags >= 1, "expected -90 opposite rollback drag on 180 overshoot");
    bool saw_overshoot_warn = false;
    for (const auto& l : logs) {
        if (l.find("180° 过冲") != std::string::npos) {
            saw_overshoot_warn = true;
            break;
        }
    }
    CHECK(saw_overshoot_warn, "expected 180 overshoot warning log");
    CHECK(guard.active_count() == 0, "all touch contacts released");
}

void test_state3b_overshoot_backstep_hook_and_timeout() {
    struct FakeClock final : public petit::IClock {
        double t = 50.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct DummyTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(make_moving_grass_720(idx++));
        }
    };
    struct State3bHooks final : public petit::nav::IWhiteLineTaskHooks {
        int obs_calls = 0;
        int recovery_calls = 0;
        int last_side_sign = -99;
        bool abort_on_recovery = true;
        FakeClock* clk = nullptr;
        double advance_clock_before_step_s = 0.0;

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            petit::nav::WhiteLineSnapshot snap{};
            snap.route.feet = {640, 457};
            snap.route.nearest = {640, 420};
            snap.route.angle = -1.5707963267948966;
            snap.route.heading = -1.5707963267948966;
            snap.fused_mask = petit::Image(1280, 720, 1, 0);
            if (obs_calls++ == 0) {
                snap.route.status = petit::RouteStatus::Follow;
                snap.up_px = 120;
            } else {
                // 冲过顶点：纯 Lost，前/左/右均无臂，身后下方有白线 -> 命中 State 3b
                snap.route.status = petit::RouteStatus::Lost;
                snap.up_px = 0;
                snap.left_px = 0;
                snap.right_px = 0;
                snap.down_px = 40;
                if (clk != nullptr && advance_clock_before_step_s > 0.0) {
                    clk->sleep_s(advance_clock_before_step_s);
                }
            }
            return snap;
        }
        petit::nav::WhiteLineHookResult on_recovery_step(int side_sign) override {
            ++recovery_calls;
            last_side_sign = side_sign;
            if (abort_on_recovery) {
                return {petit::nav::HookDecision::Abort, "state3b_budget_hit"};
            }
            return {};
        }
    };

    const petit::ResourceResolver dummy_resolver({}, {});

    // (a) State 3b 成功后必须回调 on_recovery_step(0) 并遵守其 Abort 决策
    {
        FakeClock clk;
        DummyTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames;
        State3bHooks hooks;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &dummy_resolver; // 启用 live_runtime 以命中 State 3b

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "State3b回调单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.allow_corner_turns = false;
        cfg.use_stall_guard = false;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
        const auto stats = nav.run();
        CHECK(hooks.recovery_calls == 1, "State 3b must call on_recovery_step(0)");
        CHECK(hooks.last_side_sign == 0, "State 3b must pass side_sign=0");
        CHECK(!stats.completed && stats.reason == "state3b_budget_hit",
              "State 3b must honor Abort from on_recovery_step");
        CHECK(guard.active_count() == 0, "all touch contacts released");
    }

    // (b) State 3b 推杆前/期间超时，当 complete_on_timeout=true 时必须按正常完成结束
    {
        FakeClock clk;
        DummyTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames;
        State3bHooks hooks;
        hooks.abort_on_recovery = false;
        hooks.clk = &clk;
        hooks.advance_clock_before_step_s = 120.0; // 进入 State 3b 时已超 deadline_

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &dummy_resolver;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "State3b超时单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.allow_corner_turns = false;
        cfg.use_stall_guard = false;
        cfg.complete_on_timeout = true;
        cfg.max_total_minutes = 1.0;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
        const auto stats = nav.run();
        CHECK(stats.completed, "State 3b timeout with complete_on_timeout=true must finish_ok");
        CHECK(guard.active_count() == 0, "all touch contacts released");
    }
}

void test_route_lost_emits_throttled_white_line_runtime_shot() {
    struct FakeClock final : public petit::IClock {
        double t = 200.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct DummyTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3, 0);
            img.fill_bgr(55, 168, 72);
            const int shift = (idx++ % 4) * 20;
            img.fill_rect_bgr({120 + shift, 120, 48, 48}, 115, 95, 72);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };
    struct LostHooks final : public petit::nav::IWhiteLineTaskHooks {
        int calls = 0;
        FakeClock* clk = nullptr;
        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(const petit::ImageView&, double) override {
            ++calls;
            petit::nav::WhiteLineSnapshot snap{};
            snap.fused_mask = petit::Image(1280, 720, 1, 0);
            snap.route.feet = {640, 415};
            snap.route.status = petit::RouteStatus::Lost;
            // 在第 3 帧前将时钟推进超出 10s 节流窗，验证节流释放后可再发出 1 条
            if (calls == 3 && clk != nullptr) {
                clk->t += 12.0;
            }
            return snap;
        }
    };

    FakeClock clk;
    DummyTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    LostHooks hooks;
    hooks.clk = &clk;
    std::vector<std::string> shot_lines;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) {
        if (line.rfind("@@PETIT:SHOT@@ ", 0) == 0) {
            shot_lines.emplace_back(line);
        }
    };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "丢线语义采图单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.allow_corner_turns = false;
    cfg.use_stall_guard = false;
    cfg.max_total_minutes = 1.0;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    const auto stats = nav.run();
    CHECK(!stats.completed, "unmoved all-lost run should finish with error after debounce");
    // 3 帧连续 Lost：第 1 帧发射，第 2 帧在 10s 窗口内被节流，第 3 帧时钟 +12s 后再次发射 -> 共 2 条
    CHECK(shot_lines.size() == 2u,
          "RouteStatus::Lost must emit throttled white_line shots (expected 2, got " +
              std::to_string(shot_lines.size()) + ")");
    if (!shot_lines.empty()) {
        const std::string payload_str = shot_lines[0].substr(std::string_view("@@PETIT:SHOT@@ ").size());
        const auto parsed = petit::parse_json(payload_str);
        CHECK(parsed.ok() && parsed.value.is_object(), "white_line shot JSON must be valid");
        if (parsed.ok() && parsed.value.is_object()) {
            const auto* ev = parsed.value.find("event");
            const auto* st = parsed.value.find("stage");
            const auto* tg = parsed.value.find("tag");
            CHECK(ev != nullptr && ev->as_string() == "white_line", "shot event must be white_line");
            CHECK(st != nullptr && st->as_string() == "route_lost", "shot stage must be route_lost");
            CHECK(tg != nullptr && tg->as_string() == "model:white_line|reason:route_lost",
                  "shot tag must match structured route_lost format");
        }
    }
}

void test_dead_end_skip_step_retries_and_failed_side_turn_rolls_back() {
    struct FakeClock final : public petit::IClock {
        double t = 300.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct TrackCamTouch final : public petit::ITouchBackend {
        int cam_contact = -1;
        int sx = 0, lx = 0;
        int left_drags = 0;
        int right_drags = 0;
        bool touch_down(int cid, int x, int, int = 1) override {
            if (x >= 500) {
                cam_contact = cid;
                sx = lx = x;
            }
            return true;
        }
        bool touch_move(int cid, int x, int, int = 1) override {
            if (cid == cam_contact) lx = x;
            return true;
        }
        bool touch_up(int cid) override {
            if (cid == cam_contact) {
                const int dx = lx - sx;
                if (dx < -40) ++left_drags;
                else if (dx > 40) ++right_drags;
                cam_contact = -1;
            }
            return true;
        }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int x0, int, int x1, int, int, int = 0, int = 1) override {
            const int dx = x1 - x0;
            if (dx < -40) ++left_drags;
            else if (dx > 40) ++right_drags;
            return true;
        }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3, 0);
            img.fill_bgr(55, 168, 72);
            const int shift = (idx++ % 5) * 40;
            img.fill_rect_bgr({100 + shift, 120, 96, 96}, 210, 180, 90);
            img.fill_rect_bgr({980 - shift, 160, 96, 96}, 40, 70, 185);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };

    // 1. on_dead_end 返回 SkipStep 时（路线终点补砍），导航器必须重置 lost 并继续重观测，再由下一次 on_dead_end 正常完成。
    {
        struct EndCatchupHooks final : public petit::nav::IWhiteLineTaskHooks {
            int obs_calls = 0;
            int dead_end_calls = 0;
            std::optional<petit::nav::WhiteLineSnapshot> custom_observe(const petit::ImageView&, double heading) override {
                ++obs_calls;
                petit::nav::WhiteLineSnapshot snap{};
                snap.fused_mask = petit::Image(1280, 720, 1, 0);
                snap.route.feet = {640, 415};
                snap.route.heading = heading;
                if (obs_calls <= 2) {
                    snap.route.status = petit::RouteStatus::Follow;
                    snap.route.angle = heading;
                    snap.route.nearest = {640, 390};
                    snap.up_px = 120;
                    snap.line_px = 400;
                } else {
                    snap.route.status = petit::RouteStatus::End;
                    snap.up_px = 0;
                    snap.line_px = 80;
                }
                return snap;
            }
            petit::nav::WhiteLineHookResult on_dead_end(int, petit::Image&, double, petit::VirtualJoystick&) override {
                ++dead_end_calls;
                if (dead_end_calls == 1) {
                    return {petit::nav::HookDecision::SkipStep, ""};
                }
                return {petit::nav::HookDecision::Complete, "补砍后确认终点"};
            }
        };

        FakeClock clk;
        TrackCamTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames;
        EndCatchupHooks hooks;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "终点补砍SkipStep单测";
        cfg.line_detector = "cv";
        cfg.dead_end_mode = "stop";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.allow_corner_turns = false;
        cfg.use_stall_guard = false;
        cfg.max_total_minutes = 1.0;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
        const auto stats = nav.run();
        CHECK(stats.completed, "SkipStep route-end catchup should eventually complete cleanly (" + stats.reason + ")");
        CHECK(hooks.dead_end_calls == 2,
              "on_dead_end should be called twice (1 SkipStep + 1 Complete), got " +
                  std::to_string(hooks.dead_end_calls));
    }

    // 2. 严格模式下转镜左转 90° 后前方为空白无续臂 -> 立即回滚 +90° 且不调用 on_corner_turned，随后屏蔽左侧不再重复左拐。
    {
        struct BadCornerRollbackHooks final : public petit::nav::IWhiteLineTaskHooks {
            const TrackCamTouch* tb = nullptr;
            int steps_seen = 0;
            int corner_turned_calls = 0;
            bool has_distinct_line_only_observe() const noexcept override { return true; }

            petit::nav::WhiteLineSnapshot make_straight(double heading) const {
                petit::nav::WhiteLineSnapshot snap{};
                snap.fused_mask = petit::Image(1280, 720, 1, 0);
                snap.route.feet = {640, 415};
                snap.route.heading = heading;
                snap.route.status = petit::RouteStatus::Follow;
                snap.route.angle = heading;
                snap.route.nearest = {640, 390};
                snap.up_px = 120;
                snap.line_px = 400;
                snap.rail_x_720 = 640.0;
                snap.leg_rows = 80;
                snap.ahead_px_720 = 120.0;
                return snap;
            }
            petit::nav::WhiteLineSnapshot make_left_arm_end(double heading) const {
                petit::nav::WhiteLineSnapshot snap{};
                snap.fused_mask = petit::Image(1280, 720, 1, 0);
                snap.route.feet = {640, 415};
                snap.route.heading = heading;
                snap.route.status = petit::RouteStatus::End;
                snap.up_px = 0;
                snap.left_px = 95;
                snap.right_px = 0;
                snap.line_px = 240;
                return snap;
            }
            std::optional<petit::nav::WhiteLineSnapshot> custom_observe(const petit::ImageView&, double heading) override {
                if (steps_seen == 0) {
                    return make_straight(heading);
                }
                return make_left_arm_end(heading);
            }
            std::optional<petit::nav::WhiteLineSnapshot> custom_observe_line_only(
                const petit::ImageView&, double heading) override {
                // 起步未移动前返回笔直白线通过 startup_probe；左转后立即返回空白无续臂以验证回滚。
                if (steps_seen == 0) {
                    return make_straight(heading);
                }
                if (tb != nullptr && tb->left_drags > 0 && tb->right_drags == 0) {
                    petit::nav::WhiteLineSnapshot snap{};
                    snap.fused_mask = petit::Image(1280, 720, 1, 0);
                    snap.route.feet = {640, 415};
                    snap.route.heading = heading;
                    snap.route.status = petit::RouteStatus::Lost;
                    snap.up_px = 0;
                    snap.line_px = 0;
                    return snap;
                }
                return make_left_arm_end(heading);
            }
            petit::nav::WhiteLineHookResult on_step_progress(int forward_steps, const petit::nav::WhiteLineSnapshot&) override {
                steps_seen = forward_steps;
                return {};
            }
            void on_corner_turned(int) override { ++corner_turned_calls; }
            petit::nav::WhiteLineHookResult on_dead_end(int, petit::Image&, double, petit::VirtualJoystick&) override {
                return {petit::nav::HookDecision::Complete, "回滚后安全结束"};
            }
        };

        FakeClock clk;
        TrackCamTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames;
        BadCornerRollbackHooks hooks;
        hooks.tb = &tb;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "严格模式误拐回滚单测";
        cfg.line_detector = "cv";
        cfg.dead_end_mode = "stop";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.allow_corner_turns = true;
        cfg.strict_vertical_align = true;
        cfg.use_stall_guard = false;
        cfg.max_total_minutes = 1.0;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
        const auto stats = nav.run();
        CHECK(stats.completed, "failed side turn should rollback and mask side instead of looping (" + stats.reason + ")");
        CHECK(hooks.corner_turned_calls == 0,
              "rolled-back turn must NOT invoke on_corner_turned, got " +
                  std::to_string(hooks.corner_turned_calls));
        CHECK(tb.left_drags >= 1 && tb.right_drags >= 1,
              "must see both left turn and opposite rollback camera drag (L=" +
                  std::to_string(tb.left_drags) + ", R=" + std::to_string(tb.right_drags) + ")");
    }
}

void test_missing_line_lateral_recovery_hint_recovers_before_line_lost() {
    struct FakeClock final : public petit::IClock {
        double t = 400.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += std::max(0.0, s); }
    };
    struct TrackJoyTouch final : public petit::ITouchBackend {
        std::vector<int> move_xs;
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int cid, int x, int, int = 1) override {
            if (cid == 0) move_xs.push_back(x);
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    };
    struct ScriptFrames final : public petit::IFrameSource {
        int idx = 0;
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3, 0);
            img.fill_bgr(55, 168, 72);
            const int shift = (idx++ % 5) * 40;
            img.fill_rect_bgr({100 + shift, 120, 96, 96}, 210, 180, 90);
            img.fill_rect_bgr({980 - shift, 160, 96, 96}, 40, 70, 185);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };

    // #1803：砍树后空白帧丢线时，消费业务侧横向找线提示 (+1 向右) 成功找回白线并清除残余提示，避免 line_lost 停止。
    struct LateralHintHooks final : public petit::nav::IWhiteLineTaskHooks {
        int obs_calls = 0;
        int recovery_steps = 0;
        int last_recovery_side = 0;
        int clear_calls = 0;
        int budget = 0;

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(const petit::ImageView&, double heading) override {
            ++obs_calls;
            petit::nav::WhiteLineSnapshot snap{};
            snap.fused_mask = petit::Image(1280, 720, 1, 0);
            snap.route.feet = {640, 415};
            snap.route.heading = heading;
            if (obs_calls == 1) {
                snap.route.status = petit::RouteStatus::Follow;
                snap.route.angle = heading;
                snap.route.nearest = {640, 390};
                snap.up_px = 120;
                snap.line_px = 400;
            } else if (recovery_steps == 0) {
                // 砍树后完全看不到白线（mask 全黑）
                snap.route.status = petit::RouteStatus::Lost;
            } else if (obs_calls <= 4) {
                // 横向找回 1 步后回到白线中心
                snap.route.status = petit::RouteStatus::Follow;
                snap.route.angle = heading;
                snap.route.nearest = {640, 390};
                snap.up_px = 120;
                snap.line_px = 400;
                snap.rail_x_720 = 640.0;
                snap.lateral_offset_720 = 5.0;
            } else {
                snap.route.status = petit::RouteStatus::End;
            }
            return snap;
        }
        petit::nav::WhiteLineHookResult on_step_progress(int forward_steps, const petit::nav::WhiteLineSnapshot&) override {
            if (forward_steps == 1 && recovery_steps == 0) {
                budget = 2; // 模拟砍树回正未能确认白线后挂载残余横向找回提示
            }
            return {};
        }
        int consume_missing_line_recovery_side() override {
            if (budget <= 0) return 0;
            --budget;
            return 1; // 向右找回白线
        }
        void clear_missing_line_recovery_hint() override {
            ++clear_calls;
            budget = 0;
        }
        petit::nav::WhiteLineHookResult on_recovery_step(int side_sign) override {
            ++recovery_steps;
            last_recovery_side = side_sign;
            return {};
        }
        petit::nav::WhiteLineHookResult on_dead_end(int, petit::Image&, double, petit::VirtualJoystick&) override {
            return {petit::nav::HookDecision::Complete, "横向找回后完成路线"};
        }
    };

    FakeClock clk;
    TrackJoyTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    LateralHintHooks hooks;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "砍树失线横向找回单测";
    cfg.line_detector = "cv";
    cfg.dead_end_mode = "stop";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.allow_corner_turns = false;
    cfg.use_stall_guard = false;
    cfg.max_total_minutes = 1.0;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    const auto stats = nav.run();
    CHECK(stats.completed, "lateral recovery hint should recover from Lost and complete (" + stats.reason + ")");
    CHECK(hooks.recovery_steps == 1, "expected 1 lateral recovery step, got " + std::to_string(hooks.recovery_steps));
    CHECK(hooks.last_recovery_side == 1, "expected right (+1) recovery step");
    CHECK(hooks.clear_calls >= 1, "returning to centered Follow must clear residual recovery hint");
    CHECK(hooks.budget == 0, "residual recovery budget must be cleared once back on line");
}

} // namespace

int main() {
    test_all_four_time_of_day_ridge_detection();
    test_sliding_window_stall_guard_night_and_day();
    test_sliding_window_stall_guard_snow_and_periodic_tiles_no_false_stall();
    test_state5_dead_end_blocks_opposite_pingpong_turn();
    test_corner_turn_gate_bounce_repeat_and_burst_limits();
    test_step_forward_resume_invokes_step_progress_and_enforces_budget();
    test_prev_frame_consumed_once_on_lost_debounce_continue();
    test_corner_180_overshoot_triggers_90_deg_rollback();
    test_state3b_overshoot_backstep_hook_and_timeout();
    test_route_lost_emits_throttled_white_line_runtime_shot();
    test_dead_end_skip_step_retries_and_failed_side_turn_rolls_back();
    test_missing_line_lateral_recovery_hint_recovers_before_line_lost();
    if (g_failures == 0) {
        std::cout << "test_white_line_navigator passed!\n";
        return 0;
    }
    return 1;
}
