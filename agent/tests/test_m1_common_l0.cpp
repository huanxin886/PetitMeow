#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

// 物理验证 L0 独立静态库 petit_common 零向上依赖 petit_core（本测试仅链接 petit_common）。
#include "petit/common/input/input_guards.hpp"
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/common/math/geometry.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/common/vision/morphology.hpp"
#include "petit/common/vision/resize_area.hpp"
#include "petit/image.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct MockClock {
    double now = 0.0;
    bool stalled = false;
    int sleep_calls = 0;
    double now_s() const { return now; }
    void sleep_s(double s) {
        ++sleep_calls;
        if (!stalled && s > 0.0) {
            now += s;
        }
    }
};

struct MockTouch {
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    int releases = 0;
    int last_x = 0;
    int last_y = 0;

    bool down(int, int x, int y) {
        ++downs;
        last_x = x;
        last_y = y;
        return true;
    }
    bool move(int, int x, int y) {
        ++moves;
        last_x = x;
        last_y = y;
        return true;
    }
    bool up(int) {
        ++ups;
        return true;
    }
    bool click(int x, int y, int = 0) {
        ++clicks;
        last_x = x;
        last_y = y;
        return true;
    }
    void release_all() noexcept { ++releases; }
};

void test_text_math_json() {
    using namespace petit::common;
    expect_true(trim_ascii(" \t hello \r\n ") == "hello", "trim_ascii");
    expect_true(to_lower_ascii("Petit_A1Z") == "petit_a1z", "to_lower_ascii");
    expect_true(starts_with("abcdef", "abc") && ends_with("abcdef", "def"), "starts/ends_with");
    expect_true(contains_any("hello world", {"foo", "wor"}), "contains_any");
    expect_true(utf8_codepoint_count("你好A鱼") == 4u, "utf8_codepoint_count");

    expect_true(parse_int("  +42 ") == 42, "parse_int +42");
    expect_true(parse_int("-17") == -17, "parse_int -17");
    expect_true(!parse_int("12abc").has_value(), "parse_int rejects trailing garbage");
    expect_true(parse_double("3.25").has_value() && std::abs(*parse_double("3.25") - 3.25) < 1e-9, "parse_double");
    expect_true(!parse_double("nan").has_value(), "parse_double rejects nan");
    expect_true(parse_bool("TRUE") == true && parse_bool("off") == false, "parse_bool");

    expect_true(std::abs(normalize_deg_180(190.0) - (-170.0)) < 1e-9, "normalize_deg_180");
    expect_true(std::abs(angle_diff_deg(10.0, 350.0) - 20.0) < 1e-9, "angle_diff_deg wrap");

    struct R { int x, y, w, h; };
    struct B { double x1, y1, x2, y2; };
    expect_true(std::abs(rect_iou(R{0, 0, 10, 10}, R{5, 0, 10, 10}) - (50.0 / 150.0)) < 1e-9, "rect_iou");
    expect_true(std::abs(box_iou(B{0, 0, 10, 10}, B{0, 0, 10, 10}) - 1.0) < 1e-9, "box_iou");

    const auto parsed = petit::parse_json(R"({"n":"15","d":"1.5","b":"true","s":"ok"})");
    expect_true(parsed.ok(), "parse_json");
    expect_true(json_int(parsed.value, "n", 0) == 15, "json_int from string");
    expect_true(std::abs(json_double(parsed.value, "d", 0.0) - 1.5) < 1e-9, "json_double from string");
    expect_true(json_bool(parsed.value, "b", false), "json_bool from string");
    expect_true(json_string(parsed.value, "s") == "ok", "json_string");
}

void test_vision_l0() {
    using namespace petit::common;
    expect_true(std::abs(luma_rec601(0, 0, 255) - 76.245) < 0.01, "luma_rec601 red");
    expect_true(luma_rec601_u8(255, 255, 255) == 255u, "luma_rec601_u8 white");

    petit::Image white_splash(160, 90, petit::PixelFormat::BGR24, 245);
    const SplashFrameStats ws = sample_splash_frame_stats(white_splash.view(), 90);
    expect_true(ws.sampled_pixels > 0 && ws.white_ratio >= 0.99 && ws.black_ratio <= 0.01 &&
                    ws.center_std < 0.01 && ws.is_black_or_white(),
                "sample_splash_frame_stats white splash");
    petit::Image dark_splash(160, 90, petit::PixelFormat::BGR24, 10);
    const SplashFrameStats ds = sample_splash_frame_stats(dark_splash.view(), 60);
    expect_true(ds.sampled_pixels > 0 && ds.black_ratio >= 0.99 && ds.is_black_or_white(),
                "sample_splash_frame_stats dark splash");

    GrayBuffer img(9, 9, 0);
    img.row(4)[4] = 255;
    const GrayBuffer dil = dilate_rect(img.view(), 1, 1);
    int nz = 0;
    for (std::uint8_t v : dil.data) {
        if (v != 0) ++nz;
    }
    expect_true(nz == 9, "dilate_rect 3x3 single pixel -> 9 pixels");
    const GrayBuffer er = erode_rect(dil.view(), 1, 1);
    expect_true(er.row(4)[4] == 255 && er.row(3)[4] == 0, "erode_rect recovers center");

    GrayBuffer cc_img(6, 6, 0);
    cc_img.row(1)[1] = 255;
    cc_img.row(2)[2] = 255;
    const auto c4 = find_connected_components(cc_img.view(), Connectivity::Four);
    const auto c8 = find_connected_components(cc_img.view(), Connectivity::Eight);
    expect_true(c4.size() == 2u && c8.size() == 1u, "connected_components 4 vs 8");

    std::vector<std::uint8_t> src(8 * 8 * 3, 123u);
    std::vector<std::uint8_t> dst(2 * 2 * 3, 0u);
    expect_true(resize_area_u8(src.data(), 8, 8, 8 * 3, 3, dst.data(), 2, 2, 2 * 3), "resize_area_u8");
    for (std::uint8_t v : dst) {
        expect_true(v == 123u, "resize_area_u8 constant preservation");
    }
}

