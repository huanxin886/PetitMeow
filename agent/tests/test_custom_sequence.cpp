#include "petit/task_custom_sequence.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct FakeClock final : petit::IClock {
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) t += seconds;
    }
};

struct TouchEvent {
    std::string kind;
    int contact = 0;
    int x = 0;
    int y = 0;
};

struct FakeTouchBackend final : petit::ITouchBackend {
    std::vector<TouchEvent> events;
    bool fail_next = false;

    bool touch_down(int contact, int x, int y, int /*pressure*/) override {
        if (fail_next) return false;
        events.push_back({"down", contact, x, y});
        return true;
    }
    bool touch_move(int contact, int x, int y, int /*pressure*/) override {
        if (fail_next) return false;
        events.push_back({"move", contact, x, y});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0});
        return true;
    }
    bool click(int x, int y, int contact, int /*pressure*/) override {
        if (fail_next) return false;
        events.push_back({"click", contact, x, y});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int /*duration_ms*/,
               int contact, int /*pressure*/) override {
        if (fail_next) return false;
        events.push_back({"swipe", contact, x2 - x1, y2 - y1});
        return true;
    }
};

struct FakeFrames final : petit::IFrameSource {
    int width = 1280;
    int height = 720;
    bool fail = false;

    petit::Result<petit::Image> capture() override {
        if (fail) return petit::Result<petit::Image>::failure("capture failed");
        return petit::Result<petit::Image>::success(petit::Image(width, height, 3));
    }
};

struct FakeOcr final : petit::IOcrProvider {
    std::vector<petit::OcrHit> hits;
    int call_count = 0;
    petit::Rect last_roi{};

    std::vector<petit::OcrHit> recognize(const petit::ImageView& /*frame_bgr*/,
                                         const petit::Rect& roi) override {
        ++call_count;
        last_roi = roi;
        return hits;
    }
};

struct TestHarness {
    FakeClock clock;
    FakeTouchBackend touch_backend;
    petit::TouchGuard touch;
    FakeFrames frames;
    FakeOcr ocr;
    petit::CoordMapper mapper;
    bool stop_flag = false;

    explicit TestHarness(int w = 1280, int h = 720, petit::Insets insets = {})
        : touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku)),
          mapper(w, h, insets) {
        frames.width = w;
        frames.height = h;
    }

    petit::TaskContext make_ctx(bool with_ocr = true) {
        petit::TaskContext ctx;
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.mapper = &mapper;
        ctx.clock = &clock;
        ctx.ocr = with_ocr ? &ocr : nullptr;
        ctx.is_stopping = [this]() { return stop_flag; };
        return ctx;
    }
};

void test_normalized_mapping_no_double_scaling() {
    const auto p720 = petit::map_normalized_content_point(0.5, 0.5, {0, 0, 1280, 720}, 1280, 720);
    check(p720.has_value() && p720->x == 640 && p720->y == 360, "720p center mapping");

    // 1920x1080 直接落到 1080p 像素，不做二次 720p 缩放
    const auto p1080 = petit::map_normalized_content_point(0.5, 0.25, {0, 0, 1920, 1080}, 1920, 1080);
    check(p1080.has_value() && p1080->x == 960 && p1080->y == 270, "1080p direct mapping");

    // 2400x1080 (20:9) 带左右安全区 left=120, right=80 -> safe_w=2200, safe_h=1080
    const petit::Rect safe20_9{120, 0, 2200, 1080};
    const auto p0 = petit::map_normalized_content_point(0.0, 0.0, safe20_9, 2400, 1080);
    const auto p1 = petit::map_normalized_content_point(1.0, 1.0, safe20_9, 2400, 1080);
    check(p0.has_value() && p0->x == 120 && p0->y == 0, "20:9 safe_rect top-left");
    check(p1.has_value() && p1->x == 2319 && p1->y == 1079, "20:9 safe_rect bottom-right");

    check(!petit::map_normalized_content_point(-0.01, 0.5, safe20_9, 2400, 1080).has_value(),
          "negative u rejected");
    check(!petit::map_normalized_content_point(0.5, 1.01, safe20_9, 2400, 1080).has_value(),
          "v > 1 rejected");
}

