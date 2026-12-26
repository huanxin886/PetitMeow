#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// 物理验证 L1 独立静态库零向上依赖 petit_core（本测试仅依赖 petit_perception / petit_common / petit_json_lite）。
#include "petit/common/runtime/error.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/types.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct MockOcrProvider {
    int calls = 0;
    bool should_throw = false;
    std::vector<petit::Rect> seen_rois;
    std::vector<petit::OcrHit> scripted_hits;

    std::vector<petit::OcrHit> recognize(const petit::ImageView& /*frame*/, const petit::Rect& roi) {
        ++calls;
        seen_rois.push_back(roi);
        if (should_throw) {
            throw std::runtime_error("mock ocr backend failure");
        }
        return scripted_hits;
    }
};

std::vector<std::uint8_t> make_solid_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3u);
    for (std::size_t i = 0; i < buf.size(); i += 3u) {
        buf[i] = b;
        buf[i + 1u] = g;
        buf[i + 2u] = r;
    }
    return buf;
}

void test_lazy_evaluation_and_empty_frame() {
    using namespace petit;
    using namespace petit::perception;

    FramePerception fp;
    expect_true(!fp.has_frame(), "unbound FramePerception reports has_frame == false");
    expect_true(fp.stats().cache_hits() == 0u && fp.stats().cache_misses() == 0u,
                "initial stats are zero");

    const auto empty_resize = fp.get_resized_area(480, 288);
    expect_true(!empty_resize.ok() && empty_resize.code == ErrorCode::PerceptionEmptyFrame,
                "resize on unbound frame returns PerceptionEmptyFrame");

    MockOcrProvider ocr;
    const auto empty_ocr = fp.get_ocr_roi(ocr, Rect{10, 10, 100, 40});
    expect_true(!empty_ocr.ok() && empty_ocr.code == ErrorCode::PerceptionEmptyFrame,
                "ocr on unbound frame returns PerceptionEmptyFrame");
    expect_true(ocr.calls == 0, "ocr provider is never called on empty frame");

    // 绑定有效帧后绝不预跑任何缩放/OCR/检测。
    auto buf = make_solid_bgr(1280, 720, 10u, 20u, 30u);
    const ImageView view(buf.data(), 1280, 720, 3);
    expect_true(fp.reset_for_frame(view, 1u), "first reset_for_frame returns true");
    expect_true(fp.has_frame() && fp.frame_id() == 1u, "frame bound with id=1");
    expect_true(fp.active_resize_count() == 0u && fp.active_ocr_count() == 0u,
                "strict lazy: zero active resize/ocr slots after reset");
    expect_true(!fp.cached_dialogue().has_value() && !fp.cached_overlay().has_value() &&
                    !fp.cached_hud().has_value() && !fp.cached_tool().has_value() &&
                    !fp.cached_food().has_value(),
                "strict lazy: zero structured slots computed after reset");
    expect_true(fp.stats().cache_hits() == 0u && fp.stats().cache_misses() == 0u,
                "strict lazy: zero misses/hits before any request");

    const auto bad_dim = fp.get_resized_area(0, 288);
    expect_true(!bad_dim.ok() && bad_dim.code == ErrorCode::TaskInvalidConfig,
                "non-positive resize dimensions return TaskInvalidConfig");
}

