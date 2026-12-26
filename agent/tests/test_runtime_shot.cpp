#include "test_framework.hpp"

#include <iostream>
#include <string>
#include <vector>

#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/telemetry.hpp"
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
    EXPECT_EQ(std::string(runtime_shot_kind_name(RuntimeShotKind::Backpack)), std::string("backpack"));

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
    EXPECT_TRUE(parse_runtime_shot_kind("backpack") == RuntimeShotKind::Backpack);
    EXPECT_TRUE(parse_runtime_shot_kind("backpack_item") == RuntimeShotKind::Backpack);
    EXPECT_TRUE(parse_runtime_shot_kind("flower_dock") == RuntimeShotKind::Backpack);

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
    EXPECT_TRUE(petit::emit_runtime_shot(ctx, RuntimeShotKind::Backpack, "backpack_uncertain",
                                         "model:backpack_item|var:mobile_exp|reason:hard"));
    EXPECT_EQ(lines.size(), std::size_t{6});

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
    EXPECT_EQ(parse_shot_payload(lines[5]).find("event")->as_string(), std::string("backpack"));
    EXPECT_EQ(parse_shot_payload(lines[5]).find("tag")->as_string(),
              std::string("model:backpack_item|var:mobile_exp|reason:hard"));
}

PETIT_TEST(runtime_shot_throttle_evicts_oldest_entry_when_exceeding_max_entries) {
    using petit::RuntimeShotKind;
    using petit::RuntimeShotThrottle;

    // 默认上限为 kDefaultMaxEntries (256)；max_entries == 0 回退为 kDefaultMaxEntries 防无界增长。
    RuntimeShotThrottle default_throttle;
    EXPECT_EQ(default_throttle.max_entries(), RuntimeShotThrottle::kDefaultMaxEntries);
    EXPECT_EQ(default_throttle.max_entries(), std::size_t{256});

    RuntimeShotThrottle zero_cap_throttle(5.0, 0u);
    EXPECT_EQ(zero_cap_throttle.max_entries(), RuntimeShotThrottle::kDefaultMaxEntries);
    for (int i = 0; i < 300; ++i) {
        EXPECT_TRUE(zero_cap_throttle.allow(RuntimeShotKind::Stuck, "tag_" + std::to_string(i),
                                            static_cast<double>(i)));
    }
    EXPECT_EQ(zero_cap_throttle.size(), RuntimeShotThrottle::kDefaultMaxEntries);

    // 超出 max_entries 时精准淘汰最旧时间戳键，保留较新键的节流状态。
    RuntimeShotThrottle bounded(5.0, 2u);
    EXPECT_EQ(bounded.max_entries(), std::size_t{2});
    EXPECT_TRUE(bounded.allow(RuntimeShotKind::Stuck, "tag_a", 10.0));
    EXPECT_TRUE(bounded.allow(RuntimeShotKind::Stuck, "tag_b", 11.0));
    EXPECT_EQ(bounded.size(), std::size_t{2});

    // 窗口内被拒绝不刷新时间戳，随后插入 tag_c 应淘汰最旧的 tag_a(10.0) 而保留 tag_b(11.0)。
    EXPECT_FALSE(bounded.allow(RuntimeShotKind::Stuck, "tag_a", 12.0));
    EXPECT_TRUE(bounded.allow(RuntimeShotKind::Stuck, "tag_c", 12.5));
    EXPECT_EQ(bounded.size(), std::size_t{2});

    EXPECT_FALSE(bounded.allow(RuntimeShotKind::Stuck, "tag_b", 13.0));
    EXPECT_TRUE(bounded.allow(RuntimeShotKind::Stuck, "tag_a", 13.0)); // tag_a 已被淘汰，立即放行
    EXPECT_EQ(bounded.size(), std::size_t{2});

    // 更新已有键时间戳后，下次超限应淘汰另一条相对更旧的键（不误删刚刷新的键）。
    RuntimeShotThrottle refresh_order(5.0, 2u);
    EXPECT_TRUE(refresh_order.allow(RuntimeShotKind::Fishing, "k1", 10.0));
    EXPECT_TRUE(refresh_order.allow(RuntimeShotKind::Fishing, "k2", 11.0));
    EXPECT_TRUE(refresh_order.allow(RuntimeShotKind::Fishing, "k1", 16.0)); // k1 刷新至 16.0，k2 仍为 11.0
    EXPECT_EQ(refresh_order.size(), std::size_t{2});
    EXPECT_TRUE(refresh_order.allow(RuntimeShotKind::Fishing, "k3", 17.0)); // 淘汰 k2(11.0)
    EXPECT_FALSE(refresh_order.allow(RuntimeShotKind::Fishing, "k1", 18.0));
    EXPECT_TRUE(refresh_order.allow(RuntimeShotKind::Fishing, "k2", 18.0));

    // window_s == 0.0 同样严格遵守 max_entries 上限。
    RuntimeShotThrottle no_window(0.0, 3u);
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(no_window.allow(RuntimeShotKind::Cast, "nw_" + std::to_string(i), static_cast<double>(i)));
    }
    EXPECT_EQ(no_window.size(), std::size_t{3});

    // 字符串事件名重载：规范别名与枚举共享桶，未知事件名独立节流。
    RuntimeShotThrottle by_event(5.0, 2u);
    EXPECT_TRUE(by_event.allow("bite", "t1", 10.0));
    EXPECT_FALSE(by_event.allow(RuntimeShotKind::Fishing, "t1", 12.0));
    EXPECT_TRUE(by_event.allow("custom_evt", "t1", 12.0));
    EXPECT_FALSE(by_event.allow("custom_evt", "t1", 14.0));
    EXPECT_EQ(by_event.size(), std::size_t{2});
}

