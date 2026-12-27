#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// 物理验证 L2 独立静态库零向上依赖 petit_core（本测试仅链接 petit_services，绝不引 tasks.hpp）。
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/guard_arbiter.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/services/phone_menu.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace {

using namespace petit;
using namespace petit::services;

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct RecordingTouchBackend final : public ITouchBackend {
    std::vector<std::string> events;
    int click_count = 0;
    int key_count = 0;
    std::vector<Point> clicks;
    std::vector<int> keys;

    bool touch_down(int c, int x, int y, int) override {
        events.push_back("down:" + std::to_string(c) + "@" + std::to_string(x) + "," + std::to_string(y));
        return true;
    }
    bool touch_move(int c, int x, int y, int) override {
        events.push_back("move:" + std::to_string(c) + "@" + std::to_string(x) + "," + std::to_string(y));
        return true;
    }
    bool touch_up(int c) override {
        events.push_back("up:" + std::to_string(c));
        return true;
    }
    bool click(int x, int y, int c, int) override {
        ++click_count;
        clicks.push_back(Point{x, y});
        events.push_back("click:" + std::to_string(c) + "@" + std::to_string(x) + "," + std::to_string(y));
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int c, int) override {
        events.push_back("swipe:" + std::to_string(c) + "@" + std::to_string(x1) + "," + std::to_string(y1) +
                         "->" + std::to_string(x2) + "," + std::to_string(y2));
        return true;
    }
    bool click_key(int keycode) override {
        ++key_count;
        keys.push_back(keycode);
        events.push_back("key:" + std::to_string(keycode));
        return true;
    }
};

struct FakeClockState {
    double now = 10.0;
    ServiceClock make_clock() {
        return ServiceClock{[this]() { return now; }, [this](double dt) { now += dt; }};
    }
};

Image make_blank_frame(int w = 1280, int h = 720, std::uint8_t fill = 40) { return Image(w, h, 3, fill); }

OcrHit make_hit(std::string text, int x, int y, int w = 120, int h = 36, double score = 0.95) {
    return OcrHit{std::move(text), Rect{x, y, w, h}, score};
}

// 1. 验证同帧多次评估对话与弹窗 OCR，mock OCR 与视觉检测均严格仅被调用 1 次。
void test_single_frame_zero_duplicate_ocr_and_detect() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    perception::FramePerception fp;
    fp.reset_for_frame(frame.view(), 1);

    int ocr_modal_calls = 0, ocr_prompt_calls = 0;
    int dlg_detect_calls = 0, dlg_cream_calls = 0, dlg_dark_calls = 0;
    int call_detect_calls = 0, summary_detect_calls = 0;
    const Rect modal_roi = mapper.roi("blocking_modal");
    const Rect prompt_roi = mapper.roi("blocking_prompt");

    ServiceContext ctx{};
    ctx.mapper = &mapper;
    ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
        if (roi == modal_roi) { ++ocr_modal_calls; return {make_hit("普通环境字幕", 500, 300)}; }
        if (roi == prompt_roi) { ++ocr_prompt_calls; return {}; }
        return {};
    };

    DialogueDetectHooks dlg_hooks{};
    dlg_hooks.detect = [&](const ImageView&, const CoordMapper&) -> std::optional<DialogueHit> {
        ++dlg_detect_calls; return std::nullopt;
    };
    dlg_hooks.has_cream_bubble = [&](const ImageView&, const CoordMapper&) { ++dlg_cream_calls; return false; };
    dlg_hooks.has_dark_broadcast = [&](const ImageView&, const CoordMapper&) { ++dlg_dark_calls; return false; };

    OverlayDetectHooks ov_hooks{};
    ov_hooks.detect_incoming_call = [&](const ImageView&, const CoordMapper&) -> std::optional<IncomingCallHit> {
        ++call_detect_calls; return std::nullopt;
    };
    ov_hooks.detect_friend_summary = [&](const ImageView&, const CoordMapper&) -> std::optional<FriendSummaryHit> {
        ++summary_detect_calls; return std::nullopt;
    };

    SessionNetworkQuota quota{};
    DialogueService dlg(dlg_hooks);
    OverlayGuard ov1(&quota, ov_hooks);
    OverlayGuard ov2(&quota, ov_hooks);
    const GuardPolicy policy = GuardPolicy::standard();

    for (int i = 0; i < 4; ++i) {
        const auto dv = dlg.evaluate(fp, ctx, policy, 10.0 + i * 0.01);
        expect_true(!dv.has_dialogue(), "no dialogue on clean frame");
        const auto v1 = ov1.evaluate_overlay(fp, ctx, policy, 10.0 + i * 0.01);
        const auto v2 = ov2.evaluate_overlay(fp, ctx, policy, 10.0 + i * 0.01);
        expect_true(!v1.detected() && !v2.detected(), "no overlay on clean frame");
    }

    expect_true(dlg_detect_calls == 1 && dlg_cream_calls == 1 && dlg_dark_calls == 1,
                "dialogue detectors invoked exactly once per frame");
    expect_true(call_detect_calls == 1 && summary_detect_calls == 1,
                "incoming call and friend summary checks invoked once per frame across guards");
    expect_true(ocr_modal_calls == 1 && ocr_prompt_calls == 1, "each ROI OCR invoked exactly once per frame");
    expect_true(fp.cached_dialogue().has_value() && fp.cached_overlay().has_value(),
                "dialogue and overlay slots populated in FramePerception");

    fp.reset_for_frame(frame.view(), 2);
    (void)dlg.evaluate(fp, ctx, policy, 11.0);
    (void)ov1.evaluate_overlay(fp, ctx, policy, 11.0);
    expect_true(dlg_detect_calls == 2 && call_detect_calls == 2 && ocr_modal_calls == 2,
                "caches invalidate cleanly on next frame");
}

