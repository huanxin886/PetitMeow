#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/cooking_task.hpp"
#include "petit/image.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/network_recovery.hpp"
#include "petit/shop_craft.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"

namespace {

class NetFakeClock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class NetMockTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    int release_ops = 0;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override {
        ++release_ops;
        return true;
    }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class NetScriptFrames final : public petit::IFrameSource {
public:
    explicit NetScriptFrames(std::function<petit::Image(int)> fn) : fn_(std::move(fn)) {}
    int index = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_(index++));
    }

private:
    std::function<petit::Image(int)> fn_;
};

class NetScriptOcr final : public petit::IOcrProvider {
public:
    explicit NetScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn) : fn_(std::move(fn)) {}
    int call_count = 0;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        ++call_count;
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

class NetFixedHudProbe final : public petit::IHudProbe {
public:
    bool idle = false;
    bool rod = false;
    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return rod; }
};

void fill_rect_bgr(petit::Image& img, int x1, int y1, int x2, int y2, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int cx1 = std::clamp(x1, 0, img.width());
    const int cx2 = std::clamp(x2, 0, img.width());
    const int cy1 = std::clamp(y1, 0, img.height());
    const int cy2 = std::clamp(y2, 0, img.height());
    for (int y = cy1; y < cy2; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = cx1; x < cx2; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

// 合成移动端实景配色的居中网络提示弹窗（深炭顶栏 + 暖米白正文区 + 左右深色按钮胶囊）。
petit::Image make_centered_prompt_modal_frame(int w = 1280, int h = 720, bool draw_right_pill = true) {
    petit::Image img(w, h, 3, 45);
    const double s = static_cast<double>(h) / 720.0;
    const double cx = static_cast<double>(w) * 0.5;
    const double cy = static_cast<double>(h) * 0.5;
    auto mx = [&](double x720) { return static_cast<int>(std::lround(cx + (x720 - 640.0) * s)); };
    auto my = [&](double y720) { return static_cast<int>(std::lround(cy + (y720 - 360.0) * s)); };

    // 暖米白主体框（BGR: 214, 232, 240 -> 暖米白低饱和高亮度）。
    fill_rect_bgr(img, mx(390), my(215), mx(890), my(500), 214, 232, 240);
    // 顶部深炭标题栏（BGR: 56, 62, 68）。
    fill_rect_bgr(img, mx(390), my(168), mx(890), my(215), 56, 62, 68);
    // 左侧「退出游戏」深色胶囊。
    fill_rect_bgr(img, mx(430), my(430), mx(615), my(480), 62, 66, 72);
    // 右侧「重新连接」深色胶囊。
    if (draw_right_pill) {
        fill_rect_bgr(img, mx(650), my(430), mx(855), my(480), 58, 62, 68);
    }
    return img;
}

// 合成有丰富纹理与亮度对比的 3D 主世界帧（center_std >= 18，避免被白/黑过场过滤）。
petit::Image make_textured_world_frame(int w = 1280, int h = 720) {
    petit::Image img(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            const bool checker = (((x / 32) + (y / 32)) % 2) == 0;
            row[x * 3 + 0] = checker ? 205 : 38;
            row[x * 3 + 1] = checker ? 175 : 62;
            row[x * 3 + 2] = checker ? 100 : 50;
        }
    }
    return img;
}

} // namespace

PETIT_TEST(NetworkRecoveryDynamicModalRoiAndVisualDetector) {
    // 1. 720p 与 20:9 超宽屏安全区动态坐标对齐。
    petit::CoordMapper mapper_720(1280, 720);
    const petit::Rect roi_720 = petit::network_modal_roi(mapper_720);
    EXPECT_EQ(roi_720.x, 340);
    EXPECT_EQ(roi_720.y, 160);
    EXPECT_EQ(roi_720.w, 600);
    EXPECT_EQ(roi_720.h, 360);

    petit::CoordMapper mapper_wide(2400, 1080, petit::Insets{120, 0, 120, 0});
    const petit::Rect roi_wide = petit::network_modal_roi(mapper_wide);
    // 安全区宽 2160，中心 x=1200，scale=1.5 -> w=900, h=540, x=750, y=240。
    EXPECT_EQ(roi_wide.x, 750);
    EXPECT_EQ(roi_wide.y, 240);
    EXPECT_EQ(roi_wide.w, 900);
    EXPECT_EQ(roi_wide.h, 540);

    // 2. 纯视觉检测居中深炭顶栏 + 暖米白主体 + 深底胶囊，在 720p 与 1080p 均准确命中，3D 世界帧不误报。
    const petit::Image modal_720 = make_centered_prompt_modal_frame(1280, 720);
    EXPECT_TRUE(petit::detect_center_prompt_modal(modal_720.view(), mapper_720));

    petit::CoordMapper mapper_1080(1920, 1080);
    const petit::Image modal_1080 = make_centered_prompt_modal_frame(1920, 1080);
    EXPECT_TRUE(petit::detect_center_prompt_modal(modal_1080.view(), mapper_1080));

    const petit::Image world_720 = make_textured_world_frame(1280, 720);
    EXPECT_FALSE(petit::detect_center_prompt_modal(world_720.view(), mapper_720));

    // 3. 居中弹窗仍覆盖时，即便底层 HUD 探针返回 true，也严禁误判已回主世界。
    NetFixedHudProbe hud;
    hud.idle = true;
    NetMockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    NetFakeClock clock;
    petit::TaskContext ctx{};
    ctx.mapper = &mapper_720;
    ctx.hud_probe = &hud;
    ctx.touch = &guard;
    ctx.clock = &clock;
    EXPECT_FALSE(petit::is_main_world_ready_for_reconnect(ctx, modal_720.view()));
    EXPECT_TRUE(petit::is_main_world_ready_for_reconnect(ctx, world_720.view()));
}

