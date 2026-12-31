#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

// 物理验证 L2 petit_services 独立静态库零向上依赖 petit_core / 上层业务头文件。
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace {

using namespace petit;
using namespace petit::perception;
using namespace petit::services;

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct RecordedTouch {
    std::string kind;
    int x = 0;
    int y = 0;
    int extra = 0;
};

class MockTouchBackend final : public ITouchBackend {
public:
    bool fail_click = false;
    bool fail_click_short = false;
    std::vector<RecordedTouch> events;

    bool touch_down(int c, int x, int y, int) override { events.push_back({"down", x, y, c}); return true; }
    bool touch_move(int c, int x, int y, int) override { events.push_back({"move", x, y, c}); return true; }
    bool touch_up(int c) override { events.push_back({"up", 0, 0, c}); return true; }
    bool click(int x, int y, int c, int) override {
        if (fail_click) return false;
        events.push_back({"click", x, y, c});
        return true;
    }
    bool click_short(int x, int y, int ms, int, int) override {
        events.push_back({"click_short", x, y, ms});
        return !fail_click_short;
    }
    bool swipe(int x1, int y1, int, int, int ms, int, int) override {
        events.push_back({"swipe", x1, y1, ms});
        return true;
    }
    bool click_key(int keycode) override { events.push_back({"key", keycode, 0, 0}); return true; }

    int count_kind(std::string_view k) const {
        int n = 0;
        for (const auto& e : events) { if (e.kind == k) ++n; }
        return n;
    }
    bool has_click_near(Point pt, int tol = 4) const {
        for (const auto& e : events) {
            if ((e.kind == "click" || e.kind == "click_short") &&
                std::abs(e.x - pt.x) <= tol && std::abs(e.y - pt.y) <= tol) {
                return true;
            }
        }
        return false;
    }
    bool has_key(int keycode) const {
        for (const auto& e : events) { if (e.kind == "key" && e.x == keycode) return true; }
        return false;
    }
};

struct TestEnv {
    CoordMapper mapper{1280, 720};
    MockTouchBackend backend{};
    TouchGuard touch{backend, capability_for_backend(BackendMode::Shizuku)};
    double now_s = 10.0;
    ServiceContext ctx{};

    TestEnv() {
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = ServiceClock{[this]() { return now_s; },
                                 [this](double dt) { if (dt > 0.0) now_s += dt; }};
    }
};

Image make_bgr_frame(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    Image img(w, h, PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void paint_axe_and_ring(Image& frame, const CoordMapper& mapper) {
    const Point c = mapper.point("cast_button");
    const double s = mapper.scale();
    const int r_lim = static_cast<int>(std::lround(46.0 * s));
    for (int dy = -r_lim; dy <= r_lim; ++dy) {
        for (int dx = -r_lim; dx <= r_lim; ++dx) {
            const double d = std::hypot(dx, dy) / s;
            const int x = c.x + dx, y = c.y + dy;
            if (x < 0 || x >= frame.width() || y < 0 || y >= frame.height()) continue;
            if (d >= 36.0 && d <= 44.0) frame.set_bgr(x, y, 185, 195, 205);
            else if (d < 36.0) frame.set_bgr(x, y, 78, 86, 94);
        }
    }
    frame.fill_rect_bgr({c.x, c.y - 16, 4, 37}, 242, 242, 242);
    frame.fill_rect_bgr({c.x - 14, c.y - 16, 17, 11}, 242, 242, 242);
}

Image make_synthetic_yellow_icon(bool is_tongs) {
    constexpr int kSize = 44;
    Image icon(kSize, kSize, PixelFormat::BGRA32, 0);
    const double cx = (kSize - 1) * 0.5, cy = (kSize - 1) * 0.5;
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            if (std::hypot(x - cx, y - cy) > 19.5) continue;
            std::uint8_t b = 20, g = 215, r = 245; // HSV H≈26, S≈234, V=245
            if (is_tongs) {
                if ((std::abs((x - 12) - (y - 10)) <= 2 && y >= 10 && y <= 32) ||
                    (std::abs((32 - x) - (y - 10)) <= 2 && y >= 10 && y <= 24)) {
                    b = 35; g = 45; r = 70;
                }
            } else {
                if ((y >= 11 && y <= 16 && x >= 11 && x <= 33) ||
                    (x >= 20 && x <= 24 && y >= 16 && y <= 34)) {
                    b = 245; g = 245; r = 245;
                }
            }
            icon.set_bgra(x, y, b, g, r, 255);
        }
    }
    return icon;
}

void blit_bgra(Image& dst, const Image& src, int dx, int dy) {
    for (int y = 0; y < src.height(); ++y) {
        const int ty = dy + y;
        if (ty < 0 || ty >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int tx = dx + x;
            if (tx < 0 || tx >= dst.width()) continue;
            const std::uint8_t* p = src.ptr(x, y);
            if (p[3] >= 128) dst.set_bgr(tx, ty, p[0], p[1], p[2]);
        }
    }
}

void test_tool_rod_already_equipped_and_debounce() {
    TestEnv env;
    int probe_calls = 0;
    bool rod_state = true;
    const Image frame = make_bgr_frame(1280, 720, 40, 50, 60);
    env.ctx.is_rod_equipped = [&](const ImageView&, const CoordMapper&) { ++probe_calls; return rod_state; };
    env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

    FramePerception fp;
    fp.reset_for_frame(frame.view(), 1u);
    ToolService svc;

    expect_true(svc.probe_rod_equipped(env.ctx, fp) && svc.probe_rod_equipped(env.ctx, fp),
                "rod probe detects equipped and serves cache on same frame");
    expect_true(probe_calls == 1 && svc.rod_probe_calls() == 1u && fp.stats().slot_cache_hits >= 1u,
                "same-frame rod probe invokes detector only once");
    expect_true(fp.cached_tool().has_value() && fp.cached_tool()->rod_equipped,
                "ToolPerception slot stores rod_equipped=true");

    const auto already = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, true, GuardPolicy::standard());
    expect_true(already.ok() && already.status == ToolSwitchStatus::AlreadyInDesiredState &&
                    !already.wheel_opened && env.backend.events.empty(),
                "already equipped rod never opens wheel or touches screen");

    // 防抖复核：首帧误判未持竿，防抖复核恢复持竿 -> 跳过轮盘展开。
    rod_state = false;
    int cap_seq = 0;
    env.ctx.capture_frame = [&]() {
        if (++cap_seq >= 1) rod_state = true;
        return Result<Image>::success(frame.clone());
    };
    fp.reset_for_frame(frame.view(), 2u);
    const auto deb = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, true, GuardPolicy::standard());
    expect_true(deb.ok() && deb.status == ToolSwitchStatus::AlreadyInDesiredState && env.backend.events.empty(),
                "debounce recovery avoids opening wheel with zero touch");
}

