#include "test_framework.hpp"

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::detail {
using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(BobberDetectHookFn hook);
void reset_reticle_aim_calib_for_test(double kx, double ky, int n);
} // namespace petit::detail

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
        {1280, 720, petit::kCameraCruiseSpeed720},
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

struct ScopedGlobalYawCalibReset {
    std::optional<double> prev;
    ScopedGlobalYawCalibReset() : prev(petit::global_calibrated_deg_per_camera_px720()) {
        petit::set_global_calibrated_deg_per_camera_px720(std::nullopt);
    }
    ~ScopedGlobalYawCalibReset() {
        petit::set_global_calibrated_deg_per_camera_px720(prev);
    }
};

PETIT_TEST(unified_online_deg_per_camera_px_precedence_and_cast_strategy) {
    ScopedGlobalYawCalibReset global_guard;
    ScopedEnvVar env("PETIT_DISPLAY_DPI", "");

    // 无在线标定时回退 DPI 补偿默认值：720P -> 0.215, 1080P -> 0.264。
    EXPECT_FALSE(petit::global_calibrated_deg_per_camera_px720().has_value());
    EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(720), 0.215, 0.002);
    EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(1080), 0.264, 0.003);

    // 写入全域在线标定后，VirtualJoystick / CastStrategy / resolve_effective 统一消费同一标定值。
    petit::set_global_calibrated_deg_per_camera_px720(0.242);
    EXPECT_TRUE(petit::global_calibrated_deg_per_camera_px720().has_value());
    EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(720), 0.242, 1e-6);
    EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(1080), 0.242, 1e-6);
    // 会话显式标定优先于全域缓存。
    EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(1080, 0, 0.271), 0.271, 1e-6);

    FakeClock clock;
    RecordingTouchBackend backend;
    backend.clock = &clock;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clock);

    EXPECT_NEAR(stick.effective_deg_per_camera_px720(), 0.242, 1e-6);
    stick.set_calibrated_deg_per_camera_px720(0.231);
    EXPECT_NEAR(stick.effective_deg_per_camera_px720(), 0.231, 1e-6);
    EXPECT_NEAR(stick.effective_deg_per_camera_px720(0.258), 0.258, 1e-6);

    const auto sens = petit::make_cast_camera_sensitivity(stick.effective_deg_per_camera_px720(), true);
    EXPECT_TRUE(sens.from_online_calib);
    EXPECT_NEAR(sens.deg_per_px, 0.231, 1e-6);
    EXPECT_NEAR(sens.px_per_deg, 1.0 / 0.231, 1e-6);

    // 全部 4 种 CastStrategyProfile 默认灵敏度已对齐 720P 基准 0.215 deg/px720，无旧 0.115/0.24 割裂。
    for (const auto st : {petit::CastStrategy::V034Classic, petit::CastStrategy::MobileRefined,
                          petit::CastStrategy::CenterRecheck, petit::CastStrategy::FlickCast}) {
        const auto p = petit::resolve_cast_strategy_profile(st);
        EXPECT_NEAR(p.cam_deg_per_px, 0.215, 1e-6);
        EXPECT_NEAR(p.cam_px_per_deg, 1.0 / 0.215, 1e-6);
    }

    // 超量程非法值应被安全拒绝而非污染缓存。
    petit::set_global_calibrated_deg_per_camera_px720(0.95);
    EXPECT_FALSE(petit::global_calibrated_deg_per_camera_px720().has_value());
}

PETIT_TEST(symmetric_yaw_calibrator_rejects_outliers_and_preserves_roundtrip_accuracy) {
    // 1. 720P 黄金多角度对称往返（含轻微真实测量噪声）收敛到 0.215 ± 0.002。
    {
        petit::nav::SymmetricYawCalibrator cal;
        cal.add_roundtrip_pair(80.0, +17.3, -17.1);   // 0.21625, 0.21375
        cal.add_roundtrip_pair(120.0, +25.9, -25.7);  // 0.21583, 0.21417
        cal.add_roundtrip_pair(160.0, +34.2, -34.6);  // 0.21375, 0.21625
        const auto res = cal.finalize();
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.total_samples, 6);
        EXPECT_EQ(res.accepted_samples, 6);
        EXPECT_EQ(res.rejected_outliers, 0);
        EXPECT_NEAR(res.deg_per_camera_px, 0.215, 0.002);
        EXPECT_TRUE(res.max_roundtrip_err_deg <= 0.5);
    }

    // 2. 1080P@280dpi (0.264) 注入一次系统调度抖动离群尖峰（0.395）与反向/微小坏样本，MAD 必须剔除尖峰。
    {
        petit::nav::SymmetricYawCalibrator cal;
        cal.add_roundtrip_pair(80.0, +21.1, -21.2);   // ~0.264
        cal.add_roundtrip_pair(120.0, +31.7, -47.4);  // -47.4 -> 0.395 离群尖峰！
        cal.add_roundtrip_pair(160.0, +42.3, -42.1);  // ~0.264
        EXPECT_FALSE(cal.add_sample(+100.0, -20.0));  // 方向反转
        EXPECT_FALSE(cal.add_sample(+100.0, +2.0));   // 幅度过小
        const auto res = cal.finalize();
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.accepted_samples, 5);
        EXPECT_EQ(res.rejected_outliers, 1);
        EXPECT_NEAR(res.deg_per_camera_px, 0.264, 0.003);
    }

    // 3. 样本不足时返回 ok=false。
    {
        petit::nav::SymmetricYawCalibrator cal;
        EXPECT_TRUE(cal.add_sample(+100.0, +21.5));
        const auto res = cal.finalize();
        EXPECT_FALSE(res.ok);
    }
}

