#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

namespace {

using namespace petit;
using namespace petit::coastal;

// 确定性虚拟时钟：精确推进每个触控驻留与保活切片，便于校验 25ms/20ms/120ms 与 3×60s 时间线。
class S4SimClock final : public IClock {
public:
    explicit S4SimClock(double initial_s = 100.0) : now_(initial_s) {}

    double now_s() const override { return now_; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            now_ += seconds;
        }
    }
    void advance_s(double seconds) { sleep_s(seconds); }

private:
    double now_ = 100.0;
};

struct RecordedTouchEvent {
    double timestamp_s = 0.0;
    std::string op; // "down" / "move" / "up" / "click" / "swipe"
    int contact = 0;
    int x = 0;
    int y = 0;
    int x2 = 0;
    int y2 = 0;
    int duration_ms = 0;
};

// 全事件录制假触控后端：记录每个触点的操作、坐标与虚拟时钟时间戳，支持中途回调注入停止事件。
class TimestampRecordingTouchBackend final : public ITouchBackend {
public:
    explicit TimestampRecordingTouchBackend(const S4SimClock& clock) : clock_(clock) {}

    std::vector<RecordedTouchEvent> events;
    std::function<void(const RecordedTouchEvent&)> on_event;

    bool touch_down(int contact, int x, int y, int) override {
        record({"down", contact, x, y, 0, 0, 0});
        return true;
    }

    bool touch_move(int contact, int x, int y, int) override {
        record({"move", contact, x, y, 0, 0, 0});
        return true;
    }

    bool touch_up(int contact) override {
        record({"up", contact, 0, 0, 0, 0, 0});
        return true;
    }

    bool click(int x, int y, int contact, int) override {
        record({"click", contact, x, y, 0, 0, 0});
        return true;
    }

    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int) override {
        record({"swipe", contact, x1, y1, x2, y2, duration_ms});
        return true;
    }

    int count_op(int contact, const std::string& op) const {
        int n = 0;
        for (const auto& ev : events) {
            if (ev.contact == contact && ev.op == op) ++n;
        }
        return n;
    }

    int count_moves_after(double cutoff_s) const {
        int n = 0;
        for (const auto& ev : events) {
            if (ev.op == "move" && ev.timestamp_s > cutoff_s + 1e-9) ++n;
        }
        return n;
    }

    int count_moves_from_index(std::size_t start_idx) const {
        int n = 0;
        for (std::size_t i = start_idx; i < events.size(); ++i) {
            if (events[i].op == "move") ++n;
        }
        return n;
    }

private:
    struct RawEv {
        std::string op;
        int contact;
        int x;
        int y;
        int x2;
        int y2;
        int duration_ms;
    };

    void record(const RawEv& raw) {
        RecordedTouchEvent ev{};
        ev.timestamp_s = clock_.now_s();
        ev.op = raw.op;
        ev.contact = raw.contact;
        ev.x = raw.x;
        ev.y = raw.y;
        ev.x2 = raw.x2;
        ev.y2 = raw.y2;
        ev.duration_ms = raw.duration_ms;
        events.push_back(ev);
        if (on_event) {
            on_event(ev);
        }
    }

    const S4SimClock& clock_;
};

// 生成可滚动沙滩纹理的 1280x720 合成直岸帧：
// 右侧 x >= 728 为稳定深蓝海面，左侧沙滩带随帧滚动的沙纹，避免陆地帧差误触发卡死防堵。
// 像素仅依赖 offset = (frame_idx * 17) % 64，且条带 ((y + offset) / 16) % 2 实际周期为 32；
// 预构建 32 张只读原型帧（C++11 静态局部变量线程安全初始化），逐像素完全一致且支持多线程只读共享。
const Image& cached_scrolling_right_coast_frame(int frame_idx) {
    static const std::array<Image, 32> cache = []() {
        std::array<Image, 32> frames{};
        for (int slot = 0; slot < 32; ++slot) {
            Image img(1280, 720, PixelFormat::BGR24, 0);
            img.fill_bgr(182, 202, 214); // 干湿沙滩底色
            // 滚动沙纹条带，提供清晰的前进光流运动信号
            for (int y = 0; y < 720; ++y) {
                const int band = ((y + slot) / 16) % 2;
                if (band == 0) {
                    continue;
                }
                std::uint8_t* row = img.row(y);
                for (int x = 120; x < 700; ++x) {
                    std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
                    p[0] = 160;
                    p[1] = 180;
                    p[2] = 194;
                }
            }
            // 右侧 x in [728, 1280) 为开阔深海（与既有 segment_open_ocean / test_v2_tasks 蓝色口径一致）
            img.fill_rect_bgr({728, 0, 1280 - 728, 720}, 195, 125, 18);
            frames[static_cast<std::size_t>(slot)] = std::move(img);
        }
        return frames;
    }();
    const int offset = ((frame_idx * 17) % 64 + 64) % 64;
    return cache[static_cast<std::size_t>(offset % 32)];
}

Image make_scrolling_right_coast_frame(int frame_idx) {
    return cached_scrolling_right_coast_frame(frame_idx);
}

Image make_inland_no_water_frame() {
    static const Image cached = []() {
        Image img(1280, 720, PixelFormat::BGR24, 0);
        img.fill_bgr(90, 125, 110);
        return img;
    }();
    return cached;
}

class LambdaFrameSource final : public IFrameSource {
public:
    explicit LambdaFrameSource(std::function<Result<Image>(int)> fn) : fn_(std::move(fn)) {}

    Result<Image> capture() override {
        return fn_(counter_++);
    }

private:
    std::function<Result<Image>(int)> fn_;
    int counter_ = 0;
};

} // namespace