// 2. 验证月卡与通行证安全免费放行 vs 付费/开通/进阶严格拦截并报 GUARD_PAYMENT_RISK_BLOCKED。
void test_monthly_card_and_battle_pass_safety() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    RecordingTouchBackend backend{};
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    FakeClockState clk{};
    SessionNetworkQuota quota{};
    OverlayGuard guard(&quota);
    const GuardPolicy policy = GuardPolicy::standard();

    auto run_case = [&](std::uint64_t fid, std::vector<OcrHit> modal_hits, std::vector<OcrHit> prompt_hits)
        -> std::pair<OverlayVerdict, OverlayHandleResult> {
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), fid);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        const Rect modal_roi = mapper.roi("blocking_modal");
        const Rect prompt_roi = mapper.roi("blocking_prompt");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (roi == modal_roi) return modal_hits;
            if (roi == prompt_roi) return prompt_hits;
            return {};
        };
        const OverlayVerdict v = guard.evaluate_overlay(fp, ctx, policy, clk.now);
        return {v, guard.handle_overlay(ctx, fp, v, policy)};
    };

    {
        const int before = backend.click_count;
        const auto [v, h] = run_case(10, {make_hit("种星月卡每日福利", 520, 220)}, {make_hit("点击任意处领取奖励", 520, 640)});
        expect_true(v.kind == OverlayKind::MonthlyCardReward && v.safe_to_act && h.handled && !h.blocked_unsafe &&
                        h.error_code == ErrorCode::None && backend.click_count == before + 1 &&
                        backend.clicks.back() == reward_safe_blank_point(mapper),
                    "monthly card safe reward clicks left blank once");
    }
    {
        // 英文底部提示词「Tap anywhere to claim reward」同样安全命中月卡/领奖并点左侧空白。
        const int before = backend.click_count;
        const auto [v, h] = run_case(101, {make_hit("Season Pass Daily Gift", 520, 220)},
                                     {make_hit("Tap anywhere to claim reward", 520, 650)});
        expect_true(v.kind == OverlayKind::MonthlyCardReward && v.safe_to_act && h.handled && !h.blocked_unsafe &&
                        backend.click_count == before + 1,
                    "english monthly/season card daily gift prompt handled safely");
    }
    {
        // 全屏半透明暗幕 + 底部居中白色领取提示文字预检：暗幕白字命中、亮屏主世界与纯黑加载屏均排斥。
        Image dimmed_card(1280, 720, 3);
        dimmed_card.fill_bgr(45, 55, 42);
        for (int x = 510; x <= 770; x += 6) {
            dimmed_card.fill_rect_bgr(Rect{x, 648, 3, 18}, 240, 240, 240);
        }
        expect_true(services::detect_dimmed_reward_overlay_cue_fast(dimmed_card.view(), mapper),
                    "dimmed full-screen reward overlay with bottom white prompt hits fast cue");

        Image bright_world(1280, 720, 3);
        bright_world.fill_bgr(205, 210, 215);
        expect_true(!services::detect_dimmed_reward_overlay_cue_fast(bright_world.view(), mapper),
                    "bright main-world frame must not trigger dimmed reward cue");

        Image black_loading(1280, 720, 3);
        black_loading.fill_bgr(0, 0, 0);
        expect_true(!services::detect_dimmed_reward_overlay_cue_fast(black_loading.view(), mapper),
                    "pure black loading frame must not trigger dimmed reward cue");

        // 暗绿草地鱼塘 + 脚下 8px 垂直引导白线：虽满足顶角暗亮度与白像素数，但非横向多笔画提示文字，严禁误判暗幕领奖弹窗。
        Image dark_grass_white_line(1280, 720, 3);
        dark_grass_white_line.fill_bgr(55, 168, 72);
        dark_grass_white_line.fill_rect_bgr(Rect{604, 0, 72, 720}, 43, 85, 132);
        dark_grass_white_line.fill_rect_bgr(Rect{636, 0, 8, 720}, 235, 235, 235);
        expect_true(!services::detect_dimmed_reward_overlay_cue_fast(dark_grass_white_line.view(), mapper),
                    "pond vertical white route line on dark grass must not trigger dimmed reward cue");
    }
    {
        const int before = backend.click_count;
        const auto [v, h] = run_case(11, {make_hit("种星月卡", 520, 220)}, {});
        expect_true(!v.detected() && !h.handled && backend.click_count == before, "bare monthly card promo zero clicks");
    }
    {
        const int before = backend.click_count;
        const auto [v, h] = run_case(12, {make_hit("种星月卡每日福利", 520, 220), make_hit("立即续费 ¥30", 520, 400)},
                                     {make_hit("点击任意处领取奖励", 520, 640)});
        expect_true(v.kind == OverlayKind::PaymentRiskBlocked && v.error_code == ErrorCode::GuardPaymentRiskBlocked &&
                        error_code_to_string(h.error_code) == "GUARD_PAYMENT_RISK_BLOCKED" && h.blocked_unsafe &&
                        !h.handled && backend.click_count == before,
                    "monthly card renewal blocked with GUARD_PAYMENT_RISK_BLOCKED and zero clicks");
    }
    {
        const int before = backend.click_count;
        const auto [v, h] = run_case(13, {make_hit("星光通行证", 520, 200), make_hit("免费领取", 660, 490, 120, 40)}, {});
        expect_true(v.kind == OverlayKind::BattlePassFreeClaim && v.safe_to_act && h.handled && !h.blocked_unsafe &&
                        backend.click_count == before + 1 && backend.clicks.back() == Point{720, 510},
                    "battle pass free claim clicks safe button center");
    }
    {
        const int before = backend.click_count;
        const auto [v, h] = run_case(14, {make_hit("星光通行证", 520, 200), make_hit("免费领取", 660, 490, 120, 40),
                                          make_hit("解锁进阶版", 780, 490, 120, 40)}, {});
        expect_true(v.kind == OverlayKind::PaymentRiskBlocked && !v.safe_to_act &&
                        v.error_code == ErrorCode::GuardPaymentRiskBlocked && h.blocked_unsafe && !h.handled &&
                        backend.click_count == before,
                    "battle pass paid upgrade blocked with GUARD_PAYMENT_RISK_BLOCKED and zero clicks");
    }
}

// 3. 验证会话级断网滑窗熔断跨实例共享配额并报 GUARD_NETWORK_CIRCUIT_OPEN，以及人工登录风控零点击停机。
void test_session_network_circuit_breaker() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    RecordingTouchBackend backend{};
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    FakeClockState clk{};
    clk.now = 100.0;

    NetworkCircuitConfig cfg{};
    cfg.enabled = true;
    cfg.max_retries = 3;
    cfg.window_seconds = 600.0;
    SessionNetworkQuota shared_quota(cfg);

    // 两个独立任务的 OverlayGuard 共享同一个会话级断网配额。
    OverlayGuard task_a_guard(&shared_quota);
    OverlayGuard task_b_guard(&shared_quota);
    const GuardPolicy policy = GuardPolicy::standard();

    auto trigger_disconnect = [&](OverlayGuard& g, std::uint64_t fid, double t_s) -> OverlayHandleResult {
        clk.now = t_s;
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), fid);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        const Rect modal_roi = mapper.roi("blocking_modal");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (roi == modal_roi) {
                return {
                    make_hit("网络连接已断开，请重试", 460, 280, 360, 40),
                    make_hit("退出游戏", 430, 435, 130, 40),
                    make_hit("重新连接", 700, 435, 130, 40),
                };
            }
            return {};
        };
        const OverlayVerdict v = g.evaluate_overlay(fp, ctx, policy, t_s);
        if (v.network_quota_exhausted) {
            expect_true(v.error_code == ErrorCode::GuardNetworkCircuitOpen, "evaluate flags GUARD_NETWORK_CIRCUIT_OPEN");
        }
        return g.handle_overlay(ctx, fp, v, policy);
    };

    const auto r1 = trigger_disconnect(task_a_guard, 21, 100.0);
    const auto r2 = trigger_disconnect(task_b_guard, 22, 220.0);
    const auto r3 = trigger_disconnect(task_a_guard, 23, 350.0);
    expect_true(r1.handled && r2.handled && r3.handled, "first 3 shared reconnect attempts succeed");
    expect_true(backend.click_count == 3, "3 reconnect clicks emitted");
    if (!backend.clicks.empty()) {
        expect_true(backend.clicks[0] == Point{765, 455}, "reconnect clicks right button, avoiding left exit");
    }

    // 第 4 次（t=500s，仍在 600s 滑窗内）由 Task B 触发，必须立即会话级熔断且 0 点击。
    const auto r4 = trigger_disconnect(task_b_guard, 24, 500.0);
    expect_true(r4.circuit_open && r4.requires_stop && !r4.handled, "4th attempt trips shared circuit breaker");
    expect_true(r4.error_code == ErrorCode::GuardNetworkCircuitOpen, "circuit open returns GUARD_NETWORK_CIRCUIT_OPEN");
    expect_true(error_code_to_string(r4.error_code) == "GUARD_NETWORK_CIRCUIT_OPEN", "circuit error string matches");
    expect_true(backend.click_count == 3, "circuit open emits zero clicks");

    // 滑窗推进到 t=720s（t=100s 已过期出窗），恢复允许重试 1 次。
    const auto r5 = trigger_disconnect(task_b_guard, 25, 720.0);
    expect_true(r5.handled && !r5.circuit_open && backend.click_count == 4, "quota recovers after 600s sliding window");

    // 异地顶号风险：0 点击 + 触发 stop + 发射 @@PETIT:RISK@@。
    {
        bool stopped = false;
        std::vector<std::string> logs;
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), 26);
        ServiceContext ctx{};
        ctx.mapper = &mapper; ctx.touch = &touch; ctx.clock = clk.make_clock();
        ctx.request_stop = [&]() { stopped = true; };
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        const Rect modal_roi = mapper.roi("blocking_modal");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            return (roi == modal_roi)
                       ? std::vector<OcrHit>{make_hit("您的账号已在其他设备登录，被迫下线", 420, 300, 420, 40)}
                       : std::vector<OcrHit>{};
        };
        const int before_clicks = backend.click_count;
        const OverlayVerdict v = task_a_guard.evaluate_overlay(fp, ctx, policy, 730.0);
        const OverlayHandleResult h = task_a_guard.handle_overlay(ctx, fp, v, policy);
        bool saw_risk = false;
        for (const auto& l : logs) { if (l.find("@@PETIT:RISK@@") != std::string::npos) saw_risk = true; }
        expect_true(v.kind == OverlayKind::NetworkFatalRisk && h.blocked_unsafe && h.requires_stop &&
                        stopped && backend.click_count == before_clicks && saw_risk,
                    "remote login fatal stops task with @@PETIT:RISK@@ and zero clicks");
    }
}