void test_display_zero_guard_and_invalid_config_zero_touch() {
    TestHarness h;
    auto ctx = h.make_ctx();

    const std::string json_d0 = R"({
        "display_id": 0,
        "schemaVersion": 1,
        "steps": [{"id": "t1", "type": "tap", "u": 0.5, "v": 0.5}]
    })";
    auto cfg_d0 = petit::CustomSequenceConfig::from_json(json_d0);
    check(cfg_d0.ok(), "display_id=0 json parses");
    auto res_d0 = petit::run_custom_sequence(ctx, cfg_d0.value);
    check(!res_d0.ok && res_d0.final_outcome == petit::CustomStepOutcome::DisplayGuardRejected,
          "display_id=0 rejected by guard");
    check(h.touch_backend.events.empty(), "display_id=0 sends zero touch");

    auto cfg_vd = cfg_d0.value;
    cfg_vd.display_id = -1;
    cfg_vd.require_virtual_display = true;
    auto res_vd = petit::run_custom_sequence(ctx, cfg_vd);
    check(!res_vd.ok && res_vd.final_outcome == petit::CustomStepOutcome::DisplayGuardRejected,
          "require_virtual_display without display_id rejected");
    check(h.touch_backend.events.empty(), "require_virtual_display rejection sends zero touch");

    auto bad_empty = petit::CustomSequenceConfig::from_json(R"({"schemaVersion":1,"steps":[]})");
    check(!bad_empty.ok(), "empty steps rejected");
    auto bad_dup = petit::CustomSequenceConfig::from_json(
        R"({"schemaVersion":1,"steps":[{"id":"s1","type":"wait","durationMs":100},{"id":"s1","type":"wait","durationMs":100}]})");
    check(!bad_dup.ok(), "duplicate step id rejected");
    auto bad_dur = petit::CustomSequenceConfig::from_json(
        R"({"schemaVersion":1,"steps":[{"id":"s1","type":"move","direction":"forward","durationMs":9000}]})");
    check(!bad_dur.ok(), "move > 8000ms rejected");
}

void test_move_wait_tap_and_dry_run() {
    TestHarness h(1920, 1080);
    auto ctx = h.make_ctx();

    const std::string json = R"({
        "display_id": 2,
        "schemaVersion": 1,
        "steps": [
            {"id": "m1", "type": "move", "direction": "forward", "durationMs": 500},
            {"id": "w1", "type": "wait", "durationMs": 300},
            {"id": "t1", "type": "tap", "u": 0.5, "v": 0.5}
        ]
    })";
    auto cfg = petit::CustomSequenceConfig::from_json(json);
    check(cfg.ok(), "valid sequence parses");

    // dry_run 零触控
    auto dry_cfg = cfg.value;
    dry_cfg.dry_run = true;
    auto dry_res = petit::run_custom_sequence(ctx, dry_cfg);
    check(dry_res.ok && dry_res.final_outcome == petit::CustomStepOutcome::DryRunPreview,
          "dry_run succeeds with DryRunPreview");
    check(h.touch_backend.events.empty(), "dry_run sends zero touch");
    check(dry_res.traces.size() == 3 && dry_res.traces[2].mapped_point.x == 960,
          "dry_run traces mapped 1080p tap point");

    // 真实执行 MOVE -> WAIT -> TAP
    auto res = petit::run_custom_sequence(ctx, cfg.value);
    check(res.ok && res.final_outcome == petit::CustomStepOutcome::Succeeded, "move+wait+tap succeeds");
    check(res.moves_executed == 1 && res.taps_sent == 1 && res.steps_executed == 3,
          "move+wait+tap counts accurate");
    check(!h.touch_backend.events.empty(), "touch events emitted");
    check(h.touch.active_count() == 0, "all contacts released after sequence");
    check(h.clock.t >= 0.80, "clock advanced across move + wait");
}

