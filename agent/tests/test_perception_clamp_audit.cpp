#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "petit/clamp_settlement_tracker.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/inland_audit_log.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/types.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

// 构造高对比度棋盘格模板（Gray8 与 BGR24 像素完全一致，CCoeffNormed 匹配分数严格收敛至 1.0）。
petit::Image make_checker_bgr(int w, int h, int cell, std::uint8_t lo, std::uint8_t hi) {
    petit::Image img(w, h, 3, lo);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool bright = (((x / cell) + (y / cell)) % 2) == 0;
            const std::uint8_t v = bright ? hi : lo;
            img.set_bgr(x, y, v, v, v);
        }
    }
    return img;
}

// 构造带深色上下边带的低体力吐司模板，同时满足 match_low_stamina_toast 的边带暗度与对比度门限。
petit::Image make_toast_template_bgr(int w, int h) {
    petit::Image img(w, h, 3, 30u);
    const int margin = 4;
    for (int y = margin; y < h - margin; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            const bool bright = (((x / 3) + (y / 2)) % 2) == 0;
            const std::uint8_t v = bright ? 235u : 35u;
            img.set_bgr(x, y, v, v, v);
        }
    }
    return img;
}

void stamp_bgr(petit::Image& canvas, const petit::Image& patch, int dst_x, int dst_y) {
    for (int y = 0; y < patch.height(); ++y) {
        const int cy = dst_y + y;
        if (cy < 0 || cy >= canvas.height()) continue;
        for (int x = 0; x < patch.width(); ++x) {
            const int cx = dst_x + x;
            if (cx < 0 || cx >= canvas.width()) continue;
            const std::uint8_t* src = patch.ptr(x, y);
            canvas.set_bgr(cx, cy, src[0], src[1], src[2]);
        }
    }
}

