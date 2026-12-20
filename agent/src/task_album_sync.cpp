#include "petit/task_album_sync.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

struct SpeedProfile {
    int swipe_ms;
    double settle_s;
    double swipe_dist_720;
};

constexpr std::array<SpeedProfile, 4> kSpeedProfiles = {{
    {650, 0.85, 200.0},
    {520, 0.60, 200.0},
    {400, 0.45, 180.0},
    {280, 0.30, 150.0},
}};

constexpr double kStableDeltaThreshold = 2.5;
constexpr double kSidebarDeltaThreshold = 3.0;
constexpr double kMinNameOcrScore = 0.55;
constexpr double kSettlePollIntervalS = 0.15;
constexpr int kMaxSettlePolls = 3;
constexpr int kMaxScrollTopSwipes = 18;
constexpr int kMaxSidebarScrolls = 5;

std::string join_delim(const std::vector<std::string>& items, char delim) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(delim);
        out += items[i];
    }
    return out;
}

std::string canonical_category_key(std::string_view cat) {
    if (cat == "fish") return "fish";
    if (cat == "insect" || cat == "land") return "insect";
    if (cat == "shore" || cat == "star") return "shore";
    if (cat == "plant" || cat == "furniture" || cat == "clothing" || cat == "dish" || cat == "misc") {
        return std::string(cat);
    }
    return {};
}

bool is_creature_sub_category(std::string_view cat) {
    return cat == "fish" || cat == "insect" || cat == "shore";
}

bool is_extended_major_category(std::string_view cat) {
    return cat == "plant" || cat == "furniture" || cat == "clothing" || cat == "dish" || cat == "misc";
}

bool is_valid_category(std::string_view cat) {
    return !canonical_category_key(cat).empty();
}

void emit_album_skipped(TaskContext& ctx, std::string_view category, int owned) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_skipped"));
    obj.set("category", std::string(category));
    obj.set("owned", static_cast<double>(owned));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

std::string major_for_category(std::string_view cat) {
    if (is_creature_sub_category(cat)) return "creature";
    return std::string(cat);
}

const char* major_header_keyword(std::string_view major) {
    if (major == "creature") return "生物";
    if (major == "plant") return "植物";
    if (major == "furniture") return "家具";
    if (major == "clothing") return "服饰";
    if (major == "dish") return "菜肴";
    if (major == "misc") return "杂物";
    return "";
}

const char* creature_sub_header_keyword(std::string_view cat) {
    if (cat == "fish") return "水生";
    if (cat == "insect") return "陆地";
    if (cat == "shore") return "海岸";
    return "";
}

bool has_reward_popup_text(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        if (h.text.find("恭喜获得") != std::string::npos ||
            h.text.find("恭喜獲得") != std::string::npos ||
            h.text.find("点击空白") != std::string::npos ||
            h.text.find("點擊空白") != std::string::npos ||
            h.text.find("领取奖励") != std::string::npos) {
            return true;
        }
    }
    return false;
}

Rect album_sub_header_roi(const CoordMapper& mapper) {
    // 移动端与 PC 端左上角标题均为 TopLeft 锚定：「生物 / 水生生物 68/139」「家具 / 起居 66/229」
    return mapper.map_roi(RoiSpec{Anchor::TopLeft, 70.0, 10.0, 320.0, 82.0})
        .clamped(mapper.frame_width(), mapper.frame_height());
}

Point album_category_tab_point_legacy_top(const CoordMapper& mapper, std::string_view category) {
    // PC 端顶部横排大类标签回退：水生(582, 44) / 陆地(640, 44) / 海岸(696, 44)
    double dx = 0.0;
    if (category == "fish") dx = -58.0;
    else if (category == "shore") dx = 56.0;
    return mapper.map_point(PointSpec{Anchor::TopCenter, dx, 44.0});
}

bool is_major_album_page(TaskContext& ctx, const ImageView& fv, std::string_view major) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = album_sub_header_roi(*ctx.mapper);
    if (major == "creature") {
        if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "水生生物", "陆地生物", "海岸生物"}).has_value()) {
            return true;
        }
        const Rect tabs_roi = ctx.mapper->map_roi(RoiSpec{Anchor::TopCenter, -120.0, 15.0, 240.0, 60.0})
                                  .clamped(fv.width(), fv.height());
        return detail::find_ocr_roi(ctx, fv, tabs_roi, {"水生", "陆地", "海岸"}).has_value();
    }
    const char* kw = major_header_keyword(major);
    if (!kw || *kw == '\0') return false;
    if (major == "clothing") {
        return detail::find_ocr_roi(ctx, fv, sub_header_roi, {"服饰", "服飾"}).has_value();
    }
    if (major == "misc") {
        return detail::find_ocr_roi(ctx, fv, sub_header_roi, {"杂物", "雜物"}).has_value();
    }
    return detail::find_ocr_roi(ctx, fv, sub_header_roi, {kw}).has_value();
}

bool is_any_major_album_page(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = album_sub_header_roi(*ctx.mapper);
    return detail::find_ocr_roi(ctx, fv, sub_header_roi,
                                {"生物", "水生生物", "陆地生物", "海岸生物",
                                 "植物", "家具", "服饰", "服飾", "菜肴", "杂物", "雜物"})
        .has_value();
}

bool is_album_hub_page(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect full_roi{0, 0, fv.width(), fv.height()};
    const auto hits = ctx.ocr->recognize(fv, full_roi);
    int matched_majors = 0;
    for (const char* kw : {"生物", "植物", "家具", "服饰", "菜肴", "杂物"}) {
        for (const auto& h : hits) {
            if (h.text.find(kw) != std::string::npos) {
                ++matched_majors;
                break;
            }
        }
    }
    return matched_majors >= 2;
}

bool wait_for_major_album_page(TaskContext& ctx, std::string_view major, int attempts = 3, double interval_s = 0.50) {
    for (int i = 0; i < attempts && !ctx.should_stop(); ++i) {
        if (i > 0) ctx.clock->sleep_s(interval_s);
        auto verify = ctx.frames->capture();
        if (verify.ok() && !verify.value.empty() && is_major_album_page(ctx, verify.value.view(), major)) {
            return true;
        }
    }
    return false;
}

bool enter_major_from_hub(TaskContext& ctx, const ImageView& hub_fv, std::string_view major) {
    const char* kw = major_header_keyword(major);
    if (!kw || *kw == '\0') return false;
    const Rect full_roi{0, 0, hub_fv.width(), hub_fv.height()};
    std::optional<OcrHit> hit;
    if (major == "clothing") {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw, "服飾"});
    } else if (major == "misc") {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw, "雜物"});
    } else {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw});
    }
    const Point pt = (hit.has_value() && !hit->box.empty())
                         ? hit->box.center()
                         : album_major_card_point(*ctx.mapper, major);
    (void)ctx.touch->click(pt.x, pt.y);
    ctx.clock->sleep_s(0.85);
    return wait_for_major_album_page(ctx, major, 3, 0.45);
}

