#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/network_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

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