void test_tool_rod_equip_and_stow_with_expand_diff_guard() {
    TestEnv env;
    const Image dark = make_bgr_frame(1280, 720, 30, 30, 30);
    Image expanded = make_bgr_frame(1280, 720, 30, 30, 30);
    expanded.fill_rect_bgr(env.mapper.map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0}), 220, 225, 230);

    bool rod_eq = false, wheel_should_expand = false;
    std::vector<OcrHit> ocr_hits;
    env.ctx.is_rod_equipped = [&](const ImageView&, const CoordMapper&) { return rod_eq; };
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) { return ocr_hits; };
    env.ctx.capture_frame = [&]() {
        // 仅在真正长按工具轮盘钮后返回展开画面，防抖阶段保持未展开态。
        const bool is_open = wheel_should_expand && env.backend.count_kind("down") > 0;
        return Result<Image>::success(is_open ? expanded.clone() : dark.clone());
    };

    ToolService svc;
    FramePerception fp;
    fp.reset_for_frame(dark.view(), 10u);

    // 1. 未展开（帧差 0 < 18 且无 OCR）-> 拒绝盲点 wheel_rod 防误触「星湾」。
    const auto blocked = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, true, GuardPolicy::standard());
    expect_true(!blocked.ok() && blocked.status == ToolSwitchStatus::WheelExpandUnconfirmed &&
                    !blocked.wheel_opened && blocked.last_expand_diff < 18.0 &&
                    !env.backend.has_click_near(env.mapper.point("wheel_rod")),
                "unexpanded wheel refuses blind click on wheel_rod");

    // 2. 展开帧差 >= 18 -> 允许点击回退坐标 wheel_rod 装备钓竿。
    env.backend.events.clear();
    wheel_should_expand = true;
    fp.reset_for_frame(dark.view(), 11u);
    const auto eq = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, true, GuardPolicy::standard());
    expect_true(eq.ok() && eq.status == ToolSwitchStatus::Switched && eq.wheel_opened &&
                    !eq.used_ocr_hit && eq.last_expand_diff >= 18.0 &&
                    env.backend.has_click_near(env.mapper.point("wheel_rod")),
                "expanded wheel equips rod via frame-diff guard");

    // 3. 收竿（want_equipped=false）：优先 OCR 命中坐标并在点击后复核脱手。
    env.backend.events.clear();
    rod_eq = true;
    const Point ocr_pt{1012, 118};
    ocr_hits = {{"钓竿", {ocr_pt.x - 20, ocr_pt.y - 10, 40, 20}, 0.98}};
    env.ctx.capture_frame = [&]() {
        if (env.backend.has_click_near(ocr_pt)) rod_eq = false;
        return Result<Image>::success(expanded.clone());
    };
    fp.reset_for_frame(dark.view(), 12u);
    const auto stowed = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, false, GuardPolicy::standard());
    expect_true(stowed.ok() && stowed.status == ToolSwitchStatus::Switched && !stowed.equipped_after &&
                    stowed.used_ocr_hit && env.backend.has_click_near(ocr_pt),
                "stow rod clicks OCR-located slot and verifies unstowed");

    // 4. 点击工具槽位注入失败 -> 显式返回 TouchInjectFailed + EnvRuntimeUnavailable。
    env.backend.events.clear();
    env.backend.fail_click = true;
    rod_eq = true;
    fp.reset_for_frame(dark.view(), 13u);
    const auto inject_fail = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, false, GuardPolicy::standard());
    expect_true(!inject_fail.ok() && inject_fail.status == ToolSwitchStatus::TouchInjectFailed &&
                    inject_fail.error_code == ErrorCode::EnvRuntimeUnavailable,
                "wheel slot click injection failure returns TouchInjectFailed");
}

void test_tool_axe_readonly_and_forbid_wheel_policy() {
    TestEnv env;
    Image frame = make_bgr_frame(1280, 720, 37, 37, 37);
    paint_axe_and_ring(frame, env.mapper);
    int ocr_calls = 0;
    env.ctx.is_rod_equipped = [](const ImageView&, const CoordMapper&) { return false; };
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) { ++ocr_calls; return std::vector<OcrHit>{}; };
    env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

    ToolService svc;
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 20u);

    expect_true(svc.probe_axe_ready(env.ctx, fp) && svc.probe_axe_ready(env.ctx, fp),
                "pure-icon axe button passes read-only probe and caches on same frame");
    expect_true(ocr_calls == 1 && svc.axe_probe_calls() == 1u && env.backend.events.empty() &&
                    fp.cached_tool().has_value() && fp.cached_tool()->axe_ready,
                "axe probe calls OCR once, updates ToolPerception, and sends zero touch");

    // 砍树 allow_tool_wheel=false 与高危期均严禁开轮盘。
    const Image blank = make_bgr_frame(1280, 720, 37, 37, 37);
    fp.reset_for_frame(blank.view(), 21u);
    const auto denied = svc.set_tool_equipped(env.ctx, fp, ToolKind::Axe, true, GuardPolicy::woodcutting());
    expect_true(!denied.ok() && denied.status == ToolSwitchStatus::PolicyDenied &&
                    denied.error_code == ErrorCode::TaskPreconditionFailed && env.backend.events.empty(),
                "allow_tool_wheel=false strictly forbids opening wheel for axe");

    GuardPolicy hr_policy{};
    hr_policy.high_risk_no_touch = true; hr_policy.allow_tool_wheel = false;
    const auto hr_denied = svc.set_tool_equipped(env.ctx, fp, ToolKind::FishingRod, true, hr_policy);
    expect_true(hr_denied.status == ToolSwitchStatus::PolicyDenied && env.backend.events.empty(),
                "high_risk_no_touch denies tool wheel with zero touch");
}

void test_tool_table_driven_custom_extension() {
    TestEnv env;
    bool cam_eq = false;
    ToolService svc;
    ToolWheelSpec cam{};
    cam.kind = ToolKind::Custom;
    cam.id = "camera";
    cam.display_name = "相机";
    cam.ocr_keywords = {"相机", "Camera"};
    cam.verify_after_equip = true;
    cam.custom_equipped_probe = [&](const ServiceContext&, FramePerception&) { return cam_eq; };
    svc.register_tool_spec(std::move(cam));

    expect_true(svc.find_spec(ToolKind::Custom, "camera") != nullptr && svc.find_spec_by_id("camera") != nullptr,
                "custom tool spec registered in table");

    const Image frame = make_bgr_frame(1280, 720, 40, 40, 40);
    const Point cam_pt{1030, 260};
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) {
        return std::vector<OcrHit>{{"CAMERA", {cam_pt.x - 18, cam_pt.y - 10, 36, 20}, 0.96}};
    };
    env.ctx.capture_frame = [&]() {
        if (env.backend.has_click_near(cam_pt)) cam_eq = true;
        return Result<Image>::success(frame.clone());
    };

    FramePerception fp;
    fp.reset_for_frame(frame.view(), 30u);
    const auto res = svc.set_tool_equipped(env.ctx, fp, ToolKind::Custom, true, GuardPolicy::standard(), "camera");
    expect_true(res.ok() && res.status == ToolSwitchStatus::Switched && res.used_ocr_hit &&
                    res.equipped_after && env.backend.has_click_near(cam_pt),
                "table-driven custom tool equips via OCR without changing service code");
}

void test_tool_yellow_catch_single_track_dedup() {
    TestEnv env;
    const Image tongs_icon = make_synthetic_yellow_icon(true);
    const Image bug_icon = make_synthetic_yellow_icon(false);
    Image frame = make_bgr_frame(1280, 720, 80, 120, 95);
    blit_bgra(frame, tongs_icon, 560, 260);

    ToolService svc;
    svc.set_tongs_template(tongs_icon);
    svc.set_bug_net_template(bug_icon);

    FramePerception fp;
    fp.reset_for_frame(frame.view(), 42u);
    const auto tongs_hit = svc.detect_yellow_catch(env.ctx, fp, ToolKind::Tongs);
    const auto bug_hit = svc.detect_yellow_catch(env.ctx, fp, ToolKind::BugNet);
    const auto both = svc.detect_tongs_and_bug_net(env.ctx, fp, true, true);

    expect_true(svc.yellow_candidate_extract_calls() == 1u,
                "Tongs + BugNet + combined call on same frame extract HSV candidates only ONCE");
    expect_true(tongs_hit.has_value() && tongs_hit->tool == ToolKind::Tongs && tongs_hit->score >= 0.82 &&
                    !bug_hit.has_value() && both.tongs.has_value() && !both.bug_net.has_value(),
                "single-track yellow catch matches tongs and rejects rival bug net");
    expect_true(fp.cached_tool().has_value() && fp.cached_tool()->catch_icon_visible &&
                    fp.cached_tool()->action_pt == tongs_hit->center,
                "ToolPerception slot synced with catch icon hit");

    fp.reset_for_frame(frame.view(), 43u);
    (void)svc.detect_yellow_catch(env.ctx, fp, ToolKind::Tongs);
    expect_true(svc.yellow_candidate_extract_calls() == 2u, "new frame triggers fresh HSV extraction");
}