bool return_to_album_hub(TaskContext& ctx) {
    const Point back_pt = album_back_button_point(*ctx.mapper);
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        (void)ctx.touch->click(back_pt.x, back_pt.y);
        ctx.clock->sleep_s(0.75);
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty() && is_album_hub_page(ctx, cap.value.view())) {
            return true;
        }
    }
    return false;
}

// 入口确认与自动导航：已在目标大类页直接放行；在其它大类页先点返回回主桌；在主桌点目标卡片；否则开手机进万象收藏。
bool ensure_major_album_page(TaskContext& ctx, std::string_view major) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    if (is_major_album_page(ctx, cap.value.view(), major)) return true;

    if (is_any_major_album_page(ctx, cap.value.view())) {
        if (return_to_album_hub(ctx)) {
            auto hc = ctx.frames->capture();
            if (hc.ok() && !hc.value.empty() && enter_major_from_hub(ctx, hc.value.view(), major)) {
                return true;
            }
        }
    } else if (is_album_hub_page(ctx, cap.value.view())) {
        if (enter_major_from_hub(ctx, cap.value.view(), major)) return true;
    }

    // 尝试直接在当前帧匹配入口卡片（例如兼容仅有单个大类卡片文字的单测场景）
    if (major == "creature") {
        const Rect home_creature_roi = ctx.mapper->map_roi(RoiSpec{Anchor::Center, -180.0, 80.0, 360.0, 160.0})
                                           .clamped(ctx.mapper->frame_width(), ctx.mapper->frame_height());
        if (const auto hit = detail::find_ocr_roi(ctx, cap.value.view(), home_creature_roi, {"生物"}); hit.has_value()) {
            const Point pt = !hit->box.empty() ? hit->box.center() : album_creature_card_point(*ctx.mapper);
            (void)ctx.touch->click(pt.x, pt.y);
            ctx.clock->sleep_s(0.85);
            if (wait_for_major_album_page(ctx, major, 3, 0.45)) return true;
        }
    }

    if (detail::open_phone_menu(ctx)) {
        auto pc = ctx.frames->capture();
        if (pc.ok() && !pc.value.empty()) {
            const auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"万象收藏"});
            if (app.has_value()) {
                const Point app_pt = !app->box.empty() ? app->box.center() : album_major_card_point(*ctx.mapper, major);
                (void)ctx.touch->click(app_pt.x, app_pt.y);
                ctx.clock->sleep_s(1.05);
                auto home_cap = ctx.frames->capture();
                if (home_cap.ok() && !home_cap.value.empty()) {
                    if (is_major_album_page(ctx, home_cap.value.view(), major)) return true;
                    return enter_major_from_hub(ctx, home_cap.value.view(), major);
                }
            }
        }
    }
    return false;
}