void test_resize_area_cache_and_buffer_reuse() {
    using namespace petit;
    using namespace petit::perception;

    auto frame1_buf = make_solid_bgr(1280, 720, 12u, 34u, 56u);
    auto frame2_buf = make_solid_bgr(1280, 720, 90u, 110u, 130u);
    const ImageView f1(frame1_buf.data(), 1280, 720, 3);
    const ImageView f2(frame2_buf.data(), 1280, 720, 3);

    FramePerception fp;
    expect_true(fp.reset_for_frame(f1, 100u), "bind frame 100");

    // 同帧多次 get_resized_area(480, 288) 仅计算 1 次并零拷贝命中缓存。
    const auto r1 = fp.get_resized_area(480, 288);
    expect_true(r1.ok(), "first 480x288 resize succeeds");
    expect_true(r1.value.width() == 480 && r1.value.height() == 288 && r1.value.channels() == 3,
                "480x288 dimensions match");
    expect_true(r1.value.ptr(0, 0)[0] == 12u && r1.value.ptr(0, 0)[1] == 34u && r1.value.ptr(0, 0)[2] == 56u,
                "480x288 pixel values preserved");
    expect_true(fp.stats().resize_cache_misses == 1u && fp.stats().resize_cache_hits == 0u,
                "first 480x288 records 1 miss 0 hits");

    const std::uint8_t* const ptr_480_f1 = r1.value.data();
    const auto r2 = fp.get_resized_area(480, 288);
    const auto r3 = fp.get_resized_area(480, 288);
    expect_true(r2.ok() && r3.ok(), "repeat 480x288 resizes succeed");
    expect_true(r2.value.data() == ptr_480_f1 && r3.value.data() == ptr_480_f1,
                "repeat 480x288 returns identical zero-copy buffer pointer");
    expect_true(fp.stats().resize_cache_misses == 1u && fp.stats().resize_cache_hits == 2u,
                "repeat 480x288 increments hits without recomputing");

    // 不同尺寸各自独立缓存，且不破坏已有 480x288 视图地址与内容。
    const auto s1 = fp.get_resized_area(320, 192);
    const auto s2 = fp.get_resized_area(320, 192);
    expect_true(s1.ok() && s2.ok(), "320x192 resizes succeed");
    expect_true(s1.value.width() == 320 && s1.value.height() == 192, "320x192 dimensions match");
    expect_true(s1.value.data() == s2.value.data() && s1.value.data() != ptr_480_f1,
                "320x192 uses its own independent cached buffer");
    expect_true(fp.active_resize_count() == 2u, "two distinct resize sizes cached in same frame");
    expect_true(fp.stats().resize_cache_misses == 2u && fp.stats().resize_cache_hits == 3u,
                "distinct sizes tracked independently");
    expect_true(r1.value.ptr(479, 287)[2] == 56u, "first 480x288 view remains valid after adding 320x192");

    // 幂等同帧 reset_for_frame(f1, 100) 保留缓存。
    expect_true(!fp.reset_for_frame(f1, 100u), "idempotent reset for identical frame_id+view returns false");
    const auto r4 = fp.get_resized_area(480, 288);
    expect_true(r4.ok() && r4.value.data() == ptr_480_f1 && fp.stats().resize_cache_misses == 2u,
                "idempotent reset preserves cached resize");

    // 换帧后自动失效且复写底层内存缓冲（零重新分配，data() 指针复用）。
    expect_true(fp.reset_for_frame(f2, 101u), "reset to frame 101 invalidates cache");
    expect_true(fp.active_resize_count() == 0u, "new frame starts with 0 active resize slots");
    const auto r_f2 = fp.get_resized_area(480, 288);
    expect_true(r_f2.ok(), "frame 101 480x288 resize succeeds");
    expect_true(r_f2.value.data() == ptr_480_f1,
                "frame 101 reuses exact underlying 480x288 buffer allocation");
    expect_true(r_f2.value.ptr(0, 0)[0] == 90u && r_f2.value.ptr(0, 0)[1] == 110u && r_f2.value.ptr(0, 0)[2] == 130u,
                "frame 101 pixel content updated");
    expect_true(fp.stats().resize_cache_misses == 3u && fp.stats().resize_buffer_reuses >= 1u,
                "frame 101 counted 1 miss and >=1 buffer reuse");

    // frame_id == 0（未分配帧号）每次强制失效，避免复用同一块像素缓冲时误命中旧帧。
    expect_true(fp.reset_for_frame(f2, 0u), "frame_id=0 always invalidates");
    expect_true(fp.reset_for_frame(f2, 0u), "repeated frame_id=0 still invalidates");

    // FrameStamp 绑定：相同 (generation, frame_seq, monotonic_ns) 幂等，递增 frame_seq 立即失效。
    FrameStamp st1{kFrameStampProtocolVersion, 3, 1000000, 42, false};
    FrameStamp st2{kFrameStampProtocolVersion, 3, 1016000, 43, false};
    expect_true(fp.reset_for_frame(f1, st1), "bind FrameStamp seq=42");
    const auto st_r1 = fp.get_resized_area(480, 288);
    expect_true(st_r1.ok(), "FrameStamp seq=42 resize ok");
    expect_true(!fp.reset_for_frame(f1, st1), "identical FrameStamp is idempotent");
    expect_true(fp.reset_for_frame(f2, st2), "next FrameStamp seq=43 invalidates");
    expect_true(fp.active_resize_count() == 0u, "FrameStamp change clears active resize slots");

    fp.release_buffers();
    expect_true(!fp.has_frame() && fp.active_resize_count() == 0u, "release_buffers resets state");
}