PETIT_TEST(NetworkRecoveryHardBlockThreeCategories100Percent) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal = make_centered_prompt_modal_frame(1280, 720);
    const petit::ImageView modal_v = modal.view();

    // 1. 支付/充值词 100% 拒绝（即便同时伪造网络异常与重新连接按钮）。
    const std::vector<std::string> payment_words = {
        "购买", "充值", "支付", "续费", "付款", "开通", "订阅", "¥68", "￥648",
    };
    for (const auto& kw : payment_words) {
        std::vector<petit::OcrHit> hits = {
            {"网络异常，请" + kw + "后重试", {430, 310, 420, 40}, 0.99},
            {"退出游戏", {460, 438, 120, 36}, 0.99},
            {"重新连接", {690, 438, 120, 36}, 0.99},
        };
        const auto dec = petit::classify_network_disconnect_hits(hits, mapper, &modal_v, false);
        EXPECT_EQ(dec.kind, petit::NetworkModalKind::BlockedPayment);
        EXPECT_FALSE(dec.click_xy.has_value());
    }

    // 2. 纯退出游戏确认弹窗词 100% 拒绝。
    const std::vector<std::string> exit_words = {
        "确定退出游戏", "确认退出游戏", "是否退出游戏", "是否确认退出",
    };
    for (const auto& kw : exit_words) {
        std::vector<petit::OcrHit> hits = {
            {kw, {450, 310, 360, 40}, 0.99},
            {"取消", {460, 438, 120, 36}, 0.99},
            {"确定", {690, 438, 120, 36}, 0.99},
        };
        const auto dec = petit::classify_network_disconnect_hits(hits, mapper, &modal_v, false);
        EXPECT_EQ(dec.kind, petit::NetworkModalKind::BlockedPureExit);
        EXPECT_FALSE(dec.click_xy.has_value());
    }

    // 3. 人工登录/扫码/密码/验证码/异地顶号/账号风险词 100% 拒绝（即便同时存在「欢迎进入游戏」淡出条也永不豁免），
    //    且守卫零点击并触发 @@PETIT:RISK@@ + stop。
    const std::vector<std::string> soft_login_words = {
        "验证码", "密码登录", "扫码登录", "账号登录", "手机登录", "请输入密码", "切换账号",
    };
    for (const auto& kw : soft_login_words) {
        std::vector<petit::OcrHit> hits = {
            {"网络异常，" + kw, {440, 310, 380, 40}, 0.99},
            {"重新连接", {690, 438, 120, 36}, 0.99},
        };
        const auto dec = petit::classify_network_disconnect_hits(hits, mapper, &modal_v, /*has_welcome_toast=*/true);
        EXPECT_EQ(dec.kind, petit::NetworkModalKind::BlockedManualLogin);
        EXPECT_FALSE(dec.click_xy.has_value());
    }

    const std::vector<std::string> manual_risk_words = {
        "请输入验证码", "密码登录", "扫码登录", "请完成人机验证", "安全验证",
        "图形验证码", "滑动验证", "异地登录", "已在其他设备登录", "账号顶号",
        "登录状态已失效", "账号异常", "账号封禁", "风险提示",
    };
    for (const auto& kw : manual_risk_words) {
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFakeClock clock;
        NetScriptFrames frames([&](int) { return modal.clone(); });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {}; // login_toast_roi
            return {
                {kw, {440, 310, 380, 40}, 0.99},
                {"重新连接", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped_called = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.request_task_stop = [&]() { stopped_called = true; };

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::ManualLoginRequired);
        EXPECT_EQ(nr.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped_called);
        bool saw_risk = false;
        for (const auto& l : logs) {
            if (l.rfind("@@PETIT:RISK@@ ", 0) == 0) saw_risk = true;
        }
        EXPECT_TRUE(saw_risk);
    }

    // 4. 支付阻断在 check_and_recover 中同样零点击并返回 BLOCKED_MODAL。
    {
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFakeClock clock;
        NetScriptFrames frames([&](int) { return modal.clone(); });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"确认购买星海月卡？", {440, 310, 380, 40}, 0.99},
                {"取消", {460, 438, 120, 36}, 0.99},
                {"确认", {690, 438, 120, 36}, 0.99},
            };
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::BlockedModal);
        EXPECT_EQ(nr.error_code, std::string("BLOCKED_MODAL"));
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // 5. 按钮位置防误触：重连文本离禁点词（「取消」/「退出游戏」）过近（<100px）时绝不点击该坐标；
    //    缺失右侧文字时仅在断线正文 + 左侧退出 + 右侧深色胶囊视觉确认下回退 (752, 454)。
    {
        std::vector<petit::OcrHit> cancel_overlap_hits = {
            {"网络异常，请重新登录(2001/4)", {430, 310, 420, 40}, 0.99},
            {"取消", {480, 438, 100, 36}, 0.99},
            {"重新连接", {530, 438, 100, 36}, 0.99}, // 与「取消」距离 < 100px
        };
        const auto dec_cancel_bad =
            petit::classify_network_disconnect_hits(cancel_overlap_hits, mapper, &modal_v, false);
        EXPECT_EQ(dec_cancel_bad.kind, petit::NetworkModalKind::None);
        EXPECT_FALSE(dec_cancel_bad.click_xy.has_value());

        const petit::Image modal_no_right = make_centered_prompt_modal_frame(1280, 720, /*draw_right_pill=*/false);
        const petit::ImageView modal_no_right_v = modal_no_right.view();
        std::vector<petit::OcrHit> exit_overlap_hits = {
            {"网络异常，请重新登录(2001/4)", {430, 310, 420, 40}, 0.99},
            {"退出游戏", {480, 438, 100, 36}, 0.99},
            {"重新连接", {530, 438, 100, 36}, 0.99}, // 与左侧退出距离 < 100px 且 < 635
        };
        const auto dec_exit_overlap_no_pill =
            petit::classify_network_disconnect_hits(exit_overlap_hits, mapper, &modal_no_right_v, false);
        EXPECT_EQ(dec_exit_overlap_no_pill.kind, petit::NetworkModalKind::None);
        EXPECT_FALSE(dec_exit_overlap_no_pill.click_xy.has_value());

        std::vector<petit::OcrHit> fallback_hits = {
            {"网络异常，请重新登录(2001/4)", {430, 310, 420, 40}, 0.99},
            {"退出游戏", {470, 438, 110, 36}, 0.99},
        };
        const auto dec_fb = petit::classify_network_disconnect_hits(fallback_hits, mapper, &modal_v, false);
        EXPECT_EQ(dec_fb.kind, petit::NetworkModalKind::NetworkDisconnect);
        EXPECT_TRUE(dec_fb.click_xy.has_value());
        EXPECT_EQ(dec_fb.click_xy->x, 752);
        EXPECT_EQ(dec_fb.click_xy->y, 454);

        const auto dec_no_pill =
            petit::classify_network_disconnect_hits(fallback_hits, mapper, &modal_no_right_v, false);
        EXPECT_EQ(dec_no_pill.kind, petit::NetworkModalKind::None);
        EXPECT_FALSE(dec_no_pill.click_xy.has_value());
    }
}

