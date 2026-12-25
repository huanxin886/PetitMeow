#include "test_framework.hpp"

#include <functional>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/lifecycle/reward_popup_guard.hpp"
#include "../src/tasks/task_internal.hpp"

namespace {

class MockClock final : public petit::IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class MockTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    std::vector<int> keys;
    bool support_back_key = true;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
    bool click_key(int keycode) override {
        if (!support_back_key) return false;
        keys.push_back(keycode);
        return true;
    }
};

class ScriptFrames final : public petit::IFrameSource {
public:
    explicit ScriptFrames(int count = 20) : max_frames_(count) {}
    int captures = 0;
    petit::Result<petit::Image> capture() override {
        ++captures;
        if (captures > max_frames_) {
            return petit::Result<petit::Image>::failure("eof");
        }
        petit::Image img(1280, 720, 3);
        // 把帧序号编码到首像素，方便 MockOcr 区分每次截屏。
        img.data()[0] = static_cast<std::uint8_t>(captures & 0xFF);
        return petit::Result<petit::Image>::success(std::move(img));
    }

private:
    int max_frames_;
};

class ScriptOcr final : public petit::IOcrProvider {
public:
    using Fn = std::function<std::vector<petit::OcrHit>(int frame_idx, const petit::Rect& roi)>;
    explicit ScriptOcr(Fn fn) : fn_(std::move(fn)) {}

    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        const int idx = frame.empty() ? 0 : static_cast<int>(frame.data()[0]);
        return fn_(idx, roi);
    }

private:
    Fn fn_;
};

bool intersects(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}

PETIT_TEST(RewardBlankAnchorAndOwnedRoi) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Point blank = petit::reward_blank_point(mapper);
    EXPECT_EQ(blank.x, 160);
    EXPECT_EQ(blank.y, 540);
    const petit::Rect owned = petit::reward_item_owned_roi(mapper);
    EXPECT_EQ(owned.x, 740);
    EXPECT_EQ(owned.y, 210);
    EXPECT_EQ(owned.w, 220);
    EXPECT_EQ(owned.h, 150);

    // 校验「持有」文本与 ROI/置信度过滤规则。
    EXPECT_TRUE(petit::is_item_owned_detail_hit({"持有 7", {845, 275, 58, 24}, 0.92}, owned));
    EXPECT_TRUE(petit::is_item_owned_detail_hit({"持有：1,234", {820, 260, 80, 24}, 0.85}, owned));
    EXPECT_FALSE(petit::is_item_owned_detail_hit({"持有物品", {845, 275, 68, 24}, 0.95}, owned));
    EXPECT_FALSE(petit::is_item_owned_detail_hit({"持有 7", {350, 275, 58, 24}, 0.95}, owned));
    EXPECT_FALSE(petit::is_item_owned_detail_hit({"持有 7", {845, 275, 58, 24}, 0.40}, owned));
}

PETIT_TEST(NormalCloseClicksLeftBlankAndVerifiesDisappeared) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx == 1 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"获得物品", {560, 140, 160, 30}, 0.96}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_TRUE(res.cleared);
    EXPECT_TRUE(res.had_popup);
    EXPECT_FALSE(res.limit_exceeded);
    EXPECT_EQ(res.dismissed_clicks, 1);
    EXPECT_EQ(res.detail_recoveries, 0);
    EXPECT_EQ(res.back_fallbacks, 0);
    EXPECT_EQ(backend.clicks.size(), 1u);
    EXPECT_EQ(backend.clicks[0].x, 160);
    EXPECT_EQ(backend.clicks[0].y, 540);
    EXPECT_EQ(frames.captures, 2);
}

PETIT_TEST(ItemDetailOwnedRecoveredOnceThenClosesReward) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    std::vector<std::string> logs;
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx == 1 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"季卡每日赠礼", {500, 140, 200, 30}, 0.95}};
        }
        if (idx == 2 && intersects(roi, mapper.roi("reward_item_owned"))) {
            return {{"持有 7", {845, 275, 58, 24}, 0.93}};
        }
        if (idx == 3 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"获得物品", {560, 140, 160, 30}, 0.95}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto res = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_TRUE(res.cleared);
    EXPECT_FALSE(res.limit_exceeded);
    EXPECT_EQ(res.dismissed_clicks, 2);
    EXPECT_EQ(res.detail_recoveries, 1);
    EXPECT_EQ(backend.clicks.size(), 3u);
    for (const auto& pt : backend.clicks) {
        EXPECT_EQ(pt.x, 160);
        EXPECT_EQ(pt.y, 540);
    }
    bool logged_detail = false;
    for (const auto& l : logs) {
        if (l.find("持有") != std::string::npos && l.find("1/2") != std::string::npos) {
            logged_detail = true;
        }
    }
    EXPECT_TRUE(logged_detail);
}