PETIT_TEST(run_symmetric_yaw_calibration_drives_const_speed_and_publishes_global_calib) {
    ScopedGlobalYawCalibReset global_guard;
    FakeClock clock;
    RecordingTouchBackend backend;
    backend.clock = &clock;
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1920, 1080);
    petit::VirtualJoystick stick(guard, mapper, clock);

    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.touch = &guard;
    ctx.mapper = &mapper;

    // 模拟 1080P@280dpi 真实相机（0.2636 deg/px720），在第 4 次滑动注入调度抖动尖峰。
    double sim_yaw = 15.0;
    std::size_t last_seen_ev = 0;
    int swipe_idx = 0;
    auto measure_yaw = [&]() -> std::optional<double> {
        int down_x = 0;
        bool has_down = false;
        int last_x = 0;
        for (std::size_t i = last_seen_ev; i < backend.events.size(); ++i) {
            const auto& ev = backend.events[i];
            if (ev.contact != 1) continue;
            if (ev.op == "down") {
                down_x = ev.x;
                last_x = ev.x;
                has_down = true;
            } else if (ev.op == "move" && has_down) {
                last_x = ev.x;
            } else if (ev.op == "up" && has_down) {
                const double dx_720 = static_cast<double>(last_x - down_x) / mapper.scale();
                ++swipe_idx;
                const double true_dpp = (swipe_idx == 4) ? 0.39 : 0.2636;
                sim_yaw = petit::nav::normalize_angle_deg(sim_yaw + dx_720 * true_dpp);
                has_down = false;
            }
        }
        last_seen_ev = backend.events.size();
        return sim_yaw;
    };

    petit::nav::SymmetricYawCalibConfig cfg{};
    cfg.test_dx_720 = {80.0, 120.0, 160.0};
    const auto res = petit::nav::run_symmetric_yaw_calibration(ctx, stick, measure_yaw, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.total_samples, 6);
    EXPECT_EQ(res.accepted_samples, 5);
    EXPECT_EQ(res.rejected_outliers, 1);
    EXPECT_NEAR(res.deg_per_camera_px, 0.2636, 0.003);

    // 验证结果已自动发布到 VirtualJoystick 实例与全域缓存。
    EXPECT_TRUE(stick.calibrated_deg_per_camera_px720().has_value());
    EXPECT_NEAR(*stick.calibrated_deg_per_camera_px720(), res.deg_per_camera_px, 1e-6);
    EXPECT_TRUE(petit::global_calibrated_deg_per_camera_px720().has_value());
    EXPECT_NEAR(*petit::global_calibrated_deg_per_camera_px720(), res.deg_per_camera_px, 1e-6);

    // 验证标定过程第一段确实严格遵守物理速度 <= 650 px/s。
    const auto first_seg = analyze_first_camera_segment(backend.events);
    EXPECT_TRUE(first_seg.phys_speed_px_s <= petit::kCameraHardMaxPhysSpeedPxS + 5.0);
}

class LambdaFrameSource final : public petit::IFrameSource {
public:
    explicit LambdaFrameSource(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_(idx_++));
    }
private:
    std::function<petit::Image(int)> fn_;
    int idx_ = 0;
};

void draw_filled_circle_bgr(petit::Image& img, int cx, int cy, int r,
                            std::uint8_t b, std::uint8_t g, std::uint8_t rv) {
    const int r2 = r * r;
    for (int dy = -r; dy <= r; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -r; dx <= r; ++dx) {
            if (dx * dx + dy * dy > r2) continue;
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            img.set_bgr(x, y, b, g, rv);
        }
    }
}