void test_frame_perception_food_bag_slot_cache() {
    using namespace petit;
    using namespace petit::perception;

    const CoordMapper mapper(1280, 720);
    const Image tab_tpl = make_checker_bgr(24, 24, 4, 25u, 230u);
    const Image slot_tpl = make_checker_bgr(24, 24, 6, 30u, 225u);

    FoodVision fv;
    fv.set_food_bag_tab_template(tab_tpl);
    fv.set_food_bag_slot_template(slot_tpl);

    // 帧 1：含便携餐食包页签与左下餐食槽（detect_food_bag_open == true）。
    Image bag_frame(1280, 720, 3, 120u);
    const Rect tab_roi = mapper.map_roi({Anchor::TopRight, -130.0, 140.0, 120.0, 130.0});
    const Rect slot_roi = mapper.map_roi({Anchor::BottomLeft, 90.0, -200.0, 320.0, 150.0});
    stamp_bgr(bag_frame, tab_tpl, tab_roi.x + 16, tab_roi.y + 16);
    stamp_bgr(bag_frame, slot_tpl, slot_roi.x + 20, slot_roi.y + 20);
    expect_true(fv.detect_food_bag_open(bag_frame.view(), mapper).is_any_bag_open(),
                "synthetic bag_frame triggers FoodVision::detect_food_bag_open");

    // 帧 2：普通纯色世界帧（detect_food_bag_open == false）。
    Image world_frame(1280, 720, 3, 120u);
    expect_true(!fv.detect_food_bag_open(world_frame.view(), mapper).is_any_bag_open(),
                "synthetic world_frame reports bag closed");

    FramePerception fp;
    expect_true(!fp.cached_food_bag_open().has_value(),
                "food_bag_open_slot_ is empty by default");
    expect_true(fp.reset_for_frame(bag_frame.view(), 1u),
                "reset_for_frame binds frame 1");
    expect_true(!fp.cached_food_bag_open().has_value(),
                "strict lazy: food_bag_open_slot_ stays empty after reset_for_frame");

    // 首次请求计算并写入缓存。
    const bool open_first = fp.get_or_compute_food_bag_open(bag_frame.view(), fv);
    expect_true(open_first, "frame 1 get_or_compute_food_bag_open returns true");
    expect_true(fp.cached_food_bag_open().has_value() && *fp.cached_food_bag_open(),
                "food_bag_open_slot_ stores true after first compute");
    expect_true(fp.stats().slot_cache_misses == 1u && fp.stats().slot_cache_hits == 0u,
                "first food_bag_open call records 1 miss 0 hits");

    // 同帧重复调用直接命中缓存，即便传入不同视图也不会重新执行 detect_food_bag_open。
    const bool open_second = fp.get_or_compute_food_bag_open(bag_frame.view(), fv);
    const bool open_cached_hit = fp.get_or_compute_food_bag_open(world_frame.view(), fv);
    expect_true(open_second && open_cached_hit,
                "same-frame repeat calls reuse cached food_bag_open_slot_");
    expect_true(fp.stats().slot_cache_misses == 1u && fp.stats().slot_cache_hits == 2u,
                "repeat same-frame calls increment slot_cache_hits without misses");

    // 幂等同帧 reset_for_frame 保留缓存槽。
    expect_true(!fp.reset_for_frame(bag_frame.view(), 1u),
                "idempotent reset_for_frame returns false");
    expect_true(fp.cached_food_bag_open().has_value() && *fp.cached_food_bag_open(),
                "idempotent reset preserves food_bag_open_slot_");

    // invalidate()（内部调用 clear_frame_slots()）立即清空 food_bag_open_slot_。
    fp.invalidate();
    expect_true(!fp.cached_food_bag_open().has_value(),
                "invalidate() clears food_bag_open_slot_ via clear_frame_slots()");

    // 切换至帧 2（触发 clear_frame_slots()）后重新计算并缓存 false。
    expect_true(fp.reset_for_frame(world_frame.view(), 2u),
                "reset_for_frame switches to frame 2");
    expect_true(!fp.cached_food_bag_open().has_value(),
                "frame switch clears food_bag_open_slot_");
    const bool open_f2_first = fp.get_or_compute_food_bag_open(world_frame.view(), fv);
    const bool open_f2_second = fp.get_or_compute_food_bag_open(world_frame.view(), fv, mapper);
    expect_true(!open_f2_first && !open_f2_second,
                "frame 2 computes and caches false");
    expect_true(fp.stats().slot_cache_misses == 2u && fp.stats().slot_cache_hits == 3u,
                "frame 2 records 1 new miss and 1 hit");

    // detach_frame() 也应清空 food_bag_open_slot_，且 lambda 重载同帧只求值一次。
    fp.detach_frame();
    expect_true(!fp.cached_food_bag_open().has_value(),
                "detach_frame() clears food_bag_open_slot_");
    int compute_calls = 0;
    expect_true(fp.reset_for_frame(world_frame.view(), 3u), "bind frame 3");
    const bool l1 = fp.get_or_compute_food_bag_open([&]() {
        ++compute_calls;
        return true;
    });
    const bool l2 = fp.get_or_compute_food_bag_open([&]() {
        ++compute_calls;
        return false;
    });
    expect_true(l1 && l2 && compute_calls == 1,
                "lambda overload evaluates compute callback once per frame");
}

