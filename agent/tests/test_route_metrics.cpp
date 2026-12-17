#include "test_framework.hpp"

#include "petit/json_lite.hpp"
#include "petit/route_metrics.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/task_metric_stream.hpp"
#include "petit/nav/pose_estimator.hpp"

using namespace petit;

namespace {
struct ManualClock : IClock {
    double t = 1;
    double now_s() const override { return t; }
    void sleep_s(double s) override { t += s; }
};

struct Fixture {
    std::vector<std::string> lines;
    TaskContext ctx;
    ManualClock clock;
    std::vector<JsonValue> events;
    bool stopped = false;

    Fixture() {
        ctx.clock = &clock;
        ctx.is_stopping = [&] { return stopped; };
        ctx.log = [&](std::string_view msg) {
            lines.emplace_back(msg);
            constexpr std::string_view prefix = "@@PETIT:METRIC@@ ";
            if (!msg.starts_with(prefix)) return;
            auto parsed = parse_json(msg.substr(prefix.size()));
            if (parsed.ok()) events.push_back(parsed.value);
        };
    }

    std::vector<JsonValue> select(std::string_view name) const {
        std::vector<JsonValue> out;
        for (const auto& obj : events) {
            const auto* event = obj.find("event");
            if (event && event->as_string() == name) out.push_back(obj);
        }
        return out;
    }
};
} // namespace

PETIT_TEST(route_metrics_bind_to_original_task_attempt_and_check_display_descriptor) {
    Fixture f;
    ActiveTaskContext owner{"exec-11", "pond-2", 2, 105, "PetitInlandLakeFishing", "PetitInlandLakeFishing", {}};
    bind_task_metrics(f.ctx, owner);
    auto current = owner;
    EXPECT_TRUE(same_capture_owner(owner, current));
    current.display_generation++;
    EXPECT_FALSE(same_capture_owner(owner, current));
    current = owner;
    current.task_attempt++;
    EXPECT_FALSE(same_capture_owner(owner, current));
    EXPECT_FALSE(same_capture_owner(owner, std::nullopt));
    f.ctx.emit_log("normal diagnostic");
    EXPECT_EQ(f.lines.front(), "normal diagnostic");
    owner.task_attempt = 3; // 队列残留输出仍必须归属原始尝试
    {
        RouteMetrics metrics(f.ctx, "PetitInlandLakeFishing");
        auto fishing = metrics.measure(RoutePhase::Fishing);
        f.clock.sleep_s(0.5);
        fishing.finish(RouteResult::Ok);
    }
    EXPECT_TRUE(!f.events.empty());
    long long seq = 0;
    for (const auto& obj : f.events) {
        EXPECT_EQ(obj.find("metric_run")->as_string(), "exec-11");
        EXPECT_EQ(obj.find("metric_instance")->as_string(), "pond-2");
        EXPECT_EQ(obj.find("metric_attempt")->as_string(), "2");
        const auto next = std::stoll(obj.find("metric_seq")->as_string());
        EXPECT_TRUE(next > seq);
        seq = next;
    }
}

PETIT_TEST(route_metrics_uses_monotonic_scope_and_overlapping_child_time) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitFixedFishing");
        auto fishing = metrics.measure(RoutePhase::Fishing);
        f.clock.sleep_s(0.4);
        auto cast = RouteMetrics::measure_active(f.ctx, RoutePhase::Cast);
        f.clock.sleep_s(0.3);
        cast.finish(RouteResult::Ok);
        cast.finish(RouteResult::Failed);
        f.clock.sleep_s(0.2);
        f.stopped = true;
    }
    const auto snapshots = f.select("route_phase_snapshot");
    EXPECT_EQ(snapshots.size(), 2u);
    EXPECT_TRUE(snapshots.back().find("route_final")->as_bool());
    EXPECT_EQ(snapshots.back().find("route_result")->as_string(), "cancelled");
    const auto& counters = *snapshots.back().find("counters");
    EXPECT_EQ(counters.find("cast_ms")->as_int(), 300);
    EXPECT_EQ(counters.find("cast_max_ms")->as_int(), 300);
    EXPECT_EQ(counters.find("cast_count")->as_int(), 1);
    EXPECT_EQ(counters.find("fishing_ms")->as_int(), 900);
    EXPECT_EQ(counters.find("fishing_unsuccessful")->as_int(), 1);
    EXPECT_TRUE(counters.find("navigation_ms") == nullptr);
}