// 4. 验证高危 GuardPolicy 绝不抢触控，且普通策略执行前严格先松摇杆再点击。
void test_high_risk_policy_and_joystick_release_order() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    RecordingTouchBackend backend{};
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    FakeClockState clk{};
    SessionNetworkQuota quota{};
    GuardArbiter arbiter(&quota);

    OverlayDetectHooks hooks{};
    hooks.detect_incoming_call = [](const ImageView&, const CoordMapper&) {
        IncomingCallHit hit{}; hit.hangup = Point{1100, 150}; hit.answer = Point{1180, 150}; return hit;
    };
    arbiter.overlay_guard().set_hooks(hooks);

    ServiceContext ctx{};
    ctx.mapper = &mapper; ctx.touch = &touch; ctx.clock = clk.make_clock();

    // 4a. 蓄力/收线高危期：即使存在来电/低体力，绝不抢触控且不释放玩家蓄力触点。
    expect_true(touch.down(0, 1132, 526), "press casting contact 0");
    int joystick_releases = 0;
    GuardPolicy high_risk{};
    high_risk.high_risk_no_touch = true; high_risk.allow_tool_wheel = false;
    high_risk.defer_eat_while_casting = true; high_risk.allow_dialogue_advance = false;
    high_risk.allow_overlay_dismiss = false; high_risk.allow_incoming_call_hangup = false;
    high_risk.allow_network_reconnect = false;
    high_risk.release_joystick = [&]() { ++joystick_releases; };

    perception::FramePerception fp1;
    fp1.reset_for_frame(frame.view(), 30);
    const GuardActionResult hr_res = arbiter.run_guards(ctx, fp1, high_risk);
    expect_true(hr_res.outcome == GuardActionOutcome::DeferredByPolicy && backend.click_count == 0 &&
                    joystick_releases == 0 && touch.is_pressed(0),
                "high risk policy defers overlay with zero clicks and preserves active touch");

    GuardRunOptions eat_opts{};
    eat_opts.eval.overlay.check_incoming_call = false;
    eat_opts.eval.check_dialogue = false;
    eat_opts.eval.evaluate_eat = [](perception::FramePerception&, const ServiceContext&, const GuardPolicy&, double) { return true; };
    bool eat_called = false;
    eat_opts.execute_eat = [&](ServiceContext&, perception::FramePerception&, const GuardPolicy&, double) {
        eat_called = true; return Result<bool>::success(true);
    };
    expect_true(arbiter.run_guards(ctx, fp1, high_risk, eat_opts).outcome == GuardActionOutcome::DeferredByPolicy && !eat_called,
                "defer_eat_while_casting blocks eat execution");

    // 4b. 正常巡海策略允许行动：必须严格按「松摇杆钩子 -> 释放活跃触点 -> 点击挂断」顺序执行。
    backend.events.clear();
    GuardPolicy patrol{};
    patrol.exclude_beach_cream = true; patrol.release_joystick_before_act = true;
    patrol.release_joystick = [&]() {
        ++joystick_releases;
        backend.events.push_back("release_joystick_hook");
    };
    perception::FramePerception fp2;
    fp2.reset_for_frame(frame.view(), 31);
    const GuardActionResult act_res = arbiter.run_guards(ctx, fp2, patrol);
    expect_true(act_res.acted() && act_res.joystick_released, "coastal patrol handles incoming call with joystick release");
    expect_true(!touch.is_pressed(0), "active contact 0 released before click");
    expect_true(backend.events.size() == 3u, "exact 3-step release-then-click sequence");
    if (backend.events.size() == 3u) {
        expect_true(backend.events[0] == "release_joystick_hook", "step 0 invokes release_joystick hook");
        expect_true(backend.events[1] == "up:0", "step 1 releases active touch contact");
        expect_true(backend.events[2] == "click:0@1100,150", "step 2 clicks incoming call hangup");
    }
}

// 5. 验证 GuardArbiter 严格优先级：断网 > 强阻塞弹窗 > 来电/总结 > 对话 > 进食。
void test_arbiter_priority_ordering() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    SessionNetworkQuota quota{};
    GuardArbiter arbiter(&quota);
    const GuardPolicy policy = GuardPolicy::standard();

    OverlayDetectHooks ov_hooks{};
    ov_hooks.detect_incoming_call = [](const ImageView&, const CoordMapper&) {
        IncomingCallHit hit{};
        hit.hangup = Point{1100, 150};
        return hit;
    };
    arbiter.overlay_guard().set_hooks(ov_hooks);

    DialogueDetectHooks dlg_hooks{};
    dlg_hooks.detect = [](const ImageView&, const CoordMapper&) {
        DialogueHit hit{};
        hit.kind = DialogueKind::Teardrop;
        return hit;
    };
    arbiter.dialogue_service().set_hooks(dlg_hooks);

    GuardEvalOptions opts{};
    opts.evaluate_eat = [](perception::FramePerception&, const ServiceContext&, const GuardPolicy&, double) {
        return true;
    };

    // 断网 + 来电 + 对话 + 进食 -> 断网；月卡 + 来电 + 对话 + 进食 -> 月卡；来电 + 对话 + 进食 -> 来电；对话 + 进食 -> 对话；仅进食 -> 进食。
    auto eval_with_modal = [&](std::uint64_t fid, double t, std::vector<OcrHit> modal_hits, GuardEvalOptions o) {
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), fid);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        const Rect modal_roi = mapper.roi("blocking_modal");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            return (roi == modal_roi) ? modal_hits : std::vector<OcrHit>{};
        };
        return arbiter.evaluate(fp, ctx, policy, t, o);
    };

    expect_true(eval_with_modal(40, 10.0, {make_hit("网络连接已断开", 480, 280), make_hit("重新连接", 700, 440, 120, 40)}, opts).kind ==
                    InterruptKind::NetworkDisconnect,
                "priority: network beats overlay/social/dialogue/eat");
    expect_true(eval_with_modal(41, 11.0, {make_hit("种星月卡每日福利", 500, 240)}, opts).kind ==
                    InterruptKind::BlockingOverlay,
                "priority: monthly card beats social/dialogue/eat");
    expect_true(eval_with_modal(42, 12.0, {}, opts).kind == InterruptKind::SocialOverlay,
                "priority: incoming call beats dialogue/eat");

    GuardEvalOptions no_call = opts;
    no_call.overlay.check_incoming_call = false;
    expect_true(eval_with_modal(43, 13.0, {}, no_call).kind == InterruptKind::Dialogue,
                "priority: dialogue beats eat");

    GuardEvalOptions eat_only = no_call;
    eat_only.check_dialogue = false;
    const GuardVerdict v_eat = eval_with_modal(44, 14.0, {}, eat_only);
    expect_true(v_eat.kind == InterruptKind::EatNeeded && v_eat.eat_needed,
                "priority: eat wins when higher guards clear");
}