void test_food_vision_inspect_low_stamina_precomputed_bag() {
    using namespace petit;

    const CoordMapper mapper(1280, 720);
    const Image tab_tpl = make_checker_bgr(24, 24, 4, 25u, 230u);
    const Image slot_tpl = make_checker_bgr(24, 24, 6, 30u, 225u);
    const Image toast_tpl = make_toast_template_bgr(36, 18);
    const Image empty_tpl = make_checker_bgr(20, 20, 5, 30u, 220u);

    FoodVision fv;
    fv.set_food_bag_tab_template(tab_tpl);
    fv.set_food_bag_slot_template(slot_tpl);
    fv.set_no_stamina_template(toast_tpl);
    fv.set_empty_slot_template(empty_tpl);

    // 1. 误开背包帧：inspect() 提前短路，food_bag_open=true。
    Image bag_frame(1280, 720, 3, 120u);
    const Rect tab_roi = mapper.map_roi({Anchor::TopRight, -130.0, 140.0, 120.0, 130.0});
    const Rect slot_roi = mapper.map_roi({Anchor::BottomLeft, 90.0, -200.0, 320.0, 150.0});
    stamp_bgr(bag_frame, tab_tpl, tab_roi.x + 16, tab_roi.y + 16);
    stamp_bgr(bag_frame, slot_tpl, slot_roi.x + 20, slot_roi.y + 20);
    const FoodStatus bag_st = fv.inspect(bag_frame.view(), mapper);
    expect_true(bag_st.food_bag_open && !bag_st.hud_visible,
                "FoodVision::inspect reports food_bag_open on bag frame");

    // 2. 低体力吐司命中且快捷食物槽隐藏：验证走预计算 bag_open 路径后状态准确。
    Image hidden_slot_frame(1280, 720, 3, 140u);
    const Rect strip_roi = mapper.roi("low_stamina_strip").clamped(1280, 720);
    const Rect toast_roi = mapper.roi("low_stamina_toast").clamped(1280, 720);
    hidden_slot_frame.fill_rect_bgr(strip_roi, 40u, 40u, 40u);
    const int tx = toast_roi.x + std::max(0, (toast_roi.w - toast_tpl.width()) / 2);
    const int ty = toast_roi.y + std::max(0, (toast_roi.h - toast_tpl.height()) / 2);
    stamp_bgr(hidden_slot_frame, toast_tpl, tx, ty);

    const FoodStatus hidden_st = fv.inspect(hidden_slot_frame.view(), mapper);
    expect_true(!hidden_st.food_bag_open && !hidden_st.hunger_zero && hidden_st.low_stamina_toast,
                "low-stamina toast detected without hunger_zero or bag_open");
    expect_true(!hidden_st.food_slot_visible && !hidden_st.hud_visible && hidden_st.food_configured,
                "hidden quick slot keeps hud_visible=false and food_configured=true");

    // 3. 同一低体力吐司叠加空槽模板：验证预计算 empty_score 复用并准确标记 food_configured=false。
    Image empty_slot_frame = hidden_slot_frame.clone();
    const Rect food_slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(1280, 720);
    const int ex = food_slot_roi.x + std::max(0, (food_slot_roi.w - empty_tpl.width()) / 2);
    const int ey = food_slot_roi.y + std::max(0, (food_slot_roi.h - empty_tpl.height()) / 2);
    stamp_bgr(empty_slot_frame, empty_tpl, ex, ey);

    const FoodStatus empty_st = fv.inspect(empty_slot_frame.view(), mapper);
    expect_true(!empty_st.food_bag_open && empty_st.low_stamina_toast && empty_st.food_slot_visible &&
                    empty_st.hud_visible && !empty_st.food_configured &&
                    empty_st.empty_score >= FoodVision::kEmptySlotGrayCcThreshold,
                "visible empty slot under low-stamina toast reuses precomputed empty_score");
}

