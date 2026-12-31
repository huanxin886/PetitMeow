#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/image.hpp"
#include "petit/pond.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "tasks/fishing/pond/pond_inner_bank.hpp"
#include "tasks/fishing/pond/pond_patrol_jump.hpp"
#include "tasks/fishing/pond/pond_session.hpp"
#include "tasks/fishing/pond_cast_audit.hpp"
#include "tasks/fishing/pond_stall_watchdog.hpp"

using namespace petit;

namespace {

int g_failed = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failed;
    }
}

Image make_vertical_white_line_mask(int w, int h, int wl_x, int half_w = 4) {
    Image m(w, h, 1, 0);
    const int x0 = std::max(0, wl_x - half_w);
    const int x1 = std::min(w - 1, wl_x + half_w);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = m.row(y);
        for (int x = x0; x <= x1; ++x) {
            row[x] = 255;
        }
    }
    return m;
}

void test_measure_dx() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const double dx = measure_dx_to_white_line_720(Point{480, 350}, Point{640, 420}, 1.0, wl.view(), Size{1280, 720});
    check(dx >= 155.0 && dx <= 165.0, "measure_dx_to_white_line_720 near 160px");
}

void test_side_level_band() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const Point feet{640, 420};
    check(is_wl_side_level_band_reachable_720(Point{400, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band allows mid-bank <=300px");
    check(!is_wl_side_level_band_reachable_720(Point{300, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks >300px");
    check(!is_wl_side_level_band_reachable_720(Point{880, 360}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks opposite side");
    check(!is_wl_side_level_band_reachable_720(Point{500, 240}, feet, 1.0, 265.0, -1, true, wl.view(), Size{1280, 720}),
          "side_level_band blocks cy<285");
}

void test_ahead_near_bank() {
    const Image wl = make_vertical_white_line_mask(1280, 720, 640);
    const Point feet{640, 420};
    check(is_ahead_near_bank_fish_720(Point{500, 190}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank covers upper band");
    check(is_ahead_near_bank_fish_720(Point{425, 255}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank covers oblique band");
    check(!is_ahead_near_bank_fish_720(Point{500, 120}, feet, 1.0, 250.0, -1, true, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank blocks cy=120");
    check(!is_ahead_near_bank_fish_720(Point{500, 190}, feet, 1.0, 250.0, -1, false, wl.view(), Size{1280, 720}, 265.0),
          "ahead_near_bank blocks non-single-shore");
}

void test_corner_turn_guard() {
    PondCornerTurnGuard g;
    check(g.evaluate(10.0, 1) == PondCornerTurnBlockReason::Allowed, "initial turn allowed");
    g.record_turn(10.0, 1);
    check(g.evaluate(12.0, -1) == PondCornerTurnBlockReason::BounceReversed, "reverse within 7.5s blocked");
    check(g.evaluate(12.0, 1) == PondCornerTurnBlockReason::Allowed, "same sign allowed");
    g.record_turn(12.0, 1);
    g.record_turn(14.0, 1);
    check(g.evaluate(15.0, 1) == PondCornerTurnBlockReason::BurstWindowLimit, "burst >=3 within 12s blocked");

    g.reset_all();
    g.record_180_flip(20.0);
    check(g.evaluate(21.0, 1) == PondCornerTurnBlockReason::PostFlipCooldown, "post-flip cooldown blocks");
    check(g.evaluate(22.0, 1) == PondCornerTurnBlockReason::Allowed, "after cooldown allowed");
}

void test_corner_straight_reset() {
    PondCornerTurnGuard g;
    g.record_turn(10.0, 1);
    check(!g.observe_straight_aligned(11.0, 10.0), "1st straight frame insufficient");
    check(!g.observe_straight_aligned(11.5, 10.0), "age <1.8s insufficient");
    check(g.observe_straight_aligned(12.0, 10.0), "2+ frames & >=1.8s resets reverse lock");
    check(g.evaluate(12.1, -1) == PondCornerTurnBlockReason::Allowed, "reverse unlocked after straight reset");
}

void test_clamp_large_turn_water_normal() {
    constexpr double kPi = std::numbers::pi;
    constexpr double kDeg = kPi / 180.0;
    // 1. 正常沿直岸（heading=-90° 向上，水在右侧 water_normal=0°），沿岸后撤角 +70° 与 +90° 必须钳制到 +35° 防止倒跑。
    const double c70 = clamp_pond_large_turn_to_water_normal(70.0 * kDeg, -90.0 * kDeg, +1, 130.0);
    check(std::abs(std::remainder(c70 - 35.0 * kDeg, 2.0 * kPi)) < 1e-6,
          "coastal backward turn +70 deg must clamp to water_normal+35");
    const double c90 = clamp_pond_large_turn_to_water_normal(90.0 * kDeg, -90.0 * kDeg, +1, 160.0);
    check(std::abs(std::remainder(c90 - 35.0 * kDeg, 2.0 * kPi)) < 1e-6,
          "coastal backward turn +90 deg must clamp to water_normal+35");

    // 2. Run 24 实录回归：90° 拐角转镜后旧 heading=0°（水侧法线=+90° 朝下），真鱼在屏幕前上方 -127°（|rel_deg|=143° > 95°），
    //    绝不可强行掰向 +125° 背离真鱼，必须保留原始 fish_turn_ang 直接面向真鱼。
    const double front_fish = -127.0 * kDeg;
    const double kept = clamp_pond_large_turn_to_water_normal(front_fish, 0.0, +1, 143.0);
    check(std::abs(std::remainder(kept - front_fish, 2.0 * kPi)) < 1e-6,
          "opposite-hemisphere fish after 90-deg corner turn must NOT be clamped away from fish");
}

class PondTestClock final : public IClock {
public:
    double t = 100.0;
    std::vector<double> sleeps;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        sleeps.push_back(s);
        t += s;
    }
};

class PondRecordingTouch final : public ITouchBackend {
public:
    std::vector<Point> clicks;
    std::vector<int> key_clicks;
    int downs = 0;
    int ups = 0;
    bool allow_touch = true;
    bool touch_down(int, int, int, int) override { ++downs; return allow_touch; }
    bool touch_move(int, int, int, int) override { return allow_touch; }
    bool touch_up(int) override { ++ups; return allow_touch; }
    bool click(int x, int y, int, int) override { clicks.push_back({x, y}); return allow_touch; }
    bool click_key(int keycode) override { key_clicks.push_back(keycode); return allow_touch; }
    bool swipe(int, int, int, int, int, int, int) override { return allow_touch; }
};

class PondStubHud final : public IHudProbe {
public:
    bool idle = true;
    bool rod = true;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return idle; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return rod; }
};

class PondStubOcr final : public IOcrProvider {
public:
    std::vector<OcrHit> hits;
    int calls = 0;
    std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
        ++calls;
        return hits;
    }
};

void draw_filled_ellipse_p1(Image& img, int cx, int cy, int rx, int ry,
                            std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    for (int y = cy - ry; y <= cy + ry; ++y) {
        if (y < 0 || y >= img.height()) continue;
        std::uint8_t* row = img.row(y);
        for (int x = cx - rx; x <= cx + rx; ++x) {
            if (x < 0 || x >= img.width()) continue;
            const double dx = static_cast<double>(x - cx) / static_cast<double>(std::max(1, rx));
            const double dy = static_cast<double>(y - cy) / static_cast<double>(std::max(1, ry));
            if (dx * dx + dy * dy <= 1.0) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    }
}

Image make_visit_request_frame(int width = 1280, int height = 720) {
    Image frame(width, height, 3);
    frame.fill_bgr(90, 140, 80);
    const double sx = static_cast<double>(width) / 1280.0;
    const double sy = static_cast<double>(height) / 720.0;
    const int left = static_cast<int>(std::lround(873.0 * sx));
    const int right = static_cast<int>(std::lround(1277.0 * sx));
    const int top = static_cast<int>(std::lround(147.0 * sy));
    const int bottom = static_cast<int>(std::lround(253.0 * sy));
    frame.fill_rect_bgr(Rect{left, top, right - left, bottom - top}, 214, 233, 232);
    const int rx = std::max(3, static_cast<int>(std::lround(30.0 * sx)));
    const int ry = std::max(3, static_cast<int>(std::lround(30.0 * sy)));
    draw_filled_ellipse_p1(frame, static_cast<int>(std::lround(1163.0 * sx)),
                           static_cast<int>(std::lround(200.0 * sy)), rx, ry, 184, 175, 163);
    draw_filled_ellipse_p1(frame, static_cast<int>(std::lround(1237.0 * sx)),
                           static_cast<int>(std::lround(200.0 * sy)), rx, ry, 92, 192, 226);
    return frame;
}

void test_pr1630_patrol_jump_state_and_touch_guard() {
    using namespace pond_internal;

    // 1. 仅标准白线寻路且显式开启 auto_jump 才启用（默认关闭）。
    const auto def_cfg = PondFishingConfig::from_json(R"({})");
    check(!def_cfg.fishing.auto_jump, "#1630 auto_jump defaults to false");
    check(!is_pond_patrol_jump_enabled(def_cfg, false, false), "#1630 disabled by default");

    auto on_cfg = PondFishingConfig::from_json(R"({"auto_jump":true})");
    check(is_pond_patrol_jump_enabled(on_cfg, false, false), "#1630 enabled on standard white_line");
    check(!is_pond_patrol_jump_enabled(on_cfg, true, false), "#1630 disabled on inner_bank");
    check(!is_pond_patrol_jump_enabled(on_cfg, false, true), "#1630 disabled on water_edge");
    on_cfg.patrol_source = "white_line_legacy";
    check(!is_pond_patrol_jump_enabled(on_cfg, false, false), "#1630 disabled on white_line_legacy");

    // 2. 状态机：首次提示即触发；落地窗内不重检；2 帧连续对齐接续 vs 2.5s 超时；直行 2.5s 有限补跳 1 次；
    //    终点无推进闪烁不重武装，直行期间连续 2 帧消失才重武装。
    PondPatrolJumpState js{};
    js.enabled = true;
    check(js.observe(true, 10.0, false, 0), "#1630 first prompt triggers");

    CoordMapper mapper(1280, 720);
    PondTestClock clk;
    clk.t = 10.0;
    PondRecordingTouch tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    VirtualJoystick stick(tg, mapper, clk);
    TaskContext ctx{};
    ctx.clock = &clk;
    ctx.touch = &tg;
    ctx.mapper = &mapper;

    const double kHeadingForward = -VirtualJoystick::kPi / 2.0;
    check(js.execute_jump_forward(ctx, stick, kHeadingForward), "#1630 pure-touch jump succeeds");
    const double t_jump = js.last_jump_at_s;
    check(js.consumed && js.recovering && !js.retried, "#1630 state after first jump");
    check(!stick.is_move_held(), "#1630 releases joystick after 0.35s forward jump");
    check(js.in_hud_grace_window(t_jump + 1.0), "#1630 inside 2.5s HUD grace window");
    check(!js.in_hud_grace_window(t_jump + 2.55), "#1630 HUD grace expires at 2.5s");

    // 落地前 (<1.0s) 即使识别到白线也继续等待；>=1.0s 连续 2 帧对齐 <=40° 才完成接续。
    check(js.evaluate_landing(true, false, 5.0, t_jump + 0.8) == PondJumpLandingStatus::Waiting,
          "#1630 waits during first 1.0s landing window");
    check(js.evaluate_landing(true, false, 10.0, t_jump + 1.05) == PondJumpLandingStatus::Waiting,
          "#1630 needs 2 aligned frames to rejoin");
    check(js.evaluate_landing(true, false, 12.0, t_jump + 1.15) == PondJumpLandingStatus::Rejoined,
          "#1630 rejoins on 2nd aligned frame");
    check(!js.recovering, "#1630 clears recovering on rejoin");

    // 终点等待期间无直行推进，提示闪烁 2 帧也不得重武装。
    check(!js.observe(false, t_jump + 1.4, false, 0), "#1630 no rearm without advance");
    check(!js.observe(false, t_jump + 1.6, false, 0), "#1630 still consumed without advance");
    check(js.consumed, "#1630 consumed persists when not advancing");

    // 沿直道白线推进且提示持续 >= 2.5s，最多补跳 1 次。
    js.mark_straight_advance(t_jump + 2.45);
    check(!js.observe(true, t_jump + 2.55, false, 0), "#1630 retry needs 2 consecutive visible frames");
    js.mark_straight_advance(t_jump + 2.65);
    check(js.observe(true, t_jump + 2.75, false, 0), "#1630 retry fires after 2.5s + 2 visible frames");
    clk.t = t_jump + 2.75;
    check(js.execute_jump_forward(ctx, stick, kHeadingForward), "#1630 retry jump succeeds");
    const double t_retry = js.last_jump_at_s;
    check(js.retried && js.recovering, "#1630 marks retried on second jump");
    check(js.evaluate_landing(false, true, 180.0, t_retry + 2.55) == PondJumpLandingStatus::TimedOut,
          "#1630 times out after 2.5s when white line missing");
    // 已补跳一次后，同一常驻提示不再第 3 跳。
    js.mark_straight_advance(t_retry + 5.0);
    check(!js.observe(true, t_retry + 5.1, false, 0), "#1630 blocks 3rd jump in same prompt episode");
    js.mark_straight_advance(t_retry + 5.2);
    check(!js.observe(true, t_retry + 5.3, false, 0), "#1630 still blocks 3rd jump");

    // 直行推进期间提示连续消失 2 帧才重武装（generation 变化或中断会清空计数）。
    js.mark_straight_advance(t_retry + 5.5);
    check(!js.observe(false, t_retry + 5.6, false, 0), "#1630 1st miss does not rearm");
    js.interrupt();
    js.mark_straight_advance(t_retry + 5.8);
    check(!js.observe(false, t_retry + 5.9, false, 0), "#1630 miss count reset by interrupt");
    check(js.consumed, "#1630 still consumed after 1 miss post-interrupt");
    js.mark_straight_advance(t_retry + 6.0);
    check(!js.observe(false, t_retry + 6.1, false, 0), "#1630 2nd consecutive miss rearms");
    check(!js.consumed && !js.retried, "#1630 rearmed after 2 consecutive misses");

    // 3. 路线资格与鱼影优先：有鱼影不跳；短直道丢线 (<2 帧) 可跳；>=2 帧丢线/转角/原地转不跳。
    PondJumpRouteQuery q{};
    q.status = RouteStatus::Follow;
    q.heading_err_deg = 4.0;
    q.preview_err_deg = 6.0;
    check(js.can_jump_on_route(q), "#1630 straight follow eligible");
    q.has_fish_candidate = true;
    check(!js.can_jump_on_route(q), "#1630 prioritizes fish over jump");
    q.has_fish_candidate = false;
    q.upcoming_corner = true;
    check(!js.can_jump_on_route(q), "#1630 blocks jump before corner");
    q.upcoming_corner = false;
    q.status = RouteStatus::Lost;
    q.last_seen_straight = true;
    q.lost_frames = 1;
    check(js.can_jump_on_route(q), "#1630 allows short straight gap jump");
    q.lost_frames = 2;
    check(!js.can_jump_on_route(q), "#1630 rejects long lost-line jump");
    q.status = RouteStatus::End;
    check(js.can_jump_on_route(q), "#1630 allows dead-end ledge jump");

    // 4. guard_pond_patrol_overlay 在 jump_recovering_grace=true 时等待 HUD 恢复而不累计 hidden_hud_miss_streak。
    PondStubHud hud;
    hud.idle = false;
    ctx.hud_probe = &hud;
    Image dark_frame(1280, 720, 3, 20);
    detail::PondPopupGuardState gstate{};
    for (int i = 0; i < 4; ++i) {
        const auto outcome = detail::guard_pond_patrol_overlay(
            ctx, stick, dark_frame.view(), gstate, true, nullptr, nullptr, nullptr,
            false, {}, /*jump_recovering_grace=*/true);
        check(outcome == detail::PondPopupGuardOutcome::Continue,
              "#1630 jump grace returns Continue on hidden HUD");
        check(gstate.hidden_hud_miss_streak == 0,
              "#1630 jump grace does not increment hidden_hud_miss_streak");
    }
    // 超过 2.5s 保护窗后恢复常规有界遮挡收敛。
    detail::PondPopupGuardOutcome last_out = detail::PondPopupGuardOutcome::Ok;
    for (int i = 0; i < 16; ++i) {
        last_out = detail::guard_pond_patrol_overlay(
            ctx, stick, dark_frame.view(), gstate, true, nullptr, nullptr, nullptr,
            false, {}, /*jump_recovering_grace=*/false);
        if (last_out == detail::PondPopupGuardOutcome::OverlayBlocked) break;
    }
    check(last_out == detail::PondPopupGuardOutcome::OverlayBlocked,
          "#1630 after grace window persistently hidden HUD reaches OverlayBlocked");
}

void test_pr1518_visit_request_detection_whitelist_and_guard() {
    // 1. 视觉检测：720p & 1080p 精准命中，干净背景与友邻来电返回 nullopt。
    const Image f720 = make_visit_request_frame(1280, 720);
    const auto hit720 = detect_visit_request(f720.view());
    check(hit720.has_value(), "#1518 detects 720p visit request capsule");
    if (hit720.has_value()) {
        check(std::abs(hit720->accept_point.x - 1237) <= 3 &&
                  std::abs(hit720->accept_point.y - 200) <= 3,
              "#1518 720p accept point near (1237,200)");
        check(std::abs(hit720->decline_point.x - 1163) <= 3 &&
                  std::abs(hit720->decline_point.y - 200) <= 3,
              "#1518 720p decline point near (1163,200)");
        check(hit720->nickname_box.w > 30 && hit720->nickname_box.h > 5,
              "#1518 720p nickname box non-empty");
    }

    const Image f1080 = make_visit_request_frame(1920, 1080);
    const auto hit1080 = detect_visit_request(f1080.view());
    check(hit1080.has_value() && hit1080->nickname_box.w > 60 && hit1080->nickname_box.h > 8,
          "#1518 scales cleanly to 1080p");

    Image clean(1280, 720, 3);
    clean.fill_bgr(90, 140, 80);
    check(!detect_visit_request(clean.view()).has_value(), "#1518 clean frame returns nullopt");

    // 友邻来电胶囊（红/绿钮）绝不可误判为拜访申请。
    Image call_frame(1280, 720, 3);
    call_frame.fill_bgr(100, 90, 40);
    call_frame.fill_rect_bgr(Rect{884, 120, 353, 82}, 232, 240, 246);
    draw_filled_ellipse_p1(call_frame, 1146, 160, 18, 18, 60, 68, 232);
    draw_filled_ellipse_p1(call_frame, 1204, 160, 18, 18, 60, 196, 120);
    check(!detect_visit_request(call_frame.view()).has_value(),
          "#1518 incoming friend call is not a visit request");

    // 2. 白名单规范化与精确匹配。
    const auto parsed = parse_visit_whitelist("小明; TestUser；小明;； alice ;  bob");
    check(parsed.size() == 4 && parsed[0] == "小明" && parsed[1] == "testuser" &&
              parsed[2] == "alice" && parsed[3] == "bob",
          "#1518 parses semicolon separators and deduplicates");
    check(parse_visit_whitelist(" ; ； ").empty(), "#1518 separators-only whitelist is empty");
    check(!has_visit_whitelist(" ; ； "), "#1518 has_visit_whitelist rejects separators-only");
    const auto comma_kept = parse_visit_whitelist("小明,TestUser Alice");
    check(comma_kept.size() == 1 && comma_kept[0] == "小明,testuseralice",
          "#1518 only semicolons split nicknames");
    check(match_visit_whitelist("Ｔｅｓｔ　Ｕｓｅｒ", "小明;testuser"),
          "#1518 normalizes full-width ASCII and spaces");
    check(!match_visit_whitelist("小明2", "小明"), "#1518 rejects substring/prefix mismatch");
    check(!match_visit_whitelist("", "小明") && !match_visit_whitelist("小明", ""),
          "#1518 empty nickname or whitelist never matches");

    // 3. JSON 配置解析默认值与校验。
    const auto cfg_def = PondFishingConfig::from_json(R"({})");
    check(!cfg_def.auto_accept_visit && cfg_def.visit_whitelist.empty(),
          "#1518 config defaults to off + empty whitelist");
    const auto cfg_ok = PondFishingConfig::from_json(
        R"({"auto_accept_visit":true,"visit_whitelist":"小明；TestUser"})");
    check(cfg_ok.error.empty() && cfg_ok.auto_accept_visit &&
              cfg_ok.visit_whitelist == "小明；TestUser",
          "#1518 parses auto_accept_visit and visit_whitelist");
    check(PondFishingConfig::from_json(R"({"auto_accept_visit":"yes"})").error == "invalid_auto_accept_visit",
          "#1518 rejects non-bool auto_accept_visit");
    check(PondFishingConfig::from_json(R"({"visit_whitelist":123})").error == "invalid_visit_whitelist",
          "#1518 rejects non-string visit_whitelist");

    // 4. 双帧确认、单次防重锁存、低置信/非白名单绝不点击、绝不日志泄密。
    CoordMapper mapper(1280, 720);
    PondTestClock clk;
    clk.t = 100.0;
    PondRecordingTouch tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    VirtualJoystick stick(tg, mapper, clk);
    PondStubHud hud;
    PondStubOcr ocr;
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.clock = &clk;
    ctx.touch = &tg;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    // 4a. 关闭开关或空白名单时完全不调用 OCR 也不点击。
    detail::PondPopupGuardState st{};
    ocr.hits = {{"小明", {960, 175, 80, 20}, 0.98}};
    check(detail::guard_pond_patrol_overlay(ctx, stick, f720.view(), st, true, nullptr, nullptr, nullptr,
                                            false, "小明") == detail::PondPopupGuardOutcome::Ok,
          "#1518 disabled switch skips check");
    check(detail::guard_pond_patrol_overlay(ctx, stick, f720.view(), st, true, nullptr, nullptr, nullptr,
                                            true, " ; ； ") == detail::PondPopupGuardOutcome::Ok,
          "#1518 empty whitelist skips check");
    check(ocr.calls == 0 && tb.clicks.empty(), "#1518 zero OCR and clicks when disabled/empty");

    // 4b. 置信度低于 0.85 或非白名单昵称绝不点击。
    ocr.hits = {{"小明", {960, 175, 80, 20}, 0.72}};
    check(detail::handle_pond_visit_request(ctx, f720.view(), st.visit_request, true, "小明", {}, 100.0) ==
              detail::PondVisitRequestStatus::Ignored,
          "#1518 low OCR confidence ignored");
    ocr.hits = {{"陌生人", {960, 175, 80, 20}, 0.99}};
    check(detail::handle_pond_visit_request(ctx, f720.view(), st.visit_request, true, "小明", {}, 101.2) ==
              detail::PondVisitRequestStatus::Ignored,
          "#1518 non-whitelisted nickname ignored");
    check(tb.clicks.empty(), "#1518 never clicks on low-confidence or stranger");

    // 4c. 白名单同一昵称连续两帧一致 -> 纯触控点击同意一次 -> 滞留期间锁存不重复点击 -> 隐私不打印昵称。
    ocr.hits = {{"小明", {960, 175, 80, 20}, 0.97}};
    clk.t = 110.0;
    check(detail::guard_pond_patrol_overlay(ctx, stick, f720.view(), st, true, nullptr, nullptr, nullptr,
                                            true, "小明；TestUser") == detail::PondPopupGuardOutcome::Ok,
          "#1518 1st matching frame stays pending");
    check(tb.clicks.empty(), "#1518 no click on 1st frame");
    clk.t = 111.2;
    check(detail::guard_pond_patrol_overlay(ctx, stick, f720.view(), st, true, nullptr, nullptr, nullptr,
                                            true, "小明；TestUser") == detail::PondPopupGuardOutcome::Continue,
          "#1518 2nd matching frame clicks approve and returns Continue");
    check(tb.clicks.size() == 1 && std::abs(tb.clicks[0].x - 1237) <= 3 && std::abs(tb.clicks[0].y - 200) <= 3,
          "#1518 pure-touch clicks gold accept button");
    for (const auto& line : logs) {
        check(line.find("小明") == std::string::npos, "#1518 logs never leak friend nickname");
    }
    clk.t = 112.8;
    check(detail::handle_pond_visit_request(ctx, f720.view(), st.visit_request, true, "小明；TestUser", {}, 112.8) ==
              detail::PondVisitRequestStatus::Latched,
          "#1518 lingering popup is latched without duplicate click");
    check(tb.clicks.size() == 1, "#1518 no duplicate click while latched");

    // 4d. 换新白名单昵称重置确认并需再次双帧确认；弹窗消失清空 pending。
    ocr.hits = {{"TestUser", {960, 175, 90, 20}, 0.96}};
    check(detail::handle_pond_visit_request(ctx, f720.view(), st.visit_request, true, "小明；TestUser", {}, 114.0) ==
              detail::PondVisitRequestStatus::Pending,
          "#1518 new nickname restarts two-frame confirmation");
    check(detail::handle_pond_visit_request(ctx, clean.view(), st.visit_request, true, "小明；TestUser", {}, 115.2) ==
              detail::PondVisitRequestStatus::None,
          "#1518 disappearing popup clears pending confirmation");
    check(st.visit_request.pending_nickname.empty() && st.visit_request.clicked_nickname.empty(),
          "#1518 cleared state after popup disappears");
}

void test_p1_30_watchdog_motion_clearing_and_f05_gold_priority() {
    // 1. P1-30 (F03)：冻帧 / 低纹理 VO / 无锚帧 / 非 Progress 样本均返回 0 位移，绝不复用旧步位移刷新 85s 看门狗。
    check(pond_watchdog_motion_px_from_sample(true, true, false, true, 9.0, 12.0) == 15.0,
          "P1-30 valid progress sample preserves hypot displacement");
    check(pond_watchdog_motion_px_from_sample(false, true, false, true, 9.0, 12.0) == 0.0,
          "P1-30 empty before_step anchor zeroes watchdog motion");
    check(pond_watchdog_motion_px_from_sample(true, false, false, true, 9.0, 12.0) == 0.0,
          "P1-30 frozen frame zeroes watchdog motion");
    check(pond_watchdog_motion_px_from_sample(true, true, true, true, 9.0, 12.0) == 0.0,
          "P1-30 low_texture_vo zeroes watchdog motion");
    check(pond_watchdog_motion_px_from_sample(true, true, false, false, 9.0, 12.0) == 0.0,
          "P1-30 non-progress sample zeroes watchdog motion");
    check(pond_watchdog_motion_px_from_sample(true, true, false, true, std::nan(""), 5.0) == 0.0,
          "P1-30 NaN motion sample zeroes watchdog motion");

    PondStallWatchdog wd{};
    wd.init(0.0, 0, 0);
    // t=5s 有真实位移刷新进度，随后 85s 持续冻帧/低纹理/无锚帧，必须在 t=90s 触发 LongStallRescue。
    check(wd.observe(5.0, pond_watchdog_motion_px_from_sample(true, true, false, true, 10.0, 0.0),
                     0, 0, false, false) == PondWatchdogAction::None,
          "P1-30 moving frame at t=5 refreshes watchdog progress");
    check(wd.observe(45.0, pond_watchdog_motion_px_from_sample(true, true, true, false, 10.0, 0.0),
                     0, 0, false, false) == PondWatchdogAction::None,
          "P1-30 low_texture_vo at t=45 does not refresh progress");
    check(wd.observe(89.0, pond_watchdog_motion_px_from_sample(false, false, false, false, 10.0, 0.0),
                     0, 0, false, false) == PondWatchdogAction::None,
          "P1-30 empty anchor at t=89 still below 85s threshold");
    check(wd.observe(90.0, pond_watchdog_motion_px_from_sample(true, false, false, false, 10.0, 0.0),
                     0, 0, false, false) == PondWatchdogAction::LongStallRescue,
          "P1-30 frozen/low-texture stall triggers 85s LongStallRescue at t=90");

    // 2. ★F05：共享谓词 is_gold_priority_quality / is_gold_only_quality 语义精准区分。
    check(is_gold_priority_quality("gold_priority"), "F05 recognizes gold_priority");
    check(is_gold_priority_quality("gold_first"), "F05 recognizes gold_first");
    check(is_gold_priority_quality("gold"), "F05 recognizes gold");
    check(is_gold_priority_quality("gold_only"), "F05 recognizes gold_only as priority");
    check(is_gold_priority_quality("golden"), "F05 recognizes golden as priority");
    check(!is_gold_priority_quality("all"), "F05 all is not gold priority");
    check(!is_gold_priority_quality(""), "F05 empty is not gold priority");

    check(is_gold_only_quality("gold_only"), "F05 gold_only is gold-only");
    check(is_gold_only_quality("golden"), "F05 golden is gold-only");
    check(!is_gold_only_quality("gold_priority"), "F05 gold_priority is NOT gold-only");
    check(!is_gold_only_quality("gold_first"), "F05 gold_first is NOT gold-only");
    check(!is_gold_only_quality("gold"), "F05 gold is NOT gold-only");
    check(!is_gold_only_quality("all"), "F05 all is NOT gold-only");

    // 3. ★F05：select_pond_local_sync_fish_idx 对官方正式值 "gold_priority" 正确护金且允许非金追踪。
    const Point tracked_pt{500, 320};
    const Point feet_pt{640, 460};
    const std::vector<PondLocalSyncCandidate> gold_vs_normal = {
        {Point{505, 320}, false, true},
        {Point{540, 320}, true, true},
    };
    const auto gp_gold = select_pond_local_sync_fish_idx(
        gold_vs_normal, tracked_pt, /*tracked_is_gold=*/true, feet_pt, 1.0,
        /*saw_live_fish=*/true, 250.0, "gold_priority");
    check(gp_gold.has_value() && *gp_gold == 1u,
          "F05 gold_priority tracking gold must pick gold over closer normal fish");

    const std::vector<PondLocalSyncCandidate> normal_only = {{Point{505, 320}, false, true}};
    check(!select_pond_local_sync_fish_idx(
               normal_only, tracked_pt, /*tracked_is_gold=*/true, feet_pt, 1.0,
               /*saw_live_fish=*/true, 250.0, "gold_priority")
               .has_value(),
          "F05 gold_priority tracking gold must NOT downgrade to normal fish");
    const auto gp_normal = select_pond_local_sync_fish_idx(
        normal_only, tracked_pt, /*tracked_is_gold=*/false, feet_pt, 1.0,
        /*saw_live_fish=*/true, 250.0, "gold_priority");
    check(gp_normal.has_value() && *gp_normal == 0u,
          "F05 gold_priority tracking normal fish must still allow normal fish");
    check(!select_pond_local_sync_fish_idx(
               normal_only, tracked_pt, /*tracked_is_gold=*/false, feet_pt, 1.0,
               /*saw_live_fish=*/true, 250.0, "gold_only")
               .has_value(),
          "F05 gold_only must reject normal fish even when tracked_is_gold=false");

    // 4. ★F05：inner_bank 排序对 gold_priority 与 gold_first 均置金鱼优先。
    Image water_mask(128, 72, 1, 0);
    for (int y = 10; y < 60; ++y) {
        std::uint8_t* row = water_mask.row(y);
        for (int x = 10; x < 60; ++x) row[x] = 255;
    }
    FishShadow normal_fish{};
    normal_fish.cx = 400;
    normal_fish.cy = 320;
    normal_fish.is_gold = false;
    FishShadow gold_fish{};
    gold_fish.cx = 360;
    gold_fish.cy = 240;
    gold_fish.is_gold = true;
    const auto ord_gp = order_fish_along_inner_bank(
        {normal_fish, gold_fish}, water_mask.view(), Size{1280, 720}, -1, "gold_priority", 1.0);
    check(ord_gp.size() == 2 && ord_gp.front().is_gold, "F05 inner_bank gold_priority places gold first");
    const auto ord_gf = order_fish_along_inner_bank(
        {normal_fish, gold_fish}, water_mask.view(), Size{1280, 720}, -1, "gold_first", 1.0);
    check(ord_gf.size() == 2 && ord_gf.front().is_gold, "F05 inner_bank gold_first places gold first");
}

void test_pond_reel_post_unverified_release_auto_retracts_residual_active_line() {
    static constexpr const char* kRodCastNormalHex =
        "1f82811e82811d80821d7c811c7b811d73781f696e1f676e1f676e1e676f1f68711f69731f6a731f6a741f6a741f69741f69731f69731f69731f69741f68731f68731f68731e66711b6b77197382197482187382187282187281187180187180"
        "1e7f801e7f801d7f801c7b7f1e6e731f686d1f696e1f6a701f6a711f69711f69721f69721f69731f69731f69731f69731f68731f69721f68721f68721f68721f67711f67721f67721e66711b687418728118718118718118718019717f197180"
        "1d7c7f1d7c7f1d7d7f1f6f7220696d206b70206b70206a711f69711f68711f68711f68721f68721f68721f68721f68721f68721f67721f67711f67711f67711f67711f67711f67711f66711e656f1a697518718018718018717f18707f18707e"
        "1d7a7e1c7a7e1e7174206a6d206b6f206a701f6a701f69701f68701f68701f67701f68701f67701f67701f67701f67711f67711e67701f67701f67701f67701e67701f66701e66701e66701e65701d636e1a6a7718707f186f7e186f7d186f7d"
        "1c787c1c757920686c216b6e206b6e206a6e1f696f1f686f1f68701f67701f67701f67701f67701f67701f67701f67701f67701e67701f67701e66701e66701e66701e656f1e65701e646f1e646e1e636f1c616d186c7b176e7d176e7c176e7c"
        "1c757b1e6a6e20696c206a6e206a6e1f686e1f686e20686f20676f1f676f497f815687871f666f1f666f1e666f1e666f1f67701e66701e666f1e666f1e656f1e656e1e646e1e646f1e636e1d636d1d636e1d616c1a636f196f7d196e7c176d7b"
        "1c71771f6569206a6d20696d20686d1f676d20676d1f676e20676e317074aebfb484a49c1e656d1e656e1e656e1e656e1e656e1e656e1e656e20656d29686f26676e1e646d21656f1d636d1d636c1d636c1d626c1c5e68186876176d7b176c7a"
        "1d6c701f656920696d20696d20676c20676c20676d20676d286a6f9dada42e6b701f646c1e656c1e646d1e646d1e646d21656e58868785a29e85a29c7b9e9a7fa19c8ca59e2d6b721d636d1d626c1d626c1d626c1c5e681b616d176c7a176c79"
        "1e676b1f656920676c21686c21676c20676c20666c20666c3e7678769a961f646c1e646c1e646c1e646c2a686f6f95928aa39c52818321646c28686e43787b7097935e87873c74791d626c1d616c1d616b1d616b1c5e691b5d68176977176b78"
        "1f64671f656820666a20676b20676b20676c20666b20656b21656b7f9e9a8fa9a27397947c9c9597aca391a7a144797c1f636c2e6b708ba59fdad8cb7a98933c72771d616b1d616b1d606b1d606b1d606a1d606a1c5e681b5c66186471166a77"
        "1f636520666820666a20656920666a20656a1f656a1f64691e636a1e636929676d407679326d7221636a1e626b22646c809f9aa1b1aeaabbb23d74771d626b1d616a1d616a1d606a1d606a1d606a1d60691d60691c5e671c5b6519616c166a76"
        "1f62642064672065692064681f64681f64681f64681e63681e62691e62681d62681d62691d61691d6269366f72bdc5b9dedecf5e87871f626a22646b1e616a1e61691d60691d60691d60681d5f691d5f681d5f681c5e671c5b641a5e68166975"
        "1f61631f63662064681f63671f63671f63681e63681e63681e62681e61681d61681d61681d61683f7376bcc6baa5b3ab4f7e7f1d60681d60681d606825646b1d60681c5f681c5f681d5f681c5f681c5f671c5f671c5e661b5b631a5d66166874"
        "1e60621f61651f63661f63661f62661e61661e62671e62671e61681d61671d60671d60672f696eccd2c4ebe8d8648b8a1d60681d60681c5f681d5f6823636a1c5f671c5f671d5f671c5f671c5e661c5e661c5e661c5e661b5962195d67166773"
        "1e60621e60631f62651f61651f62651e61661e61661e61661e60661d5f661d5f661f60668ea29be0dfcd9eb0a61e5f671d5f671d5f671c5f671c5f671d60671c5f661c5f661c5f661c5e661c5e651c5e661c5e651b5c641b5961185e68166772"
        "1e61631e5f611f61651e60641e60651d60641d60651e60651d5f651d5f651d5f65638a8ab7c1b8839d9729656a1d5f661d5f661c5f661d5f661c5f661c5e661c5e661c5e661c5e651c5e651c5d651c5d651c5d651b5b631b586017616b166671"
        "1d63651e5e601e60631e60641e5f641e5f641d5f641d5f641d5f641d5f65246266d2d7c9ebe7d77195911c5e641c5e651c5e651c5e651c5e651c5e651c5d651c5d651c5d651c5d651c5d641c5c641c5c641c5c641b5a611a586116646e166570"
        "1b67681d5d601d5e601e60631e60641d5f641d5f641d5f641d5f641d5e645e8886ebe7d7e2dece2964691c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5d641c5c641b5c641c5c641c5b641c5b631c5b631a5860195b6415646f15646f"
        "1a6a6c1e5d5f1d5d5e1d5d601e60631e5f631d5f631d5e631d5d631d5d64a0b3a8ebe7d7a4b5ac1d5d641c5c631c5d641c5d641c5d631c5c641c5c641c5c641c5b641c5c641c5b631c5b631b5b631c5b631b5a611a575e17606915646e15646e"
        "196c6f1c5f621d5d5e1d5c5e1d5d601d5f621d5e621d5d621c5c621c5c62b3c0b3eae7d75f86841c5c621c5b621c5c631c5c631c5b621b5b631c5b631c5b631c5b631c5b631c5b621b5a611b5b621c5b621b575f195a6215636d15636d15636d"
        "186a6d1866681e5e601d5f601c5b5d1d5f611d5e611d5c611c5c611c5b612e65694d78781c5b611c5b611c5b611c5b621c5b621b5b611c5c621e5c631c5b621c5b621b5b611b59601a575d1b5a601a585e1a575e15616915636c15626b15626c"
        "18696c18686b1b62641e5e601c5b5d1d5e5f1c5d601c5c601c5b611c5b611c5b601b5b601c5b611c5b611c5b611b5b611b5b611c5b611c5b611f5c621c5b611b5a611b5a611b5a601b585f1a575d1a565c175c6415626b15626b15616b15616b"
        "18686a18676a1766691b5b5e1c5a5c1c5b5d1c5c5f1c5b601c5b601c5a601c5a601c5b601c5b601c5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b5a601b59601b585e1a565c1a565b19585f15616a15616b15616a15616a15606a"
        "17666a1766691766691763661b5a5d1c585b1c5a5d1c5b5f1c5a5f1c5a5f1b5a5f1c5a601b595f1b5a5f1b595f1b59601c5a601b595f1b5a601b59601b59601b59601b585e1a555b1a565b19575d155f6815606a15616a156069156069156069"
        "176668176568176568166468176367195c5e1b575a1c585c1b595e1b595e1b595e1b595e1b595e1b595e1b595e1b595f1b595f1b585f1b585f1b585f1b585f1b575d1a555b1a545a19585e155f68156069156069156069155f68155f68155f68"
        "176667176467166467166467166468166367175e621a575b1b565b1b575d1b585c1b575d1b585e1b585d1b585d1b575d1b585e1b575d1b585e1b575d1a555c1a545a1a545a18585e155f67155f68155f68145f67145f68145e67145e67145f66"
        "176666176466166366166367166367166267166266166167175b6119575c1a555a1b565b1b565b1b575c1b565c1b565c1b575b1b565b1a555a1a54591a545919565c165b62145f67155f67145f67145f67145f67145e67145e66145e66145e66"
        "176465166365166365166266166266166266196367176167156066155f66155e64165b6018585d19575c19555a19555919555919565a18575c175960155d64145f67145f66145f66145e66145e66145e66145e66145e66145e65145d65145d65"
        "166265166264166165166165166165166065166065166065155f65155f64155f65155e65155f65145f65145e65145e66155f66145e66145e66145e65145e66145e66145e66145e66145e65145e65145e65145d65145d65145d65145d65145d65"
        "166163166163166164166064156064155f64155f64155f65155e65155e64155e64155e65145e64155e65145e64155e65145e64145e65145e65145e65145e65145e65145d64145e65145d65145d64145d65145d65145d64145d64145c64145d64"
        "156063156063156063166063155f63155e63155e63155e63155e63145d63155d63155e64155e64145d64145e63145d65155e64175f65155e64145d64145d64145d64145d64145d64145d64145d64145d63145c63145c63145c63145c63145c63"
        "155f62155f63155f63155f63155e63155e63155d63155d63145d63145d63145d63145d63145d63145d63145d63145d63145d63145d63155d63145d63145d64145d63145d63145d63145c63145c63145c63145c63145c63145c63145c63145c63";
    struct LocalTouch final : ITouchBackend {
        std::vector<Point> downs;
        bool touch_down(int, int x, int y, int) override { downs.push_back({x, y}); return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override { downs.push_back({x, y}); return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct LocalClock final : IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { t += s; }
    };
    struct LocalFrames final : IFrameSource {
        int calls = 0;
        std::function<Image(int)> fn;
        Result<Image> capture() override { return Result<Image>::success(fn(++calls)); }
    };

    CoordMapper mapper(1280, 720);
    const Point cast_pt = mapper.point("cast_button");
    const Point wheel_pt = mapper.point("tool_wheel");

    auto make_hud_frame = [&](bool with_wheel) {
        Image img(1280, 720, 3);
        img.fill_bgr(198, 216, 190);
        auto nib = [](char c) -> std::uint8_t {
            if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<std::uint8_t>(c - 'a' + 10);
            if (c >= 'A' && c <= 'F') return static_cast<std::uint8_t>(c - 'A' + 10);
            return 0;
        };
        const Rect dst = HudIconTinyClassifier::slot_roi(img.view(), mapper, HudIconSlot::CastButton);
        for (int y = 0; y < dst.h; ++y) {
            const int sy = (y * 32) / dst.h;
            std::uint8_t* row = img.row(dst.y + y);
            for (int x = 0; x < dst.w; ++x) {
                const int sx = (x * 32) / dst.w;
                const std::size_t off = static_cast<std::size_t>((sy * 32 + sx) * 6);
                std::uint8_t* d = row + (dst.x + x) * 3;
                d[0] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 4]) << 4) | nib(kRodCastNormalHex[off + 5]));
                d[1] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 2]) << 4) | nib(kRodCastNormalHex[off + 3]));
                d[2] = static_cast<std::uint8_t>((nib(kRodCastNormalHex[off + 0]) << 4) | nib(kRodCastNormalHex[off + 1]));
            }
        }
        if (with_wheel) {
            for (int dy = -36; dy <= 36; ++dy) {
                for (int dx = -36; dx <= 36; ++dx) {
                    const int d2 = dx * dx + dy * dy;
                    if (d2 > 34 * 34) continue;
                    std::uint8_t* p = img.row(wheel_pt.y + dy) + (wheel_pt.x + dx) * 3;
                    if (d2 <= 12 * 12) { p[0] = 60; p[1] = 70; p[2] = 90; }
                    else { p[0] = 220; p[1] = 235; p[2] = 240; }
                }
            }
        }
        return img;
    };

    LocalTouch tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    LocalClock clk;
    TemplateHudProbe real_probe;
    bool retracted = false;
    LocalFrames frames;
    frames.fn = [&](int) {
        if (!retracted) {
            for (const auto& pt : tb.downs) {
                if (std::hypot(static_cast<double>(pt.x - cast_pt.x),
                               static_cast<double>(pt.y - cast_pt.y)) <= 16.0) {
                    retracted = true;
                    break;
                }
            }
        }
        return make_hud_frame(retracted);
    };

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.hud_probe = &real_probe;

    PondFishingConfig cfg = PondFishingConfig::from_json(R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})");
    PatrolFishingResult out{};
    pond_internal::PondPatrolSession sess(ctx, cfg, out);
    sess.geometry = Size{1280, 720};
    sess.safe = Rect{0, 0, 1280, 720};

    pond_internal::PondTickState ts{};
    pond_internal::PondConfirmedCastCtx cc{};
    cc.confirm = Result<Image>::success(make_hud_frame(false));
    cc.cf = cc.confirm.value.view();
    AimCastOutcome aim{};
    aim.cast_released = true;
    aim.hit_fish = true;
    FishShadow tracked{};
    tracked.cx = 500;
    tracked.cy = 320;

    // 1. cast_released=true && release_verified=false 遇到强正向活跃垂钓态时，必须自动点击 cast_button 收净残留鱼线。
    const auto flow1 = sess.run_pond_reel_and_post(ts, cc, aim, /*release_verified=*/false, tracked, {500, 320}, 0.5);
    check(flow1 == pond_internal::PondFlow::ContinueTick, "reel_post unverified release returns ContinueTick");
    check(retracted, "reel_post unverified release auto-retracts residual active fishing line");

    // 2. !aim.cast_released 且 aim_recovery 本拍已确认空闲时，reel_post 跳过冗余抓帧。
    const int calls_before = frames.calls;
    AimCastOutcome cancelled_aim{};
    cancelled_aim.cast_released = false;
    sess.aim_recovery_verified_idle_this_tick = true;
    const auto flow2 = sess.run_pond_reel_and_post(ts, cc, cancelled_aim, /*release_verified=*/false, tracked, {500, 320}, 0.5);
    check(flow2 == pond_internal::PondFlow::ContinueTick, "reel_post cancelled aim returns ContinueTick");
    check(frames.calls == calls_before, "reel_post skips redundant capture when aim_recovery already verified idle");
    check(!sess.aim_recovery_verified_idle_this_tick, "reel_post clears aim_recovery_verified_idle_this_tick flag");
}

void test_p1_game_restart_splash_guard_stops_before_blind_tap() {
    CoordMapper mapper(1280, 720);
    PondTestClock clk;
    PondRecordingTouch tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    VirtualJoystick stick(tg, mapper, clk);
    PondStubHud hud;
    PondStubOcr ocr;
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.clock = &clk;
    ctx.touch = &tg;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    auto run_splash_case = [&](const Image& frame,
                               const std::vector<OcrHit>& frame1_hits,
                               const std::vector<OcrHit>& frame2_hits,
                               int max_frames,
                               const char* label) {
        tb.clicks.clear();
        tb.key_clicks.clear();
        logs.clear();
        hud.idle = false;
        detail::PondPopupGuardState st{};
        st.last_call_check_s = clk.now_s() + 100.0;
        detail::PondPopupGuardOutcome outcome = detail::PondPopupGuardOutcome::Ok;
        int decided_frame = 0;
        for (int i = 1; i <= max_frames; ++i) {
            ocr.hits = (i % 2 == 1) ? frame1_hits : frame2_hits;
            outcome = detail::guard_pond_patrol_overlay(ctx, stick, frame.view(), st, true);
            if (outcome == detail::PondPopupGuardOutcome::GameRestarted) {
                decided_frame = i;
                break;
            }
        }
        check(outcome == detail::PondPopupGuardOutcome::GameRestarted, label);
        check(decided_frame >= 2 && decided_frame <= max_frames,
              "P1 restart splash decided within bounded frames before blind tap");
        check(tb.clicks.empty(), "P1 restart splash performs 0 blind clicks (including (80,360))");
        check(tb.key_clicks.empty(), "P1 restart splash sends 0 BACK keys");
        bool has_restart_warn = false;
        bool has_unknown_warn = false;
        for (const auto& line : logs) {
            if (line.find("游戏疑似重启并回到启动画面") != std::string::npos) has_restart_warn = true;
            if (line.find("未知界面遮挡") != std::string::npos) has_unknown_warn = true;
        }
        check(has_restart_warn, "P1 restart splash emits clear restart warning");
        check(!has_unknown_warn, "P1 restart splash never misreports unknown overlay");
    };

    Image white_splash(1280, 720, 3);
    white_splash.fill_bgr(245, 245, 245);
    run_splash_case(white_splash,
                    {{"miHoYo", {460, 280, 320, 90}, 0.98}},
                    {{"TECH OTAKUS SAVE THE WORLD", {380, 380, 520, 48}, 0.96}},
                    2, "P1 detects miHoYo / TECH OTAKUS white splash in 2 frames");

    run_splash_case(white_splash,
                    {{"大谷地", {500, 290, 260, 80}, 0.90}},
                    {{"皇布谷地", {500, 290, 260, 80}, 0.91}},
                    2, "P1 detects 星布谷地 OCR misreads on bright-white splash in 2 frames");

    Image dark_warning(1280, 720, 3);
    dark_warning.fill_bgr(18, 18, 18);
    run_splash_case(dark_warning,
                    {{"光敏性癫痫发作", {420, 220, 420, 46}, 0.95}, {"视觉影像", {500, 300, 220, 40}, 0.94}},
                    {{"癫痫", {460, 220, 120, 46}, 0.93}, {"视觉影像", {500, 300, 220, 40}, 0.94}},
                    2, "P1 detects epilepsy warning splash in 2 frames");

    Image textured_notice(1280, 720, 3);
    textured_notice.fill_bgr(110, 125, 130);
    run_splash_case(textured_notice,
                    {{"国新出审[2025]123号", {360, 580, 420, 36}, 0.95}},
                    {{"健康游戏忠告 抵制不良游戏", {340, 560, 520, 40}, 0.96}},
                    4, "P1 detects regulatory/health notice before frame-4 blind tap with 0 clicks");

    // 单帧 OCR 抖动防误报：仅第 1 帧命中 miHoYo，第 2 帧消失，不得判为 GameRestarted。
    {
        tb.clicks.clear();
        tb.key_clicks.clear();
        hud.idle = false;
        detail::PondPopupGuardState st{};
        st.last_call_check_s = clk.now_s() + 100.0;
        ocr.hits = {{"miHoYo", {460, 280, 320, 90}, 0.98}};
        check(detail::guard_pond_patrol_overlay(ctx, stick, white_splash.view(), st, true) ==
                  detail::PondPopupGuardOutcome::Continue,
              "P1 single-frame splash hit waits for confirmation");
        check(st.game_restart_splash_streak == 1, "P1 streak increments to 1 on first hit");
        ocr.hits.clear();
        check(detail::guard_pond_patrol_overlay(ctx, stick, white_splash.view(), st, true) ==
                  detail::PondPopupGuardOutcome::Continue,
              "P1 jitter cleared on next non-splash frame");
        check(st.game_restart_splash_streak == 0, "P1 streak resets to 0 on miss");

        // 非连续帧防误报：第 1 帧纯白命中 -> 第 2 帧非纯色普通画面走淡入宽限早退 -> 第 3 帧再命中 1 帧，
        // 严格满足「连续 2 帧确认」不变量，绝不累计跨淡入宽限的残余 streak 误判 GameRestarted。
        detail::PondPopupGuardState st_nonconsec{};
        st_nonconsec.last_call_check_s = clk.now_s() + 100.0;
        ocr.hits = {{"miHoYo", {460, 280, 320, 90}, 0.98}};
        check(detail::guard_pond_patrol_overlay(ctx, stick, white_splash.view(), st_nonconsec, true) ==
                  detail::PondPopupGuardOutcome::Continue,
              "P1 non-consecutive frame 1 hits white splash");
        check(st_nonconsec.game_restart_splash_streak == 1, "P1 non-consecutive frame 1 streak == 1");
        check(detail::guard_pond_patrol_overlay(ctx, stick, textured_notice.view(), st_nonconsec, true) ==
                  detail::PondPopupGuardOutcome::Continue,
              "P1 non-consecutive frame 2 enters fade-in grace");
        check(st_nonconsec.game_restart_splash_streak == 0,
              "P1 fade-in grace early return resets game_restart_splash_streak to 0");
        check(detail::guard_pond_patrol_overlay(ctx, stick, white_splash.view(), st_nonconsec, true) ==
                  detail::PondPopupGuardOutcome::Continue,
              "P1 non-consecutive frame 3 alone does not trigger GameRestarted");
        check(st_nonconsec.game_restart_splash_streak == 1, "P1 non-consecutive frame 3 streak == 1");
    }

    // 正常游戏内带空闲 HUD 帧（即使 OCR 含敏感词）绝不误判为游戏重启；
    // 非亮白普通场景隐藏 HUD 仅含裸「星布谷地」（无标题入口上下文）也不误判。
    {
        hud.idle = true;
        detail::PondPopupGuardState st{};
        st.last_call_check_s = clk.now_s() + 100.0;
        ocr.hits = {{"miHoYo", {460, 280, 320, 90}, 0.99}, {"星布谷地", {500, 340, 200, 50}, 0.99}};
        for (int i = 0; i < 4; ++i) {
            check(detail::guard_pond_patrol_overlay(ctx, stick, white_splash.view(), st, true) ==
                      detail::PondPopupGuardOutcome::Ok,
                  "P1 normal idle-HUD frame never triggers GameRestarted");
        }
        check(st.game_restart_splash_streak == 0, "P1 idle-HUD keeps restart streak at 0");

        hud.idle = false;
        ocr.hits = {{"星布谷地", {500, 340, 200, 50}, 0.99}};
        for (int i = 0; i < 3; ++i) {
            const auto out = detail::guard_pond_patrol_overlay(ctx, stick, textured_notice.view(), st, true);
            check(out != detail::PondPopupGuardOutcome::GameRestarted,
                  "P1 bare game name on non-white scene does not false-trigger GameRestarted");
        }
    }

    // 端到端 PondPatrolSession::run() 验证：冷启动白屏触发 pond_game_restarted 且 0 次盲点/BACK。
    {
        struct SplashFrames final : IFrameSource {
            Image img;
            Result<Image> capture() override { return Result<Image>::success(img.clone()); }
        };
        SplashFrames sframes;
        sframes.img = white_splash.clone();
        tb.clicks.clear();
        tb.key_clicks.clear();
        logs.clear();
        hud.idle = false;
        ocr.hits = {{"miHoYo", {460, 280, 320, 90}, 0.98}};
        TaskContext e2e_ctx = ctx;
        e2e_ctx.frames = &sframes;
        const auto cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})");
        PatrolFishingResult res{};
        pond_internal::PondPatrolSession sess(e2e_ctx, cfg, res);
        sess.geometry = Size{1280, 720};
        sess.safe = Rect{0, 0, 1280, 720};
        sess.run();
        check(!res.ok, "P1 e2e pond run stops on game restart splash");
        check(res.error_code == "pond_game_restarted", "P1 e2e reports pond_game_restarted");
        check(tb.clicks.empty(), "P1 e2e performs 0 clicks");
        check(tb.key_clicks.empty(), "P1 e2e sends 0 BACK keys");
    }
}

void test_p3_1_step_move_failure_logs_warning_honestly() {
    struct StaticFrames final : IFrameSource {
        Image img;
        Result<Image> capture() override { return Result<Image>::success(img.clone()); }
    };

    CoordMapper mapper(1280, 720);
    PondTestClock clk;
    PondRecordingTouch tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    PondStubHud hud;
    hud.idle = true;
    StaticFrames frames;
    frames.img = Image(1280, 720, 3);
    frames.img.fill_bgr(70, 150, 80);

    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.log = [&](std::string_view msg) { logs.emplace_back(msg); };

    PondFishingConfig cfg = PondFishingConfig::from_json(
        R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":false,"auto_lock_pitch":false})");
    PatrolFishingResult out{};
    pond_internal::PondPatrolSession sess(ctx, cfg, out);
    sess.geometry = Size{1280, 720};
    sess.safe = Rect{0, 0, 1280, 720};
    sess.deadline = clk.now_s() + 60.0;
    sess.heading = pond_internal::kHeadingForward;

    auto make_aim_ctx = [&]() {
        pond_internal::PondConfirmedCastCtx cc{};
        cc.locked.cx = 520;
        cc.locked.cy = 320;
        cc.locked.box = Rect{500, 310, 40, 20};
        cc.locked.score = 0.9;
        cc.locked.is_gold = false;
        cc.confirm = Result<Image>::success(frames.img.clone());
        cc.cf = cc.confirm.value.view();
        cc.confirmed_scene.size = Size{1280, 720};
        cc.confirmed_route.feet = Point{640, 420};
        return cc;
    };

    // 1. 触控下发失败（step_move 返回 false）：不得打印“前推 500ms@0.78 绕离石埂”成功日志，
    //    不得置 recovery_walked_this_tick=true，必须输出明确失败告警。
    tb.allow_touch = false;
    logs.clear();
    {
        auto cc = make_aim_ctx();
        pond_internal::PondAimAttemptCtx ac(cc, clk.now_s());
        AimCastOutcome aim{};
        aim.cast_released = false;
        aim.invalid_knob_early_abort = true;
        aim.status = AimCastStatus::CastRejected;
        sess.recover_or_alt_retry_aim(ac, aim, clk.now_s() - 0.5, 2.4);
    }
    check(!sess.recovery_walked_this_tick, "P3-1 failed step_move leaves recovery_walked_this_tick false");
    bool saw_false_success = false;
    bool saw_honest_warn = false;
    for (const auto& line : logs) {
        if (line.find("沿巡逻方向前推 500ms@0.78 绕离石埂") != std::string::npos) saw_false_success = true;
        if (line.find("触控下发失败，未能执行前推绕离石埂") != std::string::npos) saw_honest_warn = true;
    }
    check(!saw_false_success, "P3-1 failed step_move never emits false success push log");
    check(saw_honest_warn, "P3-1 failed step_move emits explicit failure warning");

    // 2. 对照验证：触控正常（step_move 返回 true）时正常置 recovery_walked_this_tick=true 并打印前推成功日志。
    tb.allow_touch = true;
    sess.wl_consec_red_knobs = 0;
    logs.clear();
    {
        auto cc = make_aim_ctx();
        pond_internal::PondAimAttemptCtx ac(cc, clk.now_s());
        AimCastOutcome aim{};
        aim.cast_released = false;
        aim.invalid_knob_early_abort = true;
        aim.status = AimCastStatus::CastRejected;
        sess.recover_or_alt_retry_aim(ac, aim, clk.now_s() - 0.5, 2.4);
    }
    check(sess.recovery_walked_this_tick, "P3-1 succeeded step_move sets recovery_walked_this_tick true");
    bool saw_ok_log = false;
    for (const auto& line : logs) {
        if (line.find("白线直岸红球早停，沿巡逻方向前推 500ms@0.78 绕离石埂") != std::string::npos) {
            saw_ok_log = true;
        }
    }
    check(saw_ok_log, "P3-1 succeeded step_move emits honest push success info");
}

void test_pond_stamina_cancel_hint_suppressed_and_slot_hidden_guard() {
    struct CountingPondTouch final : ITouchBackend {
        int clicks = 0;
        int short_clicks = 0;
        int ups = 0;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { ++ups; return true; }
        bool click(int, int, int, int) override { ++clicks; return true; }
        bool click_short(int, int, int, int, int) override { ++short_clicks; return true; }
        bool click_key(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    CoordMapper mapper(1280, 720);
    auto draw_hollow_orange_zero = [&](Image& img) {
        const Rect hz = mapper.bottom_anchored_roi("hunger_zero", 0);
        const int cx = hz.x + hz.w / 2;
        const int cy = hz.y + hz.h / 2;
        for (int dy = -8; dy <= 8; ++dy) {
            for (int dx = -5; dx <= 5; ++dx) {
                if (std::abs(dx) < 4 && std::abs(dy) < 6) continue;
                const int px = cx + dx;
                const int py = cy + dy;
                if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                    img.set_bgr(px, py, 20, 110, 245);
                }
            }
        }
    };

    // 1. pond_cast_aim：aim.stamina_exhausted 时绝不输出误导性「鱼塘瞄准取消，记录靠岸水线方位提示」。
    {
        PondTestClock clk;
        CountingPondTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
        struct AimStaminaFrames final : IFrameSource {
            Image aim_zero_img;
            Image clean_idle_img;
            const CountingPondTouch* touch = nullptr;
            Result<Image> capture() override {
                // 瞄准阶段（touch_up 发生前）持续提供橙色 0 帧以稳定触发连续 2 帧视觉 stamina_exhausted；
                // abort_stamina 抬指后再切换为空闲干净帧（无零值且无快捷栏），验证单次偶发跳过不中断。
                const bool aim_done = (touch != nullptr && touch->ups >= 1);
                return Result<Image>::success(aim_done ? clean_idle_img.clone() : aim_zero_img.clone());
            }
        } frames;
        frames.touch = &tb;
        frames.clean_idle_img = Image(1280, 720, 3);
        frames.clean_idle_img.fill_bgr(70, 150, 80);
        frames.aim_zero_img = frames.clean_idle_img.clone();
        draw_hollow_orange_zero(frames.aim_zero_img);

        Image miss_tpl(24, 30, 3);
        miss_tpl.fill_bgr(120, 80, 20);
        miss_tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
        VisionBundle vb;
        vb.bobber.set_templates({}, miss_tpl);

        PondStubHud hud;
        hud.idle = true;
        hud.rod = true;
        FoodVision food;
        PondStubOcr ocr;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.vision = &vb;
        ctx.food = &food;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        PondFishingConfig cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":true,"auto_lock_pitch":false})");
        PatrolFishingResult out{};
        pond_internal::PondPatrolSession sess(ctx, cfg, out);
        sess.geometry = Size{1280, 720};
        sess.safe = Rect{0, 0, 1280, 720};
        sess.deadline = clk.now_s() + 60.0;
        sess.heading = pond_internal::kHeadingForward;

        // 构造一个非空水体掩膜，先证明普通取消下 infer_pond_cancel_hint 确实有值（确保抑制断言可证伪）。
        Image water_small(320, 180, 1, 0);
        for (int y = 20; y < 160; ++y) {
            std::uint8_t* row = water_small.row(y);
            for (int x = 10; x < 140; ++x) row[x] = 255;
        }
        const Point feet{640, 420};
        const Point fish_pt{420, 320};
        check(detail::infer_pond_cancel_hint(water_small.view(), Size{1280, 720}, feet, fish_pt).has_value(),
              "cancel_hint fixture must yield a valid shore hint before suppression check");
        // 对齐角色面朝并关闭预转向，确保零预抓帧直接进入瞄准主循环。
        sess.tuning.direct_turn_to_fish_on_sight = false;
        sess.last_move_angle = std::atan2(
            static_cast<double>(fish_pt.y - feet.y), static_cast<double>(fish_pt.x - feet.x));

        pond_internal::PondTickState ts{};
        pond_internal::PondConfirmedCastCtx cc{};
        cc.locked.cx = fish_pt.x;
        cc.locked.cy = fish_pt.y;
        cc.locked.box = Rect{fish_pt.x - 20, fish_pt.y - 10, 40, 20};
        cc.locked.score = 0.9;
        cc.confirm = Result<Image>::success(frames.clean_idle_img.clone());
        cc.cf = cc.confirm.value.view();
        cc.confirmed_scene.size = Size{1280, 720};
        cc.confirmed_scene.water.mask_small = std::move(water_small);
        cc.confirmed_scene.water.river_ratio = 0.28;
        cc.confirmed_route.feet = feet;
        sess.last_cast_released_here = true;

        const auto flow = sess.run_confirmed_fish_cast(ts, cc);
        check(flow == pond_internal::PondFlow::ContinueTick,
              "single visual aim stamina with clean hidden idle frame continues fishing");
        check(tb.clicks == 0 && tb.short_clicks == 0,
              "pond_cast_aim -> pond_reel_post performs 0 blind eat clicks on unconfirmed visual hit");

        bool saw_stamina_abort_log = false;
        bool saw_misleading_cancel_hint = false;
        for (const auto& line : logs) {
            if (line.find("瞄准阶段触发低体力中断") != std::string::npos) saw_stamina_abort_log = true;
            if (line.find("记录靠岸水线方位提示") != std::string::npos) saw_misleading_cancel_hint = true;
        }
        check(saw_stamina_abort_log, "aim emitted structured stamina abort diagnostic log");
        check(!saw_misleading_cancel_hint,
              "pond_cast_aim suppresses misleading cancel shore-hint log when aim.stamina_exhausted");
    }

    // 2. pond_reel_post：纯视觉瞄准命中 + 稳定空闲帧无低体力且食槽不可见 ->
    //    第 1 次仅告警继续钓鱼（0 盲点），连续第 2 次以 EatStopReason::SlotHidden 停机（绝不误报 Unconfirmed）。
    {
        struct CleanFrames final : IFrameSource {
            Image img;
            Result<Image> capture() override { return Result<Image>::success(img.clone()); }
        } frames;
        frames.img = Image(1280, 720, 3);
        frames.img.fill_bgr(75, 145, 85);

        PondTestClock clk;
        clk.t = 200.0;
        CountingPondTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
        PondStubHud hud;
        hud.idle = true;
        hud.rod = true;
        FoodVision food;
        PondStubOcr ocr;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.food = &food;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        PondFishingConfig cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":true,"auto_lock_pitch":false})");
        PatrolFishingResult out{};
        pond_internal::PondPatrolSession sess(ctx, cfg, out);
        sess.geometry = Size{1280, 720};
        sess.safe = Rect{0, 0, 1280, 720};
        sess.deadline = clk.now_s() + 60.0;

        pond_internal::PondTickState ts{};
        pond_internal::PondConfirmedCastCtx cc{};
        cc.confirm = Result<Image>::success(frames.img.clone());
        cc.cf = cc.confirm.value.view();
        cc.confirmed_scene.size = Size{1280, 720};
        cc.confirmed_route.feet = Point{640, 420};
        FishShadow tracked{};
        tracked.cx = 500;
        tracked.cy = 320;
        AimCastOutcome aim{};
        aim.cast_released = false;
        aim.stamina_exhausted = true;
        aim.status = AimCastStatus::StaminaExhausted;

        services::AimStaminaAbortRecord rec{};
        rec.trigger = services::EatTriggerSource::AimLowStaminaToast;
        rec.toast_score = 0.89;
        rec.eat_pt = mapper.bottom_anchored_point("eat_button");

        services::set_last_aim_stamina_abort_record(rec);
        const auto flow1 = sess.run_pond_reel_and_post(ts, cc, aim, false, tracked, {500, 320}, 0.2);
        check(flow1 == pond_internal::PondFlow::ContinueTick && out.ok,
              "1st unconfirmed visual aim stamina with hidden slot tolerates and continues fishing");
        check(tb.clicks == 0 && tb.short_clicks == 0 && out.eat_attempts == 0,
              "1st unconfirmed visual aim stamina performs 0 blind clicks");

        services::set_last_aim_stamina_abort_record(rec);
        const auto flow2 = sess.run_pond_reel_and_post(ts, cc, aim, false, tracked, {500, 320}, 0.2);
        check(flow2 == pond_internal::PondFlow::BreakLoop && !out.ok,
              "2nd consecutive unconfirmed visual aim stamina with hidden slot stops cleanly");
        check(out.error_code == "eat_slot_hidden",
              "bounded visual stop uses eat_slot_hidden error code");
        check(tb.clicks == 0 && tb.short_clicks == 0 && out.eat_attempts == 0,
              "2nd consecutive unconfirmed visual aim stamina still performs 0 blind clicks");
        check(out.message.find("快捷食物栏不可见或按键坐标可能偏移") != std::string::npos &&
                  out.message.find("触发源=瞄准低体力") != std::string::npos &&
                  out.message.find("进食后未能确认体力恢复") == std::string::npos,
              "bounded visual stop emits clear SlotHidden guidance without false Unconfirmed text");
    }

    // 3. pond_reel_post：OCR 确认的瞄准低体力 + 稳定空闲帧快捷栏不可见且无指示 ->
    //    经 run_auto_eat 透传真实触发源（瞄准OCR低体力），0 盲点并以 eat_slot_hidden 停机。
    {
        struct CleanFrames final : IFrameSource {
            Image img;
            Result<Image> capture() override { return Result<Image>::success(img.clone()); }
        } frames;
        frames.img = Image(1280, 720, 3);
        frames.img.fill_bgr(75, 145, 85);

        PondTestClock clk;
        clk.t = 300.0;
        CountingPondTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
        PondStubHud hud;
        hud.idle = true;
        hud.rod = true;
        FoodVision food;
        PondStubOcr ocr;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.food = &food;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        PondFishingConfig cfg = PondFishingConfig::from_json(
            R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":true,"auto_lock_pitch":false})");
        PatrolFishingResult out{};
        pond_internal::PondPatrolSession sess(ctx, cfg, out);
        sess.geometry = Size{1280, 720};
        sess.safe = Rect{0, 0, 1280, 720};
        sess.deadline = clk.now_s() + 60.0;

        pond_internal::PondTickState ts{};
        pond_internal::PondConfirmedCastCtx cc{};
        cc.confirm = Result<Image>::success(frames.img.clone());
        cc.cf = cc.confirm.value.view();
        cc.confirmed_scene.size = Size{1280, 720};
        cc.confirmed_route.feet = Point{640, 420};
        FishShadow tracked{};
        tracked.cx = 500;
        tracked.cy = 320;
        AimCastOutcome aim{};
        aim.cast_released = false;
        aim.stamina_exhausted = true;
        aim.status = AimCastStatus::StaminaExhausted;

        services::AimStaminaAbortRecord rec{};
        rec.trigger = services::EatTriggerSource::AimOcrNoStamina;
        rec.eat_pt = mapper.bottom_anchored_point("eat_button");
        services::set_last_aim_stamina_abort_record(rec);

        const auto flow = sess.run_pond_reel_and_post(ts, cc, aim, false, tracked, {500, 320}, 0.2);
        check(flow == pond_internal::PondFlow::BreakLoop && !out.ok,
              "OCR-confirmed aim stamina with hidden slot stops immediately");
        check(out.error_code == "eat_slot_hidden",
              "OCR-confirmed aim stamina with hidden slot stops with eat_slot_hidden");
        check(tb.clicks == 0 && tb.short_clicks == 0 && out.eat_attempts == 0,
              "OCR-confirmed aim stamina with hidden slot performs 0 blind eat clicks");
        check(out.message.find("触发源=瞄准OCR低体力") != std::string::npos &&
                  out.message.find("快捷食物栏不可见或按键坐标可能偏移") != std::string::npos,
              "OCR-confirmed SlotHidden stop preserves real trigger source");

        bool saw_real_diag_trigger = false;
        bool saw_forced_fallback = false;
        for (const auto& line : logs) {
            if (line.find("触发源=瞄准OCR低体力") != std::string::npos) saw_real_diag_trigger = true;
            if (line.find("触发源=强制补食") != std::string::npos) saw_forced_fallback = true;
        }
        check(saw_real_diag_trigger, "run_auto_eat diagnostic log records real trigger source");
        check(!saw_forced_fallback, "run_auto_eat diagnostic log never falls back to generic forced eat");
    }

    // 4. 盲审 P2 回归：0.35s 短复核窗内持续非空闲过渡帧（is_idle_hud==false）绝不可当作稳定空闲帧跳过或计入 SlotHidden；
    //    必须交由下方 run_safe_eat_with_rod_retry 走完整 2.6s 空闲等待路径（4a 延迟恢复空闲后正常吃食；4b 持续非空闲诚实报 PreWaitTimeout）。
    {
        auto draw_visible_food_slot = [&](Image& img) {
            const Rect slot = mapper.bottom_anchored_roi("food_slot", 0);
            const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
            const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
            const double r2 = 34.0 * 34.0;
            for (int y = std::max(0, slot.y); y < std::min(img.height(), slot.bottom()); ++y) {
                const double dy = static_cast<double>(y) - cy;
                for (int x = std::max(0, slot.x); x < std::min(img.width(), slot.right()); ++x) {
                    const double dx = static_cast<double>(x) - cx;
                    if (dx * dx + dy * dy <= r2) {
                        img.set_bgr(x, y, 52, 56, 62);
                    }
                }
            }
            img.fill_rect_bgr({slot.x + 28, slot.y + 28, 38, 38}, 30, 80, 220);
        };

        // 4a. 0.35s 内保持非空闲过渡帧（无零值/无食槽），0.60s 时切回空闲 HUD 并呈现真实零值与食槽 -> 正常吃食恢复，零跳过。
        {
            PondTestClock clk;
            clk.t = 400.0;
            const double ready_t = clk.t + 0.60;
            CountingPondTouch tb;
            TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));

            struct TimedIdleHud final : IHudProbe {
                const PondTestClock* clock = nullptr;
                double idle_after_s = 0.0;
                bool is_idle_hud(const ImageView&, const CoordMapper&) override {
                    return clock != nullptr && clock->now_s() >= idle_after_s;
                }
                bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }
            } hud;
            hud.clock = &clk;
            hud.idle_after_s = ready_t;

            struct TransitionFrames final : IFrameSource {
                const PondTestClock* clock = nullptr;
                const CountingPondTouch* touch = nullptr;
                double idle_after_s = 0.0;
                Image transition_img;
                Image hungry_idle_img;
                Image restored_idle_img;
                Result<Image> capture() override {
                    if (clock == nullptr || clock->now_s() < idle_after_s) {
                        return Result<Image>::success(transition_img.clone());
                    }
                    if (touch != nullptr && touch->short_clicks >= 1) {
                        return Result<Image>::success(restored_idle_img.clone());
                    }
                    return Result<Image>::success(hungry_idle_img.clone());
                }
            } frames;
            frames.clock = &clk;
            frames.touch = &tb;
            frames.idle_after_s = ready_t;
            frames.transition_img = Image(1280, 720, 3);
            frames.transition_img.fill_bgr(75, 145, 85);
            frames.restored_idle_img = frames.transition_img.clone();
            frames.hungry_idle_img = frames.transition_img.clone();
            draw_hollow_orange_zero(frames.hungry_idle_img);
            draw_visible_food_slot(frames.hungry_idle_img);

            FoodVision food;
            PondStubOcr ocr;
            std::vector<std::string> logs;

            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &tg;
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.food = &food;
            ctx.ocr = &ocr;
            ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

            PondFishingConfig cfg = PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":true,"auto_lock_pitch":false})");
            PatrolFishingResult out{};
            pond_internal::PondPatrolSession sess(ctx, cfg, out);
            sess.geometry = Size{1280, 720};
            sess.safe = Rect{0, 0, 1280, 720};
            sess.deadline = clk.now_s() + 60.0;

            pond_internal::PondTickState ts{};
            pond_internal::PondConfirmedCastCtx cc{};
            cc.confirm = Result<Image>::success(frames.transition_img.clone());
            cc.cf = cc.confirm.value.view();
            cc.confirmed_scene.size = Size{1280, 720};
            cc.confirmed_route.feet = Point{640, 420};
            FishShadow tracked{};
            tracked.cx = 500;
            tracked.cy = 320;
            AimCastOutcome aim{};
            aim.cast_released = false;
            aim.stamina_exhausted = true;
            aim.status = AimCastStatus::StaminaExhausted;

            services::AimStaminaAbortRecord rec{};
            rec.trigger = services::EatTriggerSource::AimLowStaminaToast;
            rec.toast_score = 0.90;
            rec.eat_pt = mapper.bottom_anchored_point("eat_button");
            services::set_last_aim_stamina_abort_record(rec);

            const auto flow = sess.run_pond_reel_and_post(ts, cc, aim, false, tracked, {500, 320}, 0.2);
            check(flow == pond_internal::PondFlow::ContinueTick && out.ok,
                  "P2 non-idle >0.35s transition frame hands off to 2.6s wait and restores cleanly");
            check(tb.short_clicks == 1 && out.eat_attempts == 1,
                  "P2 non-idle >0.35s transition frame does NOT skip eat and completes 1 real eat click");
            bool saw_skip_warn = false;
            for (const auto& line : logs) {
                if (line.find("跳过盲点空处") != std::string::npos) saw_skip_warn = true;
            }
            check(!saw_skip_warn, "P2 non-idle transition frame never logs false unconfirmed-visual skip");
        }

        // 4b. 全程持续非空闲帧（>0.35s 且超过 2.6s）：绝不误跳过或计入 SlotHidden，必须交由安全补食诚实报 PreWaitTimeout。
        {
            PondTestClock clk;
            clk.t = 500.0;
            CountingPondTouch tb;
            TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
            PondStubHud hud;
            hud.idle = false;
            hud.rod = true;

            struct NonIdleFrames final : IFrameSource {
                Image img;
                Result<Image> capture() override { return Result<Image>::success(img.clone()); }
            } frames;
            frames.img = Image(1280, 720, 3);
            frames.img.fill_bgr(75, 145, 85);

            FoodVision food;
            PondStubOcr ocr;
            std::vector<std::string> logs;

            TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &tg;
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.food = &food;
            ctx.ocr = &ocr;
            ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

            PondFishingConfig cfg = PondFishingConfig::from_json(
                R"({"patrol_minutes":5,"use_onnx":false,"auto_eat":true,"auto_lock_pitch":false})");
            PatrolFishingResult out{};
            pond_internal::PondPatrolSession sess(ctx, cfg, out);
            sess.geometry = Size{1280, 720};
            sess.safe = Rect{0, 0, 1280, 720};
            sess.deadline = clk.now_s() + 60.0;

            pond_internal::PondTickState ts{};
            pond_internal::PondConfirmedCastCtx cc{};
            cc.confirm = Result<Image>::success(frames.img.clone());
            cc.cf = cc.confirm.value.view();
            cc.confirmed_scene.size = Size{1280, 720};
            cc.confirmed_route.feet = Point{640, 420};
            FishShadow tracked{};
            tracked.cx = 500;
            tracked.cy = 320;
            AimCastOutcome aim{};
            aim.cast_released = false;
            aim.stamina_exhausted = true;
            aim.status = AimCastStatus::StaminaExhausted;

            services::AimStaminaAbortRecord rec{};
            rec.trigger = services::EatTriggerSource::AimLowStaminaToast;
            rec.toast_score = 0.90;
            rec.eat_pt = mapper.bottom_anchored_point("eat_button");
            services::set_last_aim_stamina_abort_record(rec);

            const auto flow = sess.run_pond_reel_and_post(ts, cc, aim, false, tracked, {500, 320}, 0.2);
            check(flow == pond_internal::PondFlow::BreakLoop && !out.ok,
                  "P2 persistently non-idle frame stops via pre-eat guard instead of false skip");
            check(out.error_code == "eat_pre_wait_timeout",
                  "P2 persistently non-idle frame reports eat_pre_wait_timeout (not eat_slot_hidden)");
            check(tb.clicks == 0 && tb.short_clicks == 0 && out.eat_attempts == 0,
                  "P2 persistently non-idle frame performs 0 blind eat clicks");
            bool saw_skip_warn = false;
            for (const auto& line : logs) {
                if (line.find("跳过盲点空处") != std::string::npos) saw_skip_warn = true;
            }
            check(!saw_skip_warn, "P2 persistently non-idle frame never enters unconfirmed-visual skip branch");
        }
    }
}