PETIT_TEST(NetworkRecoverySlidingWindowQuotaAndExpiry) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal = make_centered_prompt_modal_frame(1280, 720);
    const petit::Image world = make_textured_world_frame(1280, 720);

    NetFakeClock clock;
    clock.t = 1000.0;
    NetMockTouch touch_be;
    petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    NetFixedHudProbe hud;
    hud.idle = true;

    int stage = 0; // 0=modal, 1=world
    NetScriptFrames frames([&](int) {
        stage = 1;
        return world.clone();
    });
    NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (stage == 0 && roi.y >= 120 && roi.y <= 220) {
            return {
                {"网络异常，请重新登录(2001/4)", {430, 310, 420, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"重新连接", {690, 438, 120, 36}, 0.99},
            };
        }
        if (stage == 1 && roi.x >= 800 && roi.y <= 20) {
            return {{"活动中心", {960, 30, 80, 30}, 0.99}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;

    petit::NetworkReconnectGuard guard{}; // 默认 600s 内最多 3 次
    for (int i = 1; i <= 3; ++i) {
        stage = 0;
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Recovered);
        EXPECT_EQ(nr.retries_in_window, i);
        clock.t += 30.0;
    }

    // 第 4 次仍在 10 分钟窗口内 -> 立即熔断 QUOTA_EXCEEDED，不再点击重连。
    const std::size_t clicks_before_4th = touch_be.clicks.size();
    stage = 0;
    const auto nr4 = guard.check_and_recover(ctx, modal.view());
    EXPECT_EQ(nr4.outcome, petit::NetworkRecoveryOutcome::Fatal);
    EXPECT_EQ(nr4.fatal_reason, petit::NetworkFatalReason::QuotaExceeded);
    EXPECT_EQ(nr4.error_code, std::string("QUOTA_EXCEEDED"));
    EXPECT_EQ(touch_be.clicks.size(), clicks_before_4th);

    // 推进时钟越过 600s 滑窗后，旧记录过期释放额度 -> 再次断线可正常恢复。
    clock.t += 610.0;
    stage = 0;
    const auto nr5 = guard.check_and_recover(ctx, modal.view());
    EXPECT_EQ(nr5.outcome, petit::NetworkRecoveryOutcome::Recovered);
    EXPECT_EQ(nr5.retries_in_window, 1);
}

PETIT_TEST(NetworkRecoveryFiveOutcomesTitleReentryTimeoutHandbackAndStopped) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal = make_centered_prompt_modal_frame(1280, 720);
    const petit::Image world = make_textured_world_frame(1280, 720);
    const petit::Image loading_black(1280, 720, 3, 5);

    // 1. Outcome::Ok（无弹窗时热路径零 OCR、零点击）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetScriptFrames frames([&](int) { return world.clone(); });
        NetScriptOcr ocr([](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, world.view(), nullptr, /*require_visual_hint=*/true);
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Ok);
        EXPECT_EQ(ocr.call_count, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // 2. Outcome::Recovered（断线弹窗 -> 标题页点击「进入游戏」-> 清理安全奖励浮层 -> 连续 2 帧主世界就绪）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;

        int cap_idx = 0;
        NetScriptFrames frames([&](int i) {
            cap_idx = i + 1;
            if (cap_idx == 1) return world.clone(); // 标题页
            if (cap_idx == 2) return world.clone(); // 入服奖励遮罩
            return world.clone();                   // 主世界连续 2 帧
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 初始帧居中弹窗 OCR
            if (cap_idx == 0 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"网络波动，与服务器断开", {430, 310, 420, 40}, 0.99},
                    {"退出游戏", {460, 438, 120, 36}, 0.99},
                    {"重新连接", {700, 438, 120, 36}, 0.99},
                };
            }
            // 第 1 帧：退回标题页
            if (cap_idx == 1 && roi.y >= 500) {
                return {{"进入游戏", {560, 565, 160, 50}, 0.99}};
            }
            // 第 2 帧：入服安全领奖弹窗
            if (cap_idx == 2 && roi.y >= 500) {
                return {{"点击任意处领取奖励", {500, 625, 280, 40}, 0.99}};
            }
            // 第 3、4 帧：主世界右上 HUD 连续确认
            if (cap_idx >= 3 && roi.x >= 800 && roi.y <= 20) {
                return {{"活动中心", {960, 30, 80, 30}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Recovered);
        EXPECT_EQ(nr.retries_in_window, 1);
        EXPECT_TRUE(nr.elapsed_s > 0.0);
        // 至少点击了：重新连接 (760, 456) + 进入游戏 (640, 590) + 领取奖励。
        EXPECT_TRUE(touch_be.clicks.size() >= 3u);
        EXPECT_EQ(touch_be.clicks[0].x, 760);
        EXPECT_EQ(touch_be.clicks[1].x, 640);
        EXPECT_EQ(touch_be.clicks[1].y, 590);
    }

    // 3. Outcome::Fatal(Timeout)（持续黑屏加载超过 max_wait_seconds=90s -> RECONNECT_TIMEOUT）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_idx = 0;
        NetScriptFrames frames([&](int i) {
            cap_idx = i + 1;
            return loading_black.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_idx == 0 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"网络连接中断", {430, 310, 420, 40}, 0.99},
                    {"重新连接", {700, 438, 120, 36}, 0.99},
                };
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::Timeout);
        EXPECT_EQ(nr.error_code, std::string("RECONNECT_TIMEOUT"));
        EXPECT_TRUE(nr.elapsed_s >= 90.0);
    }

    // 4. Outcome::Handback（handback_on_update=true 且遇到热更新/重启弹窗）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_idx = 0;
        NetScriptFrames frames([&](int i) {
            cap_idx = i + 1;
            return world.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_idx == 0 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"网络异常", {430, 310, 420, 40}, 0.99},
                    {"重新连接", {700, 438, 120, 36}, 0.99},
                };
            }
            if (cap_idx >= 1 && roi.y >= 160 && roi.y <= 200) {
                return {{"发现新版本，需要重启游戏更新资源", {420, 300, 440, 40}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view(), nullptr, false, /*handback_on_update=*/true);
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Handback);
    }

    // 5. Outcome::Stopped（重连期间外部触发停止）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        bool stop_flag = false;
        int cap_idx = 0;
        NetScriptFrames frames([&](int i) {
            cap_idx = i + 1;
            stop_flag = true;
            return loading_black.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_idx == 0 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"网络异常", {430, 310, 420, 40}, 0.99},
                    {"重新连接", {700, 438, 120, 36}, 0.99},
                };
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Stopped);
    }

    // 5. 重连等待期遮罩清理前必须先做三类全量硬阻断预检：命中即零点击并立刻 Fatal 止损（不等 90s 超时）。
    for (const bool is_risk : {true, false}) {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_idx = 0;
        NetScriptFrames frames([&](int) {
            ++cap_idx;
            return loading_black.clone();
        });
        const petit::Rect prompt_roi = mapper.roi("blocking_prompt");
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_idx == 0 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"网络异常，请重新连接", {430, 310, 420, 40}, 0.99},
                    {"重新连接", {700, 438, 120, 36}, 0.99},
                };
            }
            // 重连等待期仅在底部提示区出现安全验证或支付词 + 诱饵按钮（modal/center_dialog 无命中）。
            if (cap_idx >= 1 && roi == prompt_roi) {
                if (is_risk) {
                    return {
                        {"请完成安全验证", {440, 560, 260, 36}, 0.99},
                        {"点击屏幕继续", {560, 620, 180, 36}, 0.99},
                    };
                }
                return {
                    {"确认支付¥68购买礼包", {440, 560, 300, 36}, 0.99},
                    {"知道了", {580, 620, 140, 36}, 0.99},
                };
            }
            return {};
        });
        std::vector<std::string> logs;
        bool stopped_called = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped_called = true; };
        ctx.is_stopping = [&]() { return stopped_called; };

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view());
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{1}); // 仅首帧点过 1 次「重新连接」，遮罩帧 0 点击
        EXPECT_TRUE(nr.elapsed_s < 10.0);                  // 立即熔断，绝不空等到 90s 超时
        if (is_risk) {
            EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::ManualLoginRequired);
            EXPECT_EQ(nr.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
            EXPECT_TRUE(stopped_called);
            bool saw_risk = false;
            for (const auto& l : logs) {
                if (l.rfind("@@PETIT:RISK@@ ", 0) == 0) saw_risk = true;
            }
            EXPECT_TRUE(saw_risk);
        } else {
            EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::BlockedModal);
            EXPECT_EQ(nr.error_code, std::string("BLOCKED_MODAL"));
        }
    }
}