void test_ocr_tap_exact_vs_contains_ambiguous_and_timeout() {
    TestHarness h(1280, 720);
    auto ctx = h.make_ctx(true);

    // 1) exact 模式："领取" 绝不能误点 "已领取"
    h.ocr.hits = {
        petit::OcrHit{"已领取", {500, 300, 120, 40}, 0.95},
    };
    const std::string exact_json = R"({
        "display_id": 2,
        "schemaVersion": 1,
        "steps": [
            {"id": "o1", "type": "ocr_tap", "text": "领取", "match": "exact", "timeoutMs": 300, "onMiss": "stop"}
        ]
    })";
    auto exact_cfg = petit::CustomSequenceConfig::from_json(exact_json);
    check(exact_cfg.ok(), "exact ocr_tap json parses");
    auto exact_res = petit::run_custom_sequence(ctx, exact_cfg.value);
    check(!exact_res.ok && exact_res.final_outcome == petit::CustomStepOutcome::TimedOut,
          "exact '领取' does NOT match '已领取' and times out");
    check(h.touch_backend.events.empty(), "exact mismatch sends zero touch");

    // 2) onMiss=skip 超时继续
    const std::string skip_json = R"({
        "display_id": 2,
        "schemaVersion": 1,
        "steps": [
            {"id": "o1", "type": "ocr_tap", "text": "领取", "match": "exact", "timeoutMs": 250, "onMiss": "skip"}
        ]
    })";
    auto skip_cfg = petit::CustomSequenceConfig::from_json(skip_json);
    auto skip_res = petit::run_custom_sequence(ctx, skip_cfg.value);
    check(skip_res.ok && skip_res.ocr_skipped == 1 &&
              skip_res.traces[0].outcome == petit::CustomStepOutcome::SkippedTimeout,
          "onMiss=skip continues cleanly");

    // 3) 多处命中 -> Ambiguous 零点击停止
    h.ocr.hits = {
        petit::OcrHit{"领取", {200, 200, 80, 40}, 0.92},
        petit::OcrHit{"领取", {600, 200, 80, 40}, 0.90},
    };
    auto amb_res = petit::run_custom_sequence(ctx, exact_cfg.value);
    check(!amb_res.ok && amb_res.final_outcome == petit::CustomStepOutcome::Ambiguous,
          "multiple OCR hits return Ambiguous");
    check(h.touch_backend.events.empty(), "Ambiguous OCR sends zero touch");

    // 4) 唯一高置信度命中 -> 精准点击中心点
    h.ocr.hits = {
        petit::OcrHit{"领取", {100, 100, 80, 40}, 0.50}, // 低于 minConfidence 0.65，被过滤
        petit::OcrHit{"领取", {500, 300, 100, 40}, 0.93},
    };
    auto ok_res = petit::run_custom_sequence(ctx, exact_cfg.value);
    check(ok_res.ok && ok_res.taps_sent == 1, "unique high-conf OCR hit clicks once");
    check(ok_res.traces[0].mapped_point.x == 550 && ok_res.traces[0].mapped_point.y == 320,
          "OCR tap clicks hit box center");

    // 5) 缺少 OCR provider -> OcrUnavailable
    auto ctx_no_ocr = h.make_ctx(false);
    auto no_ocr_res = petit::run_custom_sequence(ctx_no_ocr, exact_cfg.value);
    check(!no_ocr_res.ok && no_ocr_res.final_outcome == petit::CustomStepOutcome::OcrUnavailable,
          "missing OCR provider returns OcrUnavailable");
}

void test_steps_json_wrapper_and_stop_releases_joystick() {
    TestHarness h;
    auto ctx = h.make_ctx();

    const std::string wrapped = R"({"display_id": 2, "steps_json": "[[\"forward\",\"0.2\"],[\"wait\",\"0.1\"]]"})";
    auto cfg = petit::CustomSequenceConfig::from_json(wrapped);
    check(cfg.ok() && cfg.value.steps.size() == 2, "steps_json wrapping #744 array parses");

    // 预先置停：立即停止且零触控
    h.stop_flag = true;
    auto stopped_res = petit::run_custom_sequence(ctx, cfg.value);
    check(!stopped_res.ok && stopped_res.final_outcome == petit::CustomStepOutcome::Stopped,
          "user stop halts sequence");
    check(h.touch_backend.events.empty(), "immediate stop sends zero touch");
}