void test_tool_health_broken_and_bait_exhausted() {
    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 25, 25, 25);
    int ocr_calls = 0;
    std::vector<OcrHit> hits;
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) { ++ocr_calls; return hits; };

    ToolService svc;
    FramePerception fp;

    hits = {{"鱼竿损坏，无法继续使用", {400, 200, 220, 32}, 0.97}};
    fp.reset_for_frame(frame.view(), 50u);
    const auto broken = svc.probe_tool_health(env.ctx, fp);
    const auto broken_res = svc.check_tool_health(env.ctx, fp);
    expect_true(broken.issue == ToolHealthIssue::ToolBroken && broken.error_code == ErrorCode::GuardToolBroken &&
                    error_code_to_string(broken.error_code) == "GUARD_TOOL_BROKEN" &&
                    !broken_res.ok() && broken_res.code == ErrorCode::GuardToolBroken && ocr_calls == 1,
                "tool broken returns GUARD_TOOL_BROKEN and reuses FramePerception OCR cache");

    hits = {{"当前没有鱼饵，无法抛竿", {400, 200, 240, 32}, 0.96}};
    fp.reset_for_frame(frame.view(), 51u);
    const auto no_bait = svc.check_tool_health(env.ctx, fp);
    expect_true(!no_bait.ok() && no_bait.code == ErrorCode::GuardBaitExhausted &&
                    error_code_to_string(no_bait.code) == "GUARD_BAIT_EXHAUSTED",
                "no bait returns GUARD_BAIT_EXHAUSTED");

    hits = {{"钓到了青鱼", {400, 200, 120, 30}, 0.98}};
    fp.reset_for_frame(frame.view(), 52u);
    expect_true(svc.check_tool_health(env.ctx, fp).ok(), "normal toast passes tool health check");
}

void test_eat_same_frame_cache_no_duplicate_inspect() {
    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 50, 60, 70);
    int inspect_calls = 0, idle_calls = 0;
    env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { ++idle_calls; return true; };

    AutoEatService eat;
    FoodProbeHooks hooks{};
    hooks.inspect_food = [&](const ImageView&, const CoordMapper&) {
        ++inspect_calls;
        return FoodPerception{true, false, false, true, true, false, 0.0, 0.0};
    };
    eat.set_probe_hooks(std::move(hooks));

    FramePerception fp;
    fp.reset_for_frame(frame.view(), 100u);
    fp.store_hud(HudPerception{true, true, false, "idle"});
    fp.store_dialogue(DialoguePerception{});
    fp.store_overlay(OverlayPerception{});

    const GuardPolicy p = GuardPolicy::standard();
    const auto v1 = eat.evaluate_stamina(env.ctx, fp, p, 10.0);
    const bool ready = eat.is_pre_eat_hud_ready(env.ctx, fp, p);
    const auto v2 = eat.evaluate_stamina(fp, p, 10.0);
    const auto exec = eat.execute_eat(env.ctx, fp, p, 10.0);

    expect_true(v1.decision == StaminaDecision::NotNeeded && ready &&
                    v2.decision == StaminaDecision::NotNeeded && exec.outcome == EatOutcome::NotNeeded,
                "healthy frame evaluates NotNeeded cleanly");
    expect_true(inspect_calls == 1 && eat.food_inspect_calls() == 1u && idle_calls == 0 &&
                    fp.stats().slot_cache_misses == 1u && fp.stats().slot_cache_hits >= 2u,
                "same-frame evaluate + hud_ready + execute calls food vision only ONCE");
}