PETIT_TEST(NetworkRecoveryTaskIntegrationAbortsImmediatelyOnManualLogin) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal = make_centered_prompt_modal_frame(1280, 720);

    // 模拟真实生产 ActionSession：request_task_stop() 会立即令 ctx.should_stop() 变为 true。
    // 1. 验证 task_fishing 挂载边界遇异地顶号/验证码立即止损退出且不被 ctx.should_stop() 覆写为 Stopped。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;

        NetScriptFrames frames([&](int) { return modal.clone(); });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"您的账号已在其他设备登录，请重新输入验证码", {400, 300, 480, 40}, 0.99},
                {"重新连接", {700, 438, 120, 36}, 0.99},
            };
        });

        std::vector<std::string> logs;
        bool stopped = false;
        petit::BiteDetector bite{};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::FixedFishingConfig fcfg{};
        fcfg.max_casts = 5;
        const auto fres = petit::run_fixed_fishing(ctx, fcfg);
        EXPECT_EQ(fres.reason, petit::FishingStopReason::NetworkFatal);
        EXPECT_EQ(fres.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(fres.message.find("已手动停止"), std::string::npos);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped);
        bool saw_net_fatal_end = false;
        for (const auto& l : logs) {
            if (l.find("\"phase\":\"fish_session_end\"") != std::string::npos &&
                l.find("\"status\":\"interrupted\"") != std::string::npos &&
                l.find("\"interrupt_reason\":\"network_fatal\"") != std::string::npos) {
                saw_net_fatal_end = true;
            }
        }
        EXPECT_TRUE(saw_net_fatal_end);
    }

    // 2. 验证 task_patrol 进入主循环后突现异地顶号/验证码弹窗：
    //    即便 post_stop() 立即置位 ctx.should_stop()=true，也必须保留 network_fatal 归因与 status=interrupted，绝不覆写为「已手动停止」。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image coast(1280, 720, 3);
        coast.fill_bgr(120, 175, 200);
        coast.fill_rect_bgr({0, 80, 560, 600}, 195, 125, 18);

        int cap_cnt = 0;
        NetFixedHudProbe hud;
        hud.idle = true;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(2.5);
            if (cap_cnt == 1) {
                return coast.clone(); // 入口 HUD 校验通过，正式开启 session_guard
            }
            hud.idle = false;
            return modal.clone(); // 主循环立即弹出异地顶号+验证码居中模态框
        });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"您的账号已在其他设备登录，请重新输入验证码", {400, 300, 480, 40}, 0.99},
                {"重新连接", {700, 438, 120, 36}, 0.99},
            };
        });

        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::PatrolFishingConfig pcfg{};
        pcfg.patrol_minutes = 2.0;
        pcfg.use_map = false;
        pcfg.use_onnx = false;
        pcfg.auto_eat = false;
        const auto pres = petit::run_coastal_fishing(ctx, pcfg);
        EXPECT_FALSE(pres.ok);
        EXPECT_EQ(pres.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(pres.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(pres.message.find("已手动停止"), std::string::npos);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped);
        bool saw_net_fatal_end = false;
        for (const auto& l : logs) {
            if (l.find("\"phase\":\"fish_session_end\"") != std::string::npos &&
                l.find("\"status\":\"interrupted\"") != std::string::npos &&
                l.find("\"interrupt_reason\":\"network_fatal\"") != std::string::npos) {
                saw_net_fatal_end = true;
            }
        }
        EXPECT_TRUE(saw_net_fatal_end);
    }
}

namespace {

// 合成支持自定义比例与变体（MatchWidth / MatchHeight / 多行正文 / 单窄按钮 / 无深炭顶栏）的居中弹窗帧。
petit::Image make_variant_modal_frame(int w,
                                      int h,
                                      double xscale,
                                      double yscale,
                                      bool draw_dark_header = true,
                                      bool draw_multiline_text = false,
                                      bool single_narrow_btn = false,
                                      const petit::Image* bg = nullptr) {
    petit::Image img = (bg != nullptr && !bg->empty()) ? bg->clone() : petit::Image(w, h, 3, 45);
    const double s = static_cast<double>(h) / 720.0;
    const double cx = static_cast<double>(w) * 0.5;
    const double cy = static_cast<double>(h) * 0.5;
    auto mx = [&](double x720) { return static_cast<int>(std::lround(cx + (x720 - 640.0) * xscale * s)); };
    auto my = [&](double y720) { return static_cast<int>(std::lround(cy + (y720 - 360.0) * yscale * s)); };

    // 暖米白主体框（无深炭顶栏变体将顶栏区域同样绘制为暖白卡片）。
    fill_rect_bgr(img, mx(390), my(draw_dark_header ? 215.0 : 168.0), mx(890), my(500), 214, 232, 240);
    if (draw_dark_header) {
        fill_rect_bgr(img, mx(390), my(168), mx(890), my(215), 56, 62, 68);
    }
    if (draw_multiline_text) {
        // 多行深色正文直接落入 c1 (232..292) 与 c2 (376..412)，全像素 std_gray 远超 14.0。
        fill_rect_bgr(img, mx(435), my(248), mx(845), my(260), 42, 44, 48);
        fill_rect_bgr(img, mx(435), my(272), mx(820), my(284), 42, 44, 48);
        fill_rect_bgr(img, mx(445), my(315), mx(835), my(330), 42, 44, 48);
        fill_rect_bgr(img, mx(445), my(384), mx(810), my(396), 42, 44, 48);
    }
    if (single_narrow_btn) {
        // 单个居中窄按钮（宽 120px，在 410px 按钮带仅占 29.3% < 旧阈值 30%）。
        fill_rect_bgr(img, mx(580), my(434), mx(700), my(476), 58, 62, 68);
    } else {
        fill_rect_bgr(img, mx(430), my(430), mx(615), my(480), 62, 66, 72);
        fill_rect_bgr(img, mx(650), my(430), mx(855), my(480), 58, 62, 68);
    }
    return img;
}

bool has_risk_log_line(const std::vector<std::string>& logs) {
    for (const auto& l : logs) {
        if (l.rfind("@@PETIT:RISK@@ ", 0) == 0) return true;
    }
    return false;
}

} // namespace

