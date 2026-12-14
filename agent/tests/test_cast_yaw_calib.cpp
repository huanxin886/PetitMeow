#include "test_framework.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

namespace {

class FakeClock final : public petit::IClock {
public:
    double current_s = 1.0;
    double now_s() const override { return current_s; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            current_s += seconds;
        }
    }
};

struct RecordedTouchEvent {
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
    int dur_ms = 0;
    double ts = 0.0;
};

class RecordingTouchBackend final : public petit::ITouchBackend {
public:
    FakeClock* clock = nullptr;
    double move_ipc_delay_s = 0.0;
    std::vector<RecordedTouchEvent> events;

    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({"down", contact, x, y, 0, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        const double ts = clock ? clock->now_s() : 0.0;
        events.push_back({"move", contact, x, y, 0, ts});
        if (clock && move_ipc_delay_s > 0.0) {
            clock->sleep_s(move_ipc_delay_s);
        }
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0, 0, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        events.push_back({"click", contact, x, y, 0, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int) override {
        events.push_back({"swipe", contact, x2 - x1, y2 - y1, duration_ms, clock ? clock->now_s() : 0.0});
        if (clock && duration_ms > 0) {
            clock->sleep_s(static_cast<double>(duration_ms) / 1000.0);
        }
        return true;
    }
};

struct ScopedEnvVar {
    std::string key;
    std::string prev;
    bool had_prev = false;

    ScopedEnvVar(std::string k, const char* value) : key(std::move(k)) {
        if (const char* cur = std::getenv(key.c_str()); cur != nullptr) {
            had_prev = true;
            prev = cur;
        }
        set_raw(value);
    }

    ~ScopedEnvVar() {
        set_raw(had_prev ? prev.c_str() : nullptr);
    }

private:
    void set_raw(const char* value) const {
#if defined(_WIN32)
        _putenv_s(key.c_str(), value ? value : "");
#else
        if (value && value[0] != '\0') {
            setenv(key.c_str(), value, 1);
        } else {
            unsetenv(key.c_str());
        }
#endif
    }
};

struct DragTimingSummary {
    double start_dwell_s = 0.0;
    double net_move_s = 0.0;
    double end_dwell_s = 0.0;
    double seg_gap_s = 0.0;
    double move_dist_px = 0.0;
    double phys_speed_px_s = 0.0;
    int down_count = 0;
    int move_count = 0;
    int up_count = 0;
};

DragTimingSummary analyze_first_camera_segment(const std::vector<RecordedTouchEvent>& events) {
    DragTimingSummary out{};
    int down_idx = -1;
    int first_move_idx = -1;
    int last_move_idx = -1;
    int first_up_idx = -1;
    int second_down_idx = -1;

    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& ev = events[i];
        if (ev.contact != 1) continue;
        if (ev.op == "down") {
            ++out.down_count;
            if (down_idx < 0) {
                down_idx = static_cast<int>(i);
            } else if (second_down_idx < 0) {
                second_down_idx = static_cast<int>(i);
            }
        } else if (ev.op == "move") {
            ++out.move_count;
            if (first_up_idx < 0) {
                if (first_move_idx < 0) first_move_idx = static_cast<int>(i);
                last_move_idx = static_cast<int>(i);
            }
        } else if (ev.op == "up") {
            ++out.up_count;
            if (first_up_idx < 0) first_up_idx = static_cast<int>(i);
        }
    }

    if (down_idx >= 0 && first_move_idx >= 0 && last_move_idx >= 0 && first_up_idx >= 0) {
        const auto& down_ev = events[static_cast<std::size_t>(down_idx)];
        const auto& last_mv = events[static_cast<std::size_t>(last_move_idx)];
        const auto& up_ev = events[static_cast<std::size_t>(first_up_idx)];
        // 首帧 move 发生在起手驻留 25ms + 首拍 16ms 处，因此净移动窗口从 down + 25ms 起算。
        const double move_start_s = down_ev.ts + petit::VirtualJoystick::kCameraStartDwellS;
        out.start_dwell_s = events[static_cast<std::size_t>(first_move_idx)].ts - down_ev.ts;
        out.net_move_s = std::max(1e-6, last_mv.ts - move_start_s);
        out.end_dwell_s = up_ev.ts - last_mv.ts;
        out.move_dist_px = std::hypot(
            static_cast<double>(last_mv.x - down_ev.x),
            static_cast<double>(last_mv.y - down_ev.y));
        out.phys_speed_px_s = out.move_dist_px / out.net_move_s;
    }
    if (first_up_idx >= 0 && second_down_idx >= 0) {
        out.seg_gap_s = events[static_cast<std::size_t>(second_down_idx)].ts -
                        events[static_cast<std::size_t>(first_up_idx)].ts;
    }
    return out;
}

PETIT_TEST(const_speed_drag_duration_is_linear_across_40_80_140_200_px) {
    const double distances[] = {40.0, 80.0, 140.0, 200.0};
    double prev_net_s = 0.0;
    for (double dx : distances) {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);

        EXPECT_TRUE(stick.drag_camera(dx, 0.0, 6, 0.022));
        const auto sum = analyze_first_camera_segment(backend.events);
        EXPECT_EQ(sum.down_count, 1);
        EXPECT_EQ(sum.up_count, 1);
        EXPECT_NEAR(sum.move_dist_px, dx, 1.5);

        const double expected_move_s = dx / petit::kCameraCruiseSpeed720;
        EXPECT_NEAR(sum.net_move_s, expected_move_s, 0.005);
        EXPECT_NEAR(sum.phys_speed_px_s, petit::kCameraCruiseSpeed720, 15.0);
        EXPECT_TRUE(sum.phys_speed_px_s <= petit::kCameraHardMaxPhysSpeedPxS + 1.0);
        EXPECT_TRUE(sum.start_dwell_s >= petit::VirtualJoystick::kCameraStartDwellS - 1e-4);
        EXPECT_TRUE(sum.end_dwell_s >= petit::VirtualJoystick::kCameraEndDwellS - 1e-4);
        EXPECT_TRUE(sum.net_move_s > prev_net_s);
        prev_net_s = sum.net_move_s;
    }
}

PETIT_TEST(const_speed_camera_caps_physical_velocity_across_resolutions) {
    struct Case {
        int w;
        int h;
        double expected_cruise_720;
    };
    const Case cases[] = {
        {1280, 720, 480.0},
        {1920, 1080, 420.0},
        {2560, 1440, 315.0},
    };
    for (const auto& c : cases) {
        const double scale = static_cast<double>(c.h) / 720.0;
        EXPECT_NEAR(petit::camera_cruise_speed_px720_s(scale), c.expected_cruise_720, 1e-6);
        EXPECT_TRUE(petit::camera_cruise_speed_px720_s(scale) * scale <= petit::kCameraHardMaxPhysSpeedPxS + 1e-6);

        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(c.w, c.h);
        petit::VirtualJoystick stick(guard, mapper, clock);

        EXPECT_TRUE(stick.drag_camera(160.0, 0.0));
        const auto sum = analyze_first_camera_segment(backend.events);
        EXPECT_NEAR(sum.move_dist_px, 160.0 * scale, 2.0);
        EXPECT_TRUE(sum.phys_speed_px_s <= petit::kCameraHardMaxPhysSpeedPxS + 5.0);
        EXPECT_NEAR(sum.phys_speed_px_s, c.expected_cruise_720 * scale, 20.0);

        // 即使调用方传入极快历史步频参数，drag_camera 物理速度仍严格封顶 <= 650 px/s。
        backend.events.clear();
        EXPECT_TRUE(stick.drag_camera(180.0, 0.0, 2, 0.005));
        const auto fast_arg_sum = analyze_first_camera_segment(backend.events);
        EXPECT_TRUE(fast_arg_sum.phys_speed_px_s <= petit::kCameraHardMaxPhysSpeedPxS + 5.0);
        EXPECT_NEAR(fast_arg_sum.phys_speed_px_s, c.expected_cruise_720 * scale, 20.0);

        // slew_camera 在显式配置巡航速率时同样严格遵循物理速度上限与墙钟插值。
        backend.events.clear();
        petit::CameraSlewConfig cruise_cfg{};
        cruise_cfg.max_yaw_rate_px720_s = c.expected_cruise_720;
        const auto slew_res = stick.slew_camera(140.0, 0.0, /*keep_contact_held=*/false, cruise_cfg);
        EXPECT_TRUE(slew_res.ok);
        const auto slew_sum = analyze_first_camera_segment(backend.events);
        EXPECT_TRUE(slew_sum.phys_speed_px_s <= petit::kCameraHardMaxPhysSpeedPxS + 15.0);
    }
}

PETIT_TEST(monotonic_wall_clock_prevents_ipc_latency_speed_collapse) {
    FakeClock clock;
    RecordingTouchBackend backend;
    backend.clock = &clock;
    // 模拟 RMX3888 实测跨进程 touch_move 单步 7ms IPC 耗时。
    backend.move_ipc_delay_s = 0.007;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clock);