void test_clamp_settlement_tracker() {
    using namespace petit;

    int save_events = 0;
    ClampSettlementTracker tracker([&]() { ++save_events; });

    // 1. 非正编号拒绝；首次单调登记成功；重复编号幂等忽略。
    expect_true(!tracker.register_clamp(0, 10.0), "clamp_no=0 is rejected");
    expect_true(!tracker.register_clamp(-3, 10.0), "negative clamp_no is rejected");
    expect_true(tracker.register_clamp(1, 10.0, 7), "clamp #1 registered");
    expect_true(tracker.last_registered_clamp() == 1 && tracker.pending_count() == 1u,
                "clamp #1 recorded as pending");
    expect_true(!tracker.register_clamp(1, 10.2, 7),
                "duplicate clamp #1 is idempotently ignored");
    expect_true(tracker.pending_count() == 1u, "pending count remains 1 after duplicate");

    // 2. 确认后移出队列；已确认编号及更小编号仍被单调拒绝。
    expect_true(tracker.confirm_clamp(1), "confirm_clamp(1) resolves pending clamp #1");
    expect_true(!tracker.confirm_clamp(1), "duplicate confirm_clamp(1) returns false");
    expect_true(tracker.confirmed_count() == 1 && tracker.pending_count() == 0u,
                "confirmed_count incremented and pending cleared");
    expect_true(!tracker.register_clamp(1, 11.0, 7),
                "re-registering already-settled clamp #1 rejected monotonically");

    // 3. 模拟出钳后立刻遭遇 stop/rescan：在任何守卫前已登记的 clamp #2 在超时后准确转入 unconfirmed_count_。
    expect_true(tracker.register_clamp(2, 20.0, 1),
                "clamp #2 registered immediately before stop/rescan guard");
    expect_true(tracker.expire_pending(23.9, 4.0, /*force_all=*/false, /*save=*/true) == 0u,
                "clamp #2 does not expire before max_wait_s");
    expect_true(tracker.pending_count() == 1u && tracker.unconfirmed_count() == 0 && save_events == 0,
                "no save triggered when nothing expired");

    expect_true(tracker.expire_pending(24.0, 4.0, /*force_all=*/false, /*save=*/true) == 1u,
                "clamp #2 expires at exact timeout boundary");
    expect_true(tracker.pending_count() == 0u && tracker.unconfirmed_count() == 1 &&
                    tracker.save_calls() == 1u && save_events == 1,
                "expired clamp #2 accounted into unconfirmed_count_ and persisted once");
    expect_true(tracker.last_expired().has_value() && tracker.last_expired()->clamp_no == 2 &&
                    tracker.last_expired()->class_id == 1,
                "last_expired records expired clamp #2 metadata");

    // 4. 退出收尾强清（force_all=true, save=false）：全部未确认转入 unconfirmed_count_ 且不覆写终态摘要。
    expect_true(tracker.register_clamp(3, 30.0, 5), "clamp #3 registered");
    expect_true(tracker.register_clamp(4, 30.5, 8), "clamp #4 registered");
    expect_true(tracker.pending_count() == 2u, "two clamps pending before forced exit cleanup");
    const std::size_t flushed = tracker.expire_pending(30.6, 4.0, /*force_all=*/true, /*save=*/false);
    expect_true(flushed == 2u, "force_all flushes all pending clamps immediately");
    expect_true(tracker.pending_count() == 0u && tracker.unconfirmed_count() == 3,
                "all flushed clamps accounted into unconfirmed_count_");
    expect_true(save_events == 1 && tracker.save_calls() == 1u,
                "save=false exit cleanup does not invoke save callback or overwrite terminal state");
}