void test_ocr_roi_cache_and_utils() {
    using namespace petit;
    using namespace petit::perception;

    auto frame1_buf = make_solid_bgr(1280, 720, 0u, 0u, 0u);
    auto frame2_buf = make_solid_bgr(1280, 720, 5u, 5u, 5u);
    const ImageView f1(frame1_buf.data(), 1280, 720, 3);
    const ImageView f2(frame2_buf.data(), 1280, 720, 3);

    MockOcrProvider ocr;
    ocr.scripted_hits = {
        OcrHit{"  知道了  ", Rect{580, 560, 120, 42}, 0.98},
        OcrHit{"这是教学说明：请点击确定。", Rect{320, 300, 420, 40}, 0.95},
        OcrHit{"确定", Rect{600, 620, 90, 38}, 0.99},
    };

    FramePerception fp;
    (void)fp.reset_for_frame(f1, 1u);

    const Rect roi{500, 500, 300, 180};
    const auto h1 = fp.get_ocr_roi(ocr, roi);
    const auto h2 = fp.get_ocr_roi(ocr, roi);
    const auto h3 = ocr_roi(fp, ocr, roi);
    expect_true(h1.ok() && h2.ok() && h3.ok(), "cached OCR calls succeed");
    expect_true(ocr.calls == 1, "mock OCR provider called only once for repeated identical ROI");
    expect_true(fp.stats().ocr_cache_misses == 1u && fp.stats().ocr_cache_hits == 2u,
                "OCR cache stats track 1 miss and 2 hits");
    expect_true(h2.value.size() == 3u && h2.value[0].text == "  知道了  ", "cached OCR hits match");

    // 极近坐标容差匹配：4 边均在 tolerance_px=4 内时复用缓存；超出容差或 tolerance=0 时重新识别。
    const Rect near_roi{502, 501, 298, 179};
    const auto near_hit = fp.get_ocr_roi(ocr, near_roi, /*tolerance_px=*/4);
    expect_true(near_hit.ok() && ocr.calls == 1, "near ROI within tolerance_px=4 reuses cache");
    expect_true(fp.stats().ocr_cache_hits == 3u, "near ROI increments ocr_cache_hits");

    const auto strict_miss = fp.get_ocr_roi(ocr, near_roi, /*tolerance_px=*/0);
    expect_true(strict_miss.ok() && ocr.calls == 2, "near ROI with tolerance_px=0 executes OCR");

    // 与 ocr_utils 联动（find_ocr_roi / find_ocr_button_label_roi）共享同一帧缓存。
    const auto found_btn = find_ocr_button_label_roi(fp, ocr, roi, {"知道了", "学会了"});
    expect_true(found_btn.ok() && found_btn.value.has_value() && found_btn.value->box.x == 580,
                "find_ocr_button_label_roi hits trimmed exact button without extra OCR call");
    expect_true(ocr.calls == 2, "find_ocr_button_label_roi reused frame OCR cache");

    const auto found_any = find_ocr_roi(fp, ocr, roi, {"确定"}, /*exact=*/true);
    expect_true(found_any.ok() && found_any.value.has_value() && found_any.value->text == "确定",
                "find_ocr_roi exact match succeeds via cache");
    expect_true(ocr.calls == 2, "find_ocr_roi reused frame OCR cache");

    // 按钮短标签必须拒绝含句子标点的说明长句（防误点配置说明）。
    const std::vector<OcrHit> sentence_only = {
        OcrHit{"请先阅读说明：点击确定。", Rect{100, 100, 300, 40}, 0.99},
        OcrHit{"立即确定", Rect{200, 200, 120, 40}, 0.99},
    };
    const auto strict_none = find_ocr_button_label(sentence_only, {"确定"}, /*max_extra_codepoints=*/0);
    expect_true(!strict_none.has_value(), "strict button match rejects extra chars");
    const auto relaxed_hit = find_ocr_button_label(sentence_only, {"确定"}, /*max_extra_codepoints=*/2);
    expect_true(relaxed_hit.has_value() && relaxed_hit->text == "立即确定",
                "relaxed button match skips sentence with punct and picks short button");

    const auto texts = extract_ocr_texts(h1.value);
    expect_true(texts.size() == 3u, "extract_ocr_texts keeps all non-empty hits");

    // 换帧后 OCR 缓存自动失效，重新触发 provider。
    (void)fp.reset_for_frame(f2, 2u);
    expect_true(fp.active_ocr_count() == 0u, "new frame clears active OCR slots");
    const auto f2_ocr = fp.get_ocr_roi(ocr, roi);
    expect_true(f2_ocr.ok() && ocr.calls == 3, "new frame triggers fresh OCR call");

    // 超过软上限（32 槽）的单帧多 ROI 查询后换帧，验证收缩多余空闲尾槽后新帧仍正常工作。
    for (int i = 0; i < 40; ++i) {
        const auto many_res = fp.get_ocr_roi(ocr, Rect{i * 20, 10, 16, 16});
        expect_true(many_res.ok(), "high-cardinality OCR ROI query succeeds");
    }
    expect_true(fp.active_ocr_count() == 41u, "41 distinct OCR ROIs cached in frame 2");
    (void)fp.reset_for_frame(f1, 3u);
    expect_true(fp.active_ocr_count() == 0u, "frame 3 clears and trims excess OCR slots");
    const auto f3_btn = find_ocr_button_label_roi(fp, &ocr, roi, {"知道了"});
    expect_true(f3_btn.ok() && f3_btn.value.has_value(), "pointer overload find_ocr_button_label_roi works");

    // 显式错误处理与不吞异常。
    MockOcrProvider* null_ocr = nullptr;
    const auto null_res = fp.get_ocr_roi(null_ocr, roi);
    expect_true(!null_res.ok() && null_res.code == ErrorCode::EnvRuntimeUnavailable,
                "null OCR provider returns EnvRuntimeUnavailable");
    const auto oob_res = fp.get_ocr_roi(ocr, Rect{2000, 2000, 100, 100});
    expect_true(!oob_res.ok() && oob_res.code == ErrorCode::PerceptionOcrFailed,
                "out-of-bounds ROI returns PerceptionOcrFailed");

    MockOcrProvider throwing_ocr;
    throwing_ocr.should_throw = true;
    bool caught = false;
    try {
        const auto thrown_res = ocr_roi(throwing_ocr, f2, roi);
        expect_true(!thrown_res.ok(), "unreachable when mock throws");
    } catch (const std::runtime_error&) {
        caught = true;
    }
    expect_true(caught, "ocr_roi does not swallow exceptions from provider");
}