PETIT_TEST(cast_sector_dpi_inverse_map_and_custom_center_priority) {
    // 1. 720P@240dpi vs 1080P@280dpi 逆映射增益 K_inv = 0.58 * (dpi/240) / (H/720)。
    const double k_inv_720 = petit::reticle_inv_gain_720(720, 240);
    const double k_inv_1080 = petit::reticle_inv_gain_720(1080, 280);
    EXPECT_NEAR(k_inv_720, 0.58, 0.002);
    EXPECT_NEAR(k_inv_1080, 0.4511, 0.005);
    EXPECT_TRUE(k_inv_720 > k_inv_1080 * 1.25);

    // 2. 摇杆默认中心 (1132, 526)@720P / (1698, 789)@1080P；用户自定义校准始终最高优先。
    petit::CoordMapper m720(1280, 720);
    EXPECT_EQ(m720.cast_stick_center(), (petit::Point{1132, 526}));
    petit::CoordMapper m1080(1920, 1080);
    EXPECT_EQ(m1080.cast_stick_center(), (petit::Point{1698, 789}));

    // 加载遗留 default_anchors (-144, -174) 时 cast_stick_center 仍保持 #712 实测 (1132, 526)。
    EXPECT_TRUE(m720.apply_profile_json(
        R"({"points":{"cast_button":{"anchor":"bottom_right","dx":-144,"dy":-174}}})").ok());
    EXPECT_EQ(m720.cast_stick_center(), (petit::Point{1132, 526}));

    // 用户自定义 cast_button 或 cast_stick_center 校准立即可覆盖默认值。
    EXPECT_TRUE(m720.apply_profile_json(
        R"({"points":{"cast_button":{"anchor":"bottom_right","dx":-160,"dy":-210}}})").ok());
    EXPECT_EQ(m720.cast_stick_center(), (petit::Point{1120, 510}));
    EXPECT_TRUE(m720.apply_profile_json(
        R"({"points":{"cast_stick_center":{"anchor":"bottom_right","dx":-152,"dy":-200}}})").ok());
    EXPECT_EQ(m720.cast_stick_center(), (petit::Point{1128, 520}));

    // 3. 扇区边界 [173, 510]、±55° 与中斜俯视 0.86 Y 压缩校验。
    const auto in_sec = petit::assess_cast_sector_and_facing(60.0, -300.0, 0.0, false);
    EXPECT_TRUE(in_sec.in_distance_band);
    EXPECT_TRUE(in_sec.in_body_sector);
    EXPECT_FALSE(in_sec.needs_body_pre_align);

    const auto oblique = petit::assess_cast_sector_and_facing(0.0, -258.0, 0.0, true);
    EXPECT_NEAR(oblique.dist_720, 258.0 / petit::kReticleMidObliqueYScale, 1e-6); // 300px

    const auto too_close = petit::assess_cast_sector_and_facing(0.0, -140.0, 0.0, false);
    EXPECT_FALSE(too_close.in_distance_band);
    const auto too_far = petit::assess_cast_sector_and_facing(0.0, -540.0, 0.0, false);
    EXPECT_FALSE(too_far.in_distance_band);
}

PETIT_TEST(cast_anti_windup_strictly_caps_radius_at_95_percent_rmax) {
    constexpr double kLimit = petit::kCastStickAntiWindupRadius720; // 0.95 * 120 = 114.0
    EXPECT_NEAR(kLimit, 114.0, 1e-6);

    // 连续大误差拉推绝不允许越过 0.95 * R_max（彻底杜绝 Delta-Drag 撞墙零点漂移）。
    double sx = 0.0;
    double sy = 0.0;
    const double k_inv_720 = petit::reticle_inv_gain_720(720, 240);
    for (int step = 0; step < 12; ++step) {
        const auto st = petit::compute_reticle_anti_windup_step(
            sx, sy, +420.0, -310.0, k_inv_720, k_inv_720, 24.0, kLimit);
        EXPECT_TRUE(st.radius_720 <= kLimit + 1e-6);
        EXPECT_TRUE(std::hypot(st.next_sx, st.next_sy) <= kLimit + 1e-6);
        EXPECT_TRUE(std::abs(st.delta_sx) <= 24.0 + 1e-6);
        EXPECT_TRUE(std::abs(st.delta_sy) <= 24.0 + 1e-6);
        sx = st.next_sx;
        sy = st.next_sy;
    }
    // 终态贴近边界但严格 <= 114.0，且再向外推不会累积越界量。
    EXPECT_NEAR(std::hypot(sx, sy), kLimit, 0.5);
    const auto sat = petit::compute_reticle_anti_windup_step(
        sx, sy, +300.0, -300.0, k_inv_720, k_inv_720, 24.0, kLimit);
    EXPECT_TRUE(sat.saturated);
    EXPECT_TRUE(sat.radius_720 <= kLimit + 1e-6);
}