void test_patrol_stamina_hidden_slot_and_post_eat_grace() {
    CoordMapper mapper(1280, 720);
    Image clean_frame(1280, 720, 3);
    clean_frame.fill_bgr(75, 145, 85);

    // 在 hunger_zero ROI 内构造一枚符合几何特征的空心橙色 "0"，模拟吃完后偶发残帧或旧帧触发。
    Image stale_zero_frame = clean_frame.clone();
    const Rect hz_roi = mapper.bottom_anchored_roi("hunger_zero", 0);
    const int x0 = hz_roi.x + 16;
    const int y0 = hz_roi.y + 14;
    for (int y = y0; y < y0 + 16; ++y) {
        for (int x = x0; x < x0 + 11; ++x) {
            const bool border = (x < x0 + 3 || x >= x0 + 8 || y < y0 + 3 || y >= y0 + 13);
            if (border) {
                stale_zero_frame.set_bgr(x, y, 20, 115, 240);
            }
        }
    }

    FoodVision food;
    check(food.inspect(stale_zero_frame.view(), mapper).hunger_zero,
          "synthetic hollow orange zero triggers FoodVision::inspect");

    struct CleanFrames final : IFrameSource {
        Image img;
        Result<Image> capture() override { return Result<Image>::success(img.clone()); }
    } frames;
    frames.img = clean_frame.clone();

    struct LocalClock final : IClock {
        double t = 500.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    } clk;
    struct LocalCountingTouch final : ITouchBackend {
        int clicks = 0;
        int short_clicks = 0;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { ++clicks; return true; }
        bool click_short(int, int, int, int, int) override { ++short_clicks; return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku));
    VirtualJoystick stick(tg, mapper, clk);
    struct LocalHud final : IHudProbe {
        bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return true; }
        bool is_idle_hud(const ImageView&, const CoordMapper&) override { return true; }
    } hud;
    struct LocalOcr final : IOcrProvider {
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override { return {}; }
    } ocr;
    std::vector<std::string> logs;

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &tg;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;
    ctx.food = &food;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    // 1. 刚补食成功（< 3.0s 保护窗内）：即使首帧检出残留 0，直接跳过二次补食不误杀巡海。
    food.record_eat_succeeded(clk.now_s());
    clk.t += 0.5;
    int eat_attempts = 0;
    bool ate_now = false;
    const bool ok_in_grace = fishing_core::ensure_patrol_stamina_ok(
        ctx, stick, stale_zero_frame.view(), /*auto_eat=*/true, eat_attempts, &ate_now, false);
    check(ok_in_grace && !ate_now && eat_attempts == 0 && tb.clicks == 0 && tb.short_clicks == 0,
          "patrol stamina guard skips stale trigger within post-eat grace window with 0 clicks");

    // 2. 保护窗过期后若偶发单帧检出 0，但稳态空闲帧无指示且快捷栏自动隐藏（体力充足）：
    //    绝不强升为强制补食触发 SlotHidden，0 盲点返回 true 继续巡海。
    clk.t += FoodVision::kDefaultPostEatGraceS + 1.0;
    const bool ok_hidden_full = fishing_core::ensure_patrol_stamina_ok(
        ctx, stick, stale_zero_frame.view(), /*auto_eat=*/true, eat_attempts, &ate_now, false);
    check(ok_hidden_full && !ate_now && eat_attempts == 0 && tb.clicks == 0 && tb.short_clicks == 0,
          "patrol stamina guard accepts NotNeeded when live idle frame has hidden slot and no stamina indicator");
    bool saw_false_slot_hidden_or_reject = false;
    for (const auto& line : logs) {
        if (line.find("快捷食物栏不可见") != std::string::npos ||
            line.find("拒绝静默放行") != std::string::npos) {
            saw_false_slot_hidden_or_reject = true;
        }
    }
    check(!saw_false_slot_hidden_or_reject,
          "patrol stamina guard emits neither false SlotHidden nor false NotNeeded rejection");
}

} // namespace

int main() {
    test_measure_dx();
    test_side_level_band();
    test_ahead_near_bank();
    test_corner_turn_guard();
    test_corner_straight_reset();
    test_clamp_large_turn_water_normal();
    test_pr1630_patrol_jump_state_and_touch_guard();
    test_pr1518_visit_request_detection_whitelist_and_guard();
    test_p1_30_watchdog_motion_clearing_and_f05_gold_priority();
    test_pond_reel_post_unverified_release_auto_retracts_residual_active_line();
    test_p1_game_restart_splash_guard_stops_before_blind_tap();
    test_p3_1_step_move_failure_logs_warning_honestly();
    test_pond_stamina_cancel_hint_suppressed_and_slot_hidden_guard();
    test_patrol_stamina_hidden_slot_and_post_eat_grace();
    if (g_failed == 0) {
        std::cout << "[test_pond_p1_fixes] ALL PASSED (14/14)\n";
        return 0;
    }
    std::cerr << "[test_pond_p1_fixes] FAILED count=" << g_failed << "\n";
    return 1;
}