// 6. 验证对话防回弹、暗色播报框 3 次熔断、工作台/沙滩奶油排除区与敏感选项黑名单。
void test_dialogue_guards_and_exclusions() {
    CoordMapper mapper(1280, 720);
    RecordingTouchBackend backend{};
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    FakeClockState clk{};

    // 6a. 工作台与沙滩奶油排除区。
    {
        DialogueDetectHooks hooks{};
        hooks.detect = [](const ImageView&, const CoordMapper&) { return std::nullopt; };
        hooks.has_cream_bubble = [](const ImageView&, const CoordMapper&) { return true; };
        hooks.find_choice_pills = [](const ImageView&, const CoordMapper&) { return std::vector<Rect>{}; };
        hooks.has_waiting_dots = [](const ImageView&, const CoordMapper&) { return false; };

        DialogueService svc(hooks);
        Image frame = make_blank_frame();
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), 50);

        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.is_idle_hud = [](const ImageView&, const CoordMapper&) { return true; };

        GuardPolicy wb{};
        wb.exclude_workbench_cream = true; wb.allow_tool_wheel = false; wb.allow_back_key = false;
        const DialogueVerdict v_wb = svc.evaluate(fp, ctx, wb, 10.0);
        expect_true(!v_wb.has_dialogue() && v_wb.excluded_by_policy, "workbench cream exclusion suppresses false positive");

        GuardPolicy beach{};
        beach.exclude_beach_cream = true; beach.release_joystick_before_act = true;
        const DialogueVerdict v_beach = svc.evaluate(fp, ctx, beach, 10.0);
        expect_true(!v_beach.has_dialogue() && v_beach.excluded_by_policy, "beach cream exclusion suppresses false positive");
    }

    // 6b. 暗色播报框 3 次熔断。
    {
        DialogueDetectHooks hooks{};
        hooks.detect = [](const ImageView&, const CoordMapper&) { return std::nullopt; };
        hooks.has_cream_bubble = [](const ImageView&, const CoordMapper&) { return false; };
        hooks.has_dark_broadcast = [](const ImageView&, const CoordMapper&) { return true; };

        DialogueService svc(hooks);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        const GuardPolicy policy = GuardPolicy::standard();

        const int before_clicks = backend.click_count;
        for (int i = 0; i < 3; ++i) {
            // 每帧变化背景亮度，确保不是因帧无变化提前熔断，而是精确测满 3 次上限。
            Image f = make_blank_frame(1280, 720, static_cast<std::uint8_t>(20 + i * 25));
            perception::FramePerception fp;
            fp.reset_for_frame(f.view(), static_cast<std::uint64_t>(60 + i));
            clk.now += 1.0;
            const auto r = svc.advance(ctx, fp, policy);
            expect_true(r.acted, "dark broadcast visual advance succeeds within 3-click budget");
        }
        Image f4 = make_blank_frame(1280, 720, 120);
        perception::FramePerception fp4;
        fp4.reset_for_frame(f4.view(), 63);
        clk.now += 1.0;
        const auto r4 = svc.advance(ctx, fp4, policy);
        expect_true(!r4.acted && r4.verdict.status == DialogueStatus::DarkBroadcastTripped,
                    "dark broadcast trips circuit breaker after 3 clicks");
        expect_true(backend.click_count == before_clicks + 3, "dark broadcast capped strictly at 3 clicks");
    }

    // 6c. 敏感对话选项黑名单拦截与跨帧 150ms 关窗防回弹。
    {
        bool show_choice = true;
        DialogueDetectHooks hooks{};
        hooks.detect = [&](const ImageView&, const CoordMapper&) -> std::optional<DialogueHit> {
            if (!show_choice) return std::nullopt;
            DialogueHit h{};
            h.kind = DialogueKind::Choice;
            h.box = Rect{740, 320, 220, 48};
            h.choice_boxes = {h.box};
            return h;
        };
        hooks.has_cream_bubble = [&](const ImageView&, const CoordMapper&) { return show_choice; };

        DialogueService svc(hooks);
        Image frame = make_blank_frame();
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        ctx.ocr.recognize_fn = [](const ImageView&, const Rect&) {
            return std::vector<OcrHit>{make_hit("星海旅行", 760, 328, 140, 32)};
        };

        GuardPolicy policy = GuardPolicy::standard();
        policy.pause_on_dialogue_choice = false;
        policy.skip_sensitive_dialogue_choices = true;

        // 第 1 帧：胶囊位置初始化（ChoiceSettling）；第 2 帧位置稳定后命中黑名单拦截（0 点击）。
        perception::FramePerception fp_a;
        fp_a.reset_for_frame(frame.view(), 70);
        const auto v1 = svc.evaluate(fp_a, ctx, policy, 50.0);
        expect_true(v1.status == DialogueStatus::ChoiceSettling, "choice pill waits one frame to settle");

        perception::FramePerception fp_b;
        fp_b.reset_for_frame(frame.view(), 71);
        const int before_clicks = backend.click_count;
        const auto r2 = svc.advance(ctx, fp_b, policy);
        expect_true(!r2.acted && r2.verdict.status == DialogueStatus::SensitiveChoiceBlocked,
                    "sensitive choice keyword blocked by ui_lexicon blacklist");
        expect_true(backend.click_count == before_clicks, "sensitive choice emits zero clicks");

        // 测试 150ms 关窗防回弹：先消失，50ms 后重现 -> ReboundBlocked。
        show_choice = false;
        perception::FramePerception fp_c;
        fp_c.reset_for_frame(frame.view(), 72);
        (void)svc.evaluate(fp_c, ctx, policy, 51.0);

        show_choice = true;
        perception::FramePerception fp_d;
        fp_d.reset_for_frame(frame.view(), 73);
        const auto v_rebound = svc.evaluate(fp_d, ctx, policy, 51.05);
        expect_true(v_rebound.status == DialogueStatus::ReboundBlocked, "close rebound blocked within 150ms window");
    }
}