void test_inland_audit_strict_default_off() {
    using namespace petit;

    // 1. 严格布尔解析：仅 literal bool true 启用。
    const JsonValue v_true(true);
    const JsonValue v_false(false);
    const JsonValue v_str("true");
    const JsonValue v_int(1);
    const JsonValue v_null(nullptr);
    expect_true(is_inland_audit_enabled(&v_true), "literal JSON true enables audit");
    expect_true(!is_inland_audit_enabled(&v_false), "JSON false keeps audit disabled");
    expect_true(!is_inland_audit_enabled(&v_str), "string \"true\" must NOT enable audit");
    expect_true(!is_inland_audit_enabled(&v_int), "integer 1 must NOT enable audit");
    expect_true(!is_inland_audit_enabled(&v_null), "null must NOT enable audit");
    expect_true(!is_inland_audit_enabled(nullptr), "nullptr must NOT enable audit");

    JsonValue params = JsonValue::object();
    expect_true(!is_inland_audit_enabled(params), "missing key keeps audit disabled");
    params.set("inland_audit_log", "true");
    expect_true(!is_inland_audit_enabled(params), "string param value keeps audit disabled");
    params.set("inland_audit_log", true);
    expect_true(is_inland_audit_enabled(params), "boolean true param enables audit");

    // 2. 默认构造严格关闭，零输出、零回调触发。
    std::vector<std::string> lines;
    InlandAuditConfig default_cfg{};
    expect_true(!default_cfg.enabled, "InlandAuditConfig defaults to enabled=false");
    InlandAuditLogger logger(default_cfg, [&](const std::string& line) { lines.push_back(line); });
    expect_true(!logger.enabled(), "default InlandAuditLogger starts disabled");
    expect_true(!logger.emit("test"), "disabled emit returns false");
    expect_true(!logger.note_scan(100.0, "sig", 1, 1, 1), "disabled note_scan returns false");
    expect_true(!logger.note_patrol(100.0, "sig", "walk"), "disabled note_patrol returns false");
    expect_true(!logger.note_confirm(100.0, true, "cast", "matched"), "disabled note_confirm returns false");
    expect_true(lines.empty() && logger.seq() == 0u, "disabled logger emits zero lines");
}