void test_runtime_and_input_l0() {
    using namespace petit::common;
    MockClock clk;
    clk.now = 1000.0;
    expect_true(sleep_interruptible(&clk, 0.35, []() { return false; }, 0.05), "sleep_interruptible normal");
    expect_true(clk.sleep_calls <= 10, "sleep_interruptible bounded steps");

    MockClock stalled_clk;
    stalled_clk.stalled = true;
    expect_true(sleep_interruptible(&stalled_clk, 1.0, []() { return false; }, 0.05), "sleep_interruptible stalled guard");
    expect_true(stalled_clk.sleep_calls == 3, "stalled clock exits after 3 steps");

    ThrottleTimer throttle(2.0);
    expect_true(throttle.try_acquire(10.0), "throttle first acquire");
    expect_true(!throttle.try_acquire(11.5), "throttle blocks inside interval");
    expect_true(throttle.try_acquire(12.0), "throttle allows at interval");

    MockTouch touch;
    MockClock swipe_clk;
    expect_true(kAndroidKeyBack == 4, "kAndroidKeyBack == 4");
    const auto swipe_pts = interpolate_swipe_points(10, 20, 110, 20, 10);
    expect_true(swipe_pts.size() == 10u && swipe_pts.back().x == 110 && swipe_pts.back().y == 20,
                "interpolate_swipe_points");

    struct Pt { int x; int y; };
    expect_true(click_hit_or(&touch, std::optional<Pt>{Pt{77, 88}}, Pt{1, 2}), "click_hit_or hit");
    expect_true(touch.last_x == 77 && touch.last_y == 88, "click_hit_or target");

    expect_true(hold_click_action(&touch, &swipe_clk, 50, 60, 0.2, []() { return false; }), "hold_click_action");
    expect_true(touch.downs == 1 && touch.ups == 1, "hold_click_action down+up");

    std::vector<std::string> emitted;
    ProtocolEmitter emitter([&](std::string_view line) { emitted.emplace_back(line); });
    emitter.emit_metric(R"({"k":1})");
    emitter.emit_shot(R"({"event":"e"})");
    emitter.emit_gallery("g");
    emitter.emit_config_ack(R"({"ok":true})");
    emitter.emit_task_result(R"({"ok":true})");
    emitter.emit_risk("payment", "blocked\nline2");
    expect_true(emitted.size() == 6u, "ProtocolEmitter emitted 6 lines");
    for (const auto& line : emitted) {
        expect_true(is_protocol_line(line), "is_protocol_line recognizes all 6 prefixes");
        expect_true(!is_level_log_line(line), "machine protocol lines are not level log lines");
        expect_true(line.find('\n') == std::string::npos, "ProtocolEmitter strips newlines");
    }

    // 验证 L0 ScopedLogContext 零堆分配嵌套压栈与纯 petit_common 链接零向上依赖。
    expect_true(current_log_context_depth() == 0u && current_log_context().round_index == -1,
                "default LogContext is empty");
    {
        const ScopedLogContext ctx("exec-l0", "TaskL0", "inst-l0", 2);
        expect_true(ctx.active() && current_log_context_depth() == 1u, "ScopedLogContext push");
        const ScopedLogStage st("stage_a");
        const ScopedLogRound rd(4);
        const auto& snap = current_log_context();
        expect_true(snap.execution_id == "exec-l0" && snap.task_name == "TaskL0" &&
                        snap.op_stage == "stage_a" && snap.round_index == 4,
                    "ScopedLogStage/Round inherit outer fields");
    }
    expect_true(current_log_context_depth() == 0u, "ScopedLogContext restored on exit");
}

} // namespace

int main() {
    test_text_math_json();
    test_vision_l0();
    test_runtime_and_input_l0();
    if (g_failures > 0) {
        std::cerr << "[SUMMARY] test_m1_common_l0 FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_m1_common_l0 PASSED\n";
    return 0;
}