void test_eat_toast_single_latch_and_defer_while_casting() {
    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 45, 55, 65);
    FoodPerception scripted{true, true, false, true, true, false, 0.9, 0.0};
    bool hud_idle = true;
    env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { return hud_idle; };
    env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

    AutoEatService eat;
    FoodProbeHooks hooks{};
    hooks.inspect_food = [&](const ImageView&, const CoordMapper&) { return scripted; };
    hooks.has_hud_feedback = [](const ImageView&, const ImageView&, const CoordMapper&) { return true; };
    eat.set_probe_hooks(std::move(hooks));

    // 1. 抛竿蓄力 defer_eat_while_casting=true -> 延迟且零触控。
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 200u);
    GuardPolicy casting = GuardPolicy::standard();
    casting.defer_eat_while_casting = true;
    const auto v_cast = eat.evaluate_stamina(env.ctx, fp, casting, env.now_s);
    const auto e_cast = eat.execute_eat(env.ctx, fp, casting, env.now_s);
    expect_true(v_cast.decision == StaminaDecision::DeferredCasting &&
                    e_cast.outcome == EatOutcome::Deferred && env.backend.events.empty(),
                "defer_eat_while_casting defers eat with zero touch");

    // 2. 低体力长吐司（>4.2s 冷却）：吃一次后锁存防重吃；HUD 隐藏期绝不解锁；饥饿归零直通；空闲消退解锁。
    scripted.hunger_zero = false;
    scripted.low_stamina_toast = true;
    int caps = 0;
    env.ctx.capture_frame = [&]() {
        if (env.backend.count_kind("click_short") >= 1 && ++caps == 1) scripted.low_stamina_toast = false;
        return Result<Image>::success(frame.clone());
    };
    fp.reset_for_frame(frame.view(), 201u);
    const auto first = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(first.outcome == EatOutcome::AteRestored && eat.toast_latch().consumed(),
                "toast eat restores stamina and arms latch");

    env.now_s += 5.0;
    scripted.low_stamina_toast = true;
    env.backend.events.clear();
    fp.reset_for_frame(frame.view(), 202u);
    const auto sup_v = eat.evaluate_stamina(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    const auto sup_e = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(sup_v.decision == StaminaDecision::LatchSuppressed &&
                    sup_e.outcome == EatOutcome::Deferred && env.backend.events.empty(),
                "armed toast latch prevents duplicate eat on long toast");

    hud_idle = false;
    scripted.low_stamina_toast = false;
    fp.reset_for_frame(frame.view(), 203u);
    (void)eat.evaluate_stamina(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(eat.toast_latch().consumed(), "hidden HUD never unlocks latch");

    hud_idle = true;
    scripted.hunger_zero = true;
    scripted.low_stamina_toast = true;
    fp.reset_for_frame(frame.view(), 204u);
    expect_true(eat.evaluate_stamina(env.ctx, fp, GuardPolicy::standard(), env.now_s).decision == StaminaDecision::NeedEat,
                "hunger_zero bypasses toast latch");

    scripted.hunger_zero = false;
    scripted.low_stamina_toast = false;
    fp.reset_for_frame(frame.view(), 205u);
    (void)eat.evaluate_stamina(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(!eat.toast_latch().consumed(), "clear idle HUD with faded toast unlocks latch");

    // 3. StaminaToastLatch 边缘状态机断言（迁自 test_stamina_toast_latch.cpp）。
    StaminaToastLatch latch{};
    latch.on_eat_result(true, EatOutcome::AteRestored, false, 0);
    expect_true(latch.consumed() && !latch.should_trigger(false, true) && latch.should_trigger(true, true),
                "latch blocks pure toast while preserving hunger_zero bypass");
    latch.on_eat_result(true, EatOutcome::CircuitBroken, true, 1);
    expect_true(!latch.consumed(), "first bag misopen resets toast latch for quick retry");
    latch.on_eat_result(true, EatOutcome::CircuitBroken, false, 0);
    expect_true(!latch.consumed(), "non-restored circuit break does not consume latch");
    latch.on_eat_result(true, EatOutcome::OvereatDismissed, false, 0);
    expect_true(latch.consumed(), "OvereatDismissed consumes toast latch");
    latch.observe(true, false, false, false);
    expect_true(latch.consumed(), "observe with food_slot_visible=false keeps latch consumed");
    latch.observe(true, true, false, false);
    expect_true(!latch.consumed(), "observe unlocks latch after fade");
    latch.on_eat_result(true, EatOutcome::NoFoodConfigured, false, 0);
    expect_true(latch.consumed(), "NoFoodConfigured consumes toast latch");
}

void test_eat_3x_bag_misopen_backoff_circuit_break_and_diagnostics() {
    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 40, 40, 40);
    bool bag_open = false;
    int close_needed = 1;
    env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
    env.ctx.capture_frame = [&]() {
        const int close_ops = env.backend.count_kind("click") + env.backend.count_kind("key");
        if (bag_open && close_ops >= close_needed) bag_open = false;
        else if (!bag_open && env.backend.count_kind("click_short") > 0 && close_ops == 0) bag_open = true;
        return Result<Image>::success(frame.clone());
    };

    AutoEatServiceConfig cfg{};
    cfg.max_eat_attempts = 1;
    cfg.food_bag_circuit_limit = 3;
    AutoEatService eat(cfg);

    FoodProbeHooks hooks{};
    hooks.inspect_food = [&](const ImageView&, const CoordMapper&) {
        return FoodPerception{!bag_open, !bag_open, false, true, !bag_open, bag_open, 0.9, 0.0};
    };
    hooks.detect_food_bag = [&](const ImageView&, const CoordMapper&) {
        FoodBagHit hit{};
        if (bag_open) { hit.kind = FoodBagKind::PortableFoodBag; hit.close_pt = env.mapper.point("close_button"); }
        return hit;
    };
    eat.set_probe_hooks(std::move(hooks));
    FramePerception fp;

    // 第 1 次误开：默认 X 关包 -> BagMisopened + 1.0s 短退避。
    env.backend.events.clear();
    close_needed = 1; bag_open = false;
    fp.reset_for_frame(frame.view(), 300u);
    const auto r1 = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r1.outcome == EatOutcome::CircuitBroken && r1.food_bag_misopened && !r1.food_bag_circuit_broken &&
                    r1.error_code == ErrorCode::GuardEatBlocked && r1.diagnostics.reason == EatStopReason::BagMisopened &&
                    eat.bag_backoff().openings() == 1 && std::abs((eat.cooldown_until_s() - env.now_s) - 1.0) < 0.05,
                "1st bag misopen attributes BagMisopened and sets 1.0s cooldown");

    // 第 2 次误开：2 次默认 X -> 高位 X 纠偏 -> BACK 键兜底 -> 4.2s 退避。
    env.now_s += 2.0;
    env.backend.events.clear();
    close_needed = 4; bag_open = false;
    fp.reset_for_frame(frame.view(), 301u);
    const auto r2 = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    const Point high_x = env.mapper.map_point({Anchor::TopRight, -66.0, 35.0});
    expect_true(r2.food_bag_misopened && !r2.food_bag_circuit_broken && eat.bag_backoff().openings() == 2 &&
                    env.backend.has_click_near(env.mapper.point("close_button")) &&
                    env.backend.has_click_near(high_x) && env.backend.has_key(common::kAndroidKeyBack) &&
                    std::abs((eat.cooldown_until_s() - env.now_s) - 4.2) < 0.05,
                "2nd bag misopen escalates default X -> high X -> BACK key and sets 4.2s cooldown");

    // 第 3 次误开：达到上限 3 -> 熔断 BagCircuitBroken + GuardEatBlocked + 8.0s 冷却。
    env.now_s += 5.0;
    env.backend.events.clear();
    close_needed = 1; bag_open = false;
    fp.reset_for_frame(frame.view(), 302u);
    const auto r3 = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r3.outcome == EatOutcome::CircuitBroken && r3.food_bag_circuit_broken &&
                    r3.error_code == ErrorCode::GuardEatBlocked &&
                    r3.diagnostics.reason == EatStopReason::BagCircuitBroken &&
                    std::string_view(r3.diagnostics.code()) == "eat_bag_circuit_broken" &&
                    eat.bag_backoff().paused() && std::abs((eat.cooldown_until_s() - env.now_s) - 8.0) < 0.05,
                "3rd bag misopen trips circuit breaker with 8.0s cooldown");

    // 熔断后冷却到期仍零触控拦截。
    env.now_s += 15.0;
    env.backend.events.clear();
    fp.reset_for_frame(frame.view(), 303u);
    const auto v4 = eat.evaluate_stamina(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    const auto r4 = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(v4.decision == StaminaDecision::CircuitBroken && v4.is_blocked() &&
                    r4.outcome == EatOutcome::CircuitBroken && r4.error_code == ErrorCode::GuardEatBlocked &&
                    env.backend.events.empty(),
                "paused circuit breaker blocks with GuardEatBlocked and zero touch");

    // allow_back_key=false 时关包护栏绝不下发 kAndroidKeyBack。
    AutoEatService eat_no_back(cfg);
    eat_no_back.set_probe_hooks(FoodProbeHooks{
        [&](const ImageView&, const CoordMapper&) {
            return FoodPerception{!bag_open, !bag_open, false, true, !bag_open, bag_open, 0.9, 0.0};
        },
        [&](const ImageView&, const CoordMapper&) {
            FoodBagHit hit{};
            if (bag_open) { hit.kind = FoodBagKind::PortableFoodBag; hit.close_pt = env.mapper.point("close_button"); }
            return hit;
        }, {}, {}});
    env.backend.events.clear();
    close_needed = 99; bag_open = false;
    GuardPolicy no_back = GuardPolicy::standard();
    no_back.allow_back_key = false;
    fp.reset_for_frame(frame.view(), 304u);
    const auto r_nb = eat_no_back.execute_eat(env.ctx, fp, no_back, env.now_s);
    expect_true(r_nb.diagnostics.reason == EatStopReason::BagCloseUnconfirmed &&
                    r_nb.error_code == ErrorCode::GuardEatBlocked && !env.backend.has_key(common::kAndroidKeyBack),
                "allow_back_key=false never sends kAndroidKeyBack and reports BagCloseUnconfirmed");
}

