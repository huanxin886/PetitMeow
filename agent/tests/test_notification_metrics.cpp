#include "test_framework.hpp"

#include <string>
#include <vector>

#include "../src/task_internal.hpp"

PETIT_TEST(Unit3NoCatchAlertTrackerLifecycleAndPausedDeduction) {
    std::vector<std::string> lines;
    petit::TaskContext ctx{};
    ctx.log = [&](std::string_view msg) { lines.emplace_back(msg); };

    petit::detail::NoCatchAlertTracker tracker("coastal_fishing", "coastal", 300.0);
    tracker.start(1000.0, 0.0);

    // 299.9s: below threshold, no emit
    tracker.tick(ctx, 1299.9);
    EXPECT_FALSE(tracker.active());
    EXPECT_TRUE(lines.empty());

    // Add 30s paused time -> effective elapsed is 270s, still below 300s
    tracker.sync_paused_total(30.0);
    tracker.tick(ctx, 1300.0);
    EXPECT_FALSE(tracker.active());
    EXPECT_TRUE(lines.empty());

    // Reach 300s effective (1000 + 30 + 300 = 1330s) -> emits active=true, cycle=0 once
    tracker.tick(ctx, 1330.0);
    EXPECT_TRUE(tracker.active());
    EXPECT_EQ(tracker.cycle(), 0);
    EXPECT_EQ(lines.size(), static_cast<size_t>(1));
    EXPECT_TRUE(lines[0].find("@@PETIT:METRIC@@ ") == 0);
    EXPECT_TRUE(lines[0].find("\"phase\":\"fishing_no_catch_alert\"") != std::string::npos);
    EXPECT_TRUE(lines[0].find("\"active\":true") != std::string::npos);
    EXPECT_TRUE(lines[0].find("\"cycle\":0") != std::string::npos);

    // Subsequent ticks while active must NOT re-emit
    tracker.tick(ctx, 1400.0);
    EXPECT_EQ(lines.size(), static_cast<size_t>(1));

    // Confirmed catch clears active, increments cycle to 1, emits active=false
    tracker.on_catch(ctx, 1410.0);
    EXPECT_FALSE(tracker.active());
    EXPECT_EQ(tracker.cycle(), 1);
    EXPECT_EQ(lines.size(), static_cast<size_t>(2));
    EXPECT_TRUE(lines[1].find("\"active\":false") != std::string::npos);
    EXPECT_TRUE(lines[1].find("\"cycle\":1") != std::string::npos);

    // Next 300s dry spell triggers cycle=1
    tracker.tick(ctx, 1710.0);
    EXPECT_TRUE(tracker.active());
    EXPECT_EQ(tracker.cycle(), 1);
    EXPECT_EQ(lines.size(), static_cast<size_t>(3));
    EXPECT_TRUE(lines[2].find("\"active\":true") != std::string::npos);
    EXPECT_TRUE(lines[2].find("\"cycle\":1") != std::string::npos);
}

PETIT_TEST(Unit3RadiantCatchAndWoodcuttingProgressMetrics) {
    std::vector<std::string> lines;
    petit::TaskContext ctx{};
    ctx.log = [&](std::string_view msg) { lines.emplace_back(msg); };

    petit::detail::emit_radiant_catch_alert(ctx, "inland_lake_fishing", "pond", "GoldenKoi", 7);
    EXPECT_EQ(lines.size(), static_cast<size_t>(1));
    EXPECT_TRUE(lines[0].find("\"phase\":\"fishing_radiant_catch\"") != std::string::npos);
    EXPECT_TRUE(lines[0].find("\"mode\":\"pond\"") != std::string::npos);
    EXPECT_TRUE(lines[0].find("\"fish_name\":\"GoldenKoi\"") != std::string::npos);
    EXPECT_TRUE(lines[0].find("\"cast_index\":7") != std::string::npos);

    petit::detail::emit_woodcutting_progress(ctx, 12, "confirmed");
    EXPECT_EQ(lines.size(), static_cast<size_t>(2));
    EXPECT_TRUE(lines[1].find("\"phase\":\"woodcutting_progress\"") != std::string::npos);
    EXPECT_TRUE(lines[1].find("\"task\":\"PetitAutoWoodcutting\"") != std::string::npos);
    EXPECT_TRUE(lines[1].find("\"count\":12") != std::string::npos);
    EXPECT_TRUE(lines[1].find("\"unit\":\"confirmed\"") != std::string::npos);
}