PETIT_TEST(NetworkRecoveryTablet16x10AndVariants) {
    // 1. 16:10 平板（2880x1800 小米平板 6 Max 与 1920x1200，vertical_scale == 0.90）：
    //    覆盖 (a) MatchWidth (0.9, 0.9)、(b) MatchHeight (1.0, 1.0)、
    //    (c) 多行正文落入 c1/c2、(d) 单窄按钮、白底无深炭顶栏与非暖白陌生皮肤 8s 兜底 OCR。
    const std::vector<std::pair<int, int>> tablet_sizes = {
        {2880, 1800},
        {1920, 1200},
    };
    for (const auto& [w, h] : tablet_sizes) {
        petit::CoordMapper mapper(w, h);
        EXPECT_TRUE(std::abs(mapper.vertical_scale() - 0.90) <= 0.02);

        const std::vector<petit::Image> visual_variants = {
            make_variant_modal_frame(w, h, 0.90, 0.90, /*dark_hdr=*/true, /*multiline=*/false, /*narrow=*/false),
            make_variant_modal_frame(w, h, 1.00, 1.00, /*dark_hdr=*/true, /*multiline=*/false, /*narrow=*/false),
            make_variant_modal_frame(w, h, 0.90, 0.90, /*dark_hdr=*/true, /*multiline=*/true, /*narrow=*/false),
            make_variant_modal_frame(w, h, 1.00, 1.00, /*dark_hdr=*/true, /*multiline=*/true, /*narrow=*/true),
            make_variant_modal_frame(w, h, 0.90, 0.90, /*dark_hdr=*/false, /*multiline=*/true, /*narrow=*/true),
        };

        for (std::size_t idx = 0; idx < visual_variants.size(); ++idx) {
            const auto& frame = visual_variants[idx];
            EXPECT_TRUE(petit::detect_center_modal_visual_cue(frame.view(), mapper));
            if (idx < 4) {
                EXPECT_TRUE(petit::detect_center_prompt_modal(frame.view(), mapper));
            }

            NetFakeClock clock;
            NetMockTouch touch_be;
            petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            NetScriptFrames frames([&](int) { return frame.clone(); });
            NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.empty()) return {};
                return {
                    {"您的账号已在其他设备登录，请重新登录", {w / 3, h / 2 - 20, w / 3, 40}, 0.99},
                    {"重新登录", {w / 2 + 40, h * 62 / 100, 160, 44}, 0.99},
                };
            });
            std::vector<std::string> logs;
            bool stopped_called = false;
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &touch;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
            ctx.request_task_stop = [&]() { stopped_called = true; };

            petit::NetworkReconnectGuard guard{};
            const auto nr = guard.check_throttled(ctx, frame.view(), nullptr, 2.0, /*require_visual_hint=*/true, 8.0);
            EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
            EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::ManualLoginRequired);
            EXPECT_EQ(nr.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
            EXPECT_TRUE(ocr.call_count >= 1);
            EXPECT_TRUE(touch_be.clicks.empty());
            EXPECT_TRUE(stopped_called);
            EXPECT_TRUE(has_risk_log_line(logs));
        }

        // 陌生全深色皮肤弹窗（视觉预检故意不命中）：0s/2s/4s/6s 保持零 OCR，满 8s 必走无条件兜底 OCR 熔断。
        petit::Image dark_sdk_modal(w, h, 3, 28);
        fill_rect_bgr(dark_sdk_modal, w / 4, h / 4, w * 3 / 4, h * 3 / 4, 60, 50, 42);
        EXPECT_FALSE(petit::detect_center_modal_visual_cue(dark_sdk_modal.view(), mapper));

        NetFakeClock clock;
        clock.t = 200.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetScriptFrames frames([&](int) { return dark_sdk_modal.clone(); });
        NetScriptOcr ocr([&](const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"您的账号已在其他设备登录", {w / 3, h / 2, w / 3, 40}, 0.99}};
        });
        std::vector<std::string> logs;
        bool stopped_called = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.request_task_stop = [&]() { stopped_called = true; };

        petit::NetworkReconnectGuard guard{};
        const auto nr0 = guard.check_throttled(ctx, dark_sdk_modal.view(), nullptr, 2.0, true, 8.0);
        EXPECT_EQ(nr0.outcome, petit::NetworkRecoveryOutcome::Ok);
        EXPECT_EQ(ocr.call_count, 0);

        clock.t += 4.0;
        const auto nr4 = guard.check_throttled(ctx, dark_sdk_modal.view(), nullptr, 2.0, true, 8.0);
        EXPECT_EQ(nr4.outcome, petit::NetworkRecoveryOutcome::Ok);
        EXPECT_EQ(ocr.call_count, 0);

        clock.t += 4.1;
        const auto nr8 = guard.check_throttled(ctx, dark_sdk_modal.view(), nullptr, 2.0, true, 8.0);
        EXPECT_EQ(nr8.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(nr8.fatal_reason, petit::NetworkFatalReason::ManualLoginRequired);
        EXPECT_EQ(nr8.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(ocr.call_count, 1);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped_called);
        EXPECT_TRUE(has_risk_log_line(logs));
    }
}

PETIT_TEST(NetworkRecoveryKickoutKeywordsNoAutoRelogin) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal = make_centered_prompt_modal_frame(1280, 720);
    const petit::ImageView modal_v = modal.view();

    // 所有含「请重新登录」+「重新登录」按钮干扰的顶号/失效提示，100% 归类为 BlockedManualLogin，0 点击！
    const std::vector<std::string> kickout_messages = {
        "您的账号在别处登录，请重新登录",
        "账号已在其他地点登录，请重新登录",
        "账号在其他地方登录，请重新登录",
        "登录已失效，请重新登录",
        "登录失效，请重新登录(401)",
        "登录已过期，请重新登录",
        "登录过期，请重新登录",
        "登录凭证已失效，请重新登录",
        "会话已失效，请重新登录",
        "账号已在另一台设备登录，请重新登录",
        "另一设备正在登录，请重新登录",
        "账号已在其他客户端登录，被迫下线",
        "其他终端已登录，强制下线",
        "同一账号重复登录，已被踢下线",
        "账号已下线，请重新登录",
        "当前角色已下线，请重新登录",
        "Logged in on another device, please re-login",
        "Account logged in elsewhere",
        "You have been Kicked from the server",
        "Session Expired, please re-login",
    };

    for (const auto& body : kickout_messages) {
        const std::vector<petit::OcrHit> hits = {
            {body, {410, 300, 460, 44}, 0.99},
            {"退出游戏", {460, 438, 120, 36}, 0.99},
            {"重新登录", {690, 438, 120, 36}, 0.99},
        };
        const auto dec = petit::classify_network_disconnect_hits(hits, mapper, &modal_v, false);
        EXPECT_EQ(dec.kind, petit::NetworkModalKind::BlockedManualLogin);
        EXPECT_EQ(dec.risk_category, std::string("remote_login"));
        EXPECT_FALSE(dec.click_xy.has_value());

        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetScriptFrames frames([&](int) { return modal.clone(); });
        NetScriptOcr ocr([&](const petit::Rect&) { return hits; });
        std::vector<std::string> logs;
        bool stopped_called = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.request_task_stop = [&]() { stopped_called = true; };

        petit::NetworkReconnectGuard guard{};
        const auto nr = guard.check_and_recover(ctx, modal.view(), nullptr, /*require_visual_hint=*/false);
        EXPECT_EQ(nr.outcome, petit::NetworkRecoveryOutcome::Fatal);
        EXPECT_EQ(nr.fatal_reason, petit::NetworkFatalReason::ManualLoginRequired);
        EXPECT_EQ(nr.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped_called);
        EXPECT_TRUE(has_risk_log_line(logs));
    }
}