void test_eat_diagnostics_reasons_and_overeat_cancel() {
    for (const EatStopReason r : {
             EatStopReason::Disabled, EatStopReason::FoodNotConfigured, EatStopReason::FoodExhausted,
             EatStopReason::PreWaitTimeout, EatStopReason::Unconfirmed, EatStopReason::ClickFailed,
             EatStopReason::StateBlocked, EatStopReason::BagMisopened, EatStopReason::BagCloseUnconfirmed,
             EatStopReason::BagCircuitBroken, EatStopReason::MaxAttemptsReached, EatStopReason::SlotHidden}) {
        const std::string_view code = eat_stop_reason_code(r);
        expect_true(!code.empty() && !std::string_view(eat_stop_reason_cn(r)).empty() &&
                        parse_eat_stop_reason(code) == r,
                    "EatStopReason code/cn/parse roundtrip");
    }

    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 45, 45, 45);
    env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
    env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

    FoodPerception scripted{true, true, false, false, true, false, 0.9, 0.0};
    auto make_hooks = [&]() {
        return FoodProbeHooks{[&](const ImageView&, const CoordMapper&) { return scripted; }, {}, {}, {}};
    };

    AutoEatService eat;
    eat.set_probe_hooks(make_hooks());
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 400u);

    GuardPolicy no_eat = GuardPolicy::standard();
    no_eat.allow_eat = false;
    const auto r_dis = eat.execute_eat(env.ctx, fp, no_eat, env.now_s);
    expect_true(r_dis.outcome == EatOutcome::PolicyDisabled &&
                    r_dis.diagnostics.reason == EatStopReason::Disabled && env.backend.events.empty(),
                "allow_eat=false attributes EatStopReason::Disabled");

    const auto r_empty = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_empty.outcome == EatOutcome::NoFoodConfigured &&
                    r_empty.diagnostics.reason == EatStopReason::FoodNotConfigured &&
                    r_empty.error_code == ErrorCode::GuardEatBlocked && env.backend.events.empty(),
                "empty food slot attributes FoodNotConfigured and GuardEatBlocked");

    scripted.food_configured = true;
    env.backend.fail_click_short = true;
    AutoEatService eat_fail;
    eat_fail.set_probe_hooks(make_hooks());
    fp.reset_for_frame(frame.view(), 401u);
    const auto r_fail = eat_fail.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_fail.outcome == EatOutcome::CircuitBroken &&
                    r_fail.diagnostics.reason == EatStopReason::ClickFailed &&
                    r_fail.error_code == ErrorCode::GuardEatBlocked,
                "failed click injection attributes EatStopReason::ClickFailed");

    env.backend.fail_click_short = false;
    env.backend.events.clear();
    const Point cancel_pt{790, 488};
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) {
        if (env.backend.has_click_near(cancel_pt)) {
            return std::vector<OcrHit>{};
        }
        return std::vector<OcrHit>{
            {"还不是很饿，继续食用吗", {680, 320, 200, 30}, 0.98},
            {"取消", {cancel_pt.x - 20, cancel_pt.y - 12, 40, 24}, 0.99},
        };
    };
    AutoEatService eat_over;
    eat_over.set_probe_hooks(make_hooks());
    fp.reset_for_frame(frame.view(), 402u);
    const auto r_over = eat_over.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_over.outcome == EatOutcome::OvereatDismissed && r_over.overeat_cancelled &&
                    r_over.error_code == ErrorCode::None && env.backend.has_click_near(cancel_pt) &&
                    r_over.attempts == 0,
                "pre-eat overeat confirm dialog clicks cancel, verifies dismissal, and avoids blind eat tap");
}

void test_eat_shared_slots_workbench_parity_and_slot_hidden_wait() {
    TestEnv env;
    const Image frame = make_bgr_frame(1280, 720, 45, 55, 65);
    int idle_calls = 0;
    env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { ++idle_calls; return true; };

    FoodPerception scripted{true, false, true, true, true, false, 0.0, 0.9};
    AutoEatService eat;
    eat.set_probe_hooks(FoodProbeHooks{
        [&](const ImageView&, const CoordMapper&) { return scripted; }, {}, {},
        [](const ImageView&, const ImageView&, const CoordMapper&) { return true; }});

    // 1. is_pre_eat_hud_ready 懒写入共享 FramePerception 槽位，且同帧外部 store_dialogue 立即生效。
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 500u);
    expect_true(eat.is_pre_eat_hud_ready(env.ctx, fp, GuardPolicy::standard()),
                "clean frame populates shared FramePerception slots and passes");
    expect_true(fp.cached_overlay().has_value() && fp.cached_hud().has_value() &&
                    fp.cached_dialogue().has_value() && idle_calls == 1,
                "shared overlay/hud/dialogue slots populated once");
    expect_true(eat.is_pre_eat_hud_ready(env.ctx, fp, GuardPolicy::standard()) && idle_calls == 1,
                "repeated same-frame check reuses shared HudPerception slot");
    expect_true(!fp.cached_food().has_value(),
                "clean frame is_pre_eat_hud_ready skips redundant FoodVision::inspect");

    // 2. exclude_workbench_cream + policy.is_workbench_ui 在纯读与懒感知接口间完全一致。
    fp.store_food(scripted);
    DialoguePerception cream{};
    cream.has_cream_bubble = true;
    fp.store_dialogue(cream);
    bool is_wb = false;
    GuardPolicy wb_policy{};
    wb_policy.exclude_workbench_cream = true; wb_policy.allow_tool_wheel = false; wb_policy.allow_back_key = false;
    wb_policy.is_workbench_ui = [&](const ImageView&, const CoordMapper&) { return is_wb; };

    const auto pure_no_mapper = eat.evaluate_stamina(fp, wb_policy, env.now_s);
    const auto pure_wb_false = eat.evaluate_stamina(fp, wb_policy, env.now_s, &env.mapper);
    const auto ctx_wb_false = eat.evaluate_stamina(env.ctx, fp, wb_policy, env.now_s);
    expect_true(pure_no_mapper.decision == StaminaDecision::HudNotReady &&
                    pure_wb_false.decision == StaminaDecision::HudNotReady &&
                    ctx_wb_false.decision == StaminaDecision::HudNotReady,
                "workbench policy with is_workbench_ui=false or omitted mapper blocks cream bubble consistently");

    is_wb = true;
    const auto pure_wb_true = eat.evaluate_stamina(fp, wb_policy, env.now_s, &env.mapper);
    const auto ctx_wb_true = eat.evaluate_stamina(env.ctx, fp, wb_policy, env.now_s);
    expect_true(pure_wb_true.decision == StaminaDecision::NeedEat &&
                    ctx_wb_true.decision == StaminaDecision::NeedEat,
                "workbench policy with is_workbench_ui=true allows cream exemption consistently");

    // 3. SlotHiddenDeferred 实际走槽位重现等待窗，超时零触控暂缓且不覆写既有 last_diagnostics_。
    AutoEatServiceConfig wcfg{};
    wcfg.slot_reappear_timeout_s = 0.45; wcfg.defer_when_slot_hidden = true;
    AutoEatService eat_wait(wcfg);
    bool slot_visible_now = false, food_configured_now = false, hunger_zero_now = false;
    int wait_captures = 0;
    env.ctx.capture_frame = [&]() {
        ++wait_captures;
        return Result<Image>::success(frame.clone());
    };
    eat_wait.set_probe_hooks(FoodProbeHooks{
        [&](const ImageView&, const CoordMapper&) {
            return FoodPerception{slot_visible_now, hunger_zero_now, !hunger_zero_now,
                                  food_configured_now, slot_visible_now, false,
                                  hunger_zero_now ? 0.9 : 0.0, hunger_zero_now ? 0.0 : 0.9};
        }, {}, {}, [](const ImageView&, const ImageView&, const CoordMapper&) { return true; }});

    // 先以 hunger_zero 触发一次真实 FoodNotConfigured 归因（不锁存吐司），再验证后续暂缓均不冲掉它。
    slot_visible_now = true; food_configured_now = false; hunger_zero_now = true;
    fp.reset_for_frame(frame.view(), 501u);
    const auto r_nf = eat_wait.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_nf.diagnostics.reason == EatStopReason::FoodNotConfigured &&
                    eat_wait.last_diagnostics().reason == EatStopReason::FoodNotConfigured &&
                    eat_wait.cooldown_until_s() >= env.now_s + 4.0,
                "initial FoodNotConfigured recorded in last_diagnostics and arms 4.2s cooldown");

    // 跳过 NoFoodConfigured 的 4.2s 冷却后，验证 HudNotReady 暂缓不得覆写 last_diagnostics_
    env.now_s += 5.0;
    fp.reset_for_frame(frame.view(), 502u);
    fp.store_dialogue(DialoguePerception{false, false, true, {}, {}, 0.95});
    slot_visible_now = true; food_configured_now = true; hunger_zero_now = false;
    const auto r_hud = eat_wait.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_hud.outcome == EatOutcome::Deferred && r_hud.hud_pre_blocked &&
                    eat_wait.last_diagnostics().reason == EatStopReason::FoodNotConfigured,
                "HudNotReady deferral preserves prior real last_diagnostics");

    // SlotHiddenDeferred 走等待窗后零触控暂缓且不覆写 last_diagnostics_
    env.backend.events.clear();
    wait_captures = 0;
    slot_visible_now = false; food_configured_now = true; hunger_zero_now = false;
    fp.reset_for_frame(frame.view(), 503u);
    const auto r_hid = eat_wait.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
    expect_true(r_hid.outcome == EatOutcome::Deferred && r_hid.slot_hidden_deferred &&
                    wait_captures >= 2 && env.backend.events.empty() &&
                    eat_wait.last_diagnostics().reason == EatStopReason::FoodNotConfigured,
                "SlotHiddenDeferred executes reappear wait, defers with zero touch, and preserves last_diagnostics");
}

