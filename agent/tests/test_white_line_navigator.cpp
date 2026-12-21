#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "petit/nav/white_line_navigator.hpp"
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
    CHECK(guard.update(f_moved.view(), 1.6, 1.0) == petit::nav::StallCheckResult::Ok, "night moving should stay Ok");

    // 2. 真静止超过 stall_confirm_s 先触发 NeedRecovery，再触发 ConfirmedStalled
    guard.reset();
    CHECK(guard.update(f0.view(), 10.0, 1.0) == petit::nav::StallCheckResult::Ok, "reset anchor");
    CHECK(guard.update(f0.view(), 11.6, 1.0) == petit::nav::StallCheckResult::Ok, "before confirm");
    CHECK(guard.update(f0.view(), 12.2, 1.0) == petit::nav::StallCheckResult::NeedRecovery, "first stall triggers recovery");
    CHECK(guard.update(f0.view(), 14.5, 1.0) == petit::nav::StallCheckResult::ConfirmedStalled, "second stall confirms");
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

} // namespace

int main() {
    test_all_four_time_of_day_ridge_detection();
    test_sliding_window_stall_guard_night_and_day();
    test_state5_dead_end_blocks_opposite_pingpong_turn();
    if (g_failures == 0) {
        std::cout << "test_white_line_navigator passed!\n";
        return 0;
    }
    return 1;
}
