#include "petit/intl_lexicon.hpp"

#include <algorithm>
#include <cctype>
#include <string>

#include "petit/zh_text.hpp"

namespace petit {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return false;
    return to_lower_ascii(haystack).find(to_lower_ascii(needle)) != std::string::npos;
}

void append_zh_keywords(LexiconDomain domain, std::vector<std::string_view>& out) {
    switch (domain) {
        case LexiconDomain::MapHeader:
            out.insert(out.end(), {"显示区域负荷", "区域负荷", "星球地图"});
            break;
        case LexiconDomain::MapTabs:
            out.insert(out.end(), {"友邻", "设施", "房屋"});
            break;
        case LexiconDomain::WorldLandmarks:
            out.insert(out.end(), {"星空街市", "码头", "广场", "灯塔"});
            break;
        case LexiconDomain::DailyUi:
            out.insert(out.end(), {"领取", "一键领取", "每日交游", "街市导览"});
            break;
        case LexiconDomain::StarVisit:
            out.insert(out.end(), {"星码", "拜访", "跳过", "欢迎来到"});
            break;
        case LexiconDomain::CoopStatus:
            out.insert(out.end(), {"联机生机值已耗尽"});
            break;
    }
}

void append_en_keywords(LexiconDomain domain, std::vector<std::string_view>& out) {
    switch (domain) {
        case LexiconDomain::MapHeader:
            out.insert(out.end(), {"Display Area Load", "Area Load", "Planet Map"});
            break;
        case LexiconDomain::MapTabs:
            out.insert(out.end(), {"Neighbors", "Facilities", "Houses"});
            break;
        case LexiconDomain::WorldLandmarks:
            out.insert(out.end(), {"Starry Market", "Starsea Market", "Dock", "Plaza", "Lighthouse"});
            break;
        case LexiconDomain::DailyUi:
            out.insert(out.end(), {"Claim", "Claim All", "Daily", "Market Guide", "Collect"});
            break;
        case LexiconDomain::StarVisit:
            out.insert(out.end(), {"Star Code", "Visit", "Skip", "Welcome to", "Already on"});
            break;
        case LexiconDomain::CoopStatus:
            out.insert(out.end(), {
                "Co-op Vitality Depleted",
                "Vitality Depleted",
                "Co-op Stamina Depleted",
            });
            break;
    }
}

} // namespace

ClientLocale parse_client_locale(std::string_view raw) noexcept {
    const std::string lc = to_lower_ascii(raw);
    if (lc == "zh" || lc == "zh-cn" || lc == "zh_cn" || lc == "zh-hans" || lc == "cn" ||
        lc == "zh-tw" || lc == "zh_tw" || lc == "zh-hant" || lc == "zh-hk" || lc == "tw") {
        return ClientLocale::ZhHans;
    }
    if (lc == "en" || lc == "en-us" || lc == "en_us" || lc == "intl" || lc == "global") {
        return ClientLocale::En;
    }
    return ClientLocale::Auto;
}

std::vector<std::string_view> lexicon_keywords(LexiconDomain domain, ClientLocale locale) {
    std::vector<std::string_view> out;
    if (locale == ClientLocale::Auto || locale == ClientLocale::ZhHans) {
        append_zh_keywords(domain, out);
    }
    if (locale == ClientLocale::Auto || locale == ClientLocale::En) {
        append_en_keywords(domain, out);
    }
    return out;
}

bool lexicon_matches_any(std::string_view ocr_text, LexiconDomain domain, ClientLocale locale) {
    if (ocr_text.empty()) return false;
    const auto kws = lexicon_keywords(domain, locale);
    return std::any_of(kws.begin(), kws.end(), [&](std::string_view kw) {
        return zh_text_matches(ocr_text, kw, /*exact=*/false, /*ignore_case=*/true) ||
               contains_ci(ocr_text, kw);
    });
}

} // namespace petit