void test_inland_audit_throttling_redaction_and_fail_safe() {
    using namespace petit;

    // 精确校验上游节流常量。
    expect_true(InlandAuditLogger::kScanMinIntervalS == 8.0, "kScanMinIntervalS == 8.0");
    expect_true(InlandAuditLogger::kScanHeartbeatS == 20.0, "kScanHeartbeatS == 20.0");
    expect_true(InlandAuditLogger::kPatrolMinIntervalS == 6.0, "kPatrolMinIntervalS == 6.0");
    expect_true(InlandAuditLogger::kPatrolHeartbeatS == 25.0, "kPatrolHeartbeatS == 25.0");
    expect_true(InlandAuditLogger::kConfirmFailMinIntervalS == 5.0, "kConfirmFailMinIntervalS == 5.0");

    // 1. 扫描 / 巡航 / 确认失败节流窗口验证。
    std::vector<std::string> lines;
    InlandAuditConfig cfg{};
    cfg.enabled = true;
    cfg.sid = "test-sid-01";
    InlandAuditLogger logger(cfg, [&](const std::string& line) { lines.push_back(line); });
    expect_true(logger.enabled(), "explicit enabled=true activates logger");

    // Scan: 8s 异签名限流 + 20s 同签名心跳。
    expect_true(logger.note_scan(100.0, "sigA", 2, 1, 1), "first scan emits");
    expect_true(!logger.note_scan(101.0, "sigB", 2, 1, 1), "scan within 8s min interval throttled");
    expect_true(!logger.note_scan(107.9, "sigB", 2, 1, 1), "scan at 7.9s still throttled");
    expect_true(logger.note_scan(108.0, "sigB", 2, 1, 1), "different-sig scan emits at 8.0s");
    expect_true(!logger.note_scan(120.0, "sigB", 2, 1, 1), "same-sig scan throttled before 20s heartbeat");
    expect_true(!logger.note_scan(127.9, "sigB", 2, 1, 1), "same-sig scan throttled at 19.9s");
    expect_true(logger.note_scan(128.0, "sigB", 2, 1, 1), "same-sig scan emits at 20.0s heartbeat");
    expect_true(lines.size() == 3u && logger.count("scan_loops") == 7 && logger.count("scan_logs") == 3,
                "scan throttling emitted 3 of 7 loops");

    // Patrol: 6s 异签名限流 + 25s 同签名心跳。
    expect_true(logger.note_patrol(200.0, "p1", "cruise"), "first patrol emits");
    expect_true(!logger.note_patrol(205.9, "p2", "turn"), "patrol within 6s throttled");
    expect_true(logger.note_patrol(206.0, "p2", "turn"), "different-sig patrol emits at 6.0s");
    expect_true(!logger.note_patrol(230.9, "p2", "turn"), "same-sig patrol throttled at 24.9s");
    expect_true(logger.note_patrol(231.0, "p2", "turn"), "same-sig patrol emits at 25.0s heartbeat");
    expect_true(lines.size() == 6u && logger.count("patrol_loops") == 5 && logger.count("patrol_logs") == 3,
                "patrol throttling emitted 3 of 5 loops");

    // Confirm: 失败按 5s 限流，成功立即输出。
    expect_true(logger.note_confirm(300.0, false, "cast", "no_match"), "first confirm fail emits");
    expect_true(!logger.note_confirm(304.9, false, "cast", "no_match"), "confirm fail within 5s throttled");
    expect_true(logger.note_confirm(305.0, false, "cast", "no_match"), "confirm fail at 5.0s emits");
    expect_true(logger.note_confirm(305.1, true, "cast", "matched"), "confirm ok bypasses fail throttle");
    expect_true(lines.size() == 9u, "confirm logging total count matches expected 9 lines");

    // 2. 敏感键 + Windows/POSIX 路径 + 内联凭据递归脱敏及 JSON 协议头校验。
    lines.clear();
    JsonValue nested = JsonValue::object();
    nested.set("source_path", "/home/alice/a.png");
    nested.set("keep", 42);
    JsonValue arr = JsonValue::array();
    arr.push_back(R"(D:\Work\Private\cap.png)");
    arr.push_back("/var/tmp/fish/shot.png");
    arr.push_back("ratio=3/4");

    JsonValue::Object fields;
    fields.emplace("uid", JsonValue("123456789"));
    fields.emplace("token", JsonValue("tok_live_abc"));
    fields.emplace("secret", JsonValue("s3cr3t"));
    fields.emplace("password", JsonValue("pw1"));
    fields.emplace("passwd", JsonValue("pw2"));
    fields.emplace("cookie", JsonValue("sid=xyz"));
    fields.emplace("Authorization", JsonValue("Bearer hidden_jwt"));
    fields.emplace("image_path", JsonValue(R"(C:\Users\alice\secret\frame.png)"));
    fields.emplace("raw_frame", JsonValue("bytes"));
    fields.emplace("last_screenshot", JsonValue("/tmp/shot.png"));
    fields.emplace("summary", JsonValue(R"(C:\Users\k\secret\shot.png token=xyz)"));
    fields.emplace("posix_note", JsonValue("saved /home/k/captures/a.png done"));
    fields.emplace("inline_auth", JsonValue("Authorization: Bearer eyJsecretToken123, ok"));
    fields.emplace("nested", std::move(nested));
    fields.emplace("items", std::move(arr));

    expect_true(logger.emit("redact_test", fields), "redaction emit succeeds");
    expect_true(lines.size() == 1u, "one redaction line emitted");
    const std::string& raw_line = lines.front();
    const bool has_prefix = raw_line.starts_with(InlandAuditLogger::kLogPrefix);
    expect_true(has_prefix, "line starts with exact [audit][fish] prefix");
    const std::string_view json_part =
        has_prefix ? std::string_view(raw_line).substr(InlandAuditLogger::kLogPrefix.size())
                   : std::string_view{};
    const auto parsed = parse_json(json_part);
    expect_true(parsed.ok() && parsed.value.is_object(), "emitted payload is valid JSON object");

    if (parsed.ok() && parsed.value.is_object()) {
        const JsonValue& obj = parsed.value;
        auto eq_str = [&](std::string_view k, std::string_view expected) {
            const JsonValue* v = obj.find(k);
            return v != nullptr && v->is_string() && v->as_string() == expected;
        };
        expect_true(eq_str("ev", "redact_test"), "ev field preserved");
        expect_true(eq_str("sid", "test-sid-01"), "sid field preserved");
        expect_true(eq_str("uid", "<redacted>"), "uid redacted");
        expect_true(eq_str("token", "<redacted>"), "token redacted");
        expect_true(eq_str("secret", "<redacted>"), "secret redacted");
        expect_true(eq_str("password", "<redacted>"), "password redacted");
        expect_true(eq_str("passwd", "<redacted>"), "passwd redacted");
        expect_true(eq_str("cookie", "<redacted>"), "cookie redacted");
        expect_true(eq_str("Authorization", "<redacted>"), "Authorization (case-insensitive) redacted");
        expect_true(eq_str("image_path", "<redacted>"), "image_path redacted");
        expect_true(eq_str("raw_frame", "<redacted>"), "frame key marker redacted");
        expect_true(eq_str("last_screenshot", "<redacted>"), "screenshot key marker redacted");
        expect_true(eq_str("summary", "<path> token=<redacted>"),
                    "Windows path and inline token redacted in summary");
        expect_true(eq_str("posix_note", "saved <path> done"),
                    "POSIX path redacted in string value");
        expect_true(eq_str("inline_auth", "Authorization=<redacted>, ok"),
                    "inline Authorization Bearer token fully redacted");

        const JsonValue* nested_v = obj.find("nested");
        expect_true(nested_v != nullptr && nested_v->is_object() &&
                        nested_v->find("source_path") != nullptr &&
                        nested_v->find("source_path")->as_string() == "<redacted>" &&
                        nested_v->find("keep") != nullptr &&
                        nested_v->find("keep")->as_int() == 42,
                    "nested object sensitive key redacted while safe numeric field kept");

        const JsonValue* items_v = obj.find("items");
        expect_true(items_v != nullptr && items_v->is_array() && items_v->as_array().size() == 3u &&
                        items_v->as_array()[0].as_string() == "<path>" &&
                        items_v->as_array()[1].as_string() == "<path>" &&
                        items_v->as_array()[2].as_string() == "ratio=3/4",
                    "array Windows/POSIX paths redacted while safe ratio preserved");
    }

    expect_true(raw_line.find("123456789") == std::string::npos, "raw UID absent from serialized line");
    expect_true(raw_line.find("tok_live_abc") == std::string::npos, "raw token absent from serialized line");
    expect_true(raw_line.find("alice") == std::string::npos, "raw username/path absent from serialized line");
    expect_true(raw_line.find("eyJsecretToken123") == std::string::npos,
                "raw Bearer token absent from serialized line");

    // 3. 回调异常自动熔断自闭（enabled_ = false），永不向上抛异常或干扰钓鱼。
    int sink_calls = 0;
    InlandAuditConfig throw_cfg{};
    throw_cfg.enabled = true;
    InlandAuditLogger throwing_logger(throw_cfg, [&](const std::string&) {
        ++sink_calls;
        throw std::runtime_error("simulated log sink failure");
    });
    expect_true(throwing_logger.enabled(), "throwing_logger initially enabled");
    expect_true(!throwing_logger.emit("boom"), "sink exception caught and returns false");
    expect_true(!throwing_logger.enabled(), "logger auto-disables after sink exception");
    expect_true(sink_calls == 1, "sink invoked once before auto-disable");
    expect_true(!throwing_logger.emit("after_boom"), "subsequent emit is no-op after auto-disable");
    expect_true(!throwing_logger.note_scan(500.0, "s", 1, 1, 1),
                "subsequent note_scan is no-op after auto-disable");
    expect_true(sink_calls == 1, "sink never called again after auto-disable");
}