// 7. 验证手机菜单探测（防左侧备忘录误报）、打开、关闭、退回主世界与领奖误触「持有」自愈。
void test_phone_menu_and_reward_owned_recovery() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    RecordingTouchBackend backend{};
    TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
    FakeClockState clk{};

    // 7a. 主世界左侧备忘录追踪栏绝不误判为手机菜单展开，且同帧多次查询 HUD 仅调 1 次 OCR。
    {
        int apps_ocr_calls = 0;
        int hud_ocr_calls = 0;
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), 80);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        const Rect apps_roi = mapper.roi("phone_apps");
        const Rect tr_roi = mapper.roi("top_right_hud");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (roi == apps_roi) {
                ++apps_ocr_calls;
                return {make_hit("备忘录暂无追踪", 95, 220, 140, 32), make_hit("星海唤舟", 200, 260, 100, 32)};
            }
            if (roi == tr_roi) {
                ++hud_ocr_calls;
                return {make_hit("活动中心", 950, 40, 100, 32)};
            }
            return {};
        };

        expect_true(!PhoneMenuService::is_phone_menu_open(ctx, fp), "memo tracker in main world is not phone menu");
        expect_true(PhoneMenuService::is_main_world_hud(ctx, fp), "main world HUD confirmed");
        expect_true(!PhoneMenuService::is_phone_menu_open(ctx, fp), "cached second phone check matches");
        expect_true(apps_ocr_calls == 1 && hud_ocr_calls == 1, "HUD and phone_apps OCR each called once per frame");
    }

    // 7a-2. 无高置信模板时禁止仅凭 1 个 App 词（含追踪长句或同词重复）误判手机菜单；>=2 个不同短标签 App 词才确认展开。
    {
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        const Rect apps_roi = mapper.roi("phone_apps");
        std::vector<OcrHit> scripted_hits;
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            return (roi == apps_roi) ? scripted_hits : std::vector<OcrHit>{};
        };

        auto check_open = [&](std::uint64_t fid, std::vector<OcrHit> hits) {
            scripted_hits = std::move(hits);
            perception::FramePerception fp;
            fp.reset_for_frame(frame.view(), fid);
            return PhoneMenuService::is_phone_menu_open(ctx, fp);
        };
        expect_true(!check_open(81, {make_hit("星订单", 220, 220, 90, 30)}),
                    "single app keyword '星订单' must not trigger phone menu");
        expect_true(!check_open(82, {make_hit("穿搭", 220, 220, 70, 30)}),
                    "single app keyword '穿搭' must not trigger phone menu");
        expect_true(!check_open(83, {make_hit("活动中心", 220, 220, 100, 30)}),
                    "single app keyword '活动中心' must not trigger phone menu");
        expect_true(!check_open(84, {make_hit("星订单", 200, 200, 90, 30), make_hit("星订单", 320, 200, 90, 30)}),
                    "duplicate identical app word counts as 1 distinct app and stays false");
        expect_true(!check_open(85, {make_hit("完成1次星订单并前往活动中心", 180, 200, 280, 30)}),
                    "long quest sentence containing multiple app names is rejected");
        expect_true(check_open(86, {make_hit("星订单", 200, 220, 90, 30), make_hit("穿搭", 340, 220, 70, 30)}),
                    "two distinct short app labels confirm phone menu open");
    }

    // 7b. 手机打开 -> 关闭 -> 子 App 退回主世界完整链路。
    {
        enum class Screen { MainWorld, SubApp, PhoneMenu };
        Screen screen = Screen::MainWorld;
        int open_clicks = 0;
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
        const Rect apps_roi = mapper.roi("phone_apps");
        const Rect tr_roi = mapper.roi("top_right_hud");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (screen == Screen::PhoneMenu && roi == apps_roi) {
                return {make_hit("奇物商城", 220, 240, 110, 32), make_hit("友呼", 360, 240, 80, 32)};
            }
            if (screen == Screen::MainWorld && roi == tr_roi) return {make_hit("星海唤舟", 920, 40, 100, 32)};
            return {};
        };
        struct ScriptedBackend final : public ITouchBackend {
            Screen& screen;
            int& clicks;
            ScriptedBackend(Screen& s, int& c) : screen(s), clicks(c) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                ++clicks;
                if (x < 100 && y < 100) screen = (screen == Screen::PhoneMenu) ? Screen::MainWorld : Screen::PhoneMenu;
                else if (x > 1100 && y < 100) screen = Screen::PhoneMenu;
                return true;
            }
        } scripted(screen, open_clicks);
        TouchGuard scripted_touch(scripted, capability_for_backend(BackendMode::Shizuku));
        ctx.touch = &scripted_touch;
        perception::FramePerception fp;
        const auto opened = PhoneMenuService::open_phone_menu(ctx, fp);
        expect_true(opened.ok && opened.phone_open && screen == Screen::PhoneMenu, "open_phone_menu transitions to phone");
        screen = Screen::SubApp;
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        const auto exited = PhoneMenuService::close_subapp_and_phone_to_world(
            ctx, fp, ov, [&](const ImageView&) { return screen == Screen::SubApp; });
        expect_true(exited.ok && exited.closed_subapp && exited.closed_phone && screen == Screen::MainWorld,
                    "close_subapp_and_phone_to_world cleans subapp and phone back to main world");
    }
    // 7b-2. 手机打开阶梯按压：首击轻快零回归（75ms 走 click()），第 2/3 次重试阶梯增至 130ms / 190ms。
    {
        expect_true(PhoneMenuService::resolve_open_phone_tap_hold_ms(-1) == 75 &&
                        PhoneMenuService::resolve_open_phone_tap_hold_ms(0) == 75 &&
                        PhoneMenuService::resolve_open_phone_tap_hold_ms(1) == 130 &&
                        PhoneMenuService::resolve_open_phone_tap_hold_ms(2) == 190 &&
                        PhoneMenuService::resolve_open_phone_tap_hold_ms(5) == 190,
                    "resolve_open_phone_tap_hold_ms returns stepped 75/130/190ms schedule");

        struct SteppedTapBackend final : public ITouchBackend {
            int click_calls = 0;
            std::vector<int> short_hold_ms;
            int open_on_attempt = 1;
            bool& opened_flag;
            SteppedTapBackend(int target_attempt, bool& flag)
                : open_on_attempt(target_attempt), opened_flag(flag) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int, int, int, int) override {
                ++click_calls;
                if (click_calls + static_cast<int>(short_hold_ms.size()) >= open_on_attempt) {
                    opened_flag = true;
                }
                return true;
            }
            bool click_short(int, int, int hold_ms, int, int) override {
                short_hold_ms.push_back(hold_ms);
                if (click_calls + static_cast<int>(short_hold_ms.size()) >= open_on_attempt) {
                    opened_flag = true;
                }
                return true;
            }
        };

        const Rect apps_roi = mapper.roi("phone_apps");
        const Rect tr_roi = mapper.roi("top_right_hud");

        // 正常首击即打开：仅 1 次 click()，不触发 click_short 加长按压。
        {
            bool is_open = false;
            SteppedTapBackend fast_backend(1, is_open);
            TouchGuard fast_touch(fast_backend, capability_for_backend(BackendMode::Shizuku));
            ServiceContext ctx{};
            ctx.mapper = &mapper;
            ctx.touch = &fast_touch;
            ctx.clock = clk.make_clock();
            ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
            ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
                if (is_open && roi == apps_roi) {
                    return {make_hit("奇物商城", 220, 240, 110, 32), make_hit("友呼", 360, 240, 80, 32)};
                }
                if (!is_open && roi == tr_roi) return {make_hit("星海唤舟", 920, 40, 100, 32)};
                return {};
            };
            perception::FramePerception fp;
            const auto res = PhoneMenuService::open_phone_menu(ctx, fp);
            expect_true(res.ok && res.phone_open && res.clicks == 1 &&
                            fast_backend.click_calls == 1 && fast_backend.short_hold_ms.empty(),
                        "open_phone_menu first attempt stays fast via click() without short-hold retry");
        }

        // 前 2 次短按无响应、第 3 次（190ms）成功打开：校验第 1/2/3 次依次为 click() -> 130ms -> 190ms。
        {
            bool is_open = false;
            SteppedTapBackend retry_backend(3, is_open);
            TouchGuard retry_touch(retry_backend, capability_for_backend(BackendMode::Shizuku));
            ServiceContext ctx{};
            ctx.mapper = &mapper;
            ctx.touch = &retry_touch;
            ctx.clock = clk.make_clock();
            ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
            ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
                if (is_open && roi == apps_roi) {
                    return {make_hit("奇物商城", 220, 240, 110, 32), make_hit("友呼", 360, 240, 80, 32)};
                }
                if (!is_open && roi == tr_roi) return {make_hit("星海唤舟", 920, 40, 100, 32)};
                return {};
            };
            perception::FramePerception fp;
            const auto res = PhoneMenuService::open_phone_menu(ctx, fp);
            expect_true(res.ok && res.phone_open && res.clicks == 3 &&
                            retry_backend.click_calls == 1 &&
                            retry_backend.short_hold_ms == std::vector<int>({130, 190}),
                        "open_phone_menu retries escalate hold_ms from click(75ms) to 130ms and 190ms");
        }
    }
    // 7d. 子页主桌右上角出现误导 HUD 词时，只要 still_in_subapp 为真，初始判停与 after_guard 均不得误短路退出。
    {
        enum class Screen { MainWorld, SubApp, PhoneMenu };
        Screen screen = Screen::SubApp;
        int clicks = 0;
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
        const Rect apps_roi = mapper.roi("phone_apps");
        const Rect tr_roi = mapper.roi("top_right_hud");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (screen == Screen::PhoneMenu && roi == apps_roi) {
                return {make_hit("奇物商城", 220, 240, 110, 32), make_hit("友呼", 360, 240, 80, 32)};
            }
            // 故意在 SubApp 态也给 top_right_hud 返回白名单 HUD 词，验证 still_in_subapp 优先级高于右上角误命中。
            if ((screen == Screen::MainWorld || screen == Screen::SubApp) && roi == tr_roi) {
                return {make_hit("星海唤舟", 920, 40, 100, 32)};
            }
            return {};
        };
        struct SubappMisleadBackend final : public ITouchBackend {
            Screen& screen;
            int& clicks;
            SubappMisleadBackend(Screen& s, int& c) : screen(s), clicks(c) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                ++clicks;
                if (x > 1100 && y < 100 && screen == Screen::SubApp) {
                    screen = Screen::PhoneMenu;
                } else if (x < 100 && y < 100 && screen == Screen::PhoneMenu) {
                    screen = Screen::MainWorld;
                }
                return true;
            }
        } mislead_backend(screen, clicks);
        TouchGuard mislead_touch(mislead_backend, capability_for_backend(BackendMode::Shizuku));
        ctx.touch = &mislead_touch;
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        perception::FramePerception fp;
        const auto exited = PhoneMenuService::close_subapp_and_phone_to_world(
            ctx, fp, ov, [&](const ImageView&) { return screen == Screen::SubApp; });
        expect_true(exited.ok && exited.closed_subapp && exited.closed_phone && clicks >= 2 &&
                        screen == Screen::MainWorld,
                    "close_subapp_and_phone_to_world ignores misleading HUD while still_in_subapp is true");

        // 7d-2. 领奖弹窗清掉后回到子页主桌（after_guard 同样伴随误导 HUD 词）也不得误短路返回。
        enum class GuardScreen { RewardPopup, SubApp, PhoneMenu, MainWorld };
        GuardScreen gscreen = GuardScreen::RewardPopup;
        int gclicks = 0;
        const Rect reward_title = mapper.roi("reward_title");
        ServiceContext gctx{};
        gctx.mapper = &mapper;
        gctx.clock = clk.make_clock();
        gctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
        gctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (gscreen == GuardScreen::RewardPopup && roi == reward_title) {
                return {make_hit("获得物品", 560, 140, 140, 36)};
            }
            if (gscreen == GuardScreen::PhoneMenu && roi == apps_roi) {
                return {make_hit("奇物商城", 220, 240, 110, 32), make_hit("友呼", 360, 240, 80, 32)};
            }
            if ((gscreen == GuardScreen::SubApp || gscreen == GuardScreen::MainWorld) && roi == tr_roi) {
                return {make_hit("星海唤舟", 920, 40, 100, 32)};
            }
            return {};
        };
        struct GuardMisleadBackend final : public ITouchBackend {
            GuardScreen& screen;
            int& clicks;
            GuardMisleadBackend(GuardScreen& s, int& c) : screen(s), clicks(c) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                ++clicks;
                if (screen == GuardScreen::RewardPopup) {
                    screen = GuardScreen::SubApp;
                } else if (screen == GuardScreen::SubApp && x > 1100 && y < 100) {
                    screen = GuardScreen::PhoneMenu;
                } else if (screen == GuardScreen::PhoneMenu && x < 100 && y < 100) {
                    screen = GuardScreen::MainWorld;
                }
                return true;
            }
        } gbackend(gscreen, gclicks);
        TouchGuard gtouch(gbackend, capability_for_backend(BackendMode::Shizuku));
        gctx.touch = &gtouch;
        perception::FramePerception gfp;
        const auto gexited = PhoneMenuService::close_subapp_and_phone_to_world(
            gctx, gfp, ov, [&](const ImageView&) { return gscreen == GuardScreen::SubApp; });
        expect_true(gexited.ok && gexited.closed_subapp && gexited.closed_phone && gclicks >= 3 &&
                        gscreen == GuardScreen::MainWorld,
                    "after_guard ignores misleading HUD while still_in_subapp is true");
    }
    // 7c. 领奖弹窗误触「持有」物品详情自愈 + 返回键兜底。
    {
        int stage = 0;
        RecordingTouchBackend rw_backend{};
        TouchGuard rw_touch(rw_backend, capability_for_backend(BackendMode::Shizuku));
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &rw_touch;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
        const Rect reward_title = mapper.roi("reward_title");
        const Rect owned_roi = reward_owned_detail_roi(mapper);
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (stage == 0 && roi == reward_title) { ++stage; return {make_hit("获得物品", 560, 140, 140, 36)}; }
            if (stage == 1 && roi == owned_roi) { ++stage; return {make_hit("持有: 12", 780, 260, 100, 32, 0.96)}; }
            if ((stage == 2 || stage == 3) && roi == reward_title) { ++stage; return {make_hit("获得物品", 560, 140, 140, 36)}; }
            return {};
        };
        perception::FramePerception fp;
        const OverlayHandleResult res = ov.dismiss_reward_popup_loop(ctx, fp, GuardPolicy::standard(), 4, false);
        expect_true(res.cleared && res.detail_recoveries == 1 && res.back_fallbacks == 1 &&
                        !rw_backend.keys.empty() && rw_backend.keys.front() == common::kAndroidKeyBack,
                    "reward popup recovers owned detail and falls back to Android KEYCODE_BACK");
    }
}