// 12. 提交 2 Shift-Left 回归：封堵弹窗盖住「0」快退、暗幕伪造 hud_fb、无条件二次连点、
//     fade_dl 迟到弹窗/迟到背包处理、过饱弹窗 3 步闭环失败熔断与 CircuitBroken 安全退回。
void test_eat_closed_loop_overeat_dark_backdrop_and_no_blind_double_tap() {
    // 12a. 全屏模态暗幕压暗食槽绝不伪造 has_eat_hud_feedback，微弱噪声(<24px)拒绝，局部食槽变化仍通过。
    {
        CoordMapper mapper(1280, 720);
        Image bright = make_bgr_frame(1280, 720, 150, 175, 190);
        const Rect slot = mapper.bottom_anchored_roi("food_slot", 0);
        bright.fill_rect_bgr({slot.x + 16, slot.y + 16, 62, 62}, 70, 180, 230);

        Image dimmed = make_bgr_frame(1280, 720, 68, 80, 88);
        dimmed.fill_rect_bgr({slot.x + 16, slot.y + 16, 62, 62}, 32, 82, 105);
        expect_true(AutoEatService::is_fullscreen_modal_dimmed(bright.view(), dimmed.view()),
                    "fullscreen modal dim overlay detected by luma grid");
        expect_true(!AutoEatService::has_eat_hud_feedback(bright.view(), dimmed.view(), mapper),
                    "fullscreen modal dimming must never forge has_eat_hud_feedback");

        Image tiny_noise = bright.clone();
        tiny_noise.set_bgr(slot.x + 47, slot.y + 47, 10, 10, 10);
        expect_true(!AutoEatService::has_eat_hud_feedback(bright.view(), tiny_noise.view(), mapper),
                    "single-pixel noise inside food_slot is rejected by min_changed=24");

        Image real_change = bright.clone();
        real_change.fill_rect_bgr({slot.x + 20, slot.y + 20, 54, 54}, 30, 60, 80);
        expect_true(AutoEatService::has_eat_hud_feedback(bright.view(), real_change.view(), mapper),
                    "genuine local food_slot change on stable background triggers hud feedback");
    }

    // 12b. 封堵 eabdc52b 快退漏洞：点击吃食后弹窗盖住「0」（after_st.hunger_zero=false + 暗幕），
    //      绝不跳过弹窗 OCR 误判 AteRestored，必须闭环取消过饱弹窗并返回 OvereatDismissed（仅点 1 次 eat_button）。
    {
        TestEnv env;
        const Image bright_world = make_bgr_frame(1280, 720, 150, 175, 190);
        const Image modal_dimmed = make_bgr_frame(1280, 720, 65, 76, 84);
        const Point cancel_pt{790, 488};
        bool ate_clicked = false;
        bool modal_open = false;

        env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { return !modal_open; };
        env.ctx.capture_frame = [&]() {
            if (env.backend.count_kind("click_short") >= 1 && !ate_clicked) {
                ate_clicked = true;
                modal_open = true;
            }
            if (modal_open && env.backend.has_click_near(cancel_pt)) {
                modal_open = false;
            }
            return Result<Image>::success(modal_open ? modal_dimmed.clone() : bright_world.clone());
        };
        env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (modal_open && roi == env.mapper.roi("overeat_choice")) {
                return {
                    {"已经很饱，不需要吃", {680, 310, 220, 32}, 0.98},
                    {"算了", {cancel_pt.x - 24, cancel_pt.y - 14, 48, 28}, 0.99},
                };
            }
            return {};
        };

        AutoEatService eat;
        eat.set_probe_hooks(FoodProbeHooks{
            [&](const ImageView&, const CoordMapper&) {
                // 弹窗弹出时遮住了「0」导致 hunger_zero 变 false（精准复现 eabdc52b 误判场景）
                const bool zero_visible = !ate_clicked;
                return FoodPerception{!modal_open, zero_visible, false, true, !modal_open, false,
                                      zero_visible ? 0.95 : 0.0, 0.0};
            }, {}, {}, {}});

        FramePerception fp;
        fp.reset_for_frame(bright_world.view(), 600u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
        expect_true(res.outcome == EatOutcome::OvereatDismissed && res.overeat_cancelled &&
                        res.attempts == 1 && !modal_open && env.backend.has_click_near(cancel_pt),
                    "modal covering hunger zero is never misclassified as AteRestored and cleanly dismisses");
    }

    // 12c. 消除无条件二次连点：第 1 次点击后 HUD 被非空闲界面遮挡且无恢复证据 -> 禁止继续盲点第 2 次 eat_button，
    //      且进入 CircuitBroken 前执行安全退回发 1 次 BACK 防止卡死在确认界面。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 140, 150, 160);
        bool occluded_after_first = false;
        env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { return !occluded_after_first; };
        env.ctx.capture_frame = [&]() {
            if (env.backend.count_kind("click_short") >= 1) {
                occluded_after_first = true;
            }
            return Result<Image>::success(frame.clone());
        };

        AutoEatServiceConfig cfg{};
        cfg.max_eat_attempts = 2;
        cfg.settle_timeout_s = 0.6;
        cfg.poll_interval_s = 0.2;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [&](const ImageView&, const CoordMapper&) {
                // 仅在点击前显示低体力吐司，点击后吐司消失且画面被非空闲遮挡、无任何 hud_fb
                const bool toast = !occluded_after_first;
                return FoodPerception{!occluded_after_first, false, toast, true, !occluded_after_first, false,
                                      0.0, toast ? 0.92 : 0.0};
            }, {}, {}, [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 601u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
        expect_true(res.outcome == EatOutcome::CircuitBroken && res.attempts == 1 &&
                        env.backend.count_kind("click_short") == 1 &&
                        env.backend.has_key(common::kAndroidKeyBack),
                    "prev_unverified blocks blind 2nd eat tap when HUD is occluded and unwinds with BACK");
    }

    // 12d. fade_dl 迟到过饱弹窗与迟到奇迹弹窗均被闭环捕获处理。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 130, 150, 160);
        const Point cancel_pt{790, 488};
        int post_eat_captures = 0;
        bool late_overeat_open = false;
        env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { return !late_overeat_open; };
        env.ctx.capture_frame = [&]() {
            if (env.backend.count_kind("click_short") >= 1) {
                ++post_eat_captures;
                // 前 4 拍位于 settle 环内（旧吐司残留 + hud_fb=true，无弹窗）；
                // 进入 fade_dl 环后迟到弹出过饱确认框。
                if (post_eat_captures == 5) {
                    late_overeat_open = true;
                }
                if (late_overeat_open && env.backend.has_click_near(cancel_pt)) {
                    late_overeat_open = false;
                }
            }
            return Result<Image>::success(frame.clone());
        };
        env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (late_overeat_open && roi == env.mapper.roi("overeat_choice")) {
                return {
                    {"体力充沛，是否食用", {680, 310, 220, 32}, 0.98},
                    {"暂不", {cancel_pt.x - 20, cancel_pt.y - 12, 40, 24}, 0.99},
                };
            }
            return {};
        };

        AutoEatServiceConfig cfg{};
        cfg.settle_timeout_s = 0.7;
        cfg.poll_interval_s = 0.2;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [&](const ImageView&, const CoordMapper&) {
                return FoodPerception{true, false, true, true, true, false, 0.0, 0.9};
            }, {}, {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return true; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 602u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s);
        expect_true(res.outcome == EatOutcome::OvereatDismissed && res.overeat_cancelled &&
                        res.attempts == 1 && !late_overeat_open && env.backend.has_click_near(cancel_pt),
                    "fade_dl catches late overeat popup and dismisses cleanly");
    }

    // 12e. 过饱弹窗 3 步升级均未消失 -> 绝不返回 true / OvereatDismissed，必须返回 StillOpenFailed 并熔断。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 120, 130, 140);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return false; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };
        env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (roi == env.mapper.roi("overeat_choice")) {
                return {
                    {"太饱，吃不下", {680, 310, 200, 32}, 0.98},
                    {"取消", {740, 420, 60, 28}, 0.99},
                };
            }
            return {};
        };
        AutoEatService eat;
        eat.set_probe_hooks(FoodProbeHooks{
            [](const ImageView&, const CoordMapper&) {
                return FoodPerception{false, true, false, true, true, false, 0.9, 0.0};
            }, {}, {}, {}});
        FramePerception fp;
        fp.reset_for_frame(frame.view(), 603u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/true);
        expect_true(res.outcome == EatOutcome::CircuitBroken && res.error_code == ErrorCode::GuardEatBlocked &&
                        res.attempts == 0 && env.backend.count_kind("click_short") == 0 &&
                        env.backend.has_key(common::kAndroidKeyBack),
                    "undismissable overeat popup never false-succeeds and trips CircuitBroken with 0 eat taps");
    }
}

