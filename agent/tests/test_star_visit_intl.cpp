#include "test_framework.hpp"

#include "petit/intl_lexicon.hpp"
#include "petit/task_star_visit.hpp"

using namespace petit;

PETIT_TEST(StarCodeNormalizeAndMaskNeverLeaksPlaintext) {
    EXPECT_EQ(normalize_star_code(" ab-12_cd34 "), std::string("AB12CD34"));
    EXPECT_TRUE(normalize_star_code("12").empty());
    EXPECT_TRUE(normalize_star_code("abc$def").empty());

    const std::string masked = mask_star_code("AB12CD34");
    EXPECT_EQ(masked, std::string("AB****34"));
    EXPECT_TRUE(masked.find("12CD") == std::string::npos);
}

PETIT_TEST(StarVisitStatusClassification) {
    EXPECT_EQ(classify_star_visit_notice("您已在当前星球"), StarVisitStatus::AlreadyOnTarget);
    EXPECT_EQ(classify_star_visit_notice("房主已离线或人数已满"), StarVisitStatus::HostOfflineOrFull);
    EXPECT_EQ(classify_star_visit_notice("欢迎来到星布谷地"), StarVisitStatus::Visited);
    EXPECT_EQ(classify_star_visit_notice("未知文本"), StarVisitStatus::Failed);
}

PETIT_TEST(StarVisitRejectsInvalidCodeSafely) {
    TaskContext ctx;
    const auto cfg = StarVisitConfig::from_json(R"({"star_code": "!"})");
    const auto res = run_star_code_visit(ctx, cfg);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.status, StarVisitStatus::InvalidCode);
}

PETIT_TEST(IntlLexiconBaselineLookup) {
    EXPECT_EQ(parse_client_locale("zh-CN"), ClientLocale::ZhHans);
    EXPECT_EQ(parse_client_locale("en-US"), ClientLocale::En);
    EXPECT_EQ(parse_client_locale("auto"), ClientLocale::Auto);

    EXPECT_TRUE(lexicon_matches_any("显示区域负荷", LexiconDomain::MapHeader, ClientLocale::ZhHans));
    EXPECT_TRUE(lexicon_matches_any("友邻", LexiconDomain::MapTabs, ClientLocale::Auto));
    EXPECT_TRUE(lexicon_matches_any("联机生机值已耗尽", LexiconDomain::CoopStatus, ClientLocale::Auto));
    EXPECT_FALSE(lexicon_matches_any("无关文案", LexiconDomain::MapTabs, ClientLocale::Auto));
}

PETIT_TEST(IntlLexiconEnglishClientCoverage) {
    EXPECT_TRUE(lexicon_matches_any("Display Area Load", LexiconDomain::MapHeader, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("display area load", LexiconDomain::MapHeader, ClientLocale::Auto));
    EXPECT_TRUE(lexicon_matches_any("Neighbors", LexiconDomain::MapTabs, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("Facilities", LexiconDomain::MapTabs, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("Houses", LexiconDomain::MapTabs, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("Starry Market", LexiconDomain::WorldLandmarks, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("Claim All", LexiconDomain::DailyUi, ClientLocale::En));
    EXPECT_TRUE(lexicon_matches_any("Co-op Vitality Depleted", LexiconDomain::CoopStatus, ClientLocale::Auto));

    // ZhHans 模式下不应误命中仅属于 En 的词库
    EXPECT_FALSE(lexicon_matches_any("Display Area Load", LexiconDomain::MapHeader, ClientLocale::ZhHans));
    EXPECT_FALSE(lexicon_matches_any("Neighbors", LexiconDomain::MapTabs, ClientLocale::ZhHans));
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
    std::cout << "test_star_visit_intl: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