// 切换生物大类左侧竖排胶囊图标栏并复核左上角标题（兼容移动端左侧竖排图标栏 + PC 端顶栏回退）。
bool select_creature_sub_category(TaskContext& ctx, std::string_view cat, AlbumSyncResult& res) {
    const char* kw = creature_sub_header_keyword(cat);
    const Rect header_roi = album_sub_header_roi(*ctx.mapper);

    auto check_active = [&]() -> bool {
        if (!kw || *kw == '\0') return true;
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        const auto hdr_hits = ctx.ocr->recognize(fc.value.view(), header_roi);
        for (const auto& h : hdr_hits) {
            if (h.text.find(kw) != std::string::npos) return true;
        }
        return false;
    };

    // 1. 移动端左侧竖排胶囊图标栏点击
    const Point tab_pt = album_category_tab_point(*ctx.mapper, cat);
    (void)ctx.touch->click(tab_pt.x, tab_pt.y);
    ctx.clock->sleep_s(0.45);
    if (check_active()) return true;

    // 2. 若被奖励弹窗挡住则先关弹窗，再重试一次左侧图标栏
    if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
        const auto grid_hits = ctx.ocr->recognize(fc.value.view(), album_grid_ocr_roi(*ctx.mapper));
        if (has_reward_popup_text(grid_hits)) {
            const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
            (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
            ++res.popups_dismissed;
            ctx.clock->sleep_s(0.35);
            (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            ctx.clock->sleep_s(0.45);
            if (check_active()) return true;
        }
    }

    // 3. 回退尝试 PC 端顶栏标签（兼容极少数宽屏/PC 布局）
    const Point legacy_pt = album_category_tab_point_legacy_top(*ctx.mapper, cat);
    (void)ctx.touch->click(legacy_pt.x, legacy_pt.y);
    ctx.clock->sleep_s(0.45);
    return check_active();
}

// 切换子分类后先回顶，确保从顶部第 0 页起扫；若相邻帧已静止立即提前结束。
void scroll_category_to_top(TaskContext& ctx) {
    const auto [from_pt, to_pt] = album_scroll_top_points(*ctx.mapper);
    Image prev;
    if (auto init = ctx.frames->capture(); init.ok() && !init.value.empty()) {
        prev = std::move(init.value);
    }
    for (int i = 0; i < kMaxScrollTopSwipes && !ctx.should_stop(); ++i) {
        (void)ctx.touch->swipe(from_pt.x, from_pt.y, to_pt.x, to_pt.y, 220);
        ctx.clock->sleep_s(0.28);
        auto curr = ctx.frames->capture();
        if (!curr.ok() || curr.value.empty()) break;
        if (!prev.empty() && album_grid_frame_delta(prev.view(), curr.value.view()) < kStableDeltaThreshold) {
            break;
        }
        prev = std::move(curr.value);
    }
}

// 解码 UTF-8 为 Unicode 码点序列，用于安全的单字编辑距离容错匹配。
std::vector<char32_t> decode_utf8_codepoints(std::string_view s) {
    std::vector<char32_t> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp = 0;
        std::size_t len = 1;
        if ((c & 0x80u) == 0) {
            cp = c;
            len = 1;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            len = 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            len = 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) |
                 ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            len = 4;
        } else {
            ++i;
            continue;
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

bool is_edit_distance_one_cp(const std::vector<char32_t>& a, const std::vector<char32_t>& b) {
    const std::size_t la = a.size();
    const std::size_t lb = b.size();
    if (la > lb + 1 || lb > la + 1) return false;
    if (la == lb) {
        int diffs = 0;
        for (std::size_t i = 0; i < la; ++i) {
            if (a[i] != b[i] && ++diffs > 1) return false;
        }
        return diffs == 1;
    }
    const auto& shorter = (la < lb) ? a : b;
    const auto& longer = (la < lb) ? b : a;
    std::size_t i = 0;
    std::size_t j = 0;
    bool skipped = false;
    while (i < shorter.size() && j < longer.size()) {
        if (shorter[i] == longer[j]) {
            ++i;
            ++j;
        } else if (skipped) {
            return false;
        } else {
            skipped = true;
            ++j;
        }
    }
    return true;
}

void append_utf8_cp(std::string& out, char32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string fold_trad_to_simp_cjk(std::string_view s) {
    static const std::unordered_map<char32_t, char32_t> kMap = [] {
        std::unordered_map<char32_t, char32_t> m;
        const auto trad = decode_utf8_codepoints(
            "魚鯽鯧鯉鮭鰍鱒鰉鯷鰺魨鰨鱈鮃鮪鱂鰟鮍鰻鱔鰣鱸鯛鰷鰹鯊鰩鱖鱣鱺鱗鰭鰓鬚"
            "蝦蟹蟲蟻龍鳳龜烏鱧貝鮑蠣蟶蠑鱉鱷螢蟬鶴鷹鵝鴨雞馬鳥貓豬"
            "紅黃銀藍綠點紋雙頭長寬圓細鋸鍬葉頂劍蓋帶殼齒鉤鐵銅針線絲潔擬東愛勝麗飛躍鳴蕩湧潛淵曉櫻寫獅");
        const auto simp = decode_utf8_codepoints(
            "鱼鲫鲳鲤鲑鳅鳟鳇鳀鲹鲀鳎鳕鲆鲔鳉鳑鲏鳗鳝鲥鲈鲷鲦鲣鲨鳐鳜鳣鲡鳞鳍鳃须"
            "虾蟹虫蚁龙凤龟乌鳢贝鲍蛎蛏蝾鳖鳄萤蝉鹤鹰鹅鸭鸡马鸟猫猪"
            "红黄银蓝绿点纹双头长宽圆细锯锹叶顶剑盖带壳齿钩铁铜针线丝洁拟东爱胜丽飞跃鸣荡涌潜渊晓樱写狮");
        const std::size_t n = std::min(trad.size(), simp.size());
        for (std::size_t i = 0; i < n; ++i) {
            if (trad[i] != simp[i]) m[trad[i]] = simp[i];
        }
        return m;
    }();
    const auto cps = decode_utf8_codepoints(s);
    std::string out;
    out.reserve(s.size());
    for (char32_t cp : cps) {
        if (auto it = kMap.find(cp); it != kMap.end()) {
            append_utf8_cp(out, it->second);
        } else {
            append_utf8_cp(out, cp);
        }
    }
    return out;
}

bool is_cjk_only(const std::vector<char32_t>& cps) {
    if (cps.empty()) return false;
    for (char32_t cp : cps) {
        if (cp < 0x4E00u || cp > 0x9FFFu) return false;
    }
    return true;
}

bool is_visual_confusable_cjk_pair(char32_t a, char32_t b) {
    static const std::vector<std::pair<char32_t, char32_t>> kPairs = [] {
        std::vector<std::pair<char32_t, char32_t>> pairs;
        const auto left = decode_utf8_codepoints(
            "红免色日帧虹鱼蜂蝶蟹虾贝螺鳅鲤鲈鳗鳝鲨鲶鲟鲦鲳鲫鳟鲑鳕鲆鳎鲀鲔鳉鳀鲹鳇");
        const auto right = decode_utf8_codepoints(
            "魟鱼鱼白棘红龟峰碟解吓见骡秋里卢慢善沙念寻条昌即尊桂雪平塌屯伟将提参皇");
        const std::size_t n = std::min(left.size(), right.size());
        pairs.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            pairs.emplace_back(left[i], right[i]);
        }
        return pairs;
    }();
    for (const auto& [x, y] : kPairs) {
        if ((a == x && b == y) || (a == y && b == x)) return true;
    }
    return false;
}

bool is_album_ui_stopword(std::string_view norm) {
    static constexpr std::string_view kStop[] = {
        "生物", "水生", "陆地", "海岸", "全年", "春季", "夏季", "秋季", "冬季",
        "星湾", "穿搭", "友呼", "问田", "新", "植物", "家具", "服饰", "菜肴", "杂物",
        "默认顺序", "分组", "收集度", "套组", "全部",
    };
    for (std::string_view w : kStop) {
        if (norm == w) return true;
    }
    return false;
}

std::string match_album_species(const HarvestCatalog& catalog,
                                std::string_view raw_text,
                                std::string_view kind_hint) {
    const std::string norm = fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(raw_text));
    if (norm.empty() || is_album_ui_stopword(norm)) return {};
    const auto q = decode_utf8_codepoints(norm);

    std::string cross_exact;
    for (const auto& sp : catalog.all()) {
        auto matches_exact = [&](std::string_view v) {
            return !v.empty() && fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(v)) == norm;
        };
        bool hit = matches_exact(sp.name) || matches_exact(sp.name_tw) || matches_exact(sp.name_en);
        if (!hit) {
            for (const auto& al : sp.aliases) {
                if (matches_exact(al)) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            if (kind_hint.empty() || sp.kind == kind_hint) return sp.name;
            if (cross_exact.empty()) cross_exact = sp.name;
        }
    }
    if (!cross_exact.empty()) return cross_exact;

    if (q.size() >= 3) {
        std::string candidate;
        for (const auto& sp : catalog.all()) {
            if (!kind_hint.empty() && sp.kind != kind_hint) continue;
            const auto target = decode_utf8_codepoints(
                fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(sp.name)));
            if (target.size() < 3) continue;
            if (is_edit_distance_one_cp(q, target)) {
                if (!candidate.empty()) {
                    candidate.clear();
                    break;
                }
                candidate = sp.name;
            }
        }
        if (!candidate.empty()) return candidate;
    } else if (q.size() == 2 && is_cjk_only(q)) {
        std::string candidate;
        for (const auto& sp : catalog.all()) {
            if (!kind_hint.empty() && sp.kind != kind_hint) continue;
            const auto target = decode_utf8_codepoints(
                fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(sp.name)));
            if (target.size() != 2) continue;
            const bool diff0 = (q[0] != target[0]);
            const bool diff1 = (q[1] != target[1]);
            if (diff0 == diff1) continue;
            const std::size_t idx = diff0 ? 0 : 1;
            if (!is_visual_confusable_cjk_pair(q[idx], target[idx])) continue;
            if (!candidate.empty()) {
                candidate.clear();
                break;
            }
            candidate = sp.name;
        }
        if (!candidate.empty()) return candidate;
    }

    const auto m = catalog.match(norm, kind_hint);
    if (m.matched) {
        const auto m_cp = decode_utf8_codepoints(
            fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(m.canonical_name)));
        if (q.size() <= m_cp.size() + 1) {
            return m.canonical_name;
        }
    }
    return {};
}

// 解析左上角子分类标题，如「起居 66/229」「户外布设 15/77」「其他 4/7」「水生生物 68/139」
struct SubHeaderInfo {
    std::string sub_name;
    int collected = -1;
    int total = -1;
};