void test_structured_perception_slots() {
    using namespace petit;
    using namespace petit::perception;

    auto buf = make_solid_bgr(640, 360, 1u, 2u, 3u);
    const ImageView f1(buf.data(), 640, 360, 3);
    FramePerception fp;
    (void)fp.reset_for_frame(f1, 10u);

    int dlg_runs = 0;
    int ovl_runs = 0;
    int hud_runs = 0;
    int tool_runs = 0;
    int food_runs = 0;

    const auto& d1 = fp.get_or_compute_dialogue([&](const ImageView& v) {
        ++dlg_runs;
        DialoguePerception p{};
        p.has_cream_bubble = !v.empty();
        p.advance_pt = Point{640, 620};
        return p;
    });
    const auto& d2 = fp.get_or_compute_dialogue([&](const ImageView&) {
        ++dlg_runs;
        return DialoguePerception{};
    });
    expect_true(dlg_runs == 1 && d1.has_cream_bubble && d2.advance_pt == Point{640, 620},
                "dialogue slot computed once per frame");

    const auto& o1 = fp.get_or_compute_overlay([&]() {
        ++ovl_runs;
        OverlayPerception p{};
        p.incoming_call_detected = true;
        p.detected_kind = "incoming_call";
        return p;
    });
    const auto& o2 = fp.get_or_compute_overlay([&]() {
        ++ovl_runs;
        return OverlayPerception{};
    });
    expect_true(ovl_runs == 1 && o1.incoming_call_detected && &o2 == &o1,
                "overlay slot computed once per frame");

    const auto& h1 = fp.get_or_compute_hud([&]() {
        ++hud_runs;
        HudPerception p{};
        p.is_main_world_hud = true;
        p.matched_hud_label = "活动中心";
        return p;
    });
    const auto& h2 = fp.get_or_compute_hud([&]() {
        ++hud_runs;
        return HudPerception{};
    });
    expect_true(hud_runs == 1 && h1.is_main_world_hud && &h2 == &h1,
                "hud slot computed once per frame");

    const auto& t1 = fp.get_or_compute_tool([&]() {
        ++tool_runs;
        ToolPerception p{};
        p.axe_ready = true;
        return p;
    });
    const auto& t2 = fp.get_or_compute_tool([&]() {
        ++tool_runs;
        return ToolPerception{};
    });
    expect_true(tool_runs == 1 && t1.axe_ready && &t2 == &t1,
                "tool slot computed once per frame");

    const auto& fo1 = fp.get_or_compute_food([&]() {
        ++food_runs;
        FoodPerception p{};
        p.hunger_zero = true;
        return p;
    });
    const auto& fo2 = fp.get_or_compute_food([&]() {
        ++food_runs;
        return FoodPerception{};
    });
    expect_true(food_runs == 1 && fo1.hunger_zero && &fo2 == &fo1,
                "food slot computed once per frame");
    expect_true(fp.stats().slot_cache_misses == 5u && fp.stats().slot_cache_hits == 5u,
                "structured slot hit/miss stats exact");

    // 换帧后全部 5 个结构化槽位失效。
    (void)fp.reset_for_frame(f1, 11u);
    expect_true(!fp.cached_dialogue().has_value() && !fp.cached_overlay().has_value() &&
                    !fp.cached_hud().has_value() && !fp.cached_tool().has_value() &&
                    !fp.cached_food().has_value(),
                "all 5 structured slots cleared on frame change");
}