void test_inland_audit_redaction_bypass_hardening() {
    using namespace petit;

    // 1. 内联 uid、复合前缀键（_ / camelCase）与引号键值脱敏
    expect_true(InlandAuditLogger::redact_string("uid=100000001") == "uid=<redacted>",
                "inline uid=100000001 redacted");
    expect_true(InlandAuditLogger::redact_string("access_token=abc") == "access_token=<redacted>",
                "compound access_token=abc redacted");
    expect_true(
        InlandAuditLogger::redact_string("my_secret=xyz user_password=123 session_uid=100000001") ==
            "my_secret=<redacted> user_password=<redacted> session_uid=<redacted>",
        "compound secret/password/uid prefixes redacted");
    expect_true(InlandAuditLogger::redact_string(R"("token":"xyz")") == "token=<redacted>",
                "double-quoted token key/value redacted");
    expect_true(InlandAuditLogger::redact_string("'uid':'100000001'") == "uid=<redacted>",
                "single-quoted uid key/value redacted");
    expect_true(InlandAuditLogger::redact_string(R"("access_token": "xyz")") == "access_token=<redacted>",
                "quoted compound access_token with space redacted");
    expect_true(
        InlandAuditLogger::redact_string(R"({"token":"xyz","uid":100000001})") ==
            "{token=<redacted>,uid=<redacted>}",
        "embedded JSON string token and numeric uid redacted without swallowing braces");

    // 2. 含空格 Windows 盘符路径、UNC 路径与 file:// URI 完整脱敏
    const std::string win_space =
        InlandAuditLogger::redact_string(R"(C:\Users\Alice Smith\shot.png)");
    expect_true(win_space == "<path>", "Windows drive path with space redacted completely");
    expect_true(win_space.find("Alice") == std::string::npos &&
                    win_space.find("Smith") == std::string::npos &&
                    win_space.find("shot.png") == std::string::npos,
                "Windows space path leaks no segments");

    expect_true(
        InlandAuditLogger::redact_string(R"(saved C:\Users\Alice Smith\shot.png token=abc)") ==
            "saved <path> token=<redacted>",
        "Windows space path followed by inline secret cleanly separated");
    expect_true(
        InlandAuditLogger::redact_string(R"(C:\Users\Alice Mary Smith\my shot.png done)") ==
            "<path> done",
        "multi-space Windows directory and spaced filename redacted cleanly");
    expect_true(
        InlandAuditLogger::redact_string(R"(copied C:\a\b.png to D:\c\d.png)") ==
            "copied <path> to <path>",
        "two distinct Windows paths stay separated");

    const std::string unc = InlandAuditLogger::redact_string(R"(\\nas\share\a.png)");
    expect_true(unc == "<path>", "UNC path redacted completely");
    expect_true(unc.find("nas") == std::string::npos && unc.find("share") == std::string::npos,
                "UNC path leaks no host/share segments");
    expect_true(
        InlandAuditLogger::redact_string(R"(\\nas\shared folder\a.png, ok)") == "<path>, ok",
        "UNC path with space and trailing comma redacted cleanly");

    const std::string file_uri =
        InlandAuditLogger::redact_string("file:///home/user/shot.png");
    expect_true(file_uri == "<path>", "file:// POSIX URI redacted completely");
    expect_true(file_uri.find("home") == std::string::npos &&
                    file_uri.find("user") == std::string::npos &&
                    file_uri.find("shot.png") == std::string::npos,
                "file:// URI leaks no path segments");
    expect_true(
        InlandAuditLogger::redact_string(R"(url=file:///C:/Users/Alice Smith/shot.png done)") ==
            "url=<path> done",
        "file:// Windows URI with space redacted as a single <path>");

    // 3. 确认非敏感文本不被误杀
    expect_true(InlandAuditLogger::redact_string("squid=1 ratio=3/4 ./rel/path https://example.com/a/b") ==
                    "squid=1 ratio=3/4 ./rel/path https://example.com/a/b",
                "non-sensitive words, ratios, relative paths and https URLs preserved");
}

} // namespace

int main() {
    test_frame_perception_food_bag_slot_cache();
    test_food_vision_inspect_low_stamina_precomputed_bag();
    test_clamp_settlement_tracker();
    test_inland_audit_strict_default_off();
    test_inland_audit_throttling_redaction_and_fail_safe();
    test_inland_audit_redaction_bypass_hardening();

    if (g_failures > 0) {
        std::cerr << "[FAIL] test_perception_clamp_audit: " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "[PASS] test_perception_clamp_audit\n";
    return 0;
}
