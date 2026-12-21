#include "album_sync_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "petit/json_lite.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace album_sync_detail {

namespace {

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

}  // namespace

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
    return mapper.map_roi(RoiSpec{Anchor::TopLeft, 70.0, 10.0, 320.0, 82.0})
        .clamped(mapper.frame_width(), mapper.frame_height());
}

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

void emit_album_skipped(TaskContext& ctx, std::string_view category, int owned) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_skipped"));
    obj.set("category", std::string(category));
    obj.set("owned", static_cast<double>(owned));
    ctx.emit_log(std::string("@@PETIT:METRIC@@ ") + obj.dump());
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

}  // namespace album_sync_detail

std::string normalize_album_ocr_name(std::string_view raw, std::string_view category) {
    std::string out(raw);
    auto is_ws = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!out.empty() && is_ws(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
    while (!out.empty() && is_ws(static_cast<unsigned char>(out.back()))) out.pop_back();
    if (out.empty()) return out;

    out = album_sync_detail::fold_trad_to_simp_cjk(to_simplified(out));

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
        if (const auto canon = album_sync_detail::canonical_category_key(rc->as_string()); !canon.empty()) {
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
        } else if (const auto canon = album_sync_detail::canonical_category_key(token); !canon.empty()) {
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
            const auto canon = album_sync_detail::canonical_category_key(k);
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
    double dy = 218.0;
    if (category == "fish") dy = 144.0;
    else if (category == "shore") dy = 292.0;
    return mapper.map_point(PointSpec{Anchor::TopLeft, 76.0, dy});
}

Point album_major_card_point(const CoordMapper& mapper, std::string_view major_category) {
    if (major_category == "plant") return mapper.map_point(PointSpec{Anchor::Center, -45.0, -185.0});
    if (major_category == "misc") return mapper.map_point(PointSpec{Anchor::Center, 510.0, -175.0});
    if (major_category == "furniture") return mapper.map_point(PointSpec{Anchor::Center, -465.0, 135.0});
    if (major_category == "clothing") return mapper.map_point(PointSpec{Anchor::Center, 335.0, 25.0});
    if (major_category == "dish") return mapper.map_point(PointSpec{Anchor::Center, 485.0, 250.0});
    return album_creature_card_point(mapper);
}

Point album_back_button_point(const CoordMapper& mapper) {
    return mapper.map_point(PointSpec{Anchor::TopRight, -56.0, 46.0});
}

Rect album_grid_ocr_roi(const CoordMapper& mapper) {
    return mapper.map_roi(RoiSpec{Anchor::Center, -515.0, -265.0, 1070.0, 525.0})
        .clamped(mapper.frame_width(), mapper.frame_height());
}

Point album_reward_dismiss_point(const CoordMapper& mapper) {
    return mapper.map_point(PointSpec{Anchor::BottomCenter, 0.0, -64.0});
}

Point album_creature_card_point(const CoordMapper& mapper) {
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
    // 顶部橙色标题横幅覆盖 y < 106*s；禁止采样框越界进入顶栏。
    const int header_floor_y = std::clamp(static_cast<int>(std::lround(106.0 * s)), 0, frame_bgr.height() - 1);
    const int raw_y0 = text_box.y - static_cast<int>(std::lround(140.0 * s));
    const int y0 = std::clamp(std::max(raw_y0, header_floor_y), 0, frame_bgr.height() - 1);
    int raw_y1 = text_box.y - static_cast<int>(std::lround(16.0 * s));
    // 避开左下角「收集度」橙色徽章区域 (x < 310*s, y > 582*s)。
    if (cx < static_cast<int>(std::lround(310.0 * s))) {
        raw_y1 = std::min(raw_y1, static_cast<int>(std::lround(582.0 * s)));
    }
    const int y1 = std::clamp(raw_y1, y0, frame_bgr.height());
    const int x0 = std::clamp(cx - half_w, 0, frame_bgr.width() - 1);
    const int x1 = std::clamp(cx + half_w, x0 + 1, frame_bgr.width());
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
    return total > 0 && static_cast<double>(colorful) / static_cast<double>(total) >= 0.020;
}

}  // namespace petit