PETIT_TEST(route_metrics_only_confirms_contiguous_stall_evidence_and_debounces) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitRiverFishing");
        constexpr auto still = MovementEvidence::NoProgress;
        metrics.observe_movement(still);
        metrics.observe_movement(still); // 同时间戳不算连续采样
        f.clock.sleep_s(1);
        metrics.observe_movement(still);
        metrics.observe_movement(MovementEvidence::Unknown);
        f.clock.sleep_s(3);
        metrics.observe_movement(still);
        EXPECT_TRUE(f.select("route_stall_begin").empty());
        f.clock.sleep_s(1);
        metrics.observe_movement(still);
        f.clock.sleep_s(1);
        metrics.observe_movement(still);
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
        f.clock.sleep_s(1);
        metrics.observe_movement(still);
        metrics.observe_movement(MovementEvidence::Progress);
        const auto end = f.select("route_stall_end");
        EXPECT_EQ(end.size(), 1u);
        EXPECT_EQ(end.front().find("stall_id")->as_string(), f.select("route_stall_begin").front().find("stall_id")->as_string());
        EXPECT_EQ(end.front().find("stall_duration_ms")->as_string(), "3000");
        EXPECT_EQ(end.front().find("stall_result")->as_string(), "recovered");
        for (int i = 0; i < 3; ++i) {
            f.clock.sleep_s(1);
            metrics.observe_movement(still);
        }
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
    }
    EXPECT_EQ(f.select("route_stall_end").size(), 1u);
    EXPECT_TRUE(f.select("route_phase_snapshot").back().find("route_final")->as_bool());
}

PETIT_TEST(route_metrics_waiting_for_bite_is_not_a_stall) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitFixedFishing");
        auto bite = metrics.measure(RoutePhase::BiteWait);
        f.clock.sleep_s(20);
        bite.finish(RouteResult::Timeout);
    }
    EXPECT_TRUE(f.select("route_stall_begin").empty());
    const auto snapshots = f.select("route_phase_snapshot");
    const auto& counters = *snapshots.back().find("counters");
    EXPECT_EQ(counters.find("bite_wait_ms")->as_int(), 20000);
    EXPECT_TRUE(counters.find("stall_ms") == nullptr);
}

PETIT_TEST(route_metrics_closes_specialized_reel_stall_on_cancellation) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitFixedFishing");
        for (int i = 1; i <= 5; ++i) {
            Image frame(16, 16, 3, static_cast<std::uint8_t>(i));
            metrics.observe_reel_press(false, frame.view());
            f.clock.sleep_s(0.5);
        }
        f.stopped = true;
    }
    const auto end = f.select("route_stall_end");
    EXPECT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().find("stall_result")->as_string(), "cancelled");
    EXPECT_EQ(end.front().find("stall_reason")->as_string(), "reel_no_progress");
}

PETIT_TEST(route_metrics_reel_press_ignores_frozen_frames_and_recovers_on_accept) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitFixedFishing");
        Image frozen(16, 16, 3, 42);
        for (int i = 0; i < 6; ++i) {
            metrics.observe_reel_press(false, frozen.view());
            f.clock.sleep_s(0.5);
        }
        EXPECT_TRUE(f.select("route_stall_begin").empty());

        for (int i = 1; i <= 5; ++i) {
            Image fresh(16, 16, 3, static_cast<std::uint8_t>(50 + i));
            metrics.observe_reel_press(false, fresh.view());
            f.clock.sleep_s(0.55);
        }
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
        metrics.observe_reel_press(true, frozen.view());
    }
    const auto end = f.select("route_stall_end");
    EXPECT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().find("stall_result")->as_string(), "recovered");
    EXPECT_EQ(end.front().find("stall_reason")->as_string(), "reel_no_progress");
}