PETIT_TEST(ItemDetailConsecutiveHitsExceedLimitStopsSafely) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx == 1 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"获得物品", {560, 140, 160, 30}, 0.95}};
        }
        if (idx >= 2 && intersects(roi, mapper.roi("reward_item_owned"))) {
            return {{"持有 12", {845, 275, 64, 24}, 0.94}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_FALSE(res.cleared);
    EXPECT_TRUE(res.limit_exceeded);
    EXPECT_EQ(res.dismissed_clicks, 1);
    EXPECT_EQ(res.detail_recoveries, 2);
    EXPECT_EQ(backend.clicks.size(), 3u);
    EXPECT_FALSE(res.stop_reason.empty());
}

PETIT_TEST(PersistentPopupTriggersBackKeyFallbackAfterLeftBlank) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        // 第 1、2 帧仍停留在领奖弹窗，第 2 帧触发返回键兜底后第 3 帧消失。
        if ((idx == 1 || idx == 2) && intersects(roi, mapper.roi("reward_title"))) {
            return {{"获得物品", {560, 140, 160, 30}, 0.95}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_TRUE(res.cleared);
    EXPECT_EQ(res.dismissed_clicks, 1);
    EXPECT_EQ(res.back_fallbacks, 1);
    EXPECT_EQ(backend.clicks.size(), 1u);
    EXPECT_EQ(backend.clicks[0].x, 160);
    EXPECT_EQ(backend.clicks[0].y, 540);
    EXPECT_EQ(backend.keys.size(), 1u);
    EXPECT_EQ(backend.keys[0], petit::kAndroidKeycodeBack);
}

PETIT_TEST(OwnedAloneAndUnsafePayScreenNeverClick) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    // 场景 A：背包页只出现「持有 7」而非领奖弹窗 -> 零点击。
    ScriptOcr ocr_owned([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (intersects(roi, mapper.roi("reward_item_owned"))) {
            return {{"持有 7", {845, 275, 58, 24}, 0.96}};
        }
        return {};
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr_owned;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res_a = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_TRUE(res_a.cleared);
    EXPECT_FALSE(res_a.had_popup);
    EXPECT_EQ(backend.clicks.size(), 0u);

    // 场景 B：含「立即购买」付费风险词 -> 零点击并标记 blocked_unsafe。
    ScriptOcr ocr_pay([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (intersects(roi, mapper.roi("reward_title"))) {
            return {{"种星月卡每日福利", {500, 140, 220, 30}, 0.96}};
        }
        if (intersects(roi, mapper.roi("reward_prompt"))) {
            return {{"立即购买", {560, 620, 140, 30}, 0.95}};
        }
        return {};
    });
    ctx.ocr = &ocr_pay;
    const auto res_b = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_FALSE(res_b.cleared);
    EXPECT_TRUE(res_b.blocked_unsafe);
    EXPECT_EQ(backend.clicks.size(), 0u);
}

PETIT_TEST(CloseSubappClearsResidualRewardPopupBeforeClosingMail) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames;
    // 帧 1-2：领奖弹窗遮挡飞件箱页头 -> guard 帧 2 识别弹窗并点左侧空白 (160,540)，帧 3 确认已消；
    // 帧 4：after_guard 重新抓帧看到飞件箱页头 -> 点击关闭 X；
    // 帧 5+：回到主世界 HUD（右上角「星海唤舟」）。
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx <= 2 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"获得物品", {560, 140, 160, 30}, 0.96}};
        }
        if (idx >= 5 && intersects(roi, mapper.roi("top_right_hud"))) {
            return {{"星海唤舟", {920, 40, 100, 30}, 0.95}};
        }
        return {};
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto still_in_mail = [](const petit::ImageView& fv) {
        const int idx = fv.empty() ? 0 : static_cast<int>(fv.data()[0]);
        return idx == 4;
    };
    const bool closed = petit::detail::close_subapp_and_phone_to_world(ctx, still_in_mail);
    EXPECT_TRUE(closed);
    // 至少包含一次左侧空白清弹窗 (160, 540) 与一次关闭飞件箱 X。
    EXPECT_TRUE(backend.clicks.size() >= 2u);
    EXPECT_EQ(backend.clicks[0].x, 160);
    EXPECT_EQ(backend.clicks[0].y, 540);
}

