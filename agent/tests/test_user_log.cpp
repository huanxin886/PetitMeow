#include "petit/user_log.hpp"
#include "test_framework.hpp"

PETIT_TEST(UserLogWireLevelsOnlyConsumeKnownLeadingTags) {
    using petit::classify_user_log;
    EXPECT_EQ(std::string_view(classify_user_log("[DBG] trace").level), "DEBUG");
    EXPECT_EQ(classify_user_log("[DBG] trace").text, "trace");
    EXPECT_EQ(std::string_view(classify_user_log("starting").level), "INFO");
    EXPECT_EQ(std::string_view(classify_user_log("[warn] lost").level), "WARN");
    EXPECT_EQ(classify_user_log("[warn] lost").text, "lost");
    EXPECT_EQ(std::string_view(classify_user_log("[ok] done").level), "OK");
    EXPECT_EQ(std::string_view(classify_user_log("[err] failed").level), "ERR");
    for (const auto* raw : {"[unknown] test", "text [DBG] body", "[DBG]spoof", "[WARNED] line"}) {
        EXPECT_EQ(std::string_view(classify_user_log(raw).level), "INFO");
        EXPECT_EQ(classify_user_log(raw).text, raw);
    }
}
