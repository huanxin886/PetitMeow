#include "test_framework.hpp"

#include <iostream>
#include <string>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/runtime_shot.hpp"

namespace {

class FakeClock final : public petit::IClock {
public:
    double current_s = 0.0;
    double now_s() const override { return current_s; }
    void sleep_s(double seconds) override { current_s += seconds; }
};

petit::JsonValue parse_shot_payload(const std::string& line) {
    const std::string prefix = "@@PETIT:SHOT@@ ";
    EXPECT_TRUE(line.rfind(prefix, 0) == 0);
    EXPECT_TRUE(line.find('\n') == std::string::npos);
    EXPECT_TRUE(line.find('\r') == std::string::npos);
    auto parsed = petit::parse_json(line.substr(prefix.size()));
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.is_object());
    return parsed.value;
}

PETIT_TEST(runtime_shot_parses_all_six_categories_and_aliases) {
    using petit::RuntimeShotKind;
    using petit::parse_runtime_shot_kind;
    using petit::runtime_shot_kind_name;

    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Stuck)), std::string("stuck"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Fishing)), std::string("fishing"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Fish)), std::string("fish"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Cast)), std::string("cast"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Turnaround)), std::string("turnaround"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::PierBypass)), std::string("pier_bypass"));

    EXPECT_TRUE(parse_runtime_shot_kind("stuck") == RuntimeShotKind::Stuck);
    EXPECT_TRUE(parse_runtime_shot_kind("boulder") == RuntimeShotKind::Stuck);
    EXPECT_TRUE(parse_runtime_shot_kind("route_stall") == RuntimeShotKind::Stuck);
    EXPECT_TRUE(parse_runtime_shot_kind("fishing") == RuntimeShotKind::Fishing);
    EXPECT_TRUE(parse_runtime_shot_kind("bite") == RuntimeShotKind::Fishing);
    EXPECT_TRUE(parse_runtime_shot_kind("fish") == RuntimeShotKind::Fish);
    EXPECT_TRUE(parse_runtime_shot_kind("fish_shadow") == RuntimeShotKind::Fish);
    EXPECT_TRUE(parse_runtime_shot_kind("cast") == RuntimeShotKind::Cast);
    EXPECT_TRUE(parse_runtime_shot_kind("turnaround") == RuntimeShotKind::Turnaround);
    EXPECT_TRUE(parse_runtime_shot_kind("turn_around") == RuntimeShotKind::Turnaround);
    EXPECT_TRUE(parse_runtime_shot_kind("pier_bypass") == RuntimeShotKind::PierBypass);
    EXPECT_TRUE(parse_runtime_shot_kind("bridge") == RuntimeShotKind::PierBypass);
    EXPECT_TRUE(parse_runtime_shot_kind("pier") == RuntimeShotKind::PierBypass);
    EXPECT_FALSE(parse_runtime_shot_kind("unknown_event").has_value());
    EXPECT_FALSE(parse_runtime_shot_kind("").has_value());
}

