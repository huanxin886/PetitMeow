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