// B.S4 出口门槛 1：
// 多指后端（Shizuku / Root）3 次各 60s 模拟直岸巡航 + >=10 次同向切片过渡：
// - 0 次无故 UP/CANCEL 或回中；
// - 正常满推区间指令半径 >= 95% 设定外圈（严禁因非疾跑降为内圈 63.2%）；
// - 统一时间线观测完整记录帧龄、运动意图、pointer_id、中心/目标/实际/外圈半径与 NormalHold。
PETIT_TEST(v10_s4_straight_cruise_and_slice_handoff_zero_unwanted_release) {
    const BackendMode backends[2] = {BackendMode::Shizuku, BackendMode::Root};
    // 预热 32 帧只读周期表，随后将 2 backends × 3 runs 共 6 路彼此完全独立的 60s 仿真并行执行，
    // 像素语义、12 切片过渡与全部断言 100% 等价不变，仅消除单线程串行阻塞整个 CTest 分片的长尾。
    (void)cached_scrolling_right_coast_frame(0);

    auto run_single_cruise = [&](int b_idx, int run_idx) {
        const BackendMode mode = backends[b_idx];
        S4SimClock clock(1000.0 + run_idx * 100.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(mode));
        CoordMapper mapper(1280, 720);

        LambdaFrameSource frames([](int idx) {
            return Result<Image>::success(make_scrolling_right_coast_frame(idx));
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        CoastalSessionIdentity id{};
        id.session_id = "sess-s4-cruise";
        id.task_instance_id = "inst-" + std::to_string(b_idx) + "-" + std::to_string(run_idx);
        id.run_id = "run-" + std::to_string(run_idx);
        id.task_generation = static_cast<std::uint64_t>(run_idx + 1);
        id.lease_timeout_s = 2.0;

        std::vector<TouchTimelineSample> timeline;
        const Point stick_center = mapper.point("joystick_center");
        const double outer_r = VirtualJoystick::kDefaultRadius720 * mapper.scale();

        {
            CoastalTouchSession session(guard, mapper, clock, id);
            session.joystick().set_timeline_sink([&](const TouchTimelineSample& s) {
                timeline.push_back(s);
            });
            session.joystick().set_frame_age_ms(18.0);

            CoastalMicroConfig cfg{};
            cfg.mode = CoastalMicroMode::FishingSlice;
            cfg.patrol_only = true;
            cfg.enable_tongs = false;
            cfg.use_onnx = false;
            cfg.max_slice_s = 5.0; // 12 个切片 * 5.0s = 60.0s 连续巡航
            cfg.tick_interval_s = 0.20;
            cfg.initial_ocean_side = OceanSide::Right;
            cfg.preserve_outer_ring_cruise = true;

            const double run_start_s = clock.now_s();
            for (int slice = 0; slice < 12; ++slice) {
                const CoastalMicroResult r = run_coastal_micro_slice(ctx, cfg, session, &id);
                EXPECT_TRUE(r.ok);
                EXPECT_EQ(r.outcome, CoastalMicroOutcome::SlicePatrolled);
                EXPECT_TRUE(r.move_held_across_slice);
                EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));
                // 模拟切片间极短管线调度耗时（远小于 lease_timeout_s）
                clock.advance_s(0.015);
            }

            const double run_elapsed_s = clock.now_s() - run_start_s;
            EXPECT_TRUE(run_elapsed_s >= 60.0);
            EXPECT_TRUE(session.slice_transitions() >= 12);

            // 巡航 60s + 12 次同向切片过渡期间：contact 0 仅首拍 DOWN 1 次，0 次无故 UP！
            EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "down"), 1);
            EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);

            // 核对全部 contact 0 MOVE 事件：0 次回中，且全部落在 >= 95% 外圈半径！
            int c0_moves = 0;
            for (const auto& ev : hw.events) {
                if (ev.contact == VirtualJoystick::kMoveContact && ev.op == "move") {
                    ++c0_moves;
                    const double dist = std::hypot(static_cast<double>(ev.x - stick_center.x),
                                                   static_cast<double>(ev.y - stick_center.y));
                    EXPECT_TRUE(dist >= outer_r * 0.95);
                }
            }
            EXPECT_TRUE(c0_moves >= 120);

            // 校验时间线观测：统一 pointer_id 贯穿整个 60s，零 Cancel/Up，外圈半径 >= 95%。
            int expected_ptr_id = 0;
            int observed_c0_moves = 0;
            bool saw_sprint_state = false;
            for (const auto& s : timeline) {
                if (s.contact_id != VirtualJoystick::kMoveContact) {
                    continue;
                }
                if (s.event_kind == TouchEventKind::Down) {
                    EXPECT_TRUE(s.pointer_id > 0);
                    expected_ptr_id = s.pointer_id;
                } else if (s.event_kind == TouchEventKind::Move) {
                    ++observed_c0_moves;
                    EXPECT_EQ(s.pointer_id, expected_ptr_id);
                    EXPECT_NEAR(s.outer_radius_px, outer_r, 1e-3);
                    EXPECT_TRUE(s.actual_radius_px >= s.outer_radius_px * 0.95);
                    EXPECT_TRUE(s.target_radius_px >= s.outer_radius_px * 0.95);
                    EXPECT_EQ(s.release_reason, TouchReleaseReason::NormalHold);
                    EXPECT_NEAR(s.frame_age_ms, 18.0, 1e-3);
                    EXPECT_FALSE(s.motion_intent.empty());
                    if (s.sprinting) {
                        saw_sprint_state = true;
                    }
                } else {
                    EXPECT_TRUE(false); // 巡航持杆期间严禁出现任何 UP / CANCEL
                }
            }
            EXPECT_TRUE(observed_c0_moves >= 120);
            EXPECT_TRUE(saw_sprint_state);
        }

        // CoastalTouchSession RAII 析构必须可靠释放全部触点（绝不裸留悬空触点）。
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 1);
    };

    std::array<std::exception_ptr, 6> worker_errors{};
    std::vector<std::thread> workers;
    workers.reserve(6);
    for (int b_idx = 0; b_idx < 2; ++b_idx) {
        for (int run_idx = 0; run_idx < 3; ++run_idx) {
            const std::size_t slot = static_cast<std::size_t>(b_idx * 3 + run_idx);
            workers.emplace_back([&, b_idx, run_idx, slot]() {
                try {
                    run_single_cruise(b_idx, run_idx);
                } catch (...) {
                    worker_errors[slot] = std::current_exception();
                }
            });
        }
    }
    for (std::thread& t : workers) {
        t.join();
    }
    for (const std::exception_ptr& err : worker_errors) {
        if (err) {
            std::rethrow_exception(err);
        }
    }

    // 额外验证：连续弧线转弯即使调用方传入旧内圈慢走值 0.6316，也只更新方向并维持 >=95% 外圈、零 UP、零回中。
    {
        S4SimClock clock(1900.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        const Point c = joy.center();
        const double outer_r = joy.radius_px();
        const double angles_deg[] = {-90.0, -65.0, -35.0, -80.0, -125.0, -90.0};
        CruiseControlOptions opts{};
        opts.enforce_outer_ring = true;
        opts.sprint_requested = false;
        for (double deg : angles_deg) {
            const double rad = deg * VirtualJoystick::kPi / 180.0;
            EXPECT_TRUE(joy.drive_cruise(rad, 96.0 / VirtualJoystick::kDefaultRadius720, opts));
        }
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "down"), 1);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);
        int moves_checked = 0;
        for (const auto& ev : hw.events) {
            if (ev.contact == VirtualJoystick::kMoveContact && ev.op == "move") {
                ++moves_checked;
                const double r = std::hypot(static_cast<double>(ev.x - c.x), static_cast<double>(ev.y - c.y));
                EXPECT_TRUE(r >= outer_r * 0.95);
            }
        }
        EXPECT_TRUE(moves_checked >= 12);
        joy.release_all(TouchReleaseReason::UserStop);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// B.S4 出口门槛 2：
