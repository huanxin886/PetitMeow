#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/pond.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "tasks/fishing/pond/pond_inner_bank.hpp"
#include "tasks/fishing/pond/pond_patrol_jump.hpp"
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
    int downs = 0;
    int ups = 0;
    bool touch_down(int, int, int, int) override { ++downs; return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { ++ups; return true; }
    bool click(int x, int y, int, int) override { clicks.push_back({x, y}); return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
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
    if (g_failed == 0) {
        std::cout << "[test_pond_p1_fixes] ALL PASSED (9/9)\n";
        return 0;
    }
    std::cerr << "[test_pond_p1_fixes] FAILED count=" << g_failed << "\n";
    return 1;
}
