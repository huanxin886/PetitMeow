#include "test_framework.hpp"

#include "petit/task_routine_ext.hpp"

using namespace petit;

PETIT_TEST(ExtendedDailyDefaultsAllOff) {
    const auto cfg = ExtendedDailyConfig::from_json("{}");
    EXPECT_FALSE(cfg.any_enabled());
    EXPECT_TRUE(resolve_enabled_subtasks(cfg).empty());
    EXPECT_EQ(cfg.star_anchor_limit, 0);
    EXPECT_EQ(cfg.crop_market_min_ratio, 150);
    EXPECT_TRUE(cfg.skip_completed_today);
}

PETIT_TEST(ExtendedDailyConfigClampsBounds) {
    const auto cfg = ExtendedDailyConfig::from_json(R"({
        "star_anchor_enabled": true,
        "star_anchor_limit": 99,
        "yunguo_commission_enabled": true,
        "yunguo_max_orders": 50,
        "crop_market_enabled": true,
        "crop_market_min_ratio": 900,
        "photo_78_enabled": true,
        "photo_78_browse_count": 0,
        "rebel_stone_enabled": true,
        "npc_gift_enabled": true,
        "luca_tree_enabled": true
    })");
    EXPECT_TRUE(cfg.any_enabled());
    EXPECT_EQ(cfg.star_anchor_limit, 10);
    EXPECT_EQ(cfg.yunguo_max_orders, 5);
    EXPECT_EQ(cfg.crop_market_min_ratio, 500);
    EXPECT_EQ(cfg.photo_78_browse_count, 1);

    const auto ids = resolve_enabled_subtasks(cfg);
    EXPECT_EQ(ids.size(), 7u);
    EXPECT_EQ(ids[0], std::string("star_anchor_limit"));
    EXPECT_EQ(ids[6], std::string("luca_tree"));
}

PETIT_TEST(CropMarketPriceRatioAndSellDecision) {
    EXPECT_EQ(compute_crop_price_ratio_pct(0, 200), 0);
    EXPECT_EQ(compute_crop_price_ratio_pct(100, 150), 150);
    EXPECT_EQ(compute_crop_price_ratio_pct(80, 199), 248);

    const CropMarketQuote high{"小麦", 100, 180};
    const CropMarketQuote low{"小麦", 100, 120};
    EXPECT_TRUE(should_sell_crop(high, 150));
    EXPECT_FALSE(should_sell_crop(low, 150));
}

PETIT_TEST(StarAnchorDailyLimitClamping) {
    EXPECT_EQ(clamp_star_anchor_buy_count(0, 0, 3), 0);
    EXPECT_EQ(clamp_star_anchor_buy_count(3, 1, 3), 2);
    EXPECT_EQ(clamp_star_anchor_buy_count(5, 2, 3), 1);
    EXPECT_EQ(clamp_star_anchor_buy_count(3, 5, 3), 0);
}

PETIT_TEST(ExtendedDailyRunSkipsSafelyWhenDisabled) {
    TaskContext ctx;
    const auto cfg = ExtendedDailyConfig::from_json("{}");
    const auto res = run_extended_daily(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.subtasks_planned, 0);
    EXPECT_EQ(res.subtasks_executed, 0);
}

namespace {

class StubFrameSource final : public IFrameSource {
public:
    Result<Image> capture() override {
        Image img(1280, 720, 3, 0);
        return Result<Image>::success(std::move(img));
    }
};

class StubOcr final : public IOcrProvider {
public:
    std::vector<OcrHit> hits;
    std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
        return hits;
    }
};

class StubTouch final : public ITouchBackend {
public:
    int click_count = 0;
    Point last_click{};
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        ++click_count;
        last_click = Point{x, y};
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class StubClock final : public IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double seconds) override { t += seconds; }
};

} // namespace

