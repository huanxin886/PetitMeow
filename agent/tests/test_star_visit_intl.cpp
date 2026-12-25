#include "test_framework.hpp"

#include <functional>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/intl_lexicon.hpp"
#include "petit/task_star_visit.hpp"
#include "petit/touch_guard.hpp"

using namespace petit;

namespace {

class StarVisitClock final : public IClock {
public:
    double now = 0.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

class StarVisitTouch final : public ITouchBackend {
public:
    std::vector<Point> clicks;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class StarVisitFrames final : public IFrameSource {
public:
    int seq = 0;
    Result<Image> capture() override {
        ++seq;
        Image img(1280, 720, 3);
        img.fill_bgr(40, 50, 60);
        img.data()[0] = static_cast<std::uint8_t>(seq & 0xFF);
        return Result<Image>::success(std::move(img));
    }
};

class StarVisitOcr final : public IOcrProvider {
public:
    using Fn = std::function<std::vector<OcrHit>(int frame_seq, const Rect& roi)>;
    explicit StarVisitOcr(Fn fn) : fn_(std::move(fn)) {}
    std::vector<OcrHit> recognize(const ImageView& frame, const Rect& roi) override {
        const int idx = frame.empty() ? 0 : static_cast<int>(frame.data()[0]);
        return fn_(idx, roi);
    }

private:
    Fn fn_;
};

} // namespace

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

    // P1-28：ASCII 大小写不敏感匹配。
    EXPECT_EQ(classify_star_visit_notice("ALREADY ON this planet"), StarVisitStatus::AlreadyOnTarget);
    EXPECT_EQ(classify_star_visit_notice("Host is OFFLINE"), StarVisitStatus::HostOfflineOrFull);
    EXPECT_EQ(classify_star_visit_notice("Planet is FULL"), StarVisitStatus::HostOfflineOrFull);
    EXPECT_EQ(classify_star_visit_notice("welcome to star"), StarVisitStatus::Visited);
    EXPECT_EQ(classify_star_visit_notice("WELCOME!"), StarVisitStatus::Visited);
}

PETIT_TEST(StarVisitRejectsInvalidCodeSafely) {
    TaskContext ctx;
    const auto cfg = StarVisitConfig::from_json(R"({"star_code": "!"})");
    const auto res = run_star_code_visit(ctx, cfg);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.status, StarVisitStatus::InvalidCode);
}

PETIT_TEST(StarVisitHonestFailureWithoutEvidenceAndCaseInsensitiveRuntime) {
    const auto cfg = StarVisitConfig::from_json(R"({"star_code": "AB12CD34", "skip_animation": true})");

    // 1. 空白画面无任何到达/拜访证据：绝不可伪造 ok=true, Visited，必须诚实返回 ok=false, Failed。
    {
        StarVisitClock clock;
        StarVisitTouch touch_be;
        TouchGuard touch(touch_be, BackendCapability{});
        CoordMapper mapper(1280, 720);
        StarVisitFrames frames;
        StarVisitOcr ocr([](int, const Rect&) -> std::vector<OcrHit> { return {}; });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = run_star_code_visit(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.status, StarVisitStatus::Failed);
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // 2. 首帧命中全大写 "SKIP" 跳过动画，次帧命中全小写 "welcome to planet" -> 真实返回 Visited。
    {
        StarVisitClock clock;
        StarVisitTouch touch_be;
        TouchGuard touch(touch_be, BackendCapability{});
        CoordMapper mapper(1280, 720);
        StarVisitFrames frames;
        StarVisitOcr ocr([](int seq, const Rect& roi) -> std::vector<OcrHit> {
            if (seq == 1 && roi.x >= 1000 && roi.y <= 120) {
                return {{"SKIP", {1120, 40, 80, 32}, 0.98}};
            }
            if (seq >= 2 && roi.x <= 400 && roi.w >= 500) {
                return {{"welcome to planet", {480, 260, 260, 36}, 0.97}};
            }
            return {};
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = run_star_code_visit(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.status, StarVisitStatus::Visited);
        EXPECT_EQ(touch_be.clicks.size(), 1u);
    }

    // 3. 首帧命中 "skip" 但次帧仍无到达证据 -> 诚实返回 ok=false, Failed。
    {
        StarVisitClock clock;
        StarVisitTouch touch_be;
        TouchGuard touch(touch_be, BackendCapability{});
        CoordMapper mapper(1280, 720);
        StarVisitFrames frames;
        StarVisitOcr ocr([](int seq, const Rect& roi) -> std::vector<OcrHit> {
            if (seq == 1 && roi.x >= 1000 && roi.y <= 120) {
                return {{"skip", {1120, 40, 80, 32}, 0.98}};
            }
            return {};
        });

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = run_star_code_visit(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.status, StarVisitStatus::Failed);
        EXPECT_EQ(touch_be.clicks.size(), 1u);
    }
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