// 8. 验证审查加固项：同帧变 opts 补算不污染 has_blocking_modal、领奖循环拦通行证付费词、缺 touch/NaN 不烧配额、重连弹窗守卫。
void test_review_hardening_regressions() {
    CoordMapper mapper(1280, 720);
    Image frame = make_blank_frame();
    // 8a. 同帧先禁用来电检测、再开启来电检测：补算成功且不污染 has_blocking_modal。
    {
        int call_detects = 0;
        OverlayDetectHooks hooks{};
        hooks.detect_incoming_call = [&](const ImageView&, const CoordMapper&) {
            ++call_detects;
            IncomingCallHit h{};
            h.hangup = Point{1100, 150};
            return h;
        };
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota, hooks);
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), 90);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        OverlayEvalOptions no_call{};
        no_call.check_incoming_call = false;
        expect_true(!ov.evaluate_overlay(fp, ctx, GuardPolicy::standard(), 10.0, no_call).detected(),
                    "first eval with check_incoming_call=false detects nothing");
        expect_true(call_detects == 0, "disabled incoming call hook not invoked");
        const auto v2 = ov.evaluate_overlay(fp, ctx, GuardPolicy::standard(), 10.0, OverlayEvalOptions{});
        expect_true(v2.kind == OverlayKind::IncomingCall && call_detects == 1 &&
                        fp.cached_overlay().has_value() && !fp.cached_overlay()->has_blocking_modal,
                    "same-frame opts toggle computes incoming call once without polluting has_blocking_modal");
    }
    // 8b. 领奖清理循环遇到通行证升级付费词（解锁进阶版）零点击拦截报 GUARD_PAYMENT_RISK_BLOCKED。
    {
        RecordingTouchBackend backend{};
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        FakeClockState clk{};
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = [&]() { return Result<Image>::success(make_blank_frame()); };
        const Rect modal_roi = mapper.roi("blocking_modal");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            return (roi == modal_roi)
                       ? std::vector<OcrHit>{make_hit("获得物品", 520, 200), make_hit("解锁进阶版", 600, 420)}
                       : std::vector<OcrHit>{};
        };
        perception::FramePerception fp;
        const auto r = ov.dismiss_reward_popup_loop(ctx, fp, GuardPolicy::standard(), 3, false);
        expect_true(r.blocked_unsafe && !r.cleared && r.error_code == ErrorCode::GuardPaymentRiskBlocked &&
                        backend.click_count == 0,
                    "reward loop blocks BattlePassPayForbid with zero clicks");
    }
    // 8c. 缺失 touch 与 NaN 时钟绝不消耗 10 分钟共享配额；重连循环遵守 allow_overlay_dismiss=false。
    {
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        perception::FramePerception fp;
        fp.reset_for_frame(frame.view(), 91);
        OverlayVerdict net_v{};
        net_v.kind = OverlayKind::NetworkDisconnect;
        net_v.safe_to_act = true;
        net_v.action_pt = Point{760, 455};

        ServiceContext no_touch{};
        no_touch.mapper = &mapper;
        no_touch.clock = ServiceClock{[]() { return 100.0; }, [](double) {}};
        const auto r_null = ov.handle_overlay(no_touch, fp, net_v, GuardPolicy::standard());
        expect_true(r_null.error_code == ErrorCode::EnvRuntimeUnavailable && quota.retries_in_window(100.0) == 0,
                    "null touch does not burn network reconnect quota");

        expect_true(!quota.try_consume(std::numeric_limits<double>::quiet_NaN()) &&
                        quota.retries_in_window(100.0) == 0,
                    "NaN timestamp cannot poison SessionNetworkQuota");

        RecordingTouchBackend backend{};
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        FakeClockState clk{};
        int cap_step = 0;
        ServiceContext ctx{};
        ctx.mapper = &mapper; ctx.touch = &touch; ctx.clock = clk.make_clock();
        ctx.capture_frame = [&]() { ++cap_step; return Result<Image>::success(make_blank_frame()); };
        const Rect modal_roi = mapper.roi("blocking_modal"), tr_roi = mapper.roi("top_right_hud");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            if (cap_step == 1 && roi == modal_roi) return {make_hit("种星月卡每日福利", 520, 220)};
            if (cap_step >= 2 && roi == tr_roi) return {make_hit("活动中心", 950, 40)};
            return {};
        };
        GuardPolicy no_ov = GuardPolicy::standard();
        no_ov.allow_overlay_dismiss = false;
        const auto r_rec = ov.handle_overlay(ctx, fp, net_v, no_ov);
        expect_true(r_rec.handled && r_rec.cleared && backend.click_count == 1,
                    "reconnect loop respects allow_overlay_dismiss=false (only clicks reconnect, skips monthly card)");
    }
}