bool parse_ratio_token(std::string_view s, int& out_a, int& out_b) {
    const std::size_t slash = s.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= s.size()) return false;
    std::size_t i = slash;
    while (i > 0 && std::isdigit(static_cast<unsigned char>(s[i - 1]))) --i;
    std::size_t j = slash + 1;
    while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j]))) ++j;
    if (i == slash || j == slash + 1) return false;
    try {
        out_a = std::stoi(std::string(s.substr(i, slash - i)));
        out_b = std::stoi(std::string(s.substr(slash + 1, j - (slash + 1))));
        return out_b > 0 && out_a >= 0;
    } catch (...) {
        return false;
    }
}

std::string strip_ratio_and_trim(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (std::isdigit(c) || c == '/' || c == ' ' || c == '\t' || c == ':' || c == '|') {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

SubHeaderInfo read_album_sub_header(TaskContext& ctx, const ImageView& fv, std::string_view major) {
    SubHeaderInfo info{};
    const Rect roi = album_sub_header_roi(*ctx.mapper);
    const auto hits = ctx.ocr->recognize(fv, roi);
    const std::string major_kw = major_header_keyword(major);
    std::vector<OcrHit> sorted = hits;
    std::sort(sorted.begin(), sorted.end(), [](const OcrHit& a, const OcrHit& b) {
        return a.box.y < b.box.y;
    });
    for (const auto& h : sorted) {
        int a = -1, b = -1;
        if (info.total < 0 && parse_ratio_token(h.text, a, b)) {
            info.collected = a;
            info.total = b;
        }
        std::string cleaned = strip_ratio_and_trim(h.text);
        if (cleaned.empty() || cleaned == major_kw) continue;
        if (cleaned.find("FPS") != std::string::npos || cleaned.find("fps") != std::string::npos) continue;
        if (!major_kw.empty() && cleaned.size() > major_kw.size() && cleaned.rfind(major_kw, 0) == 0) {
            cleaned = cleaned.substr(major_kw.size());
        }
        if (cleaned.empty()) continue;
        if (info.sub_name.empty()) {
            info.sub_name = cleaned;
        }
    }
    return info;
}

bool is_set_overview_sub_category(std::string_view sub_name) {
    return sub_name.find("套组") != std::string_view::npos ||
           sub_name.find("套組") != std::string_view::npos ||
           sub_name.find("套装") != std::string_view::npos ||
           sub_name.find("套裝") != std::string_view::npos;
}

bool is_valid_generic_item_name(std::string_view raw) {
    if (raw.empty()) return false;
    if (raw.find('?') != std::string_view::npos || raw.find("？") != std::string_view::npos) return false;
    if (raw.find('/') != std::string_view::npos || raw.find('%') != std::string_view::npos) return false;
    if (raw.find("收集度") != std::string_view::npos ||
        raw.find("默认顺序") != std::string_view::npos ||
        raw.find("默認順序") != std::string_view::npos ||
        raw.find("分组") != std::string_view::npos ||
        raw.find("FPS") != std::string_view::npos) {
        return false;
    }
    const auto cps = decode_utf8_codepoints(raw);
    if (cps.size() < 2 || cps.size() > 16) return false;
    int cjk_count = 0;
    for (char32_t cp : cps) {
        if (cp >= 0x4E00u && cp <= 0x9FFFu) ++cjk_count;
    }
    if (cjk_count < 2) return false;
    if (is_album_ui_stopword(raw)) return false;
    return true;
}

struct SidebarCapsule {
    bool present = false;
    bool scrollable = false;
    int cx = 76;
    int y0 = 100;
    int y1 = 340;
};

// 检测左侧深色竖排分类胶囊条（x ≈ 40..112 @ 720p），自动判断总高度及是否可滚动（如家具 8+ 分类）。
SidebarCapsule detect_left_sidebar_capsule(const ImageView& fv, const CoordMapper& mapper) {
    SidebarCapsule cap{};
    if (fv.empty() || fv.channels() < 3) return cap;
    const double s = mapper.scale();
    const int x_start = std::clamp(static_cast<int>(std::lround(34.0 * s)), 0, fv.width() - 1);
    const int x_end = std::clamp(static_cast<int>(std::lround(116.0 * s)), x_start + 1, fv.width());
    const int y_start = std::clamp(static_cast<int>(std::lround(82.0 * s)), 0, fv.height() - 1);
    const int y_end = std::clamp(static_cast<int>(std::lround(620.0 * s)), y_start + 1, fv.height());

    int min_y = fv.height();
    int max_y = -1;
    long long sum_x = 0;
    int dark_rows = 0;
    for (int y = y_start; y < y_end; y += 2) {
        int row_dark = 0;
        int row_x_sum = 0;
        for (int x = x_start; x < x_end; x += 2) {
            const auto* p = fv.ptr(x, y);
            if (p[0] < 85 && p[1] < 85 && p[2] < 85) {
                ++row_dark;
                row_x_sum += x;
            }
        }
        if (row_dark >= std::max(6, static_cast<int>(std::lround(14.0 * s)))) {
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
            sum_x += row_x_sum / row_dark;
            ++dark_rows;
        }
    }
    if (dark_rows < 15 || max_y - min_y < static_cast<int>(std::lround(110.0 * s))) {
        return cap;
    }
    cap.present = true;
    cap.cx = static_cast<int>(sum_x / dark_rows);
    cap.y0 = min_y;
    cap.y1 = max_y;
    cap.scrollable = (max_y >= static_cast<int>(std::lround(500.0 * s)));
    return cap;
}

double sidebar_strip_delta(const ImageView& a, const ImageView& b, const SidebarCapsule& cap, const CoordMapper& mapper) {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return 255.0;
    }
    const double s = mapper.scale();
    const int x0 = std::clamp(cap.cx - static_cast<int>(std::lround(32.0 * s)), 0, a.width() - 1);
    const int x1 = std::clamp(cap.cx + static_cast<int>(std::lround(32.0 * s)), x0 + 1, a.width());
    const int y0 = std::clamp(cap.y0, 0, a.height() - 1);
    const int y1 = std::clamp(cap.y1, y0 + 1, a.height());
    double sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 4) {
        for (int x = x0; x < x1; x += 4) {
            const auto* p1 = a.ptr(x, y);
            const auto* p2 = b.ptr(x, y);
            sum += std::abs(static_cast<int>(p1[1]) - static_cast<int>(p2[1]));
            ++cnt;
        }
    }
    return cnt > 0 ? (sum / cnt) : 255.0;
}

bool wait_until_grid_settled(TaskContext& ctx, double initial_settle_s, int& current_speed) {
    ctx.clock->sleep_s(initial_settle_s);
    auto a = ctx.frames->capture();
    if (!a.ok() || a.value.empty()) return false;
    Image prev = std::move(a.value);
    for (int poll = 0; poll < kMaxSettlePolls && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(kSettlePollIntervalS);
        auto b = ctx.frames->capture();
        if (!b.ok() || b.value.empty()) return false;
        const double delta = album_grid_frame_delta(prev.view(), b.value.view());
        if (delta < kStableDeltaThreshold) {
            return true;
        }
        prev = std::move(b.value);
    }
    if (current_speed > 0) {
        --current_speed;
    }
    return false;
}