// 13. 动态海水背景波纹 + 持续 low_stamina_toast 绝不假报 AteRestored；
//     右侧快捷栏偏移自适应严格零影响正常未偏移用户，仅对显著偏移（>18px）设备校准至茶杯圆心。
void test_eat_dynamic_sea_ripple_no_false_restore_and_shifted_hud() {
    {
        TestEnv env;
        int cap_seq = 0;
        env.ctx.capture_frame = [&]() {
            const int v = (cap_seq++ % 2 == 0) ? 95 : 113;
            return Result<Image>::success(make_bgr_frame(1280, 720, v, v + 12, v - 10));
        };
        AutoEatServiceConfig cfg{};
        cfg.max_eat_attempts = 1;
        cfg.settle_timeout_s = 0.4;
        cfg.poll_interval_s = 0.15;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [](const ImageView&, const CoordMapper&) {
                return FoodPerception{true, false, true, true, true, false, 0.0, 0.92};
            }, {}, {}, {}});
        const Image init_frame = make_bgr_frame(1280, 720, 95, 107, 85);
        FramePerception fp;
        fp.reset_for_frame(init_frame.view(), 701u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/true);
        expect_true(res.outcome != EatOutcome::AteRestored,
                    "dynamic sea background ripple with persistent low_stamina_toast must NEVER fake AteRestored");
    }
    {
        TestEnv env;
        FoodVision fv;
        auto draw_hollow_orange_zero = [](Image& img, int cx, int cy) {
            for (int dy = -8; dy <= 8; ++dy) {
                for (int dx = -5; dx <= 5; ++dx) {
                    if (std::abs(dx) < 4 && std::abs(dy) < 6) continue;
                    const int px = cx + dx, py = cy + dy;
                    if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                        auto* p = img.row(py) + px * 3;
                        p[0] = 20; p[1] = 110; p[2] = 245;
                    }
                }
            }
        };
        // (a) 正常未偏移用户（红字 0 在默认中心 (1101, 257)）：默认直接命中，偏移探测严格返回 found=false
        Image normal_img = make_bgr_frame(1280, 720, 90, 120, 60);
        draw_hollow_orange_zero(normal_img, 1101, 257);
        expect_true(fv.match_hunger_zero(normal_img.view(), env.mapper) >= FoodVision::kZeroMaskCcThreshold,
                    "normal unshifted hunger_zero hits default ROI");
        expect_true(!fv.locate_shifted_hunger_zero(normal_img.view(), env.mapper, true).found,
                    "normal unshifted layout must NOT trigger shifted override");

        // (b) 贴边右移 +50px 设备（实测红字 0 在 (1151, 244)，真实茶杯在 (1223, 244)）：
        Image shifted_img = make_bgr_frame(1280, 720, 90, 120, 60);
        draw_hollow_orange_zero(shifted_img, 1151, 244);
        expect_true(fv.match_hunger_zero(shifted_img.view(), env.mapper) < FoodVision::kZeroMaskCcThreshold,
                    "shifted +50px hunger_zero misses default ROI");
        const auto hit = fv.locate_shifted_hunger_zero(shifted_img.view(), env.mapper, true);
        expect_true(hit.found && std::abs(hit.zero_center.x - 1151) <= 3 &&
                        std::abs(hit.zero_center.y - 244) <= 3 &&
                        std::abs(hit.derived_eat_point.x - 1219) <= 4 &&
                        std::abs(hit.derived_eat_point.y - 244) <= 3,
                    "shifted +50px layout locates red zero and derives true teacup click center inside r=37px");
    }
}