    EXPECT_TRUE(stick.drag_camera(140.0, 0.0));
    const auto sum = analyze_first_camera_segment(backend.events);
    const double expected_move_s = 140.0 / petit::kCameraCruiseSpeed720; // ~0.2917s

    // 若未用绝对墙钟补偿，18 步 * 7ms 会拉长 126ms（+43% 速度塌陷）；绝对时间插值应控制在 10ms 内。
    EXPECT_NEAR(sum.net_move_s, expected_move_s, 0.012);
    EXPECT_NEAR(sum.phys_speed_px_s, petit::kCameraCruiseSpeed720, 25.0);
    EXPECT_TRUE(sum.move_count >= 10);
}

PETIT_TEST(multi_segment_drag_preserves_dwell_and_gap_and_accessibility_fallback) {
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);

        EXPECT_TRUE(stick.drag_camera(360.0, 0.0));
        const auto sum = analyze_first_camera_segment(backend.events);
        EXPECT_EQ(sum.down_count, 2);
        EXPECT_EQ(sum.up_count, 2);
        EXPECT_TRUE(sum.start_dwell_s >= 0.025 - 1e-4);
        EXPECT_TRUE(sum.end_dwell_s >= 0.020 - 1e-4);
        EXPECT_TRUE(sum.seg_gap_s >= 0.120 - 1e-4);
    }

    // 单指无障碍回退路径同样遵循恒定速度折算时长。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);

        EXPECT_TRUE(stick.drag_camera(140.0, 0.0));
        EXPECT_EQ(backend.events.size(), std::size_t{1});
        EXPECT_EQ(backend.events[0].op, std::string("swipe"));
        EXPECT_TRUE(backend.events[0].dur_ms >= 300);
        EXPECT_TRUE(backend.events[0].dur_ms <= 400);
    }
}