void test_ui_lexicon_builtin_and_battle_pass() {
    using namespace petit::perception;

    const UiLexicon& lex = default_ui_lexicon();

    // 1. 月卡词表：匹配严格福利标题与领取提示，严防裸 "种星月卡"/"季卡" 推广页误触发。
    expect_true(lex.is_monthly_card_overlay({"种星月卡每日福利", "剩余20天"}),
                "monthly card strict title matched");
    expect_true(lex.is_monthly_card_overlay({"季卡每日赠礼"}),
                "season card strict title matched");
    expect_true(lex.is_monthly_card_overlay({"点击任意处领取奖励"}),
                "monthly card claim prompt matched");
    expect_true(!lex.is_monthly_card_overlay({"种星月卡", "尊享特权"}),
                "bare monthly card promo rejected");
    expect_true(lex.is_safe_monthly_card_overlay({"种星月卡每日福利", "点击空白处领取奖励"}),
                "safe monthly card overlay allowed");
    expect_true(!lex.is_safe_monthly_card_overlay({"种星月卡每日福利", "立即续费", "¥30"}),
                "monthly card with payment keywords blocked");

    // 2. 通行证 / 战令词表：免费安全放行 vs 付费开通/解锁/进阶/充值严格拦截。
    const auto bp_free = lex.evaluate_battle_pass({"星光通行证", "基础奖励", "免费领取"});
    expect_true(bp_free.is_battle_pass && bp_free.has_free_claim && !bp_free.blocked_by_pay_forbid &&
                    bp_free.safe_to_claim(),
                "free battle pass safely allowed");

    const auto bp_free_ji = lex.evaluate_battle_pass({"星海纪行", "一键领取"});
    expect_true(bp_free_ji.safe_to_claim(), "free battle pass '星海纪行' + '一键领取' allowed");

    const auto bp_pay_unlock = lex.evaluate_battle_pass({"星光通行证", "免费领取", "解锁进阶版"});
    expect_true(bp_pay_unlock.is_battle_pass && bp_pay_unlock.blocked_by_pay_forbid &&
                    !bp_pay_unlock.safe_to_claim(),
                "battle pass with '解锁进阶版' strictly blocked");

    const auto bp_pay_open = lex.evaluate_battle_pass({"赛季战令", "立即开通", "¥68"});
    expect_true(bp_pay_open.blocked_by_pay_forbid && !bp_pay_open.safe_to_claim(),
                "battle pass with '立即开通' / '¥68' strictly blocked");

    const auto bp_pay_usd = lex.evaluate_battle_pass({"通行证", "免费领取", "USD 9.99"});
    expect_true(bp_pay_usd.blocked_by_pay_forbid && !bp_pay_usd.safe_to_claim(),
                "battle pass with ASCII uppercase USD strictly blocked (case-insensitive)");

    const auto bp_pay_lvl = lex.evaluate_battle_pass({"星海通行证", "购买等级"});
    expect_true(bp_pay_lvl.blocked_by_pay_forbid && !bp_pay_lvl.safe_to_claim(),
                "battle pass with '购买等级' strictly blocked");

    expect_true(lex.is_battle_pass_button_safe("一键领取"), "safe battle pass button '一键领取' allowed");
    expect_true(lex.is_battle_pass_button_safe(" 免费领取 "), "safe battle pass button '免费领取' allowed");
    expect_true(!lex.is_battle_pass_button_safe("开通进阶版"), "pay button '开通进阶版' blocked");
    expect_true(!lex.is_battle_pass_button_safe("解锁通行证"), "pay button '解锁通行证' blocked");
    expect_true(!lex.is_battle_pass_button_safe("充值领取"), "pay button '充值领取' blocked");

    // 3. 主世界右上角 HUD 词表（合并 3 份分散定义 + 覆盖态排除词）。
    expect_true(lex.is_top_right_hud({"活动中心", "星海唤舟"}), "HUD matches 活动中心/星海唤舟");
    expect_true(lex.is_top_right_hud({"星球建设", "沐雪季"}), "HUD matches 星球建设/沐雪季");
    expect_true(!lex.is_top_right_hud({"沐雪季生物"}, /*reject_blocking=*/true),
                "HUD rejects encyclopedia season filter '沐雪季生物'");
    expect_true(!lex.is_top_right_hud({"繁花季生物", "沐雪季"}, /*reject_blocking=*/true),
                "HUD rejects generic season filter '繁花季生物' even when '沐雪季' is also present");
    expect_true(!lex.is_top_right_hud({"万象收藏", "沐雪季"}, /*reject_blocking=*/true),
                "HUD rejects frame containing encyclopedia title '万象收藏'");
    expect_true(!lex.is_top_right_hud({"萬象收藏", "沐雪季"}, /*reject_blocking=*/true),
                "HUD rejects frame containing traditional encyclopedia title '萬象收藏'");
    expect_true(lex.is_top_right_hud({"背包", "回家"}), "HUD matches 背包/回家");
    expect_true(!lex.is_top_right_hud({"背包", "关闭"}, /*reject_blocking=*/true),
                "HUD rejects frame when blocking word '关闭' is present");
    expect_true(!lex.is_top_right_hud({"星湾", "跳過"}, /*reject_blocking=*/true),
                "HUD rejects frame when traditional '跳過' is present");
    expect_true(lex.is_top_right_hud({"背包", "关闭"}, /*reject_blocking=*/false),
                "HUD allows bypass of blocking rejection when explicitly disabled");
    // 3b. 逐框匹配防跨框无分隔符拼接产生伪阻挡词（如「活动开关」+「闭幕」拼出「关闭」或「返」+「回家」拼出「返回」）。
    expect_true(lex.is_top_right_hud({"活动开关", "闭幕倒计时", "星湾"}, /*reject_blocking=*/true),
                "HUD blocks per-box only: cross-box '开关'+'闭幕' must not form false blocking '关闭'");
    expect_true(lex.is_top_right_hud({"返", "回家"}, /*reject_blocking=*/true),
                "HUD blocks per-box only: cross-box '返'+'回家' must not form false blocking '返回'");
    // 3c. 季节词与常驻核心词清晰分层：热更清空季节词后常驻核心主世界词依然全量生效。
    {
        UiLexicon no_season;
        const auto rep = no_season.load_overrides_json(R"({"replace":true,"top_right_hud_seasonal":[]})");
        expect_true(rep.ok(), "clearing seasonal HUD words succeeds");
        expect_true(!no_season.is_top_right_hud({"沐雪季"}), "cleared seasonal word no longer matches");
        expect_true(no_season.is_top_right_hud({"活动中心"}) &&
                        no_season.is_top_right_hud({"络米足迹"}) &&
                        no_season.is_top_right_hud({"星球建设"}) &&
                        no_season.is_top_right_hud({"星海唤舟"}) &&
                        no_season.is_top_right_hud({"街市导览"}) &&
                        no_season.is_top_right_hud({"回家"}),
                    "permanent core HUD words stay valid across season rotation");
    }
    // 3d. 工具抽屉词组收敛至 UiLexicon，繁简体自动去重计数。
    std::string first_tool;
    expect_true(lex.count_distinct_matches({"灑水桶", "捕蟲網", "洒水桶"}, LexiconCategory::ToolDrawerItems, &first_tool) == 2u &&
                    !first_tool.empty(),
                "ToolDrawerItems counts distinct normalized traditional/simplified tools");

    // 4. 背包满 / 工具耐久损坏 / 无鱼饵（含砍树独有词 "行囊已满"）。
    expect_true(lex.is_bag_full({"背包已满"}), "bag full matches 背包已满");
    expect_true(lex.is_bag_full({"提示：行囊已满，请先清理"}), "bag full matches woodcutting 行囊已满");
    expect_true(lex.is_tool_broken({"鱼竿损坏"}), "tool broken matches 鱼竿损坏");
    expect_true(lex.is_tool_broken({"当前工具耐久不足"}), "tool broken matches 工具耐久/耐久不足");
    expect_true(lex.is_tool_broken({"镐斧损坏"}), "tool broken matches 镐斧损坏");
    expect_true(lex.is_no_bait({"鱼饵不足"}) && lex.is_no_bait({"没有鱼饵"}), "no bait matches");
    expect_true(lex.is_bag_or_tool_stop({"行囊已满"}) &&
                    lex.is_bag_or_tool_stop({"工具耐久"}) &&
                    lex.is_bag_or_tool_stop({"没有鱼饵"}),
                "combined is_bag_or_tool_stop covers all 3 categories");

    // 5. 教学/确认弹窗、面板关闭禁词（不含「消耗」）、好友总结/来电与敏感对话黑名单。
    expect_true(lex.is_guide_modal_button(" 学会了 "), "guide strict button 学会了");
    expect_true(lex.is_guide_modal_button("知道了"), "guide strict button 知道了");
    expect_true(!lex.is_guide_modal_button("好的", /*has_guide_context=*/false),
                "guide button 好的 requires guide context");
    expect_true(lex.is_guide_modal_button("好的", /*has_guide_context=*/true),
                "guide button 好的 allowed with guide context");
    expect_true(lex.has_guide_modal_context({"什么是紧绷红线"}), "guide context detected");

    expect_true(!lex.has_panel_close_forbid({"背包", "消耗品", "装备"}),
                "panel close forbid does NOT false-positive on 消耗品 tab");
    expect_true(lex.has_panel_close_forbid({"购买礼包 ¥6"}), "panel close forbid blocks payment");
    expect_true(lex.has_payment_or_forbid_risk({"消耗 100 星石"}), "general overlay forbid blocks 消耗");
    expect_true(lex.has_payment_or_forbid_risk({"直购礼包"}) &&
                    lex.has_payment_or_forbid_risk({"付费解锁"}) &&
                    lex.has_payment_or_forbid_risk({"RMB 30"}) &&
                    lex.has_payment_or_forbid_risk({"$4.99"}),
                "general overlay forbid covers 付费/直购/RMB/$");
    expect_true(!lex.is_safe_monthly_card_overlay({"种星月卡每日福利", "直购特惠"}),
                "monthly card blocked by newly synced 直购 keyword");
    expect_true(lex.has_exit_forbid({"确定退出游戏"}), "exit forbid detected");
    for (const char* kw : {"退出账号", "退出登录", "登出", "注销", "切换账号"}) {
        const std::vector<std::string> sample{kw};
        expect_true(lex.has_exit_forbid(sample), "exit forbid covers account logout keyword");
        expect_true(lex.has_payment_or_forbid_risk(sample), "overlay forbid covers account logout keyword");
        expect_true(lex.has_panel_close_forbid(sample), "panel close forbid covers account logout keyword");
    }

    expect_true(lex.is_friend_summary({"好友互动总结", "难忘的互动记录"}), "friend summary matched");
    expect_true(lex.is_incoming_call({"友邻来电"}), "incoming call matched");

    const auto blk_default = lex.match_dialogue_blacklist({"·去星空街市！"});
    expect_true(blk_default.has_value() && *blk_default == "去星空街市",
                "dialogue blacklist strips punctuation and matches default word");
    const auto blk_custom = lex.match_dialogue_blacklist({"确认重建家园？"}, false, "删除，重建家园");
    expect_true(blk_custom.has_value() && *blk_custom == "重建家园",
                "dialogue blacklist matches custom keyword list");

    // 6. 过饱确认与取消扩充词表（繁简/英文全覆盖，且「否」「no」严格整词防误命中「是否食用」「normal」）。
    for (const char* kw : {"已经很饱", "已經很飽", "太饱", "太飽", "吃不下", "不需要吃",
                           "效果覆盖", "效果覆蓋", "体力充沛", "體力充沛", "精力充沛"}) {
        const std::string msg = std::string("overeat confirm covers ") + kw;
        expect_true(lex.is_overeat_confirm({kw}), msg.c_str());
    }
    for (const char* kw : {"算了", "不了", "暂不", "暫不", "不吃", "不食用", "否",
                           "关闭", "關閉", "返回", "no", "NO", "not now", "Not Now"}) {
        const std::string msg = std::string("overeat cancel covers ") + kw;
        expect_true(lex.is_overeat_cancel(kw), msg.c_str());
    }
    expect_true(!lex.is_overeat_cancel("是否食用") && !lex.is_overeat_cancel("是否继续食用") &&
                    !lex.is_overeat_cancel("normal") && !lex.is_overeat_cancel("cannot"),
                "overeat cancel short words '否'/'no' never false-match prompt sentences");
}