PETIT_TEST(CoastalPatrolKickoutWithOceanVisibleAndBlurredHud) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image coast(1280, 720, 3);
    coast.fill_bgr(120, 175, 200);                         // 沙滩
    coast.fill_rect_bgr({0, 80, 560, 600}, 195, 125, 18);  // 左侧大面积深蓝海洋（raw_deep_ocean_ratio > 0.25）

    // 子例 A：海面依然露出 + 右下角暗化 HUD 仍返回 idle=true + 无深炭顶栏多行文字单窄按钮顶号弹窗 -> 快速视觉门控立即熔断。
    {
        const petit::Image kickout_coast =
            make_variant_modal_frame(1280, 720, 1.0, 1.0, /*dark_hdr=*/false, /*multiline=*/true, /*narrow=*/true, &coast);
        NetFakeClock clock;
        clock.t = 500.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = true; // 模拟暗化背景下 CCoeffNormed 仍返回 idle=true
        hud.rod = true;

        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? coast.clone() : kickout_coast.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_cnt <= 1 || roi.y < 120) return {};
            return {
                {"您的账号在别处登录，请重新登录", {420, 300, 440, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"重新登录", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::PatrolFishingConfig pcfg{};
        pcfg.patrol_minutes = 15.0;
        pcfg.use_map = false;
        pcfg.use_onnx = false;
        pcfg.auto_eat = false;
        const auto pres = petit::run_coastal_fishing(ctx, pcfg);
        EXPECT_FALSE(pres.ok);
        EXPECT_EQ(pres.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(pres.interrupt_reason, std::string("network_fatal"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE((clock.now_s() - 500.0) <= 10.0);
    }

    // 子例 B：海面露出 + HUD 仍为 true + 陌生全暗弹窗（视觉预检故意不命中）-> 8s 兜底 OCR 在 <= 12s 内熔断，绝不空转 10 分钟。
    {
        petit::Image dark_kickout_coast = coast.clone();
        fill_rect_bgr(dark_kickout_coast, 420, 220, 860, 470, 52, 48, 44);
        EXPECT_FALSE(petit::detect_center_modal_visual_cue(dark_kickout_coast.view(), mapper));

        NetFakeClock clock;
        clock.t = 600.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = true;
        hud.rod = true;

        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.1);
            return (cap_cnt == 1) ? coast.clone() : dark_kickout_coast.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_cnt <= 1 || roi.y < 120) return {};
            return {
                {"登录已失效，请重新登录", {420, 300, 440, 40}, 0.99},
                {"重新登录", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::PatrolFishingConfig pcfg{};
        pcfg.patrol_minutes = 15.0;
        pcfg.use_map = false;
        pcfg.use_onnx = false;
        pcfg.auto_eat = false;
        const auto pres = petit::run_coastal_fishing(ctx, pcfg);
        EXPECT_FALSE(pres.ok);
        EXPECT_EQ(pres.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(pres.interrupt_reason, std::string("network_fatal"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE((clock.now_s() - 600.0) <= 15.0);
    }

    // 子例 C：海面依然露出（raw_deep_ocean_ratio > 0）+ hud_ready == false + 陌生暗色弹窗 -> 4s 解耦兜底在 < 8s 内触发熔断。
    {
        petit::Image dark_kickout_coast = coast.clone();
        fill_rect_bgr(dark_kickout_coast, 420, 220, 860, 470, 52, 48, 44);
        NetFakeClock clock;
        clock.t = 700.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = true;
        hud.rod = true;

        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            if (cap_cnt == 1) {
                return coast.clone();
            }
            hud.idle = false; // 弹窗后 HUD 消失，但周边海水依然大面积露出
            return dark_kickout_coast.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_cnt <= 1 || roi.y < 120) return {};
            return {{"账号已在其他客户端登录，被迫下线", {420, 300, 440, 40}, 0.99}};
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::PatrolFishingConfig pcfg{};
        pcfg.patrol_minutes = 15.0;
        pcfg.use_map = false;
        pcfg.use_onnx = false;
        pcfg.auto_eat = false;
        const auto pres = petit::run_coastal_fishing(ctx, pcfg);
        EXPECT_FALSE(pres.ok);
        EXPECT_EQ(pres.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(pres.interrupt_reason, std::string("network_fatal"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE((clock.now_s() - 700.0) <= 10.0);
    }
}

PETIT_TEST(AccidentalDialogueNeverClicksKickoutExitButton) {
    petit::CoordMapper mapper(1280, 720);
    // 居中暖白弹窗（命中 is_text_input_modal_open，旧逻辑会点击「退出游戏」或兜底 (500,485)）。
    const petit::Image kickout_modal =
        make_variant_modal_frame(1280, 720, 1.0, 1.0, /*dark_hdr=*/false, /*multiline=*/true, /*narrow=*/false);
    EXPECT_TRUE(petit::is_text_input_modal_open(kickout_modal.view(), mapper));

    // 1. 完整顶号文案 + 「退出游戏」+「确定」：0 点击，立即发射 @@PETIT:RISK@@ 并停机。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(touch, mapper, clock);
        NetFixedHudProbe hud;
        hud.idle = false;
        NetScriptFrames frames([&](int) { return kickout_modal.clone(); });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"您的账号已在其他设备登录", {420, 290, 440, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"确定", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        const petit::ImageView fv = kickout_modal.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, &stick, 8.0, /*relock_pitch_after=*/true, &fv);
        EXPECT_FALSE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
    }

    // 2. 即使正文 OCR 漏字、仅识别到「退出游戏」+「确定」：同样严禁点击「退出游戏」或 (500, 485) 兜底点。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;
        NetScriptFrames frames([&](int) { return kickout_modal.clone(); });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"确定", {690, 438, 120, 36}, 0.99},
            };
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const petit::ImageView fv = kickout_modal.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, nullptr, 8.0, false, &fv);
        EXPECT_FALSE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }
}

PETIT_TEST(AuxiliaryTasksKickoutCircuitBreaker) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image world = make_textured_world_frame(1280, 720);
    const petit::Image kickout_modal = make_centered_prompt_modal_frame(1280, 720);

    auto make_kickout_ocr = [](int& cap_cnt) {
        return NetScriptOcr([&cap_cnt](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_cnt < 2 || roi.y < 120) return {};
            return {
                {"您的账号在别处登录，请重新登录", {410, 300, 460, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"重新登录", {690, 438, 120, 36}, 0.99},
            };
        });
    };

    // 1. 探索辅助（max_minutes=0 持续监听）：第 2 帧顶号弹窗 -> 1~2 个巡检周期内熔断退出，不再永久空转。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? world.clone() : kickout_modal.clone();
        });
        auto ocr = make_kickout_ocr(cap_cnt);
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::ExplorationAssistConfig cfg{};
        cfg.max_minutes = 0.0; // 持续运行模式
        cfg.max_ticks = 0;
        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE(cap_cnt <= 4);
    }

    // 2. 白线砍树（run_auto_woodcutting）：第 2 帧顶号弹窗 -> 立即熔断返回 false 并发射 @@PETIT:RISK@@。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? world.clone() : kickout_modal.clone();
        });
        auto ocr = make_kickout_ocr(cap_cnt);
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::nav::AutoWoodcuttingConfig wcfg{};
        const bool ok = petit::run_auto_woodcutting(ctx, wcfg);
        EXPECT_FALSE(ok);
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE(cap_cnt <= 5);
    }

    // 3. 自动烹饪辅助模式（run_assist_only_loop，idle_timeout_s=0）：第 2 帧顶号弹窗 -> 立即熔断退出。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? world.clone() : kickout_modal.clone();
        });
        auto ocr = make_kickout_ocr(cap_cnt);
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::AutoCookTaskConfig ccfg{};
        ccfg.mode = petit::CookMode::AssistOnly;
        ccfg.idle_timeout_s = 0.0;
        petit::MobileCookingVision dummy_cook_vision;
        const auto res = petit::run_auto_cook_task(ctx, ccfg, &dummy_cook_vision);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("network_fatal"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE(cap_cnt <= 4);
    }

    // 4. 手工制作辅助模式（run_assist_crafting，idle_timeout_s=0）：第 2 帧顶号弹窗 -> 立即熔断退出。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? world.clone() : kickout_modal.clone();
        });
        auto ocr = make_kickout_ocr(cap_cnt);
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::CraftingVision craft_vision;
        petit::Image tiny_tpl(24, 16, 3, 90);
        craft_vision.set_confirm_template(tiny_tpl);

        petit::AssistCraftingConfig cfg{};
        cfg.mode = "assist_only";
        cfg.idle_timeout_s = 0.0;
        cfg.max_ticks = 0;
        const auto res = petit::run_assist_crafting(ctx, cfg, &craft_vision);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("network_fatal"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
        EXPECT_TRUE(cap_cnt <= 4);
    }

    // 5. 商店批量采购（run_shop_bulk_buy）：顶号弹窗出现后零点击并立即熔断（不误报 shop_not_found 且不点取消）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return kickout_modal.clone();
        });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"您的账号在别处登录，请重新登录", {410, 300, 460, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"重新登录", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        const auto scfg = petit::ShopBulkBuyConfig::from_json("");
        const auto res = petit::run_shop_bulk_buy(ctx, scfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("network_fatal"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
    }

    // 6. 友邻聊天（run_npc_chat，rounds=0 无限模式）：第 2 帧顶号弹窗 -> 立即熔断退出且不被覆写为「已手动停止」。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            clock.sleep_s(1.2);
            return (cap_cnt == 1) ? world.clone() : kickout_modal.clone();
        });
        auto ocr = make_kickout_ocr(cap_cnt);
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::NpcChatConfig ncfg{};
        ncfg.rounds = 0;
        ncfg.nav_mode = "nearby_only";
        ncfg.use_cached_map = false;
        ncfg.reacquire_wait_s = 3.0;
        const auto res = petit::run_npc_chat(ctx, ncfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.message.find("已手动停止"), std::string::npos);
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
    }
}