// 识别抖动时间迟滞（单帧/短时噪声不误松杆）+ 帧龄/丢海过期上限安全释放 + 全 7 类松杆原因分类。
PETIT_TEST(v10_s4_jitter_hysteresis_and_stale_frame_release) {
    // 1. 核对全部松杆原因字符串编码与任务书完全一致。
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::NormalHold)), "normal_hold");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::SharpTurn)), "sharp_turn");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::Interact)), "interact");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::StaleFrame)), "stale_frame");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::Risk)), "risk");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::UserStop)), "user_stop");
    EXPECT_EQ(std::string(touch_release_reason_to_string(TouchReleaseReason::BoundaryReset)), "boundary_reset");

    // 2. VisionHysteresisGuard：短时抖动维持 JitterHold，帧龄过期或持续失效立即 StaleExpired。
    VisionHysteresisConfig hcfg{};
    hcfg.jitter_hysteresis_s = 0.36;
    hcfg.stale_frame_limit_s = 1.00;
    hcfg.max_jitter_ticks = 3;
    VisionHysteresisGuard hguard(hcfg);

    EXPECT_EQ(hguard.evaluate(10.00, 0.02, true), VisionTrustState::Trusted);
    EXPECT_EQ(hguard.evaluate(10.12, 0.02, false), VisionTrustState::JitterHold);
    EXPECT_EQ(hguard.evaluate(10.24, 0.02, false), VisionTrustState::JitterHold);
    // 恢复有效观测即重置抖动计数
    EXPECT_EQ(hguard.evaluate(10.36, 0.02, true), VisionTrustState::Trusted);
    // 单帧帧龄超过 stale_frame_limit_s 立即判过期，绝不等待 3 拍
    EXPECT_EQ(hguard.evaluate(10.48, 1.25, true), VisionTrustState::StaleExpired);

    // 3. 在微循环中注入 1 帧丢海抖动：必须保持持杆 0 次误松杆；随后连续 3 帧丢海则以 StaleFrame 安全释放。
    S4SimClock clock(500.0);
    TimestampRecordingTouchBackend hw(clock);
    TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);

    // 帧序：0..2 正常右海，帧 3 单帧丢海抖动，帧 4..6 恢复右海，帧 7..9 持续无水丢海。
    LambdaFrameSource frames([](int idx) {
        if (idx == 3 || idx >= 7) {
            return Result<Image>::success(make_inland_no_water_frame());
        }
        return Result<Image>::success(make_scrolling_right_coast_frame(idx));
    });

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    CoastalSessionIdentity id{"s-jit", "inst-jit", "run-jit", 1, 2.0};
    CoastalTouchSession session(guard, mapper, clock, id);

    CoastalMicroConfig cfg{};
    cfg.patrol_only = true;
    cfg.enable_tongs = false;
    cfg.use_onnx = false;
    cfg.tick_interval_s = 0.12;
    cfg.max_slice_s = 10.0;
    cfg.max_ticks = 6; // 走过帧 0..5（含帧 3 单帧抖动）
    cfg.initial_ocean_side = OceanSide::Right;

    const CoastalMicroResult r1 = run_coastal_micro_slice(ctx, cfg, session, &id);
    EXPECT_TRUE(r1.ok);
    EXPECT_EQ(r1.outcome, CoastalMicroOutcome::SlicePatrolled);
    // 帧 3 单帧丢海抖动未导致误松杆！
    EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);
    EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

    // 下一切片走过帧 6（正常）+ 帧 7..9（持续丢海）-> 触发 StaleFrame 安全释放！
    cfg.max_ticks = 8;
    const CoastalMicroResult r2 = run_coastal_micro_slice(ctx, cfg, session, &id);
    EXPECT_TRUE(r2.ok);
    EXPECT_EQ(r2.outcome, CoastalMicroOutcome::OceanLostNeedNav);
    EXPECT_EQ(r2.last_release_reason, TouchReleaseReason::StaleFrame);
    EXPECT_EQ(guard.active_count(), 0);

    // 确认时间线记录了 StaleFrame 的 UP 释放事件，且可显式记录 SharpTurn / Interact / Risk。
    bool saw_stale_up = false;
    for (const auto& s : session.joystick().timeline_snapshot()) {
        if (s.event_kind == TouchEventKind::Up && s.release_reason == TouchReleaseReason::StaleFrame) {
            saw_stale_up = true;
            break;
        }
    }
    EXPECT_TRUE(saw_stale_up);

    // 验证显式 SharpTurn 与 Interact 释放原因记录（恢复锁止后测试单点释放）。
    session.joystick().clear_stop_lock();
    EXPECT_TRUE(session.joystick().drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    session.joystick().release_move(TouchReleaseReason::SharpTurn);
    EXPECT_EQ(session.joystick().last_release_reason(), TouchReleaseReason::SharpTurn);
    EXPECT_TRUE(session.joystick().drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    session.joystick().release_move(TouchReleaseReason::Interact);
    EXPECT_EQ(session.joystick().last_release_reason(), TouchReleaseReason::Interact);
    EXPECT_EQ(guard.active_count(), 0);
}

// B.S4 出口门槛 3：
// 左右各 10 次急转、短转拒绝不伪判成功、小幅同向修正合并 + 速度/加速度限幅、
// 镜头边界重置期间移动指零断触、以及 25ms 起手 / 20ms 尾驻留 / 120ms 段间保护严格保留。
PETIT_TEST(v10_s4_smooth_turn_left_right_10x_and_boundary_reset) {
    // 1. 保护边界静态校验：严禁低于 25ms / 20ms / 120ms。
    CameraTurnTimingProfile valid_prof{};
    EXPECT_TRUE(valid_prof.validate_protection_guards());
    CameraTurnTimingProfile bad_start = valid_prof;
    bad_start.start_dwell_ms = 10.0;
    EXPECT_FALSE(bad_start.validate_protection_guards());
    CameraTurnTimingProfile bad_end = valid_prof;
    bad_end.end_dwell_ms = 5.0;
    EXPECT_FALSE(bad_end.validate_protection_guards());
    CameraTurnTimingProfile bad_gap = valid_prof;
    bad_gap.segment_gap_ms = 60.0;
    EXPECT_FALSE(bad_gap.validate_protection_guards());

    // 2. 左右各 10 次完整急转（共 20 次）+ 左右短转拒绝不伪判成功。
    const OceanSide sides[2] = {OceanSide::Left, OceanSide::Right};
    for (int s_idx = 0; s_idx < 2; ++s_idx) {
        const OceanSide old_side = sides[s_idx];
        const OceanSide expected_new_side = (old_side == OceanSide::Left) ? OceanSide::Right : OceanSide::Left;

        // 2a. 短转拒绝：progress < min_turn_dx(580) 时即使诱饵帧完全满足 tight_err 也绝不伪判 Locked！
        {
            MainSmoothTurnServo short_servo(old_side, {}, /*close_to_rock=*/false);
            MainSmoothTurnObservation obs{};
            obs.now_s = 10.0;
            obs.obs_side = expected_new_side;
            obs.ocean_px_720 = 150000;
            obs.has_ahead_coast = true;
            obs.steer_err_x_720 = 12.0; // 极小误差诱饵
            obs.ahead_water_ratio = 0.05;
            obs.inland_ocean_ratio = 0.01;

            int short_steps = 0;
            while (short_servo.progress_yaw_dx() < 500 && short_steps < 10) {
                const MainSmoothTurnStep st = short_servo.step(obs);
                EXPECT_EQ(st.action, MainSmoothTurnAction::Yaw);
                EXPECT_EQ(short_servo.locked_side(), OceanSide::None);
                obs.now_s += 0.12;
                ++short_steps;
            }
            const SmoothTurnTelemetry tel = short_servo.telemetry();
            EXPECT_FALSE(tel.locked);
            EXPECT_TRUE(tel.short_turn_rejections >= 1);
            EXPECT_FALSE(short_servo.can_lock_at_progress());
        }

        // 2b. 连续 10 次急转：每次扫过 min_turn_dx 后锁定至对侧，且通过 VirtualJoystick 真实执行转镜段。
        for (int turn_i = 0; turn_i < 10; ++turn_i) {
            S4SimClock clock(200.0 + turn_i * 10.0);
            TimestampRecordingTouchBackend hw(clock);
            TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
            CoordMapper mapper(1280, 720);
            VirtualJoystick joy(guard, mapper, clock);

            MainSmoothTurnServo servo(old_side, {}, /*close_to_rock=*/false);
            MainSmoothTurnObservation obs{};
            obs.now_s = clock.now_s();
            bool locked = false;

            for (int step_i = 0; step_i < 24; ++step_i) {
                obs.now_s = clock.now_s();
                if (servo.progress_yaw_dx() >= 680) {
                    obs.obs_side = expected_new_side;
                    obs.ocean_px_720 = 135000;
                    obs.has_ahead_coast = true;
                    obs.steer_err_x_720 = 28.0;
                    obs.ahead_water_ratio = 0.08;
                    obs.inland_ocean_ratio = 0.02;
                } else {
                    obs.obs_side = old_side;
                    obs.ocean_px_720 = 60000;
                    obs.has_ahead_coast = false;
                    obs.steer_err_x_720 = std::nullopt;
                    obs.ahead_water_ratio = 0.15;
                    obs.inland_ocean_ratio = 0.20;
                }
                const MainSmoothTurnStep st = servo.step(obs);
                if (st.action == MainSmoothTurnAction::Locked) {
                    EXPECT_EQ(st.target_side, expected_new_side);
                    locked = true;
                    break;
                }
                EXPECT_EQ(st.action, MainSmoothTurnAction::Yaw);
                // 方向验证：旧海在左时向左负向扫海，旧海在右时向右正向扫海
                EXPECT_TRUE(old_side == OceanSide::Left ? (st.yaw_dx < 0) : (st.yaw_dx > 0));
                const CameraSlewResult sr = joy.slew_camera(static_cast<double>(st.yaw_dx), 0.0, true);
                EXPECT_TRUE(sr.ok);
            }
            joy.release_camera(TouchReleaseReason::NormalHold);
            EXPECT_TRUE(locked);
            EXPECT_TRUE(servo.progress_yaw_dx() >= 580);
            EXPECT_TRUE(servo.telemetry().locked);
            EXPECT_TRUE(std::abs(servo.telemetry().expected_yaw_deg) >= 130.0);
            EXPECT_EQ(guard.active_count(), 0);
        }
    }

    // 3. 小幅同向修正合并 + 边界重置仅重置镜头指（移动指零断触）+ 25ms/20ms/120ms 保护实测不可绕过。
    {
        S4SimClock clock(300.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        // 先持续满推移动指（contact 0）
        EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "down"), 1);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);

        // 故意传入全 0ms 保护参数，验证底层强制钳位保留 25ms/20ms/120ms 保护边界！
        CameraSlewConfig zero_attempt{};
        zero_attempt.start_dwell_s = 0.0;
        zero_attempt.end_dwell_s = 0.0;
        zero_attempt.segment_gap_s = 0.0;
        zero_attempt.max_yaw_rate_px720_s = 900.0;
        zero_attempt.max_yaw_accel_px720_s2 = 3000.0;

        // 连续 4 次同向小幅修正（每次 +30px，合计 +120px <= 220px），必须合并在同 1 次 contact 1 接触内！
        for (int i = 0; i < 4; ++i) {
            const CameraSlewResult sr = joy.slew_camera(30.0, 0.0, /*keep_contact_held=*/true, zero_attempt);
            EXPECT_TRUE(sr.ok);
            EXPECT_EQ(sr.boundary_resets, 0);
            EXPECT_TRUE(sr.camera_still_held);
            if (i > 0) {
                EXPECT_TRUE(sr.merged_in_contact);
            }
        }
        EXPECT_EQ(hw.count_op(VirtualJoystick::kCameraContact, "down"), 1);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kCameraContact, "up"), 0);

        // 继续同向推 +180px（累计 300px > 220px 安全单段范围），必然触发至少 1 次镜头指 BoundaryReset！
        const CameraSlewResult reset_sr = joy.slew_camera(180.0, 0.0, /*keep_contact_held=*/true, zero_attempt);
        EXPECT_TRUE(reset_sr.ok);
        EXPECT_TRUE(reset_sr.boundary_resets >= 1);

        // 移动指（contact 0）在整个小修合并 + 镜头边界重置期间必须 0 次 UP！
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);
        EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

        // 显式释放镜头指并核验全部 contact 1 的物理时序保护边界（25ms 起手、20ms 尾驻留、120ms 段间保护）。
        joy.release_camera(TouchReleaseReason::NormalHold);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);

        double last_c1_down_t = -1.0;
        double last_c1_move_t = -1.0;
        double last_c1_up_t = -1.0;
        bool saw_first_move_after_down = false;
        int checked_start_dwells = 0;
        int checked_end_dwells = 0;
        int checked_seg_gaps = 0;

        for (const auto& ev : hw.events) {
            if (ev.contact != VirtualJoystick::kCameraContact) {
                continue;
            }
            if (ev.op == "down") {
                if (last_c1_up_t >= 0.0) {
                    const double gap_s = ev.timestamp_s - last_c1_up_t;
                    EXPECT_TRUE(gap_s >= VirtualJoystick::kCameraSegmentGapS - 1e-6);
                    ++checked_seg_gaps;
                }
                last_c1_down_t = ev.timestamp_s;
                saw_first_move_after_down = false;
            } else if (ev.op == "move") {
                if (!saw_first_move_after_down && last_c1_down_t >= 0.0) {
                    const double start_dwell_s = ev.timestamp_s - last_c1_down_t;
                    EXPECT_TRUE(start_dwell_s >= VirtualJoystick::kCameraStartDwellS - 1e-6);
                    ++checked_start_dwells;
                    saw_first_move_after_down = true;
                }
                last_c1_move_t = ev.timestamp_s;
            } else if (ev.op == "up") {
                if (last_c1_move_t >= 0.0) {
                    const double end_dwell_s = ev.timestamp_s - last_c1_move_t;
                    EXPECT_TRUE(end_dwell_s >= VirtualJoystick::kCameraEndDwellS - 1e-6);
                    ++checked_end_dwells;
                }
                last_c1_up_t = ev.timestamp_s;
            }
        }
        EXPECT_TRUE(checked_start_dwells >= 2);
        EXPECT_TRUE(checked_end_dwells >= 2);
        EXPECT_TRUE(checked_seg_gaps >= 1);

        // 确认时间线中包含 BoundaryReset 记录。
        bool saw_boundary_reset = false;
        for (const auto& s : joy.timeline_snapshot()) {
            if (s.contact_id == VirtualJoystick::kCameraContact &&
                s.event_kind == TouchEventKind::Up &&
                s.release_reason == TouchReleaseReason::BoundaryReset) {
                saw_boundary_reset = true;
                break;
            }
        }
        EXPECT_TRUE(saw_boundary_reset);

        joy.release_all(TouchReleaseReason::UserStop);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3b. 向左推镜触及左侧安全边界（避开左摇杆区）重置镜头指：移动指零断触，镜头指不侵入摇杆外圈。
    {
        S4SimClock clock(360.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Root));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        const CameraSlewResult left_sr = joy.slew_camera(-320.0, 0.0, /*keep_contact_held=*/true);
        EXPECT_TRUE(left_sr.ok);
        EXPECT_TRUE(left_sr.boundary_resets >= 1);
        EXPECT_EQ(hw.count_op(VirtualJoystick::kMoveContact, "up"), 0);
        EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

        const double stick_right_edge = static_cast<double>(joy.center().x) + joy.radius_px();
        for (const auto& ev : hw.events) {
            if (ev.contact == VirtualJoystick::kCameraContact && (ev.op == "down" || ev.op == "move")) {
                EXPECT_TRUE(static_cast<double>(ev.x) > stick_right_edge);
            }
        }
        joy.release_all(TouchReleaseReason::UserStop);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4. SmoothYawCoalescer 独立核验速度/加速度限幅与边界重置标志。
    {
        SmoothYawCoalescer coalescer;
        const SmallYawMergeCommand c1 = coalescer.plan(120.0, 0.05);
        EXPECT_TRUE(c1.clamped_dx_720 > 0.0 && c1.clamped_dx_720 <= 120.0);
        EXPECT_FALSE(c1.need_boundary_reset);
        EXPECT_TRUE(c1.planned_duration_ms > 0.0);

        // 连续大额同向累积应触发边界重置建议
        bool triggered_reset = false;
        for (int i = 0; i < 8; ++i) {
            const SmallYawMergeCommand ck = coalescer.plan(60.0, 0.10);
            if (ck.need_boundary_reset) {
                triggered_reset = true;
                coalescer.notify_boundary_reset();
            }
        }
        EXPECT_TRUE(triggered_reset);
    }
}