PETIT_TEST(ExtendedDailyExecutesMatchedSubtaskAndSkipsCompleted) {
    StubFrameSource frames;
    StubOcr ocr;
    StubTouch touch_backend;
    TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
    StubClock clock;
    CoordMapper mapper(1280, 720);

    TaskContext ctx;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    ocr.hits = {
        OcrHit{"露卡树", Rect{600, 300, 120, 40}, 0.96},
    };
    const auto cfg = ExtendedDailyConfig::from_json(R"({
        "luca_tree_enabled": true,
        "rebel_stone_enabled": true
    })");
    const auto res = run_extended_daily(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.subtasks_planned, 2);
    EXPECT_EQ(res.subtasks_executed, 1);
    EXPECT_EQ(res.subtasks_skipped, 1);
    EXPECT_EQ(touch_backend.click_count, 1);
    EXPECT_EQ(res.executed_ids.size(), 1u);
    EXPECT_EQ(res.executed_ids[0], std::string("luca_tree"));

    // 当画面出现"今日已完成"且 skip_completed_today=true 时应跳过不点击
    touch_backend.click_count = 0;
    ocr.hits = {
        OcrHit{"今日已完成", Rect{500, 200, 160, 40}, 0.98},
        OcrHit{"露卡树", Rect{600, 300, 120, 40}, 0.96},
    };
    const auto res_done = run_extended_daily(ctx, cfg);
    EXPECT_TRUE(res_done.ok);
    EXPECT_EQ(res_done.subtasks_executed, 0);
    EXPECT_EQ(touch_backend.click_count, 0);
}

PETIT_TEST(ExtendedDailyBlocksPaymentAndBattlePassOverlays) {
    StubFrameSource frames;
    StubOcr ocr;
    StubTouch touch_backend;
    TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku));
    StubClock clock;
    CoordMapper mapper(1280, 720);

    TaskContext ctx;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 场景 1：仅出现裸「购买」「Buy」时，星锚限购不得全屏误点。
    const auto star_cfg = ExtendedDailyConfig::from_json(R"({
        "star_anchor_enabled": true,
        "star_anchor_limit": 3
    })");
    ocr.hits = {
        OcrHit{"购买", Rect{580, 520, 120, 44}, 0.98},
        OcrHit{"Buy", Rect{740, 520, 100, 44}, 0.98},
    };
    const auto r1 = run_extended_daily(ctx, star_cfg);
    EXPECT_TRUE(r1.ok);
    EXPECT_EQ(r1.subtasks_executed, 0);
    EXPECT_EQ(touch_backend.click_count, 0);

    // 场景 2：出现「星锚」但同屏命中付费弹窗词（立即购买/¥68），必须零点击硬阻断。
    ocr.hits = {
        OcrHit{"星锚", Rect{520, 260, 100, 36}, 0.96},
        OcrHit{"立即购买 ¥68", Rect{560, 520, 180, 44}, 0.97},
    };
    const auto r2 = run_extended_daily(ctx, star_cfg);
    EXPECT_TRUE(r2.ok);
    EXPECT_EQ(r2.subtasks_executed, 0);
    EXPECT_EQ(touch_backend.click_count, 0);

    // 场景 3：战令/通行证豪华版付费弹窗遮挡露卡树，必须零点击硬阻断。
    const auto luca_cfg = ExtendedDailyConfig::from_json(R"({
        "luca_tree_enabled": true
    })");
    ocr.hits = {
        OcrHit{"露卡树", Rect{600, 300, 120, 40}, 0.96},
        OcrHit{"星光通行证", Rect{480, 160, 220, 36}, 0.97},
        OcrHit{"立即解锁豪华版礼包", Rect{520, 520, 240, 40}, 0.97},
    };
    const auto r3 = run_extended_daily(ctx, luca_cfg);
    EXPECT_TRUE(r3.ok);
    EXPECT_EQ(r3.subtasks_executed, 0);
    EXPECT_EQ(touch_backend.click_count, 0);

    // 场景 4：农作物市场子项遇到支付弹窗，同样零点击硬阻断。
    const auto crop_cfg = ExtendedDailyConfig::from_json(R"({
        "crop_market_enabled": true
    })");
    ocr.hits = {
        OcrHit{"高价收购", Rect{580, 340, 140, 40}, 0.96},
        OcrHit{"确认支付 ¥30", Rect{520, 500, 180, 40}, 0.97},
    };
    const auto r4 = run_extended_daily(ctx, crop_cfg);
    EXPECT_TRUE(r4.ok);
    EXPECT_EQ(r4.subtasks_executed, 0);
    EXPECT_EQ(touch_backend.click_count, 0);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "test_daily_ext: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