PETIT_TEST(RoutinePostClaimOwnedOnlyDetailRecoveredOnFirstRound) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames(40);

    bool claimed_clicked = false;
    bool owned_detail_open = false;
    bool mail_closed = false;
    const petit::Rect header_roi = petit::detail::map_720(mapper, 30, 15, 360, 75);
    const petit::Rect claim_roi = petit::detail::map_720(mapper, 240, 615, 260, 80);

    class HookMailTouch final : public petit::ITouchBackend {
    public:
        std::vector<petit::Point> clicks;
        bool& claimed_clicked;
        bool& owned_detail_open;
        bool& mail_closed;
        HookMailTouch(bool& c, bool& o, bool& m)
            : claimed_clicked(c), owned_detail_open(o), mail_closed(m) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click_key(int) override { return true; }
        bool click(int x, int y, int, int) override {
            clicks.push_back({x, y});
            if (!claimed_clicked && x >= 240 && x <= 500 && y >= 615) {
                claimed_clicked = true;
                owned_detail_open = true; // 点击领取后首帧直接弹出「持有 7」（无「获得物品」标题）
            } else if (owned_detail_open && x == 160 && y == 540) {
                owned_detail_open = false;
            } else if (claimed_clicked && !owned_detail_open && x >= 1150 && y <= 100) {
                mail_closed = true;
            }
            return true;
        }
    } mail_backend(claimed_clicked, owned_detail_open, mail_closed);
    petit::TouchGuard mail_touch(mail_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (mail_closed) {
            if (intersects(roi, mapper.roi("top_right_hud"))) {
                return {{"星海唤舟", {920, 40, 100, 30}, 0.95}};
            }
            return {};
        }
        if (owned_detail_open) {
            if (intersects(roi, mapper.roi("reward_item_owned"))) {
                return {{"持有 7", {845, 275, 58, 24}, 0.95}};
            }
            return {};
        }
        if (intersects(roi, header_roi)) {
            return {{"飞件箱", {120, 40, 90, 30}, 0.98}};
        }
        if (!claimed_clicked && intersects(roi, claim_roi)) {
            return {{"领取全部", {326, 650, 100, 32}, 0.98}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &mail_touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::ClaimMailConfig cfg{};
    cfg.delete_read_mail = false;
    const auto res = petit::run_claim_mail(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(owned_detail_open);
    EXPECT_EQ(res.claimed_count, 1);
}

PETIT_TEST(RoutinePostClaimUnsafePopupAbortsWithoutFalseClaimCount) {
    MockClock clock;
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames(30);

    bool claimed_clicked = false;
    const petit::Rect header_roi = petit::detail::map_720(mapper, 30, 15, 360, 75);
    const petit::Rect claim_roi = petit::detail::map_720(mapper, 240, 615, 260, 80);

    class UnsafeMailTouch final : public petit::ITouchBackend {
    public:
        bool& claimed_clicked;
        int blank_clicks = 0;
        explicit UnsafeMailTouch(bool& c) : claimed_clicked(c) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click_key(int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (!claimed_clicked && x >= 240 && x <= 500 && y >= 615) {
                claimed_clicked = true;
            } else if (x == 160 && y == 540) {
                ++blank_clicks;
            }
            return true;
        }
    } unsafe_backend(claimed_clicked);
    petit::TouchGuard unsafe_touch(unsafe_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (claimed_clicked) {
            if (intersects(roi, mapper.roi("reward_title"))) {
                return {{"种星月卡每日福利", {500, 140, 220, 30}, 0.96}};
            }
            if (intersects(roi, mapper.roi("reward_prompt"))) {
                return {{"立即购买", {560, 620, 140, 30}, 0.96}};
            }
            return {};
        }
        if (intersects(roi, header_roi)) {
            return {{"飞件箱", {120, 40, 90, 30}, 0.98}};
        }
        if (intersects(roi, claim_roi)) {
            return {{"领取全部", {326, 650, 100, 32}, 0.98}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &unsafe_touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::ClaimMailConfig cfg{};
    cfg.delete_read_mail = false;
    const auto res = petit::run_claim_mail(ctx, cfg);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.claimed_count, 0);
    EXPECT_EQ(unsafe_backend.blank_clicks, 0);
    EXPECT_TRUE(res.message.find("清弹窗异常") != std::string::npos);
}

PETIT_TEST(DismissBlockingOverlayPropagatesPostClickGuardFailure) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames(20);

    // 首帧传入「点击任意处领取」触发点击左侧空白，随后复核帧命中付费词「立即购买」-> 必须返回 false。
    auto init_cap = frames.capture();
    EXPECT_TRUE(init_cap.ok());
    ScriptOcr ocr([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx == 1 && intersects(roi, mapper.roi("blocking_prompt"))) {
            return {{"点击任意处领取", {560, 620, 180, 30}, 0.96}};
        }
        if (idx >= 2 && intersects(roi, mapper.roi("reward_title"))) {
            return {{"种星月卡每日福利", {500, 140, 220, 30}, 0.97}};
        }
        if (idx >= 2 && intersects(roi, mapper.roi("reward_prompt"))) {
            return {{"立即购买", {560, 620, 140, 30}, 0.97}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const bool ok = petit::detail::dismiss_blocking_overlay_if_safe(ctx, init_cap.value.view());
    EXPECT_FALSE(ok);
    EXPECT_EQ(backend.clicks.size(), 1u);
}

PETIT_TEST(StartGameMonthlyCardPostClickLimitOrUnsafeLatchesStop) {
    class NonBlankFrames final : public petit::IFrameSource {
    public:
        int captures = 0;
        petit::Result<petit::Image> capture() override {
            ++captures;
            petit::Image img(1280, 720, 3, 120); // 中灰帧，避免被误判为纯黑/纯白开屏
            img.data()[0] = static_cast<std::uint8_t>(captures & 0xFF);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };

    petit::CoordMapper mapper(1280, 720);

    // 场景 A：点击「进入游戏」后出现月卡弹窗，首击后持续卡在「持有 9」超限 -> 锁存止损，仅允许 1+2=3 次空白点击。
    {
        MockClock clock;
        NonBlankFrames frames;
        bool enter_clicked = false;
        bool monthly_clicked_once = false;
        class HookStartTouch final : public petit::ITouchBackend {
        public:
            int blank_clicks = 0;
            bool& enter_clicked;
            bool& monthly_clicked_once;
            HookStartTouch(bool& e, bool& m) : enter_clicked(e), monthly_clicked_once(m) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click_key(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (!enter_clicked && x >= 560 && x <= 720) {
                    enter_clicked = true;
                } else if (x == 160 && y == 540) {
                    ++blank_clicks;
                    monthly_clicked_once = true;
                }
                return true;
            }
        } start_backend(enter_clicked, monthly_clicked_once);
        petit::TouchGuard start_touch(start_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!enter_clicked) {
                if (intersects(roi, mapper.roi("center_dialog"))) {
                    return {{"进入游戏", {580, 520, 120, 36}, 0.98}};
                }
                return {};
            }
            if (monthly_clicked_once && intersects(roi, mapper.roi("reward_item_owned"))) {
                return {{"持有 9", {845, 275, 58, 24}, 0.96}};
            }
            if (intersects(roi, mapper.roi("reward_title"))) {
                return {{"种星月卡每日福利", {500, 180, 220, 30}, 0.97}};
            }
            if (intersects(roi, mapper.roi("reward_prompt"))) {
                return {{"点击任意处领取", {560, 640, 180, 30}, 0.97}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &start_touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 10.0;
        cfg.poll_interval_s = 0.5;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(start_backend.blank_clicks, 3);
    }

    // 场景 B：点击「进入游戏」后月卡首击揭出含「微信支付」的下层弹窗 -> blocked_unsafe 锁存，后续零重击（总共仅首击 1 次）。
    {
        MockClock clock;
        NonBlankFrames frames;
        bool enter_clicked = false;
        bool monthly_clicked_once = false;
        class UnsafeStartTouch final : public petit::ITouchBackend {
        public:
            int blank_clicks = 0;
            bool& enter_clicked;
            bool& monthly_clicked_once;
            UnsafeStartTouch(bool& e, bool& m) : enter_clicked(e), monthly_clicked_once(m) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click_key(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (!enter_clicked && x >= 560 && x <= 720) {
                    enter_clicked = true;
                } else if (x == 160 && y == 540) {
                    ++blank_clicks;
                    monthly_clicked_once = true;
                }
                return true;
            }
        } unsafe_backend(enter_clicked, monthly_clicked_once);
        petit::TouchGuard unsafe_touch(unsafe_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!enter_clicked) {
                if (intersects(roi, mapper.roi("center_dialog"))) {
                    return {{"进入游戏", {580, 520, 120, 36}, 0.98}};
                }
                return {};
            }
            if (intersects(roi, mapper.roi("reward_title"))) {
                return {{"种星月卡每日福利", {500, 180, 220, 30}, 0.97}};
            }
            if (intersects(roi, mapper.roi("reward_prompt"))) {
                if (monthly_clicked_once) {
                    return {{"微信支付", {560, 640, 140, 30}, 0.97}};
                }
                return {{"点击任意处领取", {560, 640, 180, 30}, 0.97}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &unsafe_touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 10.0;
        cfg.poll_interval_s = 0.5;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(unsafe_backend.blank_clicks, 1);
    }
}

PETIT_TEST(CloseSubappRejectsFailedGuardAndClearsPostRewardOwnedDetail) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    // 场景 A：close_phone_if_open=false（如从设置页启动）且残留弹窗命中付费风险词 -> 必须返回 false 且零点击。
    ScriptFrames frames_unsafe(10);
    ScriptOcr ocr_unsafe([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (intersects(roi, mapper.roi("reward_title"))) {
            return {{"种星月卡每日福利", {500, 140, 220, 30}, 0.96}};
        }
        if (intersects(roi, mapper.roi("reward_prompt"))) {
            return {{"立即购买", {560, 620, 140, 30}, 0.96}};
        }
        return {};
    });
    petit::TaskContext ctx{};
    ctx.frames = &frames_unsafe;
    ctx.touch = &touch;
    ctx.ocr = &ocr_unsafe;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const bool ok_unsafe = petit::detail::close_subapp_and_phone_to_world(
        ctx, [](const petit::ImageView&) { return false; }, /*close_phone_if_open=*/false);
    EXPECT_FALSE(ok_unsafe);
    EXPECT_EQ(backend.clicks.size(), 0u);

    // 场景 B：assume_post_reward=true 时首轮即可清掉遮挡子页页头的纯「持有 7」卡片，再点关闭 X 回到主世界。
    ScriptFrames frames_owned(15);
    ScriptOcr ocr_owned([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx <= 2 && intersects(roi, mapper.roi("reward_item_owned"))) {
            return {{"持有 7", {845, 275, 58, 24}, 0.96}};
        }
        if (idx >= 5 && intersects(roi, mapper.roi("top_right_hud"))) {
            return {{"星海唤舟", {920, 40, 100, 30}, 0.95}};
        }
        return {};
    });
    ctx.frames = &frames_owned;
    ctx.ocr = &ocr_owned;
    const bool ok_owned = petit::detail::close_subapp_and_phone_to_world(
        ctx,
        [](const petit::ImageView& fv) { return !fv.empty() && static_cast<int>(fv.data()[0]) == 4; },
        /*close_phone_if_open=*/true,
        0.78,
        2.0,
        /*assume_post_reward=*/true);
    EXPECT_TRUE(ok_owned);
    EXPECT_TRUE(backend.clicks.size() >= 2u);
    EXPECT_EQ(backend.clicks[0].x, 160);
    EXPECT_EQ(backend.clicks[0].y, 540);
}

class MidGrayFrames final : public petit::IFrameSource {
public:
    explicit MidGrayFrames(int count = 60) : max_frames_(count) {}
    int captures = 0;
    petit::Result<petit::Image> capture() override {
        ++captures;
        if (captures > max_frames_) {
            return petit::Result<petit::Image>::failure("eof");
        }
        petit::Image img(1280, 720, 3);
        std::fill(img.data(), img.data() + static_cast<std::size_t>(1280) * 720 * 3, static_cast<std::uint8_t>(128));
        img.data()[0] = static_cast<std::uint8_t>(captures & 0xFF);
        return petit::Result<petit::Image>::success(std::move(img));
    }

private:
    int max_frames_;
};

PETIT_TEST(start_game_escapes_stuck_footprints_subpage_to_world) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    MidGrayFrames frames(40);
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect top_left_header = mapper.map_roi({petit::Anchor::TopLeft, 20.0, 12.0, 520.0, 110.0});
    const petit::Point close_pt = mapper.point("close_button");

    ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (backend.clicks.empty()) {
            if (intersects(roi, top_left_header)) {
                return {{"络米足迹", {80, 30, 140, 32}, 0.96}};
            }
            return {};
        }
        if (intersects(roi, mapper.roi("top_right_hud"))) {
            return {{"星海唤舟", {920, 40, 100, 30}, 0.95}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 20.0;
    cfg.poll_interval_s = 1.0;
    cfg.hud_confirm_frames = 2;

    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_TRUE(res.success);
    EXPECT_TRUE(res.world_ready);
    EXPECT_TRUE(res.hud_confirmed);
    EXPECT_TRUE(res.popups_dismissed >= 1);
    EXPECT_EQ(backend.clicks.size(), 1u);
    EXPECT_EQ(backend.clicks[0].x, close_pt.x);
    EXPECT_EQ(backend.clicks[0].y, close_pt.y);
}

PETIT_TEST(start_game_global_escape_respects_payment_forbid_guardrail) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    MidGrayFrames frames(40);
    petit::CoordMapper mapper(1280, 720);

    ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (intersects(roi, mapper.roi("center_dialog"))) {
            return {{"确认支付 ¥30", {520, 340, 200, 36}, 0.97}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 12.0;
    cfg.poll_interval_s = 1.0;
    cfg.hud_confirm_frames = 2;

    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.error_code, std::string("WORLD_HUD_TIMEOUT"));
    EXPECT_EQ(backend.clicks.size(), 0u);
    EXPECT_EQ(backend.keys.size(), 0u);
}

PETIT_TEST(Pr1062CombinedDailyPassRoisAndSafetyGuards) {
    petit::CoordMapper mapper(1280, 720);
    auto box_inside = [](const petit::Rect& inner, const petit::Rect& outer) {
        return inner.x >= outer.x && inner.y >= outer.y &&
               inner.right() <= outer.right() && inner.bottom() <= outer.bottom();
    };
    const petit::Rect zh_prompt{567, 682, 146, 17};
    const petit::Rect vi_prompt{516, 696, 368, 23};
    const petit::Rect right_season{958, 238, 199, 22};
    const petit::Rect right_season_l2{1106, 258, 52, 23};

    EXPECT_TRUE(box_inside(zh_prompt, mapper.roi("reward_prompt")));
    EXPECT_TRUE(box_inside(vi_prompt, mapper.roi("reward_prompt")));
    EXPECT_TRUE(box_inside(zh_prompt, mapper.roi("blocking_prompt")));
    EXPECT_TRUE(box_inside(vi_prompt, mapper.roi("blocking_prompt")));
    EXPECT_TRUE(box_inside(right_season, mapper.roi("blocking_modal")));
    EXPECT_TRUE(box_inside(right_season_l2, mapper.roi("blocking_modal")));

    EXPECT_TRUE(petit::is_daily_card_overlay_texts({"种星月卡每日福利", "季卡每日赠礼"}));
    EXPECT_TRUE(petit::is_daily_card_overlay_texts({"季卡", "每日赠礼"}));
    EXPECT_TRUE(petit::is_daily_card_overlay_texts({"Season Pass Daily Gift", "Tap anywhere to collect"}));
    EXPECT_FALSE(petit::is_daily_card_overlay_texts({"点击任意处领取奖励"}));
    EXPECT_FALSE(petit::is_daily_card_overlay_texts({"种星月卡", "立享特权"}));
    EXPECT_FALSE(petit::is_daily_card_overlay_texts({"季卡", "立即开通"}));

    EXPECT_FALSE(petit::has_blocking_overlay_forbid_texts({"种星月卡每日福利", "剩余 3 天可前往续费"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"种星月卡每日福利", "立即续费", "点击任意处领取奖励"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"季卡每日赠礼", "前往续费"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"种星月卡每日福利", "立即购买"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"种星月卡每日福利", "微信支付"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"立即续费", "前往"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"Season Pass Daily Gift", "Buy", "Tap anywhere to collect"}));
    EXPECT_TRUE(petit::has_blocking_overlay_forbid_texts({"Season Pass Daily Gift", "Renew"}));

    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"请输入验证码"}));
    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"用户协议与隐私政策"}));
    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"发现新版本"}));
    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"Privacy Policy"}));
    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"进入游戏"}));
    EXPECT_TRUE(petit::has_startup_unsafe_overlay_texts({"Log in"}));
    EXPECT_FALSE(petit::has_startup_unsafe_overlay_texts({"种星月卡每日福利", "点击任意处领取奖励"}));
}