// 14. 快捷栏隐藏零盲点、体力充足返回 NotNeeded、OCR 实锤归类 SlotHidden、点击后隐藏识别恢复与零回归。
void test_eat_slot_hidden_no_blind_click_and_normal_regression() {
    // 14a-1. 权威 OCR 证实低体力（AimOcrNoStamina）但快捷食物栏不可见且当前帧无指示：
    //        发 0 次盲点，归类 EatStopReason::SlotHidden（绝非 Unconfirmed），提示包含 eat_pt 与校准引导。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 90, 120, 110);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.slot_reappear_timeout_s = 0.25;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [](const ImageView&, const CoordMapper&) {
                return FoodPerception{false, false, false, false, false, false, 0.0, 0.0};
            },
            {},
            {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 801u);
        ScopedEatTriggerSource ocr_scope(EatTriggerSource::AimOcrNoStamina);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/true);
        const Point ep = env.mapper.bottom_anchored_point("eat_button");
        const std::string ep_str = "(" + std::to_string(ep.x) + "," + std::to_string(ep.y) + ")";
        expect_true(res.outcome == EatOutcome::CircuitBroken &&
                        res.error_code == ErrorCode::GuardEatBlocked &&
                        res.diagnostics.reason == EatStopReason::SlotHidden &&
                        res.diagnostics.reason != EatStopReason::Unconfirmed &&
                        res.attempts == 0 && env.backend.events.empty() &&
                        res.message.find(ep_str) != std::string::npos &&
                        res.message.find("快捷食物栏不可见") != std::string::npos,
                    "authoritative OCR no-stamina with hidden slot sends 0 blind clicks and returns SlotHidden with eat_pt");
    }

    // 14a-2. 非权威强制补食（无 OCR 实锤）且快捷食物栏隐藏、当前帧无低体力/零值指示：
    //        按游戏机制「体力充足时快捷食物栏自动隐藏」发 0 次盲点，直接返回 NotNeeded 不误停机。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 90, 120, 110);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.slot_reappear_timeout_s = 0.25;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [](const ImageView&, const CoordMapper&) {
                return FoodPerception{false, false, false, false, false, false, 0.0, 0.0};
            },
            {},
            {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 806u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/true);
        expect_true(res.outcome == EatOutcome::NotNeeded &&
                        res.error_code == ErrorCode::None &&
                        res.diagnostics.reason == EatStopReason::None &&
                        res.attempts == 0 && env.backend.events.empty(),
                    "non-authoritative force eat with hidden slot and no stamina indicator returns NotNeeded with 0 clicks");
    }

    // 14a-3. 点击前可见食槽，点击后因动态背景未触发像素差分但复核帧食槽已自动隐藏且无低体力指示：
    //        按游戏机制判定进食已生效（AteRestored）并写入补食后冷却时间戳，绝不误报 SlotHidden。
    {
        TestEnv env;
        FoodVision food;
        env.ctx.food = &food;
        const Image frame = make_bgr_frame(1280, 720, 90, 120, 110);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.slot_reappear_timeout_s = 0.15;
        cfg.settle_timeout_s = 0.30;
        cfg.poll_interval_s = 0.15;
        cfg.max_eat_attempts = 2;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [&](const ImageView&, const CoordMapper&) {
                const bool before_click = env.backend.count_kind("click_short") == 0;
                return FoodPerception{before_click, false, before_click, before_click, before_click, false,
                                      0.0, before_click ? 0.90 : 0.0};
            },
            {},
            {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 807u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/false);
        food.record_eat_succeeded(eat.last_eat_succeeded_s());
        expect_true(res.outcome == EatOutcome::AteRestored &&
                        res.attempts == 1 &&
                        env.backend.count_kind("click_short") == 1 &&
                        eat.last_eat_succeeded_s() >= env.now_s &&
                        food.within_post_eat_grace(eat.last_eat_succeeded_s() + 1.0) &&
                        !food.within_post_eat_grace(eat.last_eat_succeeded_s() + FoodVision::kDefaultPostEatGraceS + 0.5),
                    "visible slot vanishing on clean idle recheck after tap restores cleanly and arms post-eat grace");
    }

    // 14b. 真实确认到低体力/零值但快捷食物栏始终不可见且点击未恢复：准确归类 SlotHidden（绝非 Unconfirmed）。
    for (const bool use_zero : {true, false}) {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 95, 115, 105);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.slot_reappear_timeout_s = 0.20;
        cfg.settle_timeout_s = 0.40;
        cfg.poll_interval_s = 0.15;
        cfg.max_eat_attempts = 2;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [use_zero](const ImageView&, const CoordMapper&) {
                return FoodPerception{false, use_zero, !use_zero, true, false, false,
                                      use_zero ? 0.92 : 0.0, use_zero ? 0.0 : 0.91};
            },
            {},
            {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), use_zero ? 802u : 803u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/false);
        expect_true(res.outcome == EatOutcome::CircuitBroken &&
                        res.error_code == ErrorCode::GuardEatBlocked &&
                        res.diagnostics.reason == EatStopReason::SlotHidden &&
                        res.diagnostics.reason != EatStopReason::Unconfirmed &&
                        res.message.find("eat_pt=") != std::string::npos,
                    "confirmed stamina indicator with persistently hidden slot classifies as SlotHidden");
    }

    // 14c. 正常补食路径零回归：快捷栏可见 + 真实零值 -> 正常点击 eat_button 并确认恢复 AteRestored。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 80, 120, 140);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.settle_timeout_s = 0.60;
        cfg.poll_interval_s = 0.15;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [&](const ImageView&, const CoordMapper&) {
                const bool zero = env.backend.count_kind("click_short") == 0;
                return FoodPerception{true, zero, false, true, true, false, zero ? 0.94 : 0.0, 0.0};
            },
            {},
            {},
            [&](const ImageView&, const ImageView&, const CoordMapper&) {
                return env.backend.count_kind("click_short") >= 1;
            }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 804u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/false);
        expect_true(res.outcome == EatOutcome::AteRestored &&
                        res.attempts == 1 &&
                        env.backend.count_kind("click_short") == 1 &&
                        env.backend.has_click_near(env.mapper.bottom_anchored_point("eat_button")),
                    "visible slot with real hunger zero clicks eat_button and restores cleanly");
    }

    // 14d. 真实未恢复零回归：快捷栏可见但点击后仍未恢复 -> 仍正确归类 Unconfirmed（绝不误报 SlotHidden）。
    {
        TestEnv env;
        const Image frame = make_bgr_frame(1280, 720, 80, 120, 140);
        env.ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };
        env.ctx.capture_frame = [&]() { return Result<Image>::success(frame.clone()); };

        AutoEatServiceConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.settle_timeout_s = 0.40;
        cfg.poll_interval_s = 0.15;
        cfg.max_eat_attempts = 2;
        AutoEatService eat(cfg);
        eat.set_probe_hooks(FoodProbeHooks{
            [](const ImageView&, const CoordMapper&) {
                return FoodPerception{true, true, false, true, true, false, 0.93, 0.0};
            },
            {},
            {},
            [](const ImageView&, const ImageView&, const CoordMapper&) { return false; }});

        FramePerception fp;
        fp.reset_for_frame(frame.view(), 805u);
        const auto res = eat.execute_eat(env.ctx, fp, GuardPolicy::standard(), env.now_s, /*force_attempt=*/false);
        expect_true(res.outcome == EatOutcome::CircuitBroken &&
                        res.error_code == ErrorCode::GuardEatBlocked &&
                        res.diagnostics.reason == EatStopReason::Unconfirmed &&
                        res.diagnostics.reason != EatStopReason::SlotHidden &&
                        res.attempts == 2 && env.backend.count_kind("click_short") == 2,
                    "visible slot failing to recover after taps still classifies as Unconfirmed");
    }
}

} // namespace

int main() {
    test_tool_rod_already_equipped_and_debounce();
    test_tool_rod_equip_and_stow_with_expand_diff_guard();
    test_tool_axe_readonly_and_forbid_wheel_policy();
    test_tool_table_driven_custom_extension();
    test_tool_yellow_catch_single_track_dedup();
    test_tool_health_broken_and_bait_exhausted();
    test_eat_same_frame_cache_no_duplicate_inspect();
    test_eat_toast_single_latch_and_defer_while_casting();
    test_eat_3x_bag_misopen_backoff_circuit_break_and_diagnostics();
    test_eat_diagnostics_reasons_and_overeat_cancel();
    test_eat_shared_slots_workbench_parity_and_slot_hidden_wait();
    test_eat_closed_loop_overeat_dark_backdrop_and_no_blind_double_tap();
    test_eat_dynamic_sea_ripple_no_false_restore_and_shifted_hud();
    test_eat_slot_hidden_no_blind_click_and_normal_regression();

    if (g_failures > 0) {
        std::cerr << "[test_m3_tools_and_eat] FAILED count=" << g_failures << "\n";
        return 1;
    }
    std::cout << "[test_m3_tools_and_eat] PASSED (14 test suites)\n";
    return 0;
}