PETIT_TEST(runtime_shot_emits_all_six_events_with_sanitized_json) {
    FakeClock clock;
    clock.current_s = 10.0;
    std::vector<std::string> lines;
    petit::TaskContext ctx;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { lines.emplace_back(line); };

    petit::JsonValue meta = petit::JsonValue::object();
    meta.set("score", 0.91);

    EXPECT_TRUE(petit::emit_stuck_shot(ctx, "reel_no_progress", "reel_no_progress", &meta));
    EXPECT_TRUE(petit::emit_fishing_shot(ctx, "ring", "bite", &meta));
    EXPECT_TRUE(petit::emit_fish_shot(ctx, "shadow_seen", "shadow_seen", &meta));
    EXPECT_TRUE(petit::emit_cast_shot(ctx, "released", "cast_released"));
    EXPECT_TRUE(petit::emit_turnaround_shot(ctx, "inland_180", "left", true));
    EXPECT_TRUE(petit::emit_pier_bypass_shot(ctx, "bypass_enter", "right", 42));

    EXPECT_EQ(lines.size(), std::size_t{6});

    const auto p0 = parse_shot_payload(lines[0]);
    EXPECT_EQ(p0.find("event")->as_string(), std::string("stuck"));
    EXPECT_EQ(p0.find("stage")->as_string(), std::string("reel_no_progress"));
    EXPECT_EQ(p0.find("tag")->as_string(), std::string("reel_no_progress"));

    const auto p1 = parse_shot_payload(lines[1]);
    EXPECT_EQ(p1.find("event")->as_string(), std::string("fishing"));
    EXPECT_EQ(p1.find("stage")->as_string(), std::string("ring"));

    const auto p2 = parse_shot_payload(lines[2]);
    EXPECT_EQ(p2.find("event")->as_string(), std::string("fish"));
    EXPECT_EQ(p2.find("stage")->as_string(), std::string("shadow_seen"));

    const auto p3 = parse_shot_payload(lines[3]);
    EXPECT_EQ(p3.find("event")->as_string(), std::string("cast"));
    EXPECT_EQ(p3.find("tag")->as_string(), std::string("cast_released"));

    const auto p4 = parse_shot_payload(lines[4]);
    EXPECT_EQ(p4.find("event")->as_string(), std::string("turnaround"));
    EXPECT_EQ(p4.find("stage")->as_string(), std::string("inland_180"));
    EXPECT_EQ(p4.find("meta")->find("side")->as_string(), std::string("left"));
    EXPECT_TRUE(p4.find("meta")->find("force_inland_180")->as_bool(false));

    const auto p5 = parse_shot_payload(lines[5]);
    EXPECT_EQ(p5.find("event")->as_string(), std::string("pier_bypass"));
    EXPECT_EQ(p5.find("stage")->as_string(), std::string("bypass_enter"));
    EXPECT_EQ(p5.find("meta")->find("side")->as_string(), std::string("right"));
    EXPECT_EQ(p5.find("meta")->find("near_feet_px")->as_int(), 42);
}

PETIT_TEST(runtime_shot_throttle_limits_spam_independently_by_kind_and_tag) {
    FakeClock clock;
    clock.current_s = 100.0;
    std::vector<std::string> lines;
    petit::TaskContext ctx;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { lines.emplace_back(line); };

    petit::RuntimeShotThrottle throttle(5.0);

    // 同 kind + 同 tag 窗口内限频
    EXPECT_TRUE(petit::emit_pier_bypass_shot(ctx, "bypass_enter", "left", 18, &throttle));
    clock.current_s = 102.0;
    EXPECT_FALSE(petit::emit_pier_bypass_shot(ctx, "bypass_enter", "left", 20, &throttle));

    // 不同 kind 不互相阻塞
    EXPECT_TRUE(petit::emit_turnaround_shot(ctx, "coast_turnaround", "left", false, &throttle));
    // 同 kind 不同 tag 独立节流
    EXPECT_TRUE(petit::emit_turnaround_shot(ctx, "inland_180", "left", true, &throttle));

    // 超出窗口后重新放行
    clock.current_s = 105.1;
    EXPECT_TRUE(petit::emit_pier_bypass_shot(ctx, "bypass_enter", "left", 12, &throttle));

    // reset 后立刻放行
    throttle.reset();
    EXPECT_TRUE(petit::emit_pier_bypass_shot(ctx, "bypass_enter", "left", 8, &throttle));

    EXPECT_EQ(lines.size(), std::size_t{5});
}

PETIT_TEST(runtime_shot_handles_missing_logger_and_strips_control_chars) {
    petit::TaskContext empty_ctx;
    EXPECT_FALSE(petit::emit_turnaround_shot(empty_ctx, "coast_turnaround", "left", false));

    const std::string line = petit::format_runtime_shot_line(
        petit::RuntimeShotKind::PierBypass,
        "bypass\nenter\r\t../bad",
        "tag\nwith/slash");
    const auto parsed = parse_shot_payload(line);
    EXPECT_EQ(parsed.find("event")->as_string(), std::string("pier_bypass"));
    EXPECT_TRUE(parsed.find("stage")->as_string().find('\n') == std::string::npos);
    EXPECT_TRUE(parsed.find("tag")->as_string().find('/') == std::string::npos);
}