PETIT_TEST(cast_anti_windup_honors_fullscreen_max_radius_above_114px) {
    // 复现 Run 94-98 倒拉空竿：首跳已在 (-27,-140) (r=142.6px > 114px)，传入全屏半径 420px 做向上微调，
    // 必须沿误差继续向上推进（sy < -140），绝不得被旧 114px 硬限幅倒拉回 (-15,-113)。
    const auto st = petit::compute_reticle_anti_windup_step(
        -27.0, -140.0, +4.0, -24.0, 1.0, 1.0, 28.0, 420.0);
    EXPECT_FALSE(st.saturated);
    EXPECT_TRUE(st.next_sy < -150.0);
    EXPECT_TRUE(st.radius_720 > 150.0);
    EXPECT_TRUE(st.delta_sy < -15.0);

    // 传入 420px 且超限时，应投影至 420px 而非坍缩回 114px。
    const auto cap420 = petit::compute_reticle_anti_windup_step(
        -200.0, -370.0, -40.0, -40.0, 1.0, 1.0, 40.0, 420.0);
    EXPECT_TRUE(cap420.saturated);
    EXPECT_NEAR(cap420.radius_720, 420.0, 1e-3);
}

PETIT_TEST(pre_cast_body_heading_alignment_gate_45_deg) {
    // 1. |θ_fish - ψ_body| = 15° <= 45°：不触发多余左摇杆移动。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        // 角色位于 (640, 420)，鱼影在正前方略右 (700, 200) -> θ_fish ≈ +15.3°。
        const auto out = petit::ensure_body_facing_fish_before_cast(ctx, stick, {700, 200}, 0.0, false);
        EXPECT_FALSE(out.aligned_pushed);
        EXPECT_TRUE(backend.events.empty());
    }

    // 2. |θ_fish - ψ_body| = 110° > 45°（背/侧对鱼影）：强制短推左摇杆 0.08–0.12s 转向面对鱼影。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        // 身体面朝左侧 (-90°)，鱼影在正前方 (+20°) -> |Δθ| ≈ 110° > 45°。
        const auto out = petit::ensure_body_facing_fish_before_cast(ctx, stick, {720, 200}, -90.0, false);
        EXPECT_TRUE(out.aligned_pushed);
        EXPECT_TRUE(out.push_duration_s >= petit::kCastPreAlignMinPushS - 1e-6);
        EXPECT_TRUE(out.push_duration_s <= petit::kCastPreAlignMaxPushS + 1e-6);
        EXPECT_TRUE(std::abs(out.heading_diff_deg) > 45.0);
        EXPECT_EQ(guard.active_count(), 0);

        bool saw_c0_down = false;
        bool saw_c0_up = false;
        for (const auto& ev : backend.events) {
            if (ev.contact == 0 && ev.op == "down") saw_c0_down = true;
            if (ev.contact == 0 && ev.op == "up") saw_c0_up = true;
        }
        EXPECT_TRUE(saw_c0_down);
        EXPECT_TRUE(saw_c0_up);
    }

    // 3. 红球早停 force_align=true：即使鱼影在正下方 (±180°) 且估计朝向重合 (|Δθ|=0°<=45°)，仍必触发强制左摇杆对准。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        const auto out = petit::ensure_body_facing_fish_before_cast(
            ctx, stick, {640, 620}, /*body_heading_screen_deg=*/180.0,
            /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false, /*force_align=*/true);
        EXPECT_TRUE(out.aligned_pushed);
        EXPECT_NEAR(out.heading_diff_deg, 0.0, 1e-6);
        EXPECT_NEAR(out.push_duration_s, petit::kCastPreAlignMaxPushS, 1e-6);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_FALSE(backend.events.empty());
    }
}