void emit_album_progress(TaskContext& ctx,
                         std::string_view category,
                         int page_index,
                         const std::vector<std::string>& page_names) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_progress"));
    obj.set("category", std::string(category));
    obj.set("page", std::to_string(page_index));
    obj.set("names", join_delim(page_names, '|'));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

void emit_album_category_done(TaskContext& ctx,
                              std::string_view major,
                              std::string_view sub_name,
                              int collected,
                              int total,
                              const std::vector<std::string>& unlocked_names,
                              bool overwrite) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_category_done"));
    obj.set("major", std::string(major));
    obj.set("sub", std::string(sub_name));
    obj.set("collected", static_cast<double>(collected));
    obj.set("total", static_cast<double>(total));
    obj.set("names", join_delim(unlocked_names, '|'));
    obj.set("overwrite", overwrite);
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

void emit_album_done(TaskContext& ctx,
                     const std::vector<std::string>& all_names,
                     const std::vector<std::string>& scanned_categories,
                     const std::vector<std::string>& skipped_categories,
                     const std::vector<std::string>& unmatched_names,
                     bool overwrite) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_done"));
    obj.set("names", join_delim(all_names, '|'));
    obj.set("categories", join_delim(scanned_categories, ','));
    obj.set("skipped", join_delim(skipped_categories, ','));
    obj.set("unmatched", join_delim(unmatched_names, '|'));
    obj.set("overwrite", overwrite);
    obj.set("total_matched", static_cast<double>(all_names.size()));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
}

// 扫描当前打开的非生物子分类网格页（通过黑白/彩色判别过滤未解锁条目）。
void scan_extended_sub_grid(TaskContext& ctx,
                            const AlbumSyncConfig& cfg,
                            std::string_view major,
                            const SubHeaderInfo& hdr,
                            int& current_speed,
                            AlbumSyncResult& res) {
    scroll_category_to_top(ctx);
    std::unordered_set<std::string> sub_seen;
    std::vector<std::string> sub_unlocked;
    Image prev_frame;
    int stable_streak = 0;

    for (int page = 0; page < cfg.max_pages_per_category; ++page) {
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
        const auto hits = ctx.ocr->recognize(fv, grid_roi);

        if (has_reward_popup_text(hits)) {
            const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
            (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
            ++res.popups_dismissed;
            ctx.clock->sleep_s(0.35);
            continue;
        }

        for (const auto& h : hits) {
            if (h.text.empty() || h.score < kMinNameOcrScore) continue;
            if (!is_valid_generic_item_name(h.text)) continue;
            // 家具/植物/服饰/菜肴/杂物：未解锁项缩略图为黑白灰度，非黑白即已解锁
            if (!h.box.empty() && !is_album_card_unlocked_color(fv, h.box, *ctx.mapper)) {
                continue;
            }
            const std::string name = fold_trad_to_simp_cjk(h.text);
            if (sub_seen.insert(name).second) {
                sub_unlocked.push_back(name);
            }
        }
        ++res.pages_scanned;

        if (!prev_frame.empty()) {
            const double delta = album_grid_frame_delta(prev_frame.view(), fv);
            if (delta < kStableDeltaThreshold) {
                ++stable_streak;
                if (stable_streak >= cfg.boundary_repeats) break;
            } else {
                stable_streak = 0;
            }
        }
        prev_frame = std::move(cap.value);

        const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
        const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
        (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
        (void)wait_until_grid_settled(ctx, prof.settle_s, current_speed);
    }

    const int reported_collected = (hdr.collected >= 0) ? hdr.collected : static_cast<int>(sub_unlocked.size());
    const int reported_total = (hdr.total >= 0) ? hdr.total : reported_collected;
    emit_album_category_done(ctx, major, hdr.sub_name.empty() ? std::string(major) : hdr.sub_name,
                             reported_collected, reported_total, sub_unlocked, cfg.overwrite);
}

// 动态遍历任意非生物大类（植物/家具/服饰/菜肴/杂物）的全部左侧子分类（支持左侧栏下滑）。
void scan_extended_major_category(TaskContext& ctx,
                                  const AlbumSyncConfig& cfg,
                                  std::string_view major,
                                  int& current_speed,
                                  AlbumSyncResult& res) {
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) return;

    const double s = ctx.mapper->scale();
    const SidebarCapsule sidebar = detect_left_sidebar_capsule(init_cap.value.view(), *ctx.mapper);
    std::unordered_set<std::string> visited_subs;

    auto process_current_sub = [&]() -> bool {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        SubHeaderInfo hdr = read_album_sub_header(ctx, fc.value.view(), major);
        const std::string key = hdr.sub_name.empty() ? ("tab_" + std::to_string(visited_subs.size())) : hdr.sub_name;
        if (!visited_subs.insert(key).second) {
            return false;
        }
        // 家具/服饰等的「套组」页仅展示套组总览横幅，记录套组总进度后跳过逐项网格扫描
        if (is_set_overview_sub_category(hdr.sub_name)) {
            if (hdr.collected >= 0 && hdr.total >= 0) {
                emit_album_category_done(ctx, major, hdr.sub_name, hdr.collected, hdr.total, {}, cfg.overwrite);
            }
            return true;
        }
        scan_extended_sub_grid(ctx, cfg, major, hdr, current_speed, res);
        return true;
    };

    if (!sidebar.present) {
        (void)process_current_sub();
        return;
    }

    // 实机测绘（家具侧边栏）：图标间距 ~68px，点击热区高 ~50px；步长取 48px 可严格避免跨过任意子分类图标
    const int step_y = std::max(32, static_cast<int>(std::lround(48.0 * s)));
    const int first_y = sidebar.y0 + static_cast<int>(std::lround(36.0 * s));
    const int last_y = sidebar.y1 - static_cast<int>(std::lround(30.0 * s));

    auto build_slot_ys = [&](int start_y) {
        std::vector<int> ys;
        for (int y = start_y; y <= last_y; y += step_y) {
            ys.push_back(y);
        }
        if (ys.empty() || last_y - ys.back() >= static_cast<int>(std::lround(24.0 * s))) {
            ys.push_back(last_y);
        }
        return ys;
    };

    // 1. 依次点击当前可见的左侧子分类图标
    for (int y : build_slot_ys(first_y)) {
        if (ctx.should_stop()) break;
        (void)ctx.touch->click(sidebar.cx, y);
        ctx.clock->sleep_s(0.45);
        (void)process_current_sub();
    }

    // 2. 若左侧分类栏高度触底（如家具 8+ 分类），温和慢速下滑左侧栏继续遍历隐藏子分类
    if (sidebar.scrollable && !ctx.should_stop()) {
        int sidebar_stuck = 0;
        for (int scroll_i = 0; scroll_i < kMaxSidebarScrolls && !ctx.should_stop(); ++scroll_i) {
            auto before = ctx.frames->capture();
            if (!before.ok() || before.value.empty()) break;

            const int swipe_from_y = sidebar.y1 - static_cast<int>(std::lround(60.0 * s));
            const int swipe_to_y = std::max(sidebar.y0 + static_cast<int>(std::lround(70.0 * s)),
                                            swipe_from_y - static_cast<int>(std::lround(220.0 * s)));
            (void)ctx.touch->swipe(sidebar.cx, swipe_from_y, sidebar.cx, swipe_to_y, 650);
            ctx.clock->sleep_s(0.55);

            auto after = ctx.frames->capture();
            if (!after.ok() || after.value.empty()) break;
            const double delta = sidebar_strip_delta(before.value.view(), after.value.view(), sidebar, *ctx.mapper);
            if (delta < kSidebarDeltaThreshold) {
                if (++sidebar_stuck >= 2) break;
                continue;
            }
            sidebar_stuck = 0;

            bool found_new = false;
            for (int y : build_slot_ys(first_y)) {
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(sidebar.cx, y);
                ctx.clock->sleep_s(0.45);
                if (process_current_sub()) {
                    found_new = true;
                }
            }
            if (!found_new) {
                if (++sidebar_stuck >= 2) break;
            }
        }
    }
}

} // namespace