void test_sprint_uses_registered_slot_and_dry_run_null_clock_safe() {
    // 1) move + sprint=true 必须点击已注册的 sprint_button (960, 575)，绝不误点 (0,0)
    {
        TestHarness h(1280, 720);
        auto ctx = h.make_ctx(false);
        const std::string json = R"({
            "display_id": 2,
            "schemaVersion": 1,
            "steps": [
                {"id": "m_sprint", "type": "move", "direction": "forward", "durationMs": 200, "sprint": true}
            ]
        })";
        auto cfg = petit::CustomSequenceConfig::from_json(json);
        check(cfg.ok(), "sprint move json parses");
        auto res = petit::run_custom_sequence(ctx, cfg.value);
        check(res.ok && res.moves_executed == 1, "sprint move succeeds");

        const petit::Point expected_sprint = h.mapper.point("sprint_button");
        bool tapped_sprint_slot = false;
        bool tapped_origin = false;
        for (const auto& ev : h.touch_backend.events) {
            if (ev.contact == 2 && ev.kind == "down") {
                if (ev.x == expected_sprint.x && ev.y == expected_sprint.y) tapped_sprint_slot = true;
                if (ev.x == 0 && ev.y == 0) tapped_origin = true;
            }
        }
        check(tapped_sprint_slot, "sprint move taps registered sprint_button slot");
        check(!tapped_origin, "sprint move never taps (0,0)");
    }

    // 2) dry_run + ctx.clock == nullptr：ocr_tap 唯一命中与多处命中均零崩溃、零触控
    {
        TestHarness h(1280, 720);
        auto ctx = h.make_ctx(true);
        ctx.clock = nullptr;
        ctx.touch = nullptr;

        const std::string json = R"({
            "display_id": 2,
            "schemaVersion": 1,
            "steps": [
                {"id": "o_dry", "type": "ocr_tap", "text": "领取", "match": "exact", "timeoutMs": 300}
            ]
        })";
        auto cfg = petit::CustomSequenceConfig::from_json(json);
        check(cfg.ok(), "dry_run ocr_tap json parses");
        cfg.value.dry_run = true;

        h.ocr.hits = {petit::OcrHit{"领取", {500, 300, 100, 40}, 0.95}};
        auto uniq_res = petit::run_custom_sequence(ctx, cfg.value);
        check(uniq_res.ok && uniq_res.final_outcome == petit::CustomStepOutcome::DryRunPreview,
              "dry_run null-clock unique OCR match returns DryRunPreview");
        check(uniq_res.traces.size() == 1 && uniq_res.traces[0].actual_ms == 0,
              "dry_run null-clock unique OCR match has 0 actual_ms");

        h.ocr.hits = {
            petit::OcrHit{"领取", {200, 200, 80, 40}, 0.92},
            petit::OcrHit{"领取", {600, 200, 80, 40}, 0.90},
        };
        auto amb_res = petit::run_custom_sequence(ctx, cfg.value);
        check(!amb_res.ok && amb_res.final_outcome == petit::CustomStepOutcome::Ambiguous,
              "dry_run null-clock ambiguous OCR returns Ambiguous without crash");
        check(h.touch_backend.events.empty(), "dry_run null-clock sends zero touch");
    }
}

} // namespace

int main() {
    test_normalized_mapping_no_double_scaling();
    test_display_zero_guard_and_invalid_config_zero_touch();
    test_move_wait_tap_and_dry_run();
    test_ocr_tap_exact_vs_contains_ambiguous_and_timeout();
    test_steps_json_wrapper_and_stop_releases_joystick();
    test_sprint_uses_registered_slot_and_dry_run_null_clock_safe();

    if (g_failures > 0) {
        std::cerr << "test_custom_sequence FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "test_custom_sequence PASSED\n";
    return 0;
}