PETIT_TEST(KickoutThrottleWindowShopRedeemAndSubtaskPropagation) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image world = make_textured_world_frame(1280, 720);
    // 构造既满足 ShopVision::detect_unexpected_dialog_cancel（暖米白大框 + 左右深色胶囊）又满足顶号弹窗的帧。
    petit::Image shop_kickout_modal = make_centered_prompt_modal_frame(1280, 720, /*draw_right_pill=*/true);
    // 确保 detect_unexpected_dialog_cancel 真实命中（否则测不到防误点「退出游戏」路径）。
    const auto ucancel_probe = petit::ShopVision::detect_unexpected_dialog_cancel(shop_kickout_modal.view(), mapper);
    EXPECT_TRUE(ucancel_probe.has_value());
    EXPECT_TRUE(ucancel_probe->x > 0);

    // 1. 商店 2.0s 节流窗穿透防护：首帧奖励遮罩刷新 last_visual_check_s_，仅 0.45s 后弹出顶号弹窗，
    //    cancel_modal_if_safe 必须走非节流复核并 0 弹窗点击直接 MANUAL_LOGIN_REQUIRED 熔断。
    {
        NetFakeClock clock;
        clock.t = 300.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            return (cap_cnt == 1) ? world.clone() : shop_kickout_modal.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (cap_cnt == 1) {
                // 首帧为「获得物品」结算画面（奖励覆盖层），触发底部关闭并使时钟仅推进 0.45s（< 2.0s 节流窗）。
                if (roi.h >= 500) {
                    return {
                        {"获得物品", {560, 140, 160, 40}, 0.99},
                        {"点击任意处继续", {520, 620, 240, 36}, 0.99},
                    };
                }
                return {};
            }
            if (roi.y >= 120 && roi.y <= 220) {
                return {
                    {"您的账号在别处登录，请重新登录", {410, 300, 460, 40}, 0.99},
                    {"退出游戏", {460, 438, 120, 36}, 0.99},
                    {"重新登录", {690, 438, 120, 36}, 0.99},
                };
            }
            return {};
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        const auto scfg = petit::ShopBulkBuyConfig::from_json("");
        const auto res = petit::run_shop_bulk_buy(ctx, scfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("network_fatal"));
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
        // 仅允许首帧关奖励的 1 次左侧/底部空白安全点击（严禁点击顶号弹窗「退出游戏」x=460..580, y=438..474）。
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{1});
        EXPECT_TRUE(touch_be.clicks[0].y >= 600 ||
                    (touch_be.clicks[0].x <= 240 && touch_be.clicks[0].y >= 500));
        EXPECT_TRUE((clock.now_s() - 300.0) < 2.0);
    }

    // 2. exit_shop_safely 遇顶号弹窗：非节流核验立即中止，0 点击（既不点「退出游戏」也不点右上关闭 X）。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetScriptFrames frames([&](int) { return shop_kickout_modal.clone(); });
        NetScriptOcr ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 120) return {};
            return {
                {"您的账号已在其他设备登录", {410, 300, 460, 40}, 0.99},
                {"退出游戏", {460, 438, 120, 36}, 0.99},
                {"确定", {690, 438, 120, 36}, 0.99},
            };
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        const auto ex = petit::exit_shop_safely(ctx);
        EXPECT_FALSE(ex.exited);
        EXPECT_EQ(ex.stop_reason, std::string("network_fatal"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(has_risk_log_line(logs));
    }

    // 3. run_redeem_codes 提交兑换码后 2.0s 节流窗内结果轮询遇顶号弹窗（带「确定」诱饵按钮）：
    //    绝不把顶号弹窗「确定」当兑换结果点击，立即 MANUAL_LOGIN_REQUIRED 熔断。
    {
        class MockTextInput final : public petit::IInputTextProvider {
        public:
            bool input_text(std::string_view) override { return true; }
        } text_input;

        NetFakeClock clock;
        clock.t = 400.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        bool submitted = false;
        std::size_t clicks_at_submit = 0;
        NetScriptFrames frames([&](int) {
            return submitted ? shop_kickout_modal.clone() : world.clone();
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!submitted) {
                // 兑换码输入弹窗就绪 + 提交按钮「兑换」可见。
                if (roi.y >= 130 && roi.y <= 155 && roi.h <= 120) {
                    return {{"请输入兑换码", {540, 175, 200, 36}, 0.99}};
                }
                if (roi.y >= 395 && roi.y <= 415 && roi.h <= 110) {
                    return {{"兑换", {600, 440, 80, 36}, 0.99}};
                }
                return {};
            }
            // 提交后立刻在 0.35s 首次结果轮询（<2.0s 节流窗）出现顶号弹窗 + 「确定」诱饵。
            if (roi.y >= 130 && roi.y <= 200) {
                return {
                    {"您的账号已在其他设备登录", {420, 300, 440, 40}, 0.99},
                    {"确定", {600, 440, 80, 36}, 0.99},
                };
            }
            return {};
        });
        // 通过重写 touch click 捕获「点击提交兑换」的精确时刻。
        class RedeemHookTouch final : public petit::ITouchBackend {
        public:
            bool& submitted_ref;
            std::size_t& clicks_at_submit_ref;
            std::vector<petit::Point> clicks;
            RedeemHookTouch(bool& s, std::size_t& c) : submitted_ref(s), clicks_at_submit_ref(c) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                clicks.push_back({x, y});
                // 提交按钮中心 (640, 458)
                if (!submitted_ref && std::abs(x - 640) <= 40 && std::abs(y - 458) <= 30) {
                    submitted_ref = true;
                    clicks_at_submit_ref = clicks.size();
                }
                return true;
            }
        } hook_touch_be(submitted, clicks_at_submit);
        petit::TouchGuard hook_touch(hook_touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &hook_touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.text_input = &text_input;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::RedeemCodesConfig rcfg{};
        rcfg.use_builtin = false;
        rcfg.custom_codes = "TESTCODE123";
        const auto res = petit::run_redeem_codes(ctx, rcfg);
        EXPECT_TRUE(submitted);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
        // 提交点击后严禁再产生任何点击（绝不误点顶号弹窗的「确定」按钮）。
        EXPECT_EQ(hook_touch_be.clicks.size(), clicks_at_submit);
    }

    // 4. run_npc_chat（rounds=0 无限模式）在委托 run_auto_navigate 寻路期间触发顶号熔断：
    //    必须透传 network_fatal / MANUAL_LOGIN_REQUIRED，绝不被覆写为 ok=true 或「已手动停止」。
    {
        NetFakeClock clock;
        clock.t = 500.0;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int cap_cnt = 0;
        NetScriptFrames frames([&](int) {
            ++cap_cnt;
            if (cap_cnt <= 2) {
                return world.clone(); // 第 1~2 帧处于主世界且未见交互胶囊，进入 run_auto_navigate
            }
            clock.sleep_s(1.5);
            return shop_kickout_modal.clone(); // 寻路子任务内弹出顶号弹窗
        });
        NetScriptOcr ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 左上 HUD 假装已有追踪横幅，跳过开地图直接进入 run_auto_navigate。
            if (cap_cnt <= 2 && roi.x < 100 && roi.y < 160) {
                return {{"正在寻找 绵朵莉", {30, 80, 180, 32}, 0.99}};
            }
            if (cap_cnt >= 3 && roi.y >= 120 && roi.y <= 220) {
                return {
                    {"您的账号在别处登录，请重新登录", {410, 300, 460, 40}, 0.99},
                    {"退出游戏", {460, 438, 120, 36}, 0.99},
                    {"重新登录", {690, 438, 120, 36}, 0.99},
                };
            }
            return {};
        });
        std::vector<std::string> logs;
        bool stopped = false;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };
        ctx.request_task_stop = [&]() { stopped = true; };
        ctx.is_stopping = [&]() { return stopped; };

        petit::NpcChatConfig ncfg{};
        ncfg.target_name = "绵朵莉";
        ncfg.rounds = 0;
        ncfg.nav_mode = "auto";
        ncfg.use_cached_map = false;
        ncfg.reacquire_wait_s = 0.0;
        const auto res = petit::run_npc_chat(ctx, ncfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.interrupt_reason, std::string("network_fatal"));
        EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
        EXPECT_EQ(res.message.find("已手动停止"), std::string::npos);
        EXPECT_TRUE(stopped);
        EXPECT_TRUE(has_risk_log_line(logs));
    }
}