PETIT_TEST(cast_knob_red_ball_early_abort_and_260ms_hold_gate) {
    // 1. 720P & 1080P 合成正反例：鲜红小球 >= 400*s² 命中，暖沙/金环/海蓝/灰盘 0 误报。
    for (const auto& [w, h] : std::vector<std::pair<int, int>>{{1280, 720}, {1920, 1080}}) {
        petit::CoordMapper mapper(w, h);
        const double s = mapper.scale();
        const petit::Point c = mapper.cast_stick_center();

        // 正例：右下抛竿摇杆鲜红小球 (r = 28*s -> 面积 ~2460*s² >= 400*s²)。
        petit::Image pos_img(w, h, 3);
        pos_img.fill_bgr(175, 115, 25); // 蔚蓝海面背景
        draw_filled_circle_bgr(pos_img, c.x, c.y, static_cast<int>(std::lround(28.0 * s)), 28, 32, 232);
        const auto pos_chk = petit::BobberDetector::detect_cast_knob_red_invalid(pos_img.view(), mapper);
        EXPECT_TRUE(pos_chk.is_red_invalid);
        EXPECT_TRUE(pos_chk.red_pixels_720 >= 1500.0);

        // 正例 B（Run 140 r=217 实拍像素）：白天亮石地砖上拖至外圈上沿 (dx=+19, dy=-127) 的半透明红球 BGR(117,119,212) (S=114)。
        petit::Image dragged_red(w, h, 3);
        dragged_red.fill_bgr(175, 190, 175); // 亮石地砖
        draw_filled_circle_bgr(dragged_red,
                               c.x + static_cast<int>(std::lround(19.0 * s)),
                               c.y - static_cast<int>(std::lround(127.0 * s)),
                               static_cast<int>(std::lround(24.0 * s)), 117, 119, 212);
        const auto dragged_chk = petit::BobberDetector::detect_cast_knob_red_invalid(dragged_red.view(), mapper);
        EXPECT_TRUE(dragged_chk.is_red_invalid);
        EXPECT_TRUE(dragged_chk.red_pixels_720 >= 1200.0);

        // 正例 C（R21 夜间暗水面实拍像素）：深蓝夜水背景上的半透明红球内部 BGR(57,58,106) (H=0, S=118, V=106)，
        // 必须由全天光照不变纯红门控稳定检出（杜绝夜间 red_ok=0 诱发 fb_drag=5 落水）。
        petit::Image night_red(w, h, 3);
        night_red.fill_bgr(115, 88, 45); // 深蓝夜水背景
        draw_filled_circle_bgr(night_red,
                               c.x - static_cast<int>(std::lround(124.0 * s)),
                               c.y,
                               static_cast<int>(std::lround(24.0 * s)), 57, 58, 106);
        const auto night_chk = petit::BobberDetector::detect_cast_knob_red_invalid(night_red.view(), mapper);
        EXPECT_TRUE(night_chk.is_red_invalid);
        EXPECT_TRUE(night_chk.red_pixels_720 >= 1200.0);

        // 反例 A：暖沙滩 + 灰白摇杆底盘 + 金黄咬钩环 + 橙褐木头（g-b>12 必须 0 误报）。
        petit::Image neg_sand(w, h, 3);
        neg_sand.fill_bgr(155, 190, 215); // 暖沙滩
        draw_filled_circle_bgr(neg_sand, c.x, c.y, static_cast<int>(std::lround(60.0 * s)), 210, 215, 220);
        draw_filled_circle_bgr(neg_sand, c.x, c.y, static_cast<int>(std::lround(30.0 * s)), 70, 200, 245); // 金黄
        draw_filled_circle_bgr(neg_sand,
                               c.x - static_cast<int>(std::lround(80.0 * s)),
                               c.y,
                               static_cast<int>(std::lround(24.0 * s)), 48, 75, 140); // 橙褐木头
        const auto neg_chk = petit::BobberDetector::detect_cast_knob_red_invalid(neg_sand.view(), mapper);
        EXPECT_FALSE(neg_chk.is_red_invalid);
        EXPECT_EQ(neg_chk.red_pixels, 0);
    }

    // 2. 端到端 aim_and_cast_reticle_guarded：
    //    - 即使传入 fallback_hold_s=0.15s，也严格等待 >= 260ms 再发首次 move；
    //    - t=0.30s 右下红球出现时立即极速早停返回 invalid_knob_early_abort=true（远快于地面红叉 1.2s 等待）。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        petit::Image miss_tpl(24, 30, 3);
        miss_tpl.fill_bgr(120, 80, 20);
        miss_tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
        vb.bobber.set_templates({}, miss_tpl);

        const petit::Point c = mapper.cast_stick_center();
        const double t_start = clock.now_s();
        LambdaFrameSource frames([&](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(165, 195, 210);
            if ((clock.now_s() - t_start) >= 0.28) {
                draw_filled_circle_bgr(img, c.x, c.y, 28, 25, 30, 235);
            }
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 260}, /*fallback_hold_s=*/0.15, /*timeout_s=*/4.0,
            /*strict_hit=*/true, /*cancel_down=*/true);
        EXPECT_TRUE(ar.invalid_knob_early_abort);
        EXPECT_TRUE(ar.cast_rejected);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::CastRejected);
        EXPECT_EQ(guard.active_count(), 0);

        double down_t = -1.0;
        double up_t = -1.0;
        int move_cnt = 0;
        for (const auto& ev : backend.events) {
            if (ev.contact == 0 && ev.op == "down" && down_t < 0.0) {
                down_t = ev.ts;
                EXPECT_EQ(ev.x, 1132);
                EXPECT_EQ(ev.y, 526);
            }
            if (ev.contact == 0 && ev.op == "move") {
                ++move_cnt;
            }
            if (ev.contact == 0 && ev.op == "up" && up_t < 0.0) {
                up_t = ev.ts;
            }
        }
        EXPECT_TRUE(down_t > 0.0);
        EXPECT_TRUE(up_t > down_t);
        // 红球无效态下直接原地松手取消（0 次拖拽），且早停严格越过 Unity 250ms 长按门槛并远快于旧 1.2s 等待。
        EXPECT_EQ(move_cnt, 0);
        EXPECT_TRUE((up_t - down_t) >= petit::kCastHoldBeforeDragS - 1e-6);
        EXPECT_TRUE((up_t - down_t) <= 0.45);
    }
}