PETIT_TEST(runtime_shot_supports_five_new_categories_and_structured_tags) {
    using petit::RuntimeShotKind;
    using petit::format_structured_shot_tag;
    using petit::parse_runtime_shot_kind;
    using petit::runtime_shot_kind_name;

    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::WhiteLine)), std::string("white_line"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::InlandSeg)), std::string("inland_seg"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::CoastalSeg)), std::string("coastal_seg"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Beachcombing)), std::string("beachcombing"));
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Woodcut)), std::string("woodcut"));

    EXPECT_TRUE(parse_runtime_shot_kind("white_line") == RuntimeShotKind::WhiteLine);
    EXPECT_TRUE(parse_runtime_shot_kind("whiteline") == RuntimeShotKind::WhiteLine);
    EXPECT_TRUE(parse_runtime_shot_kind("inland_seg") == RuntimeShotKind::InlandSeg);
    EXPECT_TRUE(parse_runtime_shot_kind("inland_seg_v7") == RuntimeShotKind::InlandSeg);
    EXPECT_TRUE(parse_runtime_shot_kind("coastal_seg") == RuntimeShotKind::CoastalSeg);
    EXPECT_TRUE(parse_runtime_shot_kind("beach_seg") == RuntimeShotKind::CoastalSeg);
    EXPECT_TRUE(parse_runtime_shot_kind("beachcombing") == RuntimeShotKind::Beachcombing);
    EXPECT_TRUE(parse_runtime_shot_kind("beachcombing_det") == RuntimeShotKind::Beachcombing);
    EXPECT_TRUE(parse_runtime_shot_kind("beachcombing_det_crop") == RuntimeShotKind::Beachcombing);
    EXPECT_TRUE(parse_runtime_shot_kind("woodcut") == RuntimeShotKind::Woodcut);
    EXPECT_TRUE(parse_runtime_shot_kind("chop_tile_seg") == RuntimeShotKind::Woodcut);
    EXPECT_TRUE(parse_runtime_shot_kind("chop_viewgen_seg") == RuntimeShotKind::Woodcut);

    const std::string tag_wl = format_structured_shot_tag("inland_seg_v7", "route_lost");
    EXPECT_EQ(tag_wl, std::string("model:inland_seg_v7|reason:route_lost"));
    const std::string tag_crop = format_structured_shot_tag("beachcombing_det_crop", "uniform");
    EXPECT_EQ(tag_crop, std::string("model:beachcombing_det_crop|reason:uniform"));
    EXPECT_TRUE(tag_crop.size() <= 64u);

    FakeClock clock;
    clock.current_s = 50.0;
    std::vector<std::string> lines;
    petit::TaskContext ctx;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { lines.emplace_back(line); };

    petit::JsonValue meta = petit::JsonValue::object();
    meta.set("line_px", 0);
    meta.set("token", std::string("secret_tok_999"));
    EXPECT_TRUE(petit::emit_white_line_shot(ctx, "route_lost", tag_wl, &meta));
    EXPECT_TRUE(petit::emit_runtime_shot(ctx, RuntimeShotKind::InlandSeg, "seg_fg_drop",
                                         format_structured_shot_tag("inland_seg_v7", "hard")));
    EXPECT_TRUE(petit::emit_runtime_shot(ctx, RuntimeShotKind::CoastalSeg, "seg_uncertainty",
                                         format_structured_shot_tag("coastal_seg", "hard")));
    EXPECT_TRUE(petit::emit_runtime_shot(ctx, RuntimeShotKind::Beachcombing, "det_borderline", tag_crop));
    EXPECT_TRUE(petit::emit_runtime_shot(ctx, RuntimeShotKind::Woodcut, "uniform_sample",
                                         format_structured_shot_tag("chop_viewgen_seg", "uniform")));
    EXPECT_EQ(lines.size(), std::size_t{5});

    const auto p0 = parse_shot_payload(lines[0]);
    EXPECT_EQ(p0.find("event")->as_string(), std::string("white_line"));
    EXPECT_EQ(p0.find("stage")->as_string(), std::string("route_lost"));
    EXPECT_EQ(p0.find("tag")->as_string(), std::string("model:inland_seg_v7|reason:route_lost"));
    EXPECT_TRUE(lines[0].find("secret_tok_999") == std::string::npos);

    EXPECT_EQ(parse_shot_payload(lines[1]).find("event")->as_string(), std::string("inland_seg"));
    EXPECT_EQ(parse_shot_payload(lines[2]).find("event")->as_string(), std::string("coastal_seg"));
    EXPECT_EQ(parse_shot_payload(lines[3]).find("event")->as_string(), std::string("beachcombing"));
    EXPECT_EQ(parse_shot_payload(lines[3]).find("tag")->as_string(),
              std::string("model:beachcombing_det_crop|reason:uniform"));
    EXPECT_EQ(parse_shot_payload(lines[4]).find("event")->as_string(), std::string("woodcut"));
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
    std::cout << "[test_runtime_shot] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