PETIT_TEST(route_metrics_unreliable_evidence_cannot_be_reused_as_a_confirmed_sample) {
    Fixture f;
    RouteMetrics metrics(f.ctx, "PetitAutoNavigate");
    for (int i = 0; i < 8; ++i) {
        f.clock.sleep_s(0.65);
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(0.10);
        metrics.observe_movement(MovementEvidence::Unknown);
    }
    EXPECT_TRUE(f.select("route_stall_begin").empty());
    f.clock.sleep_s(10);
    for (int i = 0; i < 5; ++i) {
        f.clock.sleep_s(0.65);
        metrics.observe_movement(MovementEvidence::NoProgress);
    }
    EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
    metrics.observe_movement(MovementEvidence::Idle);
    EXPECT_EQ(f.select("route_stall_end").size(), 1u);
    EXPECT_EQ(f.select("route_stall_end").front().find("stall_result")->as_string(), "unknown");
}

PETIT_TEST(route_stall_wire_protocol_never_contains_frame_bytes_or_identity) {
    Fixture f;
    RouteMetrics metrics(f.ctx, "PetitInlandLakeFishing");
    Image frame(16, 16, 3, 62);
    for (int i = 0; i < 3; ++i) {
        metrics.observe_movement(MovementEvidence::NoProgress, frame.view());
        f.clock.sleep_s(1);
    }
    metrics.observe_movement(MovementEvidence::Progress);
    EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
    EXPECT_EQ(f.select("route_stall_end").size(), 1u);
    for (const auto& event : f.events) {
        for (const auto* field : {"stall_frame_hash", "stall_frame_width", "stall_frame_height",
                                  "stall_seen_uptime_ms", "image", "jpeg", "frame"}) {
            EXPECT_TRUE(event.find(field) == nullptr);
        }
    }
}

PETIT_TEST(route_metrics_cooldown_never_suppresses_local_stall_time_and_end_carries_counters) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitAutoNavigate");
        for (int incident = 0; incident < 2; ++incident) {
            for (int sample = 0; sample < 3; ++sample) {
                metrics.observe_movement(MovementEvidence::NoProgress);
                if (sample < 2) f.clock.sleep_s(1);
            }
            metrics.observe_movement(MovementEvidence::Progress);
            f.clock.sleep_s(1);
        }
    }
    const auto begin = f.select("route_stall_begin");
    const auto end = f.select("route_stall_end");
    EXPECT_EQ(begin.size(), 1u);
    EXPECT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().find("stall_id")->as_string(), begin.front().find("stall_id")->as_string());
    const auto* end_counters = end.front().find("counters");
    EXPECT_TRUE(end_counters != nullptr);
    EXPECT_EQ(end_counters->find("stall_ms")->as_int(), 2000);
    const auto snapshots = f.select("route_phase_snapshot");
    const auto* counters = snapshots.back().find("counters");
    EXPECT_EQ(counters->find("stall_count")->as_int(), 2);
    EXPECT_EQ(counters->find("stall_ms")->as_int(), 4000);
}

PETIT_TEST(route_metrics_vo_requires_fresh_pixels_and_quality_before_zero_or_progress) {
    Image prev(160, 120, 3, 45);
    Image cur = prev.clone();
    nav::VoObservation vo{};
    vo.valid = true;
    vo.texture_score = 0.4;
    vo.inlier_cells = 10;
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::Unknown);
    cur.fill_rect_bgr({52, 35, 35, 40}, 150, 170, 160);
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::NoProgress);
    vo.dy_px = 8;
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::Progress);
    vo.inlier_cells = 1;
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::Unknown);
}