PETIT_TEST(runtime_shot_attaches_active_trace_context_and_redacts_identity_meta) {
    petit::JsonValue meta = petit::JsonValue::object();
    meta.set("uid", std::string("123456789"));
    meta.set("playerUid", std::string("987654321"));
    meta.set("account_id", std::string("acc_plain"));
    meta.set("userId", std::string("usr_plain"));
    meta.set("uid_hash", std::string("deadbeef"));
    meta.set("bpp_uid", std::string("island_01"));
    meta.set("guide_modal", true);

    // 无活跃 trace 时不新增 trace_id / span_id，且 7 精确身份键被脱敏、safe 键放行。
    const std::string line_no_trace = petit::format_runtime_shot_line(
        petit::RuntimeShotKind::Stuck, "stall", "stall_tag", &meta);
    EXPECT_TRUE(line_no_trace.find("123456789") == std::string::npos);
    EXPECT_TRUE(line_no_trace.find("987654321") == std::string::npos);
    EXPECT_TRUE(line_no_trace.find("acc_plain") == std::string::npos);
    EXPECT_TRUE(line_no_trace.find("usr_plain") == std::string::npos);
    const auto p_no_trace = parse_shot_payload(line_no_trace);
    EXPECT_TRUE(p_no_trace.find("trace_id") == nullptr);
    EXPECT_TRUE(p_no_trace.find("span_id") == nullptr);
    const auto* safe_meta = p_no_trace.find("meta");
    EXPECT_TRUE(safe_meta != nullptr && safe_meta->is_object());
    EXPECT_EQ(safe_meta->find("uid")->as_string(), std::string(petit::common::kRedactedSecret));
    EXPECT_EQ(safe_meta->find("uid_hash")->as_string(), std::string("deadbeef"));
    EXPECT_EQ(safe_meta->find("bpp_uid")->as_string(), std::string("island_01"));
    EXPECT_TRUE(safe_meta->find("guide_modal")->as_bool(false));

    // 活跃 trace 存在合法 hex trace_id / span_id 时自动挂载并归一小写。
    {
        const petit::common::ScopedLogContext trace_ctx(
            "exec-rs", "PetitPatrol", "inst-rs", 1, -1, {},
            "0123456789ABCDEF0123456789abcdef", "FEDCBA9876543210");
        const std::string line_with_trace = petit::format_runtime_shot_line(
            petit::RuntimeShotKind::WhiteLine, "route_lost", "wl_tag");
        const auto p_trace = parse_shot_payload(line_with_trace);
        EXPECT_TRUE(p_trace.find("trace_id") != nullptr);
        EXPECT_TRUE(p_trace.find("span_id") != nullptr);
        EXPECT_EQ(p_trace.find("trace_id")->as_string(), std::string("0123456789abcdef0123456789abcdef"));
        EXPECT_EQ(p_trace.find("span_id")->as_string(), std::string("fedcba9876543210"));
    }

    // 非法非 hex trace/span 不挂载；退出作用域后恢复不挂载。
    {
        const petit::common::ScopedLogContext bad_trace(
            "exec-rs", "PetitPatrol", "inst-rs", 1, -1, {},
            "not-valid-hex!", "bad_span");
        const auto p_bad = parse_shot_payload(petit::format_runtime_shot_line(
            petit::RuntimeShotKind::Cast, "released", "cast_tag"));
        EXPECT_TRUE(p_bad.find("trace_id") == nullptr);
        EXPECT_TRUE(p_bad.find("span_id") == nullptr);
    }
    const auto p_after = parse_shot_payload(petit::format_runtime_shot_line(
        petit::RuntimeShotKind::Cast, "released", "cast_tag"));
    EXPECT_TRUE(p_after.find("trace_id") == nullptr);
    EXPECT_TRUE(p_after.find("span_id") == nullptr);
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