// NF-06：无 OCR 能力或 OCR 返回空/无明确退出词时，暖白居中模态框严禁盲点固定取消坐标 (500, 485)。
PETIT_TEST(NF06RecoveryNeverBlindClicksModalWhenOcrMissingOrEmpty) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_frame = make_centered_prompt_modal_frame(1280, 720);
    const petit::Image world_frame = make_textured_world_frame(1280, 720);

    // 1. ctx.ocr == nullptr：无法核验弹窗安全性，零点击安全退出自愈。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;
        NetScriptFrames frames([&](int) { return modal_frame.clone(); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = nullptr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const petit::ImageView fv = modal_frame.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, nullptr, 8.0, false, &fv);
        EXPECT_FALSE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // 2. ctx.ocr 存在但返回空结果：严禁退回 (500, 485) 盲点，零点击重试后安全退出。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;
        NetScriptFrames frames([&](int) { return modal_frame.clone(); });
        NetScriptOcr empty_ocr([](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const petit::ImageView fv = modal_frame.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, nullptr, 8.0, false, &fv);
        EXPECT_FALSE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // 3. OCR 明确识出带有效框的「取消」按钮：仍能精准点击该按钮完成恢复。
    {
        NetFakeClock clock;
        NetMockTouch touch_be;
        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NetFixedHudProbe hud;
        hud.idle = false;
        NetScriptFrames frames([&](int) {
            return touch_be.clicks.empty() ? modal_frame.clone() : world_frame.clone();
        });
        NetScriptOcr cancel_ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!touch_be.clicks.empty()) return {};
            if (roi.y >= 380) {
                return {{"取消", {460, 450, 96, 36}, 0.99}};
            }
            return {{"输入昵称", {520, 260, 180, 32}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &cancel_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const petit::ImageView fv = modal_frame.view();
        const auto rec = petit::recover_from_accidental_dialogue(ctx, nullptr, 8.0, false, &fv);
        EXPECT_TRUE(rec.was_blocked);
        EXPECT_TRUE(rec.recovered);
        EXPECT_EQ(rec.actions_taken, 1);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{1});
        EXPECT_EQ(touch_be.clicks[0], (petit::Point{508, 468}));
    }
}