std::string normalize_album_ocr_name(std::string_view raw, std::string_view category) {
    std::string out(raw);
    auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!out.empty() && is_ws(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
    while (!out.empty() && is_ws(static_cast<unsigned char>(out.back()))) out.pop_back();
    if (out.empty()) return out;

    // 复用 zh_text 繁简归一 + 本文件 CJK 折叠（避免维护重复映射表）
    out = fold_trad_to_simp_cjk(to_simplified(out));

    // 鱼类常见 OCR 形近误识精确别名（上游 #751 实测样例）
    if (category.empty() || category == "fish") {
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 5> kFishAliases = {{
            {"银鮸", "银鲢"},
            {"赤礅", "赤鱄"},
            {"彩虹鮸", "彩虹鱼"},
            {"黑珍珠鯛", "黑珍珠鲷"},
            {"銀鰱", "银鲢"},
        }};
        for (const auto& [alias, canonical] : kFishAliases) {
            if (out == alias) {
                return std::string(canonical);
            }
        }
    }
    return out;
}

bool album_header_matches_local_count(std::string_view header_text, const AlbumLocalCount& local) {
    if (local.total <= 0 || local.owned < 0 || local.owned > local.total) {
        return false;
    }
    // 严格扫描全部 "<digits> / <digits>" 对：若出现多组或与本地 owned/total 任一不一致，绝不跳过。
    std::vector<std::pair<int, int>> pairs;
    std::size_t i = 0;
    const std::size_t n = header_text.size();
    while (i < n) {
        if (!std::isdigit(static_cast<unsigned char>(header_text[i]))) {
            ++i;
            continue;
        }
        std::size_t j = i;
        int lhs = 0;
        while (j < n && std::isdigit(static_cast<unsigned char>(header_text[j]))) {
            lhs = lhs * 10 + (header_text[j] - '0');
            ++j;
        }
        std::size_t k = j;
        while (k < n && std::isspace(static_cast<unsigned char>(header_text[k]))) ++k;
        if (k < n && header_text[k] == '/') {
            ++k;
            while (k < n && std::isspace(static_cast<unsigned char>(header_text[k]))) ++k;
            if (k < n && std::isdigit(static_cast<unsigned char>(header_text[k]))) {
                int rhs = 0;
                while (k < n && std::isdigit(static_cast<unsigned char>(header_text[k]))) {
                    rhs = rhs * 10 + (header_text[k] - '0');
                    ++k;
                }
                pairs.emplace_back(lhs, rhs);
                i = k;
                continue;
            }
        }
        i = j;
    }
    return pairs.size() == 1 && pairs[0].first == local.owned && pairs[0].second == local.total;
}

AlbumSyncConfig AlbumSyncConfig::from_json(std::string_view json_text) {
    AlbumSyncConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& root = parsed.value;

    if (const auto* sp = root.find("speed"); sp && sp->is_number()) {
        cfg.speed = std::clamp(static_cast<int>(std::lround(sp->as_double())), 0, 3);
    }
    if (const auto* mp = root.find("max_pages_per_category"); mp && mp->is_number()) {
        cfg.max_pages_per_category = std::clamp(static_cast<int>(std::lround(mp->as_double())), 1, 120);
    }
    if (const auto* br = root.find("boundary_repeats"); br && br->is_number()) {
        cfg.boundary_repeats = std::clamp(static_cast<int>(std::lround(br->as_double())), 1, 5);
    }
    if (const auto* ov = root.find("overwrite"); ov && ov->is_bool()) {
        cfg.overwrite = ov->as_bool();
    }
    if (const auto* rc = root.find("resume_category"); rc && rc->is_string()) {
        if (const auto canon = canonical_category_key(rc->as_string()); !canon.empty()) {
            cfg.resume_category = canon;
        }
    }
    if (const auto* rp = root.find("resume_page"); rp && rp->is_number()) {
        cfg.resume_page = std::max(0, static_cast<int>(std::lround(rp->as_double())));
    }
    if (const auto* ve = root.find("verify_entry"); ve && ve->is_bool()) {
        cfg.verify_entry = ve->as_bool();
    }

    auto append_token = [](std::vector<std::string>& out, std::string_view token) {
        if (token == "all") {
            for (const char* c : {"fish", "insect", "shore", "plant", "furniture", "clothing", "dish", "misc"}) {
                out.emplace_back(c);
            }
        } else if (token == "creature") {
            for (const char* c : {"fish", "insect", "shore"}) {
                out.emplace_back(c);
            }
        } else if (const auto canon = canonical_category_key(token); !canon.empty()) {
            out.emplace_back(canon);
        }
    };

    const auto* cats = root.find("categories");
    if (!cats) cats = root.find("creature_tabs");
    if (cats) {
        std::vector<std::string> picked;
        if (cats->is_array()) {
            for (const auto& el : cats->as_array()) {
                if (el.is_string()) {
                    append_token(picked, el.as_string());
                }
            }
        } else if (cats->is_string()) {
            const std::string& raw = cats->as_string();
            if (!raw.empty()) {
                std::size_t start = 0;
                while (start <= raw.size()) {
                    const std::size_t comma = raw.find(',', start);
                    const std::string token = (comma == std::string::npos)
                                                  ? raw.substr(start)
                                                  : raw.substr(start, comma - start);
                    append_token(picked, token);
                    if (comma == std::string::npos) break;
                    start = comma + 1;
                }
            }
        }
        if (!picked.empty()) {
            // 去重保序
            std::vector<std::string> dedup;
            std::unordered_set<std::string> seen;
            for (auto& c : picked) {
                if (seen.insert(c).second) dedup.push_back(std::move(c));
            }
            cfg.categories = std::move(dedup);
        }
    }
    if (const auto* cc = root.find("creature_counts"); cc && cc->is_object()) {
        for (const auto& [k, v] : cc->as_object()) {
            const auto canon = canonical_category_key(k);
            if (canon.empty() || !v.is_object()) continue;
            const auto* owned = v.find("owned");
            const auto* total = v.find("total");
            if (owned && owned->is_number() && total && total->is_number()) {
                cfg.local_counts[canon] = AlbumLocalCount{
                    static_cast<int>(std::lround(owned->as_double())),
                    static_cast<int>(std::lround(total->as_double())),
                };
            }
        }
    }
    return cfg;
}

Point album_category_tab_point(const CoordMapper& mapper, std::string_view category) {
    // 移动端实机测绘左侧竖排胶囊图标栏（TopLeft 锚定）：
    // 水生(76, 144) / 陆地(76, 218) / 海岸(76, 292)
    double dy = 218.0;
    if (category == "fish") dy = 144.0;
    else if (category == "shore") dy = 292.0;
    return mapper.map_point(PointSpec{Anchor::TopLeft, 76.0, dy});
}

Point album_major_card_point(const CoordMapper& mapper, std::string_view major_category) {
    // 1280x720 万象收藏主桌 6 大分类入口锚点（Center 锚定，适配各宽高比）
    if (major_category == "plant") return mapper.map_point(PointSpec{Anchor::Center, -45.0, -185.0});
    if (major_category == "misc") return mapper.map_point(PointSpec{Anchor::Center, 510.0, -175.0});
    if (major_category == "furniture") return mapper.map_point(PointSpec{Anchor::Center, -465.0, 135.0});
    if (major_category == "clothing") return mapper.map_point(PointSpec{Anchor::Center, 335.0, 25.0});
    if (major_category == "dish") return mapper.map_point(PointSpec{Anchor::Center, 485.0, 250.0});
    return album_creature_card_point(mapper);
}

Point album_back_button_point(const CoordMapper& mapper) {
    // 1280x720 图鉴页右上角弯箭头返回钮 (1224, 46)
    return mapper.map_point(PointSpec{Anchor::TopRight, -56.0, 46.0});
}

Rect album_grid_ocr_roi(const CoordMapper& mapper) {
    // 1280x720 网格内容区 (125, 95, 1070, 525)，避开左侧竖排分类胶囊(x=40..112)与底栏(y>=620)
    return mapper.map_roi(RoiSpec{Anchor::Center, -515.0, -265.0, 1070.0, 525.0})
        .clamped(mapper.frame_width(), mapper.frame_height());
}

Point album_reward_dismiss_point(const CoordMapper& mapper) {
    return mapper.map_point(PointSpec{Anchor::BottomCenter, 0.0, -64.0});
}

Point album_creature_card_point(const CoordMapper& mapper) {
    // 1280x720 万象收藏主桌「生物」入口卡片中心 (590, 545)
    return mapper.map_point(PointSpec{Anchor::Center, -50.0, 185.0});
}

std::pair<Point, Point> album_swipe_down_points(const CoordMapper& mapper, double dist_720) {
    const Point from_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 90.0});
    const Point to_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 90.0 - dist_720});
    return {from_pt, to_pt};
}