// 9. CPP-02 & CPP-04 回归：局部复核抓帧绝不悬空写入调用方 fp、画面变更自动失效槽位、ScopedPerceptionFrame 与时钟回拨剪枝。
void test_cpp02_non_dangling_fp_and_cpp04_quota_prune() {
    CoordMapper mapper(1280, 720);

    // 9a. ScopedPerceptionFrame 离开作用域自动解绑，覆写新帧时绝不误摘除新帧视图。
    {
        ServiceContext ctx{};
        ctx.capture_frame = []() { return Result<Image>::success(make_blank_frame(64, 64, 55)); };
        perception::FramePerception local_fp;
        {
            auto cap1 = ctx.capture_scoped(local_fp);
            expect_true(cap1.ok() && local_fp.has_frame() && local_fp.frame().data() == cap1.value.image().data(),
                        "capture_scoped binds live image");
            ScopedPerceptionFrame held = std::move(cap1.value);
            auto cap2 = ctx.capture_scoped(local_fp);
            expect_true(cap2.ok(), "second capture_scoped succeeds");
            const std::uint8_t* ptr2 = cap2.value.image().data();
            held = std::move(cap2.value);
            expect_true(local_fp.has_frame() && local_fp.frame().data() == ptr2,
                        "replacing ScopedPerceptionFrame keeps newer bound frame intact");
        }
        expect_true(!local_fp.has_frame() && local_fp.frame().data() == nullptr,
                    "ScopedPerceptionFrame auto-detaches local_fp on scope exit");
    }

    // 9b. OverlayGuard::handle_overlay -> dismiss_reward_popup_loop 超时失败后，调用方 fp 仍指向调用方自有帧（零 UAF），
    //     且缓存槽位已失效，紧接 DialogueService::evaluate 仅读取调用方存活帧像素。
    {
        Image caller_frame = make_blank_frame(1280, 720, 77);
        const std::uint8_t* caller_ptr = caller_frame.data();
        perception::FramePerception caller_fp;
        caller_fp.reset_for_frame(caller_frame.view(), 501);
        caller_fp.store_dialogue(perception::DialoguePerception{true, false, true, Point{640, 500}, {}, 0.9});
        caller_fp.store_overlay(perception::OverlayPerception{});

        RecordingTouchBackend backend{};
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        FakeClockState clk{};
        SessionNetworkQuota quota{};
        OverlayGuard ov(&quota);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = []() { return Result<Image>::success(make_blank_frame(1280, 720, 12)); };
        const Rect reward_title = mapper.roi("reward_title");
        ctx.ocr.recognize_fn = [&](const ImageView&, const Rect& roi) -> std::vector<OcrHit> {
            return (roi == reward_title) ? std::vector<OcrHit>{make_hit("获得物品", 560, 140, 140, 36)}
                                         : std::vector<OcrHit>{};
        };

        OverlayVerdict reward_v{};
        reward_v.kind = OverlayKind::RewardPopup;
        reward_v.safe_to_act = true;
        reward_v.action_pt = reward_safe_blank_point(mapper);

        const OverlayHandleResult h = ov.handle_overlay(ctx, caller_fp, reward_v, GuardPolicy::standard());
        expect_true(!h.cleared && h.handled && h.error_code == ErrorCode::GuardOverlayTimeout,
                    "reward popup timeout reproduces pond_config_guard failure path");
        expect_true(caller_fp.has_frame() && caller_fp.frame().data() == caller_ptr,
                    "caller fp still references live caller_frame after dismiss_reward_popup_loop timeout");
        expect_true(!caller_fp.cached_dialogue().has_value() && !caller_fp.cached_overlay().has_value(),
                    "caller fp perception slots invalidated after screen mutation");

        const std::uint8_t* seen_in_dialogue = nullptr;
        DialogueDetectHooks dlg_hooks{};
        dlg_hooks.detect = [&](const ImageView& view, const CoordMapper&) -> std::optional<DialogueHit> {
            seen_in_dialogue = view.data();
            return std::nullopt;
        };
        dlg_hooks.has_cream_bubble = [](const ImageView&, const CoordMapper&) { return false; };
        dlg_hooks.has_dark_broadcast = [](const ImageView&, const CoordMapper&) { return false; };
        DialogueService dlg(dlg_hooks);
        (void)dlg.evaluate(caller_fp, ctx, GuardPolicy::standard(), clk.now);
        expect_true(seen_in_dialogue == caller_ptr,
                    "subsequent DialogueService::evaluate reads live caller_frame without UAF");

        // 传入空 fp 时退出后同样保持未绑定（绝不残留悬空指针）。
        perception::FramePerception empty_fp;
        (void)ov.dismiss_reward_popup_loop(ctx, empty_fp, GuardPolicy::standard(), 1, false);
        expect_true(!empty_fp.has_frame() && empty_fp.frame().data() == nullptr,
                    "unbound caller fp stays unbound after dismiss_reward_popup_loop");
    }

    // 9c. OverlayGuard::handle_network_disconnect 与 PhoneMenuService 全路径均不覆写调用方 fp 帧指针。
    {
        Image caller_frame = make_blank_frame(1280, 720, 88);
        const std::uint8_t* caller_ptr = caller_frame.data();
        perception::FramePerception caller_fp;
        caller_fp.reset_for_frame(caller_frame.view(), 502);
        caller_fp.store_hud(perception::HudPerception{true, true, false, "idle_hud"});

        RecordingTouchBackend backend{};
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku));
        FakeClockState clk{};
        NetworkCircuitConfig ncfg{};
        ncfg.max_wait_seconds = 1.5;
        SessionNetworkQuota quota(ncfg);
        OverlayGuard ov(&quota);
        ServiceContext ctx{};
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = clk.make_clock();
        ctx.capture_frame = []() { return Result<Image>::success(make_blank_frame(1280, 720, 33)); };

        OverlayVerdict net_v{};
        net_v.kind = OverlayKind::NetworkDisconnect;
        net_v.safe_to_act = true;
        net_v.action_pt = Point{760, 455};
        const auto net_res = ov.handle_overlay(ctx, caller_fp, net_v, GuardPolicy::standard());
        expect_true(net_res.handled && !net_res.cleared && net_res.error_code == ErrorCode::GuardOverlayTimeout,
                    "network disconnect timeout path exercised");
        expect_true(caller_fp.has_frame() && caller_fp.frame().data() == caller_ptr,
                    "caller fp keeps live caller_frame after handle_network_disconnect");
        expect_true(!caller_fp.cached_hud().has_value(),
                    "caller fp HUD slot invalidated after network reconnect click");

        // PhoneMenuService::open_phone_menu / close_phone_menu / close_subapp_and_phone_to_world
        caller_fp.store_hud(perception::HudPerception{true, true, false, "idle_hud"});
        const auto open_res = PhoneMenuService::open_phone_menu(ctx, caller_fp, GuardPolicy::standard());
        expect_true(!open_res.ok && open_res.clicks > 0, "open_phone_menu timeout exercised");
        expect_true(caller_fp.has_frame() && caller_fp.frame().data() == caller_ptr &&
                        !caller_fp.cached_hud().has_value(),
                    "open_phone_menu preserves caller_frame and invalidates cached HUD");

        const auto subapp_res = PhoneMenuService::close_subapp_and_phone_to_world(
            ctx, caller_fp, ov, [](const ImageView&) { return true; }, GuardPolicy::standard(), PhoneExitOptions{});
        expect_true(!subapp_res.ok && subapp_res.clicks > 0, "close_subapp timeout exercised");
        expect_true(caller_fp.has_frame() && caller_fp.frame().data() == caller_ptr,
                    "close_subapp_and_phone_to_world preserves live caller_frame");
    }

    // 9d. CPP-04: SessionNetworkQuota::prune_locked 清理未来时间戳（时钟回拨后不锁死配额）。
    {
        NetworkCircuitConfig cfg{};
        cfg.enabled = true;
        cfg.max_retries = 3;
        cfg.window_seconds = 600.0;
        SessionNetworkQuota quota(cfg);
        expect_true(quota.try_consume(500.0) && quota.try_consume(510.0) && quota.try_consume(520.0),
                    "consume 3 retries at t=500..520");
        expect_true(quota.is_open(530.0), "circuit open at t=530");
        // 时钟重置/回拨到 t=10.0 时，未来时间戳应被 prune_locked 清除，允许新会话重试。
        expect_true(quota.retries_in_window(10.0) == 0 && !quota.is_open(10.0),
                    "future timestamps pruned on clock reset");
        expect_true(quota.try_consume(10.0) && quota.retries_in_window(10.0) == 1,
                    "quota usable again after pruning future timestamps");
    }
}

} // namespace

int main() {
    test_single_frame_zero_duplicate_ocr_and_detect();
    test_monthly_card_and_battle_pass_safety();
    test_session_network_circuit_breaker();
    test_high_risk_policy_and_joystick_release_order();
    test_arbiter_priority_ordering();
    test_dialogue_guards_and_exclusions();
    test_phone_menu_and_reward_owned_recovery();
    test_review_hardening_regressions();
    test_cpp02_non_dangling_fp_and_cpp04_quota_prune();

    if (g_failures > 0) {
        std::cerr << "[M3-A] test_m3_services FAILED with " << g_failures << " failure(s).\n";
        return 1;
    }
    std::cout << "[M3-A] test_m3_services PASSED (all 9 suites green).\n";
    return 0;
}
