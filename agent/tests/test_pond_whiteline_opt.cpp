#include "test_framework.hpp"

#include "../src/pond_cast_audit.hpp"
#include "../src/pond_patrol_guard.hpp"

#include <iostream>
#include <string>

using namespace petit;

PETIT_TEST(PondFailSkipZone_AddContainsTtlAndGoldIsolation) {
    PondFailSkipZone zone;
    zone.add(Point{500, 320}, /*is_gold=*/false, /*now_s=*/10.0, /*scale=*/1.0, /*ttl_s=*/12.0);

    EXPECT_TRUE(zone.contains(Point{520, 340}, false, 15.0, 1.0));
    EXPECT_NEAR(zone.remaining_s(Point{520, 340}, false, 15.0, 1.0), 7.0, 1e-6);

    // 金边鱼影不受普通鱼失败跳过区屏蔽。
    EXPECT_FALSE(zone.contains(Point{520, 340}, true, 15.0, 1.0));

    // 超出 75px 半径不命中。
    EXPECT_FALSE(zone.contains(Point{600, 320}, false, 15.0, 1.0));

    // 1080p (scale=1.5) 半径按比例放大至 112.5px。
    EXPECT_TRUE(zone.contains(Point{600, 320}, false, 15.0, 1.5));

    // TTL 到期后自动失效。
    EXPECT_FALSE(zone.contains(Point{500, 320}, false, 22.0, 1.0));
    zone.prune(22.0);
    EXPECT_EQ(zone.size(), 0u);
}

PETIT_TEST(PondFailSkipZone_OverlapRefreshesAndEvictsOldest) {
    PondFailSkipZone zone;
    zone.add(Point{300, 300}, false, 1.0, 1.0, 10.0);
    zone.add(Point{310, 305}, false, 5.0, 1.0, 10.0);
    EXPECT_EQ(zone.size(), 1u);
    EXPECT_NEAR(zone.remaining_s(Point{310, 305}, false, 6.0, 1.0), 9.0, 1e-6);

    // 填满上限并验证最旧条目被淘汰。
    for (int i = 1; i <= static_cast<int>(kPondFailSkipMaxEntries); ++i) {
        zone.add(Point{100 + i * 200, 400}, false, 10.0 + static_cast<double>(i), 1.0, 30.0);
    }
    EXPECT_EQ(zone.size(), kPondFailSkipMaxEntries);
    EXPECT_FALSE(zone.contains(Point{310, 305}, false, 20.0, 1.0));
}

PETIT_TEST(PondSkipAuditTracker_DedupsSameFishAndEmitsOnReasonChange) {
    PondSkipAuditTracker audit;

    const auto first = audit.observe(PondSkipAuditReason::GateTooFar, Point{800, 320}, false, 10.0, 1.0, "dx=560");
    EXPECT_TRUE(first.has_value());
    EXPECT_TRUE(first->find("reason=too_far") != std::string::npos);

    // 同一条鱼漂移 40px（<=110px）且原因不变，3s 内去重。
    const auto dup = audit.observe(PondSkipAuditReason::GateTooFar, Point{840, 320}, false, 11.5, 1.0, "dx=560");
    EXPECT_FALSE(dup.has_value());

    // 原因变化立即补记。
    const auto changed = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, false, 12.0, 1.0);
    EXPECT_TRUE(changed.has_value());
    EXPECT_TRUE(changed->find("reason=confirm_failed") != std::string::npos);

    // 相同坐标但金边标记不同，按独立鱼影记录。
    const auto gold = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, true, 12.1, 1.0);
    EXPECT_TRUE(gold.has_value());
    EXPECT_TRUE(gold->find("gold=1") != std::string::npos);

    // 超过 3s 后重新出现再次记录。
    const auto expired = audit.observe(PondSkipAuditReason::ConfirmFailed, Point{840, 320}, false, 15.5, 1.0);
    EXPECT_TRUE(expired.has_value());

    EXPECT_EQ(audit.counts().gate_too_far, 2);
    EXPECT_EQ(audit.counts().confirm_failed, 3);
    EXPECT_EQ(audit.counts().total(), 5);
    const std::string summary = audit.format_summary_cn();
    EXPECT_TRUE(summary.find("总跳过 5 次") != std::string::npos);
}

PETIT_TEST(PondSkipAuditTracker_RateLimitsAndFlushesSuppressedCount) {
    PondSkipAuditTracker audit;
    int emitted = 0;
    for (int i = 0; i < 25; ++i) {
        const auto line = audit.observe(
            PondSkipAuditReason::FilterSkipZone, Point{50 + i * 200, 300}, false, 100.0 + i * 0.1, 1.0);
        if (line.has_value()) {
            ++emitted;
        }
    }
    EXPECT_EQ(emitted, static_cast<int>(kPondAuditMaxLogsPerWindow));
    EXPECT_EQ(audit.suppressed_count(), 5);

    // 10s 窗口滑出后放行并注明此前省略数。
    const auto after_window = audit.observe(
        PondSkipAuditReason::AimCancelled, Point{900, 300}, false, 115.0, 1.0);
    EXPECT_TRUE(after_window.has_value());
    EXPECT_TRUE(after_window->find("此前限流省略 5 条") != std::string::npos);
    EXPECT_EQ(audit.suppressed_count(), 0);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : ::petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";
    return failed == 0 ? 0 : 1;
}