PETIT_TEST(default_deg_per_camera_px720_matches_720p_1080p_and_env_dpi) {
    EXPECT_EQ(petit::fallback_display_dpi_for_height(720), 240);
    EXPECT_EQ(petit::fallback_display_dpi_for_height(800), 240);
    EXPECT_EQ(petit::fallback_display_dpi_for_height(1080), 280);
    EXPECT_EQ(petit::fallback_display_dpi_for_height(1200), 280);
    EXPECT_EQ(petit::fallback_display_dpi_for_height(1440), 320);

    // 显式参数对齐黄金标定值：720P@240dpi = 0.215, 1080P@280dpi ~= 0.264。
    const double dpp_720 = petit::default_deg_per_camera_px720(720, 240);
    const double dpp_1080 = petit::default_deg_per_camera_px720(1080, 280);
    EXPECT_NEAR(dpp_720, 0.215, 0.002);
    EXPECT_NEAR(dpp_1080, 0.264, 0.003);
    EXPECT_TRUE(dpp_1080 > dpp_720 * 1.18);

    // 环境变量 PETIT_DISPLAY_DPI 生效，且无效值安全回退到高度兜底。
    {
        ScopedEnvVar env("PETIT_DISPLAY_DPI", "420");
        EXPECT_EQ(petit::resolve_display_dpi(1080), 420);
        const double dpp_high_dpi = petit::default_deg_per_camera_px720(1080);
        EXPECT_TRUE(dpp_high_dpi < dpp_1080);
    }
    {
        ScopedEnvVar env("PETIT_DISPLAY_DPI", "not_a_number");
        EXPECT_EQ(petit::resolve_display_dpi(1080), 280);
        EXPECT_NEAR(petit::default_deg_per_camera_px720(1080), dpp_1080, 1e-6);
    }
    {
        ScopedEnvVar env("PETIT_DISPLAY_DPI", "");
        EXPECT_EQ(petit::resolve_display_dpi(720), 240);
        EXPECT_NEAR(petit::default_deg_per_camera_px720(720), dpp_720, 1e-6);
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
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_cast_yaw_calib] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