void test_ui_lexicon_json_overrides() {
    using namespace petit;
    using namespace petit::perception;

    UiLexicon lex;
    expect_true(!lex.evaluate_battle_pass({"星旅巡礼手册", "免费领奖"}).safe_to_claim(),
                "custom battle pass terms not matched before JSON override");

    const std::string json_override = R"({
        "version": 1,
        "unknown_future_key": ["ignored"],
        "battle_pass_titles": ["星旅巡礼手册", "星光通行证"],
        "battle_pass_free_claims": ["免费领奖"],
        "battle_pass_pay_forbid": ["解锁典藏礼盒", "星愿进阶"],
        "top_right_hud": ["星海巡游"],
        "bag_full": ["储物格已满"],
        "tool_broken": ["伐木斧已报废"]
    })";
    const auto loaded = lex.load_overrides_json(json_override);
    expect_true(loaded.ok(), "load_overrides_json succeeds");
    // "星光通行证" 已在内建词表中应被去重，因此实际新增应为 7 条。
    expect_true(loaded.value == 7u && lex.override_count() == 7u,
                "load_overrides_json deduplicates existing builtin terms");

    const auto bp_custom_free = lex.evaluate_battle_pass({"星旅巡礼手册", "免费领奖"});
    expect_true(bp_custom_free.safe_to_claim(), "JSON appended free battle pass allowed");

    const auto bp_custom_pay = lex.evaluate_battle_pass({"星旅巡礼手册", "免费领奖", "星愿进阶"});
    expect_true(bp_custom_pay.blocked_by_pay_forbid && !bp_custom_pay.safe_to_claim(),
                "JSON appended pay forbid keyword strictly blocks battle pass");

    // 验证外部 JSON 绝对不能删除或削弱内建付费禁点黑名单。
    const auto bp_builtin_pay = lex.evaluate_battle_pass({"星旅巡礼手册", "免费领奖", "立即开通"});
    expect_true(bp_builtin_pay.blocked_by_pay_forbid && !bp_builtin_pay.safe_to_claim(),
                "builtin pay forbid remains active after JSON override");

    expect_true(lex.is_top_right_hud({"星海巡游"}), "JSON appended top_right_hud matched");
    expect_true(lex.is_bag_full({"储物格已满"}), "JSON appended bag_full matched");
    expect_true(lex.is_tool_broken({"伐木斧已报废"}), "JSON appended tool_broken matched");

    // 兼容 "categories" 嵌套格式覆盖加载。
    const auto nested_loaded = lex.load_overrides_json(
        R"({"categories":{"monthly_card_titles":["星光月卡每日福利"],"no_bait":["诱饵已耗尽"]}})");
    expect_true(nested_loaded.ok() && nested_loaded.value == 2u, "load_overrides_json loads nested categories");
    expect_true(lex.is_safe_monthly_card_overlay({"星光月卡每日福利"}),
                "nested-appended monthly card title matched");
    expect_true(lex.is_no_bait({"诱饵已耗尽"}), "nested-appended no_bait matched");

    // reset_overrides 恢复纯内建词表。
    lex.reset_overrides();
    expect_true(lex.override_count() == 0u, "reset_overrides clears override_count");
    expect_true(!lex.is_top_right_hud({"星海巡游"}), "reset_overrides drops appended words");
    expect_true(lex.is_top_right_hud({"活动中心"}), "reset_overrides keeps builtin words");

    // 错误处理验证：畸形 JSON 与非法类型。
    const auto bad_json = lex.load_overrides_json("{invalid json");
    expect_true(!bad_json.ok() && bad_json.code == ErrorCode::TaskInvalidConfig,
                "malformed override json returns TaskInvalidConfig");

    const auto bad_type = lex.load_overrides_json(R"({"battle_pass_titles": "not_an_array"})");
    expect_true(!bad_type.ok() && bad_type.code == ErrorCode::TaskInvalidConfig,
                "non-array category value returns TaskInvalidConfig");

    // 原子性回归验证：前半段合法、后半段非法时整批拒绝且零脏写入。
    UiLexicon atomic_lex;
    const std::string partial_invalid = R"({
        "bag_full": ["临时储物格已满"],
        "tool_broken": "not_an_array"
    })";
    const auto atomic_res = atomic_lex.load_overrides_json(partial_invalid);
    expect_true(!atomic_res.ok() && atomic_res.code == ErrorCode::TaskInvalidConfig,
                "partial invalid override json rejected with TaskInvalidConfig");
    expect_true(atomic_lex.override_count() == 0u,
                "rejected override json leaves override_count untouched");
    expect_true(!atomic_lex.is_bag_full({"临时储物格已满"}),
                "rejected override json leaves zero dirty writes");

    // 同时含顶层分类键与 "categories" 嵌套对象时合并生效，不静默丢弃顶层键。
    const std::string mixed_json = R"({
        "bag_full": ["顶层行囊满"],
        "categories": {
            "tool_broken": ["嵌套工具损毁"]
        }
    })";
    const auto mixed_res = atomic_lex.load_overrides_json(mixed_json);
    expect_true(mixed_res.ok() && mixed_res.value == 2u,
                "mixed top-level and categories override json merges both");
    expect_true(atomic_lex.is_bag_full({"顶层行囊满"}) && atomic_lex.is_tool_broken({"嵌套工具损毁"}),
                "mixed top-level and categories terms both active");
}

} // namespace

int main() {
    test_lazy_evaluation_and_empty_frame();
    test_resize_area_cache_and_buffer_reuse();
    test_ocr_roi_cache_and_utils();
    test_structured_perception_slots();
    test_ui_lexicon_builtin_and_battle_pass();
    test_ui_lexicon_json_overrides();

    if (g_failures > 0) {
        std::cerr << "[SUMMARY] test_m2_perception_cache FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_m2_perception_cache PASSED\n";
    return 0;
}