PETIT_TEST(DailyCardMixedWithBattlePassPayForbidIsHardBlocked) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames(20);

    // 场景 1：月卡标题混入战令/付费豪华礼包词，不得被低天数白名单绕过，必须零点击硬阻断。
    ScriptOcr ocr_mixed([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (intersects(roi, mapper.roi("reward_title")) || intersects(roi, mapper.roi("blocking_modal"))) {
            return {
                {"种星月卡每日福利", {500, 140, 220, 30}, 0.96},
                {"立即解锁豪华版礼包特惠", {480, 320, 280, 36}, 0.96},
            };
        }
        if (intersects(roi, mapper.roi("reward_prompt")) || intersects(roi, mapper.roi("blocking_prompt"))) {
            return {{"点击任意处领取奖励", {560, 682, 160, 22}, 0.95}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr_mixed;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res_guard = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_FALSE(res_guard.cleared);
    EXPECT_TRUE(res_guard.blocked_unsafe);
    EXPECT_EQ(backend.clicks.size(), 0u);

    // OverlayGuard::evaluate_overlay 同样必须返回 PaymentRiskBlocked。
    petit::services::OverlayGuard ovl_guard;
    petit::services::ServiceContext sctx = petit::detail::make_service_context(ctx);
    petit::Image img(1280, 720, 3, 40);
    petit::perception::FramePerception fp;
    fp.reset_for_frame(img.view(), 1);
    const auto verdict = ovl_guard.evaluate_overlay(
        fp, sctx, petit::services::GuardPolicy::standard(), clock.now_s());
    EXPECT_EQ(verdict.kind, petit::services::OverlayKind::PaymentRiskBlocked);
    EXPECT_FALSE(verdict.safe_to_act);

    // run_start_game 启动期同样零点击、零按键阻断。
    petit::StartGameConfig scfg{};
    scfg.timeout_s = 6.0;
    scfg.poll_interval_s = 1.0;
    scfg.hud_confirm_frames = 2;
    const auto res_start = petit::run_start_game(ctx, scfg);
    EXPECT_FALSE(res_start.success);
    EXPECT_EQ(backend.clicks.size(), 0u);
    EXPECT_EQ(backend.keys.size(), 0u);

    // 场景 2：纯正每日福利卡 + 严格低天数续期提醒行，仍可安全领取（第 1 帧点空白，第 2 帧消失）。
    ScriptFrames frames_safe(10);
    ScriptOcr ocr_safe([&](int idx, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (idx > 1) return {};
        if (intersects(roi, mapper.roi("reward_title")) || intersects(roi, mapper.roi("blocking_modal"))) {
            return {
                {"种星月卡每日福利", {500, 140, 220, 30}, 0.96},
                {"剩余 3 天可前往续费", {500, 200, 220, 26}, 0.95},
            };
        }
        if (intersects(roi, mapper.roi("reward_prompt"))) {
            return {{"点击任意处领取奖励", {560, 682, 160, 22}, 0.95}};
        }
        return {};
    });
    ctx.frames = &frames_safe;
    ctx.ocr = &ocr_safe;
    const auto res_safe = petit::guard_dismiss_reward_popup(ctx, 4, true);
    EXPECT_TRUE(res_safe.cleared);
    EXPECT_FALSE(res_safe.blocked_unsafe);
    EXPECT_EQ(backend.clicks.size(), 1u);
}

// 包 6 P1-24 回归：
// 1) 付费/退出禁词弹窗即使右上角存在可匹配关闭 X，绝不可绕过安全护栏点击关闭 X；
// 2) 右上角 HUD 透出但中央仍覆盖不安全弹窗时，unsafe_blocked 必须阻断 hud_streak 累加；
// 3) 不可清除的纯视觉奶油气泡触发对话恢复必须受跨轮总上限熔断，绝不无限重击。
PETIT_TEST(StartGameForbidPopupBlocksCloseXAndUnsafeBlockerPreventsHudStreak) {
    petit::CoordMapper mapper(1280, 720);

    // 构造一个 24x24 清晰可匹配的关闭 X 模板并印在 close_x ROI 内 (1210, 36)。
    petit::Image x_tpl(24, 24, 3);
    x_tpl.fill_bgr(35, 35, 40);
    for (int i = 4; i < 20; ++i) {
        x_tpl.set_bgr(i, i, 245, 245, 245);
        x_tpl.set_bgr(i, 23 - i, 245, 245, 245);
        if (i + 1 < 20) {
            x_tpl.set_bgr(i + 1, i, 245, 245, 245);
            x_tpl.set_bgr(i + 1, 23 - i, 245, 245, 245);
        }
    }
    petit::VisionBundle vision{};
    vision.claim.set_close_x(x_tpl);

    auto make_frame_with_close_x = [&]() {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(85, 95, 110);
        for (int y = 0; y < x_tpl.height(); ++y) {
            for (int x = 0; x < x_tpl.width(); ++x) {
                const std::uint8_t* p = x_tpl.ptr(x, y);
                img.set_bgr(1200 + x, 36 + y, p[0], p[1], p[2]);
            }
        }
        return img;
    };
    const petit::Image close_x_frame = make_frame_with_close_x();
    EXPECT_TRUE(vision.claim.find_close_x(close_x_frame.view(), mapper, 0.80).has_value());

    // 场景 1：点击进入游戏后弹出「确认退出登录 / 立即充值」弹窗且右上角有真实关闭 X -> 除首帧「进入游戏」外零点击关闭 X。
    {
        MockClock clock;
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        bool entered = false;

        struct EnterThenForbidFrames final : public petit::IFrameSource {
            const petit::Image& img;
            explicit EnterThenForbidFrames(const petit::Image& f) : img(f) {}
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::success(img.clone());
            }
        } frames(close_x_frame);

        struct EnterOcr final : public petit::IOcrProvider {
            const petit::CoordMapper& m;
            const MockTouch& tb;
            bool& entered;
            EnterOcr(const petit::CoordMapper& mapper_, const MockTouch& touch_be, bool& ent)
                : m(mapper_), tb(touch_be), entered(ent) {}
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (!entered && !tb.clicks.empty()) {
                    entered = true;
                }
                if (!entered && intersects(roi, m.roi("title_btn"))) {
                    return {{"进入游戏", {580, 560, 120, 36}, 0.99}};
                }
                if (entered && (intersects(roi, m.roi("blocking_modal")) || intersects(roi, m.roi("center_dialog")))) {
                    return {{"确认退出登录", {520, 320, 200, 34}, 0.99}};
                }
                return {};
            }
        } ocr(mapper, backend, entered);

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 12.0;
        cfg.poll_interval_s = 1.0;
        cfg.hud_confirm_frames = 2;

        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.enter_clicks, 1);
        // 仅允许点击 1 次「进入游戏」，绝不允许点击右上角关闭 X 或任何其他点。
        EXPECT_EQ(backend.clicks.size(), 1u);
    }

    // 场景 2：右上角主世界 HUD 透出但中央覆盖「确认退出登录」弹窗 -> unsafe_blocked 阻断 hud_streak，绝不误判进服成功。
    {
        MockClock clock;
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrames frames(30);
        ScriptOcr ocr([&](int, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (intersects(roi, mapper.roi("top_right_hud"))) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            }
            if (intersects(roi, mapper.roi("center_dialog")) || intersects(roi, mapper.roi("blocking_modal"))) {
                return {{"确认退出登录", {520, 320, 200, 34}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 10.0;
        cfg.poll_interval_s = 1.0;
        cfg.hud_confirm_frames = 2;

        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_FALSE(res.hud_confirmed);
        EXPECT_EQ(backend.clicks.size(), 0u);
    }

    // 场景 3：不可清除的纯视觉奶油气泡（无主世界 HUD，走 Step 7）-> 对话恢复跨轮总上限熔断（最多 4 轮 × 3 次 = 12 次），绝不无限重击。
    {
        MockClock clock;
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::Image cream_frame(1280, 720, 3);
        cream_frame.fill_bgr(75, 115, 80);
        const petit::Rect bi = mapper.bottom_anchored_roi("bubble_interior");
        cream_frame.fill_rect_bgr(bi, 212, 234, 236);
        cream_frame.fill_rect_bgr({bi.x + 20, bi.y + 20, 180, 14}, 52, 52, 52);

        struct StaticCreamFrames final : public petit::IFrameSource {
            const petit::Image& img;
            explicit StaticCreamFrames(const petit::Image& f) : img(f) {}
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::success(img.clone());
            }
        } frames(cream_frame);

        ScriptOcr ocr([](int, const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 60.0;
        cfg.poll_interval_s = 0.5;
        cfg.hud_confirm_frames = 2;

        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        const petit::Point adv_pt = mapper.point("dialogue_continue");
        int dialogue_clicks = 0;
        for (const auto& pt : backend.clicks) {
            if (std::abs(pt.x - adv_pt.x) <= 20 && std::abs(pt.y - adv_pt.y) <= 20) {
                ++dialogue_clicks;
            }
        }
        // 单轮纯视觉奶油气泡最多点击 3 次 × 跨轮上限 4 轮 = 严格等于 12 次，后续不再重复触发。
        EXPECT_EQ(dialogue_clicks, 12);
    }
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