// B.S4 出口门槛 4：
// 跨切片所有权（session_id/task_instance_id/run_id/task_generation 代次校验 + 租约超时自动释放）、
// 用户停止/风险熔断/转镜中途取消后立即全释放且后续 MOVE = 0、以及无障碍单指降级零 contact>=1。
PETIT_TEST(v10_s4_cross_slice_ownership_generation_lease_and_stop_zero_move) {
    // 1. 代次变更拒绝继承旧持杆 + 强制先释放旧触点。
    {
        S4SimClock clock(400.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);

        LambdaFrameSource frames([](int idx) {
            return Result<Image>::success(make_scrolling_right_coast_frame(idx));
        });
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        CoastalSessionIdentity gen1{"sess-1", "inst-A", "run-1", 1, 1.5};
        CoastalTouchSession session(guard, mapper, clock, gen1);

        CoastalMicroConfig cfg{};
        cfg.patrol_only = true;
        cfg.enable_tongs = false;
        cfg.max_slice_s = 1.0;
        cfg.max_ticks = 3;
        cfg.tick_interval_s = 0.12;
        cfg.initial_ocean_side = OceanSide::Right;

        const CoastalMicroResult r1 = run_coastal_micro_slice(ctx, cfg, session, &gen1);
        EXPECT_TRUE(r1.ok);
        EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

        // 传入错误 task_generation（2 != 1）：必须立即强制释放旧触点并拒绝执行！
        CoastalSessionIdentity gen2 = gen1;
        gen2.task_generation = 2;
        const std::size_t events_before_reject = hw.events.size();
        const CoastalMicroResult r_reject = run_coastal_micro_slice(ctx, cfg, session, &gen2);
        EXPECT_FALSE(r_reject.ok);
        EXPECT_EQ(r_reject.outcome, CoastalMicroOutcome::Stopped);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(hw.count_moves_from_index(events_before_reject), 0);

        // 显式切换到新代次后可正常重新持杆。
        session.reset_for_new_generation(gen2, clock.now_s());
        const CoastalMicroResult r2 = run_coastal_micro_slice(ctx, cfg, session, &gen2);
        EXPECT_TRUE(r2.ok);
        EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

        // 2. 租约超时自动释放守卫：推进时间超过 lease_timeout_s(1.5s) 后强制释放全部触点且锁止后续零 MOVE！
        clock.advance_s(1.8);
        const std::size_t idx_before_timeout = hw.events.size();
        EXPECT_TRUE(session.enforce_lease_timeout(clock.now_s()));
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(session.last_release_reason(), TouchReleaseReason::StaleFrame);
        EXPECT_TRUE(session.is_stopped());

        // 超时后滞后切片与直接推杆调用一律硬拒绝，严禁产生任何 MOVE！
        const CoastalMicroResult r_stale = run_coastal_micro_slice(ctx, cfg, session, &gen2);
        EXPECT_FALSE(r_stale.ok);
        EXPECT_EQ(r_stale.outcome, CoastalMicroOutcome::Stopped);
        EXPECT_FALSE(session.joystick().drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_EQ(hw.count_moves_from_index(idx_before_timeout), 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3b. slew_camera 中途触发用户停止：立即释放 contact 0 + contact 1 且后续 MOVE = 0。
    {
        S4SimClock clock(650.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        bool stop_flag = false;
        std::size_t stop_idx = 0;
        joy.set_external_stop_probe([&]() { return stop_flag; });
        EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        int cam_moves = 0;
        hw.on_event = [&](const RecordedTouchEvent& ev) {
            if (ev.contact == VirtualJoystick::kCameraContact && ev.op == "move" && ++cam_moves == 2 && !stop_flag) {
                stop_flag = true;
                stop_idx = hw.events.size();
            }
        };
        const CameraSlewResult sr = joy.slew_camera(260.0, 0.0, true);
        EXPECT_FALSE(sr.ok);
        EXPECT_TRUE(stop_flag);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(hw.count_moves_from_index(stop_idx), 0);
    }

    // 3. 用户停止发生在 drag_camera / slew_camera 中途：必须释放 contact 0/1/2 全部触点，且停止后 MOVE = 0！
    {
        S4SimClock clock(600.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        bool external_stop = false;
        double stop_trigger_t = -1.0;
        std::size_t stop_event_idx = 0;

        joy.set_external_stop_probe([&]() { return external_stop; });

        // 先按住移动指（contact 0）
        EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_TRUE(guard.is_pressed(VirtualJoystick::kMoveContact));

        // 当镜头指发出第 2 次 MOVE 时，模拟用户按下停止按钮！
        int c1_moves = 0;
        hw.on_event = [&](const RecordedTouchEvent& ev) {
            if (ev.contact == VirtualJoystick::kCameraContact && ev.op == "move") {
                if (++c1_moves == 2 && !external_stop) {
                    external_stop = true;
                    stop_trigger_t = ev.timestamp_s;
                    stop_event_idx = hw.events.size();
                }
            }
        };

        // 执行拖拽转镜：中途命中停止后必须立即释放 contact 0 + contact 1 并返回 false！
        EXPECT_FALSE(joy.drag_camera(200.0, 0.0, 8, 0.025, true));
        EXPECT_TRUE(external_stop);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_TRUE(joy.is_stop_locked());

        // 停止触发点之后，后续所有控制调用必须全部拒发，且 MOVE 增量严格为 0！
        EXPECT_FALSE(joy.push(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_FALSE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_FALSE(joy.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.5, false));
        EXPECT_FALSE(joy.slew_camera(40.0, 0.0, true).ok);
        EXPECT_FALSE(joy.drag_camera(80.0, 0.0, 6, 0.02, true));
        EXPECT_FALSE(joy.tap_action({900, 500}, 0.04, true));
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(hw.count_moves_from_index(stop_event_idx), 0);
        EXPECT_EQ(hw.count_moves_after(stop_trigger_t), 0);
    }

    // 4. 风险熔断释放全触点并锁止后续 MOVE = 0。
    {
        S4SimClock clock(700.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Root));
        CoordMapper mapper(1280, 720);
        CoastalSessionIdentity id{"sess-risk", "inst-risk", "run-risk", 1, 1.5};
        CoastalTouchSession session(guard, mapper, clock, id);

        EXPECT_TRUE(session.joystick().drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_TRUE(session.joystick().slew_camera(35.0, 0.0, true).ok);
        EXPECT_EQ(guard.active_count(), 2);

        const std::size_t before_stop = hw.events.size();
        session.cancel_and_release(TouchReleaseReason::Risk);
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_EQ(session.last_release_reason(), TouchReleaseReason::Risk);
        EXPECT_FALSE(session.joystick().drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
        EXPECT_EQ(hw.count_moves_from_index(before_stop), 0);
    }

    // 5. 无障碍单指模式独立验收：严禁发出任何 contact >= 1，停止后零残留。
    {
        S4SimClock clock(800.0);
        TimestampRecordingTouchBackend hw(clock);
        TouchGuard guard(hw, capability_for_backend(BackendMode::Accessibility));
        CoordMapper mapper(1280, 720);
        VirtualJoystick joy(guard, mapper, clock);

        EXPECT_FALSE(joy.is_multitouch());
        EXPECT_TRUE(joy.step_cruise(-VirtualJoystick::kPi * 0.5, 0.80, {}, false));
        const CameraSlewResult sr = joy.slew_camera(140.0, 0.0, true);
        EXPECT_TRUE(sr.ok);
        EXPECT_FALSE(sr.camera_still_held);
        EXPECT_TRUE(joy.tap_slot("interact_button", 0.04, true));

        int swipes = 0;
        for (const auto& ev : hw.events) {
            EXPECT_EQ(ev.contact, 0); // 绝不发出 contact >= 1
            if (ev.op == "swipe") ++swipes;
        }
        EXPECT_TRUE(swipes >= 3);
        joy.stop_and_lock(TouchReleaseReason::UserStop);
        EXPECT_EQ(guard.active_count(), 0);
        const std::size_t after_stop = hw.events.size();
        EXPECT_FALSE(joy.step_cruise(-VirtualJoystick::kPi * 0.5, 0.50, {}, false));
        EXPECT_EQ(hw.events.size(), after_stop);
    }
}

PETIT_TEST(Issue17VirtualJoystickReseatEscalatesMoveStartDwellFor15Fps) {
    S4SimClock clock(1000.0);
    TimestampRecordingTouchBackend hw(clock);
    TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku));
    CoordMapper mapper(1280, 720);
    VirtualJoystick joy(guard, mapper, clock);

    const auto last_down_to_move_gap_ms = [&]() -> double {
        double down_t = -1.0;
        double move_t = -1.0;
        for (const auto& ev : hw.events) {
            if (ev.contact != VirtualJoystick::kMoveContact) continue;
            if (ev.op == "down") {
                down_t = ev.timestamp_s;
                move_t = -1.0;
            } else if (ev.op == "move" && down_t >= 0.0 && move_t < 0.0) {
                move_t = ev.timestamp_s;
            }
        }
        return (down_t >= 0.0 && move_t >= 0.0) ? ((move_t - down_t) * 1000.0) : -1.0;
    };

    // 1. 首次正常推杆即使用 65ms 防低帧驻留（跨过 30 FPS 完整 2 帧），防止同帧合并吞触
    EXPECT_NEAR(joy.effective_move_start_dwell_s(), VirtualJoystick::kMoveStartDwellS, 1e-6);
    EXPECT_TRUE(joy.push(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_NEAR(last_down_to_move_gap_ms(), 65.0, 0.5);

    // 2. 首次 reseat（空圈重按自愈）将 DOWN->MOVE 驻留阶梯抬升至 >= 80ms（跨越 15 FPS 66.7ms 帧窗）
    EXPECT_TRUE(joy.reseat(-VirtualJoystick::kPi * 0.5, 1.0, 0.08));
    EXPECT_EQ(joy.reseat_dwell_level(), 1);
    EXPECT_TRUE(joy.effective_move_start_dwell_s() >= 0.080);
    EXPECT_TRUE(last_down_to_move_gap_ms() >= 80.0 - 0.5);

    // 3. 再次 reseat 抬升至二阶 100ms，且 NormalHold 松杆后绝不退回低档（防每条鱼后反复掉触控）
    EXPECT_TRUE(joy.reseat(-VirtualJoystick::kPi * 0.5, 1.0, 0.08));
    EXPECT_EQ(joy.reseat_dwell_level(), 2);
    EXPECT_NEAR(last_down_to_move_gap_ms(), 100.0, 0.5);
    joy.release_move(TouchReleaseReason::NormalHold);
    EXPECT_EQ(joy.reseat_dwell_level(), 2);
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_NEAR(last_down_to_move_gap_ms(), 100.0, 0.5);

    // 4. reset_reseat_dwell 恢复默认 65ms；set_move_start_dwell_s 支持显式低帧驻留配置并安全钳位
    joy.reset_reseat_dwell();
    EXPECT_NEAR(joy.effective_move_start_dwell_s(), 0.065, 1e-6);
    joy.set_move_start_dwell_s(0.085);
    joy.release_move(TouchReleaseReason::NormalHold);
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_NEAR(last_down_to_move_gap_ms(), 85.0, 0.5);

    joy.set_move_start_dwell_s(2.0);
    EXPECT_NEAR(joy.effective_move_start_dwell_s(), VirtualJoystick::kMoveStartDwellMaxS, 1e-6);
    joy.set_move_start_dwell_s(0.0);
    EXPECT_NEAR(joy.effective_move_start_dwell_s(), VirtualJoystick::kMoveStartDwellS, 1e-6);
}

PETIT_TEST(Bench21ReleaseMoveToCameraDragZeroMsRaceAutoPaced) {
    S4SimClock clock(2000.0);
    TimestampRecordingTouchBackend hw(clock);
    TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku), &clock);
    CoordMapper mapper(1280, 720);
    VirtualJoystick joy(guard, mapper, clock);

    // 1. 复现 bench21：持续推左摇杆 contact=0 -> 松杆 (ACTION_UP) -> 0ms 紧接 drag_camera (contact=1)
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    joy.release_move(TouchReleaseReason::NormalHold);
    const double t_move_up = clock.now_s();

    EXPECT_TRUE(joy.drag_camera(-196.0, 0.0, 6, 0.025, /*resume_move=*/false));
    double t_cam1_down = -1.0;
    double t_cam1_up = -1.0;
    for (const auto& ev : hw.events) {
        if (ev.contact == VirtualJoystick::kCameraContact && ev.op == "down" && t_cam1_down < 0.0) {
            t_cam1_down = ev.timestamp_s;
        }
        if (ev.contact == VirtualJoystick::kCameraContact && ev.op == "up") {
            t_cam1_up = ev.timestamp_s;
        }
    }
    // contact=1 DOWN 必须与 contact=0 UP 保持 >=50ms 跨帧流重置间隔，根治 0-1ms 吞转镜！
    EXPECT_TRUE(t_cam1_down >= t_move_up + 0.050 - 1e-6);
    EXPECT_TRUE(t_cam1_up > t_cam1_down);

    // 2. 外层不写任何 sleep(0.12) 直接连发第二次 drag_camera：底层 TouchGuard 自动补齐 >=120ms 镜头段间保护！
    const std::size_t idx_before_seg2 = hw.events.size();
    EXPECT_TRUE(joy.drag_camera(-180.0, 0.0, 6, 0.025, /*resume_move=*/false));
    double t_cam2_down = -1.0;
    for (std::size_t i = idx_before_seg2; i < hw.events.size(); ++i) {
        if (hw.events[i].contact == VirtualJoystick::kCameraContact && hw.events[i].op == "down") {
            t_cam2_down = hw.events[i].timestamp_s;
            break;
        }
    }
    EXPECT_TRUE(t_cam2_down >= t_cam1_up + VirtualJoystick::kCameraSegmentGapS - 1e-6);

    // 3. 业务已耗时 508ms 后再转镜：差值已满，入口补睡严格为 0ms！
    clock.advance_s(0.508);
    const double t_before_seg3 = clock.now_s();
    const std::size_t idx_before_seg3 = hw.events.size();
    EXPECT_TRUE(joy.drag_camera(160.0, 0.0, 6, 0.025, /*resume_move=*/false));
    double t_cam3_down = -1.0;
    for (std::size_t i = idx_before_seg3; i < hw.events.size(); ++i) {
        if (hw.events[i].contact == VirtualJoystick::kCameraContact && hw.events[i].op == "down") {
            t_cam3_down = hw.events[i].timestamp_s;
            break;
        }
    }
    EXPECT_NEAR(t_cam3_down - t_before_seg3, 0.0, 1e-6);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(VirtualJoystickReseatDwellDecaysAfterStableMotionWindow) {
    S4SimClock clock(3000.0);
    TimestampRecordingTouchBackend hw(clock);
    TouchGuard guard(hw, capability_for_backend(BackendMode::Shizuku), &clock);
    CoordMapper mapper(1280, 720);
    VirtualJoystick joy(guard, mapper, clock);

    EXPECT_TRUE(joy.push(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_TRUE(joy.reseat(-VirtualJoystick::kPi * 0.5, 1.0, 0.08));
    EXPECT_TRUE(joy.reseat(-VirtualJoystick::kPi * 0.5, 1.0, 0.08));
    EXPECT_EQ(joy.reseat_dwell_level(), 2);

    // 短时稳定 10s 维持 level 2；持续稳定满推超过 45s 后回落至 level 1，再过 45s 回落至默认 level 0。
    clock.advance_s(10.0);
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_EQ(joy.reseat_dwell_level(), 2);

    clock.advance_s(VirtualJoystick::kReseatDwellDecayStableWindowS);
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_EQ(joy.reseat_dwell_level(), 1);

    clock.advance_s(VirtualJoystick::kReseatDwellDecayStableWindowS);
    EXPECT_TRUE(joy.drive_cruise(-VirtualJoystick::kPi * 0.5, 1.0));
    EXPECT_EQ(joy.reseat_dwell_level(), 0);
    EXPECT_NEAR(joy.effective_move_start_dwell_s(), VirtualJoystick::kMoveStartDwellS, 1e-6);
}