PETIT_TEST(route_metrics_navigation_span_rejects_unissued_command_and_records_actual_cost) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitCoastalFishing");
        auto unissued = metrics.measure(RoutePhase::Navigation);
        f.clock.sleep_s(1);
        unissued.dismiss();
        RouteMetrics::Span movement;
        movement = metrics.measure(RoutePhase::Navigation);
        f.clock.sleep_s(.25);
        movement.finish(RouteResult::Ok);
        auto search = metrics.measure(RoutePhase::FishSearch);
        f.clock.sleep_s(2);
        search.finish(RouteResult::Ok);
    }
    const auto snapshots = f.select("route_phase_snapshot");
    const auto* counters = snapshots.back().find("counters");
    EXPECT_EQ(counters->find("navigation_ms")->as_int(), 250);
    EXPECT_EQ(counters->find("navigation_count")->as_int(), 1);
    EXPECT_EQ(counters->find("fish_search_ms")->as_int(), 2000);
}

// [M-06] 回归：低端机或 ONNX 步进间隔 2.2s（位于 1.75s..2.75s 区间）仍可触发连续停滞确认，
// 而超过 2.75s（例如 3.0s）的断档仍正确重置连续计数。
PETIT_TEST(route_metrics_m06_continuity_window_handles_slow_onnx_steps) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitCoastalFishing");
        // 先验证 3.0s (> 2.75s) 断档不误累积
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(3.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(3.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        EXPECT_TRUE(f.select("route_stall_begin").empty());

        // 再验证 2.2s (<= 2.75s) 低速步进连续 3 次正确确认停滞
        f.clock.sleep_s(2.2);
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(2.2);
        metrics.observe_movement(MovementEvidence::NoProgress);
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
        metrics.observe_movement(MovementEvidence::Progress);
    }
    const auto end = f.select("route_stall_end");
    EXPECT_EQ(end.size(), 1u);
    EXPECT_EQ(end.front().find("stall_duration_ms")->as_string(), "4400");
    EXPECT_EQ(end.front().find("stall_result")->as_string(), "recovered");
}

// [M-06] 回归：暂停期间冻结活跃时钟（含嵌套 PauseScope 与显式 deduct_pause_s），
// 绝不把暂停等待虚增进活跃阶段耗时或停滞时长。
PETIT_TEST(route_metrics_m06_pause_freezes_active_spans_and_stall_duration) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitCoastalFishing");
        auto fishing = metrics.measure(RoutePhase::Fishing);
        f.clock.sleep_s(0.4);

        // 嵌套暂停 10s：期间活跃时钟冻结，不计入 fishing_ms
        {
            auto outer_pause = metrics.pause_scope();
            EXPECT_TRUE(metrics.is_paused());
            f.clock.sleep_s(4.0);
            {
                auto inner_pause = RouteMetrics::pause_active(f.ctx);
                f.clock.sleep_s(6.0);
            }
            EXPECT_TRUE(metrics.is_paused());
        }
        EXPECT_FALSE(metrics.is_paused());
        EXPECT_TRUE(std::abs(metrics.paused_s() - 10.0) < 1e-6);

        // 恢复后再运行 0.6s，总计活跃 1000ms
        f.clock.sleep_s(0.6);
        fishing.finish(RouteResult::Ok);

        // 显式 deduct_pause_s 扣减外部测量到的 5s 暂停
        auto nav = metrics.measure(RoutePhase::Navigation);
        f.clock.sleep_s(5.5);
        metrics.deduct_pause_s(5.0);
        metrics.deduct_pause_s(-2.0); // 非正值忽略
        nav.finish(RouteResult::Ok);
        EXPECT_TRUE(std::abs(metrics.paused_s() - 15.0) < 1e-6);

        // 停滞观察跨越 8s 暂停时，停滞时长仅计活跃 2000ms
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(1.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        metrics.pause();
        f.clock.sleep_s(8.0);
        metrics.resume();
        f.clock.sleep_s(1.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
        metrics.observe_movement(MovementEvidence::Progress);
    }
    const auto snapshots = f.select("route_phase_snapshot");
    EXPECT_TRUE(!snapshots.empty());
    const auto* counters = snapshots.back().find("counters");
    EXPECT_EQ(counters->find("fishing_ms")->as_int(), 1000);
    EXPECT_EQ(counters->find("navigation_ms")->as_int(), 500);
    EXPECT_EQ(counters->find("stall_ms")->as_int(), 2000);
}