std::pair<Point, Point> album_scroll_top_points(const CoordMapper& mapper) {
    const Point from_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, -210.0});
    const Point to_pt = mapper.map_point(PointSpec{Anchor::Center, 170.0, 240.0});
    return {from_pt, to_pt};
}

double album_grid_frame_delta(const ImageView& prev_bgr, const ImageView& curr_bgr) {
    if (prev_bgr.empty() || curr_bgr.empty()) return 255.0;
    if (prev_bgr.width() != curr_bgr.width() || prev_bgr.height() != curr_bgr.height()) return 255.0;
    if (prev_bgr.channels() < 3 || curr_bgr.channels() < 3) return 255.0;

    const int w = prev_bgr.width();
    const int h = prev_bgr.height();
    const int x0 = std::clamp(w * 12 / 100, 0, w - 1);
    const int x1 = std::clamp(w * 90 / 100, x0 + 1, w);
    const int y0 = std::clamp(h * 14 / 100, 0, h - 1);
    const int y1 = std::clamp(h * 84 / 100, y0 + 1, h);

    double sum = 0.0;
    int count = 0;
    for (int y = y0; y < y1; y += 6) {
        for (int x = x0; x < x1; x += 6) {
            const auto* p1 = prev_bgr.ptr(x, y);
            const auto* p2 = curr_bgr.ptr(x, y);
            sum += std::abs(static_cast<int>(p1[1]) - static_cast<int>(p2[1]));
            ++count;
        }
    }
    return (count > 0) ? (sum / count) : 255.0;
}

bool is_album_card_unlocked_color(const ImageView& frame_bgr,
                                  const Rect& text_box,
                                  const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || text_box.empty()) return false;
    const double s = mapper.scale();
    const int cx = text_box.x + text_box.w / 2;
    const int half_w = std::max(16, static_cast<int>(std::lround(72.0 * s)));
    // 顶部橙色标题横幅覆盖 y < 106*s；禁止采样框越界进入顶栏，避免滚动时顶部半截未解锁卡片被误判为彩色。
    const int header_floor_y = std::clamp(static_cast<int>(std::lround(106.0 * s)), 0, frame_bgr.height() - 1);
    const int raw_y0 = text_box.y - static_cast<int>(std::lround(140.0 * s));
    const int y0 = std::clamp(std::max(raw_y0, header_floor_y), 0, frame_bgr.height() - 1);
    int raw_y1 = text_box.y - static_cast<int>(std::lround(16.0 * s));
    // 左下角「收集度」橙色徽章位于 x < 310*s, y > 582*s，同样避开以免误采背景彩色
    if (cx < static_cast<int>(std::lround(310.0 * s))) {
        raw_y1 = std::min(raw_y1, static_cast<int>(std::lround(582.0 * s)));
    }
    const int y1 = std::clamp(raw_y1, y0, frame_bgr.height());
    const int x0 = std::clamp(cx - half_w, 0, frame_bgr.width() - 1);
    const int x1 = std::clamp(cx + half_w, x0 + 1, frame_bgr.width());
    // 若卡片图标大部分已被顶栏遮挡（可见高度不足 48*s），跳过该半截行（相邻页已有完整视图）
    const int min_visible_h = std::max(12, static_cast<int>(std::lround(48.0 * s)));
    if (x1 - x0 < 12 || y1 - y0 < min_visible_h) return false;

    int total = 0;
    int colorful = 0;
    for (int y = y0; y < y1; y += 2) {
        for (int x = x0; x < x1; x += 2) {
            const auto* p = frame_bgr.ptr(x, y);
            const int peak = std::max({p[0], p[1], p[2]});
            const int low = std::min({p[0], p[1], p[2]});
            if (peak - low >= 45) {
                ++colorful;
            }
            ++total;
        }
    }
    // 实机测绘（避开顶栏后）：未解锁黑白家具 f45 = 0.000，已解锁彩色家具 f45 = 0.254..0.406；阈值 2.0% 留足淡色余量。
    return total > 0 && static_cast<double>(colorful) / static_cast<double>(total) >= 0.020;
}

AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog) {
    AlbumSyncResult res{};
    if (ctx.frames == nullptr || ctx.ocr == nullptr || ctx.mapper == nullptr ||
        ctx.touch == nullptr || ctx.clock == nullptr) {
        res.message = "图鉴同步上下文不完整";
        return res;
    }

    HarvestCatalog local_catalog;
    const HarvestCatalog* catalog = injected_catalog;
    if (catalog == nullptr && ctx.resolver != nullptr) {
        if (local_catalog.load_default(*ctx.resolver).ok() && !local_catalog.empty()) {
            catalog = &local_catalog;
        }
    }

    int current_speed = std::clamp(cfg.speed, 0, 3);
    std::unordered_set<std::string> seen_names;
    bool skipping_resume = !cfg.resume_category.empty();
    std::string active_major;
    std::vector<std::string> scanned_creature_cats;

    for (const std::string& cat : cfg.categories) {
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        if (skipping_resume) {
            if (cat == cfg.resume_category) {
                skipping_resume = false;
            } else {
                continue;
            }
        }

        const std::string target_major = major_for_category(cat);
        if (active_major != target_major) {
            if (cfg.verify_entry) {
                if (!ensure_major_album_page(ctx, target_major)) {
                    if (res.categories_scanned == 0) {
                        res.ok = false;
                        res.message = "未能进入万象收藏-" + std::string(major_header_keyword(target_major)) +
                                      "图鉴页，请确认已处于主世界或万象收藏界面";
                        return res;
                    }
                    detail::emit_warn(ctx, "图鉴同步：未能切入大类「" + target_major + "」，跳过");
                    continue;
                }
            }
            active_major = target_major;
        }

        if (is_extended_major_category(cat)) {
            ++res.categories_scanned;
            res.scanned_categories.push_back(cat);
            scan_extended_major_category(ctx, cfg, cat, current_speed, res);
            continue;
        }

        // 生物大类（水生 / 陆地 / 海岸）：点击左侧竖排胶囊图标栏并复核标题
        if (!select_creature_sub_category(ctx, cat, res)) {
            detail::emit_warn(ctx, "图鉴同步：生物子分类「" + cat + "」标题复核未命中，继续尝试扫描");
        }
        // 对齐上游 #752：非覆盖模式下若顶栏进度 owned/total 唯一且精确匹配本地缓存，跳过重扫该分类。
        if (!cfg.overwrite) {
            if (const auto it = cfg.local_counts.find(cat); it != cfg.local_counts.end()) {
                if (auto hdr_cap = ctx.frames->capture(); hdr_cap.ok() && !hdr_cap.value.empty()) {
                    const Rect header_roi = detail::map_720(*ctx.mapper, 70, 15, 760, 75);
                    const auto hdr_hits = ctx.ocr->recognize(hdr_cap.value.view(), header_roi);
                    std::string header_joined;
                    for (const auto& hh : hdr_hits) {
                        if (!header_joined.empty()) header_joined.push_back(' ');
                        header_joined += hh.text;
                    }
                    if (album_header_matches_local_count(header_joined, it->second)) {
                        res.skipped_categories.push_back(cat);
                        res.skipped_counts[cat] = it->second.owned;
                        emit_album_skipped(ctx, cat, it->second.owned);
                        continue;
                    }
                }
            }
        }
        ++res.categories_scanned;
        res.scanned_categories.push_back(cat);
        scanned_creature_cats.push_back(cat);

        scroll_category_to_top(ctx);

        Image prev_frame;
        int stable_streak = 0;

        for (int page = 0; page < cfg.max_pages_per_category; ++page) {
            if (ctx.should_stop()) {
                res.stopped = true;
                break;
            }

            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                res.message = "截屏失败";
                return res;
            }
            const ImageView fv = cap.value.view();
            const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
            const auto hits = ctx.ocr->recognize(fv, grid_roi);

            if (has_reward_popup_text(hits)) {
                const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
                (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
                ++res.popups_dismissed;
                ctx.clock->sleep_s(0.35);
                continue;
            }

            std::vector<std::string> page_names;
            const bool should_record = !(cat == cfg.resume_category && page < cfg.resume_page);
            if (should_record) {
                for (const auto& h : hits) {
                    if (h.text.empty() || h.score < kMinNameOcrScore) continue;
                    const std::string normalized = normalize_album_ocr_name(h.text, cat);
                    std::string resolved;
                    if (catalog != nullptr && !catalog->empty()) {
                        resolved = match_album_species(*catalog, normalized, cat);
                        if (resolved.empty() && normalized != h.text) {
                            resolved = match_album_species(*catalog, h.text, cat);
                        }
                        if (resolved.empty() && !normalized.empty()) {
                            res.unmatched_names.push_back(normalized);
                        }
                    } else {
                        resolved = normalized;
                    }
                    if (!resolved.empty() && seen_names.insert(resolved).second) {
                        page_names.push_back(resolved);
                        res.collected_names.push_back(resolved);
                    }
                }
                emit_album_progress(ctx, cat, page, page_names);
                ++res.pages_scanned;
            }

            if (!prev_frame.empty()) {
                const double delta = album_grid_frame_delta(prev_frame.view(), fv);
                if (delta < kStableDeltaThreshold) {
                    ++stable_streak;
                    if (stable_streak >= cfg.boundary_repeats) {
                        break;
                    }
                } else {
                    stable_streak = 0;
                }
            }
            prev_frame = std::move(cap.value);

            const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
            const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
            (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
            (void)wait_until_grid_settled(ctx, prof.settle_s, current_speed);
        }
    }

    if (!res.stopped) {
        if (!scanned_creature_cats.empty() || !res.collected_names.empty() || !res.skipped_categories.empty()) {
            emit_album_done(ctx, res.collected_names, scanned_creature_cats, res.skipped_categories,
                            res.unmatched_names, cfg.overwrite);
        }
        res.ok = true;
        res.message = "图鉴同步完成（分类 " + std::to_string(res.categories_scanned) +
                      "，翻页 " + std::to_string(res.pages_scanned) +
                      "，生物匹配 " + std::to_string(res.collected_names.size()) + " 种）";
    } else {
        res.ok = false;
        res.message = "图鉴同步已手动停止（已保存断点进度，累计 " +
                      std::to_string(res.collected_names.size()) + " 种）";
    }
    return res;
}

} // namespace petit