PETIT_TEST(v034_classic_720p_and_1080p_dpi_single_shot_anti_windup_and_deadzone) {
    // 1. V034Classic 在 720P@240dpi vs 1080P@280dpi 下端到端核验：
    //    - 自动按 DPI 计算逆增益 K_inv (720P=0.58 vs 1080P=0.451)，1080P 归一化手指位移严格按 DPI 缩放防过冲；
    //    - 真实中心 (1132,526) / (1698,789)、>=260ms 静止等待、Anti-Windup <= 0.95*R_max、残差收敛并松手 HitCast。
    struct HookGuard {
        ~HookGuard() { petit::detail::set_bobber_detect_test_hook({}); }
    } hook_guard;

    double first_step_norm_720 = 0.0;
    double first_step_norm_1080 = 0.0;
    struct ResCase {
        int w;
        int h;
        const char* dpi_env;
        int exp_cx;
        int exp_cy;
        double* out_first_step_720;
    };
    const ResCase cases[] = {
        {1280, 720, "240", 1132, 526, &first_step_norm_720},
        {1920, 1080, "280", 1698, 789, &first_step_norm_1080},
    };

    for (const auto& c : cases) {
        ScopedEnvVar env("PETIT_DISPLAY_DPI", c.dpi_env);
        petit::detail::reset_reticle_aim_calib_for_test(0.0, 0.0, 0); // 恢复自动 DPI 增益

        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(c.w, c.h);
        const double s = mapper.scale();
        petit::VisionBundle vb;
        petit::Image miss_tpl(24, 30, 3);
        miss_tpl.fill_bgr(120, 80, 20);
        miss_tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
        vb.bobber.set_templates({}, miss_tpl);

        const petit::Point fish_pt{
            static_cast<int>(std::lround(800.0 * s)),
            static_cast<int>(std::lround(320.0 * s)),
        };
        const petit::Point bob_start{
            static_cast<int>(std::lround(640.0 * s)),
            static_cast<int>(std::lround(320.0 * s)),
        };

        int frame_idx = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                const petit::ReticleClassifierAI*) {
                petit::BobberHit bh{};
                bh.scale = 1.0;
                bh.ai_used = true;
                if (frame_idx == 1) {
                    // 首帧远距 Miss (160px@720) -> 触发 V034Classic DPI 单次直达。
                    bh.state = petit::BobberState::Miss;
                    bh.center = bob_start;
                    bh.ai_label = petit::ReticleClass::Miss;
                    bh.ai_confidence = 0.92;
                    bh.ai_probs = {0.02, 0.92, 0.04, 0.02};
                } else {
                    // 随后落在鱼心 -> 立即确认实线 HitCast。
                    bh.state = petit::BobberState::Hit;
                    bh.center = fish_pt;
                    bh.ai_label = petit::ReticleClass::Solid;
                    bh.ai_confidence = 0.96;
                    bh.ai_probs = {0.01, 0.02, 0.96, 0.01};
                }
                return bh;
            });

        LambdaFrameSource frames([&](int) {
            ++frame_idx;
            petit::Image img(c.w, c.h, 3);
            img.fill_bgr(185, 120, 25);
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, fish_pt, /*fallback_hold_s=*/0.20, /*timeout_s=*/3.0,
            /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, {}, std::nullopt,
            petit::CastStrategy::V034Classic);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(guard.active_count(), 0);

        double down_t = -1.0;
        double move_t = -1.0;
        bool saw_move = false;
        for (const auto& ev : backend.events) {
            if (ev.contact == 0 && ev.op == "down" && down_t < 0.0) {
                down_t = ev.ts;
                EXPECT_EQ(ev.x, c.exp_cx);
                EXPECT_EQ(ev.y, c.exp_cy);
            }
            if (ev.contact == 0 && ev.op == "move") {
                const double r_720 = std::hypot(static_cast<double>(ev.x - c.exp_cx),
                                                static_cast<double>(ev.y - c.exp_cy)) / s;
                EXPECT_TRUE(r_720 <= petit::kCastStickAntiWindupRadius720 + 1.0);
                if (!saw_move) {
                    saw_move = true;
                    move_t = ev.ts;
                    *c.out_first_step_720 = static_cast<double>(ev.x - c.exp_cx) / s;
                }
            }
        }
        EXPECT_TRUE(saw_move);
        EXPECT_TRUE((move_t - down_t) >= petit::kCastHoldBeforeDragS - 1e-6);
    }

    // 720P@240dpi (0.85 * 0.58 * 160 ≈ 78.9) vs 1080P@280dpi (0.85 * 0.451 * 160 ≈ 61.3)
    EXPECT_NEAR(first_step_norm_720, 78.9, 2.5);
    EXPECT_NEAR(first_step_norm_1080, 61.3, 2.5);
    EXPECT_TRUE(first_step_norm_720 > first_step_norm_1080 * 1.24);

    // 2. 近距盲区（d < 145px < d_min=173px）自动略退一步并回身面向鱼影。
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        // 鱼在脚边正前方 100px (< 145px)：触发略退一步 + 回身面向鱼影。
        const auto pa = petit::ensure_body_facing_fish_before_cast(
            ctx, stick, {640, 320}, 0.0, false, /*adjust_too_close_sector=*/true);
        EXPECT_TRUE(pa.stepped_back_from_near_deadzone);
        EXPECT_TRUE(pa.aligned_pushed);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(rmx3888_1080p_scaled_720p_frame_uses_physical_short_side_env) {
    ScopedGlobalYawCalibReset global_guard;

    // 1. resolve_display_short_side 优先级（显式 > PETIT_DISPLAY_SHORT_SIDE clamp 360..4320 > frame_height > 720）
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "");
        EXPECT_EQ(petit::resolve_display_short_side(720), 720);
        EXPECT_EQ(petit::resolve_display_short_side(1080), 1080);
        EXPECT_EQ(petit::resolve_display_short_side(0), 720);
        EXPECT_EQ(petit::resolve_display_short_side(720, 1440), 1440);
        EXPECT_EQ(petit::resolve_display_short_side(720, 100), 360);
        EXPECT_EQ(petit::resolve_display_short_side(720, 9000), 4320);
    }
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "1080");
        EXPECT_EQ(petit::resolve_display_short_side(720), 1080);
        EXPECT_EQ(petit::resolve_display_short_side(720, 1440), 1440);
    }
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "200");
        EXPECT_EQ(petit::resolve_display_short_side(720), 360);
    }
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "8000");
        EXPECT_EQ(petit::resolve_display_short_side(720), 4320);
    }
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "0");
        EXPECT_EQ(petit::resolve_display_short_side(720), 720);
        EXPECT_EQ(petit::resolve_display_short_side(1080), 1080);
    }
    {
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "invalid_value");
        EXPECT_EQ(petit::resolve_display_short_side(720), 720);
    }

    // 2. RMX3888 1080P@280dpi 虚拟屏 + 框架统一 display_short_side=720 截帧（mapper 收到 1280x720）：
    //    验证全部 3 处物理比例公式按真实物理短边 1080 生效，彻底修复 0.677 / 0.190 / 810 px/s 失配。
    {
        ScopedEnvVar env_dpi("PETIT_DISPLAY_DPI", "280");
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "1080");

        // 公式 1：reticle_inv_gain_720 -> K_inv ≈ 0.451（前向增益 ≈ 2.217），而非错误 0.677
        const double k_inv = petit::reticle_inv_gain_720(720);
        const double k_rad = petit::reticle_radial_gain_720(720);
        EXPECT_NEAR(k_inv, 0.4511, 0.002);
        EXPECT_NEAR(k_rad, 2.2167, 0.01);

        // 公式 2：default_deg_per_camera_px720 -> dpp ≈ 0.264，而非错误 0.190
        const double dpp = petit::default_deg_per_camera_px720(720);
        EXPECT_NEAR(dpp, 0.2642, 0.002);
        EXPECT_NEAR(petit::resolve_effective_deg_per_camera_px720(720), dpp, 1e-6);

        // 公式 3：camera_cruise_speed_px720_s -> 420.0 px720/s（1080P 物理速度 630 px/s <= 650 px/s，而非 810 px/s）
        const double cruise_from_frame_scale = petit::camera_cruise_speed_px720_s(1.0);
        EXPECT_NEAR(cruise_from_frame_scale, 420.0, 1e-6);
        EXPECT_TRUE(cruise_from_frame_scale * (1080.0 / 720.0) <= petit::kCameraHardMaxPhysSpeedPxS + 1e-6);

        // 端到端 VirtualJoystick：CoordMapper(1280, 720) 坐标维持 720p 帧空间，物理速度严格封顶 <= 650 px/s
        FakeClock clock;
        RecordingTouchBackend backend;
        backend.clock = &clock;
        petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);

        EXPECT_NEAR(stick.effective_deg_per_camera_px720(), dpp, 1e-6);
        EXPECT_TRUE(stick.drag_camera(160.0, 0.0));
        const auto sum = analyze_first_camera_segment(backend.events);
        EXPECT_NEAR(sum.move_dist_px, 160.0, 1.5);
        EXPECT_NEAR(sum.phys_speed_px_s, 420.0, 15.0);
        const double real_1080_phys_speed = sum.phys_speed_px_s * (1080.0 / 720.0);
        EXPECT_NEAR(real_1080_phys_speed, 630.0, 20.0);
        EXPECT_TRUE(real_1080_phys_speed <= petit::kCameraHardMaxPhysSpeedPxS + 5.0);

        // 端到端 aim_and_cast_reticle_guarded：1280x720 帧上按 1080P@280dpi 增益起手，首步位移 ≈ 61.3px（非 92.1px）
        struct HookGuard {
            ~HookGuard() { petit::detail::set_bobber_detect_test_hook({}); }
        } hook_guard;
        petit::detail::reset_reticle_aim_calib_for_test(0.0, 0.0, 0);

        FakeClock aim_clock;
        RecordingTouchBackend aim_backend;
        aim_backend.clock = &aim_clock;
        petit::TouchGuard aim_guard(aim_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper aim_mapper(1280, 720);
        petit::VisionBundle vb;
        petit::Image miss_tpl(24, 30, 3);
        miss_tpl.fill_bgr(120, 80, 20);
        miss_tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
        vb.bobber.set_templates({}, miss_tpl);

        const petit::Point fish_pt{800, 320};
        const petit::Point bob_start{640, 320};
        int frame_idx = 0;
        petit::detail::set_bobber_detect_test_hook(
            [&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                const petit::ReticleClassifierAI*) {
                petit::BobberHit bh{};
                bh.scale = 1.0;
                bh.ai_used = true;
                if (frame_idx == 1) {
                    bh.state = petit::BobberState::Miss;
                    bh.center = bob_start;
                    bh.ai_label = petit::ReticleClass::Miss;
                    bh.ai_confidence = 0.92;
                    bh.ai_probs = {0.02, 0.92, 0.04, 0.02};
                } else {
                    bh.state = petit::BobberState::Hit;
                    bh.center = fish_pt;
                    bh.ai_label = petit::ReticleClass::Solid;
                    bh.ai_confidence = 0.96;
                    bh.ai_probs = {0.01, 0.02, 0.96, 0.01};
                }
                return bh;
            });

        LambdaFrameSource frames([&](int) {
            ++frame_idx;
            petit::Image img(1280, 720, 3);
            img.fill_bgr(185, 120, 25);
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &aim_guard;
        ctx.clock = &aim_clock;
        ctx.mapper = &aim_mapper;
        ctx.vision = &vb;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, fish_pt, /*fallback_hold_s=*/0.20, /*timeout_s=*/3.0,
            /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, {}, std::nullopt,
            petit::CastStrategy::V034Classic);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);

        double first_step_720 = 0.0;
        bool saw_move = false;
        for (const auto& ev : aim_backend.events) {
            if (ev.contact == 0 && ev.op == "move" && !saw_move) {
                saw_move = true;
                first_step_720 = static_cast<double>(ev.x - 1132);
            }
        }
        EXPECT_TRUE(saw_move);
        // 0.85 * 0.4511 * 160 ≈ 61.35 px（修复前错误值约为 0.85 * 0.6767 * 160 ≈ 92.0 px）
        EXPECT_NEAR(first_step_720, 61.3, 2.5);
    }

    // 3. 向后兼容回退：未设置 PETIT_DISPLAY_SHORT_SIDE 时 100% 沿用 frame_height
    {
        ScopedEnvVar env_dpi("PETIT_DISPLAY_DPI", "");
        ScopedEnvVar env_short("PETIT_DISPLAY_SHORT_SIDE", "");

        EXPECT_NEAR(petit::reticle_inv_gain_720(720), 0.580, 0.002);
        EXPECT_NEAR(petit::reticle_inv_gain_720(1080), 0.4511, 0.002);
        EXPECT_NEAR(petit::default_deg_per_camera_px720(720), 0.215, 0.002);
        EXPECT_NEAR(petit::default_deg_per_camera_px720(1080), 0.2642, 0.002);
        EXPECT_NEAR(petit::camera_cruise_speed_px720_s(1.0), 540.0, 1e-6);
        EXPECT_NEAR(petit::camera_cruise_speed_px720_s(1.5), 420.0, 1e-6);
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