// [M-06] 回归：PauseScope 期间忽略 deduct_pause_s 避免双重扣减，且超额扣减受活跃时钟单调高水位钳制，
// 绝不导致 Span 因时钟倒流被静默丢弃或误打断连续停滞链。
PETIT_TEST(route_metrics_m06_deduct_pause_ignores_nested_pause_and_clamps_monotonic_clock) {
    Fixture f;
    {
        RouteMetrics metrics(f.ctx, "PetitCoastalFishing");
        auto fishing = metrics.measure(RoutePhase::Fishing);
        f.clock.sleep_s(0.5);

        // 暂停作用域内误调 deduct_pause_s 不得叠加双重扣减
        {
            auto scope = metrics.pause_scope();
            f.clock.sleep_s(4.0);
            metrics.deduct_pause_s(4.0);
        }
        EXPECT_TRUE(std::abs(metrics.paused_s() - 4.0) < 1e-6);
        f.clock.sleep_s(0.5);
        fishing.finish(RouteResult::Ok);

        // 非暂停态下超额调用 deduct_pause_s(100.0)：按单调高水位钳制至实耗 2.0s，
        // Span 仍正常记为 0ms（不被丢弃），后续停滞观测单调前进不断链。
        auto cast = metrics.measure(RoutePhase::Cast);
        f.clock.sleep_s(2.0);
        metrics.deduct_pause_s(100.0);
        EXPECT_TRUE(std::abs(metrics.paused_s() - 6.0) < 1e-6);
        cast.finish(RouteResult::Ok);

        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(1.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        f.clock.sleep_s(1.0);
        metrics.deduct_pause_s(0.0);
        metrics.observe_movement(MovementEvidence::NoProgress);
        EXPECT_EQ(f.select("route_stall_begin").size(), 1u);
        metrics.observe_movement(MovementEvidence::Progress);
    }
    const auto snapshots = f.select("route_phase_snapshot");
    EXPECT_TRUE(!snapshots.empty());
    const auto* counters = snapshots.back().find("counters");
    EXPECT_EQ(counters->find("fishing_ms")->as_int(), 1000);
    EXPECT_EQ(counters->find("cast_count")->as_int(), 1);
    EXPECT_EQ(counters->find("cast_ms")->as_int(), 0);
    EXPECT_EQ(counters->find("stall_count")->as_int(), 1);
    EXPECT_EQ(counters->find("stall_ms")->as_int(), 2000);
}

PETIT_TEST(ClassifyRouteVo_RespectsAdaptiveRequiredInlierCells) {
    Image prev(160, 120, 3, 45);
    Image cur = prev.clone();
    cur.fill_rect_bgr({52, 35, 35, 40}, 150, 170, 160);

    nav::VoObservation vo{};
    vo.valid = true;
    vo.texture_score = 0.35;
    vo.inlier_cells = 3;
    vo.required_inlier_cells = 3;
    vo.dx_px = 4.0;
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::Progress);

    vo.inlier_cells = 2;
    EXPECT_EQ(classify_route_vo(prev.view(), cur.view(), vo), MovementEvidence::Unknown);
}
