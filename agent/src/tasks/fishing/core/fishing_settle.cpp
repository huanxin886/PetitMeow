#include "fishing_core.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/utf8.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/resource_resolver.hpp"

namespace petit::detail {

double score_catch_toast_visual(const ImageView& fv, const CoordMapper& mapper) {
    return fishing_core::score_catch_toast_frame(fv, mapper);
}

std::shared_ptr<const HarvestCatalog> resolve_fishing_harvest_catalog(const ResourceResolver* resolver) {
    if (resolver == nullptr) {
        return nullptr;
    }
    const auto cat_path = resolver->resolve_data("harvest_catalog.json");
    if (!cat_path.has_value()) {
        return nullptr;
    }
    const auto rec_path = resolver->resolve_data("cuisine_recipes.json");
    std::string cache_key = cat_path->string();
    cache_key.push_back('|');
    if (rec_path.has_value()) {
        cache_key += rec_path->string();
    }

    static std::mutex s_mu;
    static std::unordered_map<std::string, std::shared_ptr<const HarvestCatalog>> s_cache;
    {
        std::lock_guard<std::mutex> lk(s_mu);
        if (const auto it = s_cache.find(cache_key); it != s_cache.end()) {
            return it->second;
        }
    }

    auto loaded = std::make_shared<HarvestCatalog>();
    if (!loaded->load_default(*resolver).ok() || loaded->empty()) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(s_mu);
    auto [it, inserted] = s_cache.emplace(std::move(cache_key), std::move(loaded));
    return it->second;
}

namespace {

// 构造左侧渔获吐司宽区 ROI：向上扩展 1 槽高度以兼容多条吐司叠层与焕彩标签，
// 底边严格对齐 primary_roi.bottom()，防止向下侵入左下角联机玩家捕获播报区。
Rect make_catch_toast_wide_roi(const Rect& primary_roi) noexcept {
    const int top = std::max(0, primary_roi.y - primary_roi.h);
    const int bottom = primary_roi.y + primary_roi.h;
    return Rect{
        std::max(0, primary_roi.x - primary_roi.w / 6),
        top,
        primary_roi.w + primary_roi.w / 3,
        std::max(0, bottom - top),
    };
}

bool contains_whole_ascii_word(std::string_view lower_text, std::string_view word) noexcept {
    std::size_t pos = 0;
    while ((pos = lower_text.find(word, pos)) != std::string_view::npos) {
        const bool left_ok = (pos == 0) || !std::isalnum(static_cast<unsigned char>(lower_text[pos - 1]));
        const std::size_t end = pos + word.size();
        const bool right_ok = (end >= lower_text.size()) || !std::isalnum(static_cast<unsigned char>(lower_text[end]));
        if (left_ok && right_ok) {
            return true;
        }
        pos += word.size();
    }
    return false;
}

bool is_pure_qty_subline(std::string_view raw) {
    const std::string t = common::trim_ascii(raw);
    if (t.empty()) return false;
    if (HarvestToastOcr::is_trailing_qty_text(t)) return true;
    std::size_t i = 0;
    while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
    if (i == 0) return false;
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) ++i;
    const std::string_view unit(t.data() + i, t.size() - i);
    static constexpr std::array<std::string_view, 5> kQtyUnits = {"条", "尾", "个", "只", "份"};
    for (std::string_view u : kQtyUnits) {
        if (unit == u) return true;
    }
    return false;
}

bool has_numeric_measurement_unit(std::string_view lower_trimmed) noexcept {
    static constexpr std::array<std::string_view, 5> kAsciiUnits = {"cm", "mm", "kg", "m", "g"};
    static constexpr std::array<std::string_view, 7> kCjkUnits = {"厘米", "毫米", "千克", "克", "斤", "两", "米"};
    const std::size_t n = lower_trimmed.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(lower_trimmed[i]))) continue;
        std::size_t j = i;
        while (j < n && (std::isdigit(static_cast<unsigned char>(lower_trimmed[j])) || lower_trimmed[j] == '.')) {
            ++j;
        }
        while (j < n && (lower_trimmed[j] == ' ' || lower_trimmed[j] == '\t')) {
            ++j;
        }
        const std::string_view tail = lower_trimmed.substr(j);
        for (std::string_view u : kAsciiUnits) {
            if (common::starts_with(tail, u)) {
                const bool boundary =
                    (tail.size() == u.size()) || !std::isalpha(static_cast<unsigned char>(tail[u.size()]));
                if (boundary) return true;
            }
        }
        for (std::string_view u : kCjkUnits) {
            if (common::starts_with(tail, u)) {
                return true;
            }
        }
        i = (j > i) ? (j - 1) : i;
    }
    return false;
}

bool has_star_or_quality_cue(std::string_view raw, std::string_view lower_trimmed) noexcept {
    if (raw.find("★") != std::string_view::npos || raw.find("☆") != std::string_view::npos ||
        raw.find("⭐") != std::string_view::npos) {
        return true;
    }
    static constexpr std::array<std::string_view, 12> kQualityMarkers = {
        "星级", "金冠", "银冠", "皇冠", "王冠", "品质",
        "金色品质", "紫色品质", "稀有", "传说", "史诗", "star",
    };
    for (std::string_view mk : kQualityMarkers) {
        if (mk == "star") {
            if (contains_whole_ascii_word(lower_trimmed, mk)) return true;
        } else if (raw.find(mk) != std::string_view::npos) {
            return true;
        }
    }
    // 仅匹配“数字/中文数字 + 星”（如 3星 / 五星），避免含“星”字的玩家昵称（如“星海小橘”）被误判为星级。
    static constexpr std::array<std::string_view, 10> kStarNums = {
        "1星", "2星", "3星", "4星", "5星", "一星", "二星", "三星", "四星", "五星",
    };
    for (std::string_view sn : kStarNums) {
        if (raw.find(sn) != std::string_view::npos) return true;
    }
    const std::size_t n = lower_trimmed.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (lower_trimmed[i] < '1' || lower_trimmed[i] > '5') continue;
        std::size_t j = i + 1;
        while (j < n && (lower_trimmed[j] == ' ' || lower_trimmed[j] == '\t')) ++j;
        if (common::starts_with(lower_trimmed.substr(j), "星")) {
            return true;
        }
    }
    return false;
}

bool looks_like_aquatic_fish_suffix(std::string_view norm) noexcept;

bool is_pure_new_catch_badge_line(std::string_view trimmed) {
    std::string rem(trimmed);
    static constexpr std::array<std::string_view, 12> kNewBadgeTokens = {
        "首次捕获", "首次获得", "新图鉴", "新圖鑑", "新发现", "新發現",
        "新纪录", "新记录", "新紀錄", "已收录", "已收錄", "图鉴",
    };
    for (std::string_view tk : kNewBadgeTokens) {
        std::size_t pos = 0;
        while ((pos = rem.find(tk, pos)) != std::string::npos) {
            rem.erase(pos, tk.size());
        }
    }
    const std::string lower = common::to_lower_ascii(rem);
    std::string ascii_clean;
    ascii_clean.reserve(lower.size());
    for (std::size_t i = 0; i < lower.size();) {
        if (common::starts_with(std::string_view(lower).substr(i), "new record")) {
            i += 10;
            continue;
        }
        if (common::starts_with(std::string_view(lower).substr(i), "new") &&
            (i == 0 || !std::isalnum(static_cast<unsigned char>(lower[i - 1]))) &&
            (i + 3 >= lower.size() || !std::isalnum(static_cast<unsigned char>(lower[i + 3])))) {
            i += 3;
            continue;
        }
        ascii_clean.push_back(lower[i]);
        ++i;
    }
    static constexpr std::array<std::string_view, 10> kPuncts = {
        "【", "】", "「", "」", "《", "》", "！", "·", "：", " ",
    };
    for (std::string_view p : kPuncts) {
        std::size_t pos = 0;
        while ((pos = ascii_clean.find(p, pos)) != std::string::npos) {
            ascii_clean.erase(pos, p.size());
        }
    }
    std::string leftover;
    for (char c : ascii_clean) {
        if (c == '[' || c == ']' || c == '(' || c == ')' || c == '!' || c == ':' || c == '-' ||
            c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        leftover.push_back(c);
    }
    return leftover.empty();
}

// 判断某行是否属于“纯属性/纯标签”合法渔获副行（尺寸/重量/星级/品质/数量/新图鉴/焕彩），
// 严防将含物种名的复合主行（如「【焕彩】红月雷龙」「新图鉴 虹鳟鱼」「巨型黃貂魚」）误判为纯属性副行。
bool is_benign_catch_toast_subline(std::string_view raw, const HarvestCatalog* catalog = nullptr) {
    const std::string trimmed = common::trim_ascii(raw);
    if (trimmed.empty()) return false;
    if (is_pure_qty_subline(trimmed)) return true;

    if (catalog != nullptr && !catalog->empty()) {
        const HarvestMatchResult m = catalog->match(trimmed);
        if (m.matched) return false;
    }

    if (HarvestToastOcr::is_radiant_text(trimmed) || is_radiant_catch_text({trimmed})) {
        const CatchOcrInfo parsed = extract_catch_info({trimmed}, /*dialogue_only=*/false);
        return !parsed.name.has_value();
    }
    if (HarvestToastOcr::is_new_catch_text(trimmed) || has_new_catch_cue_text({trimmed})) {
        return is_pure_new_catch_badge_line(trimmed);
    }

    static constexpr std::array<std::string_view, 14> kAttrLabels = {
        "新纪录", "新记录", "新发现", "已收录", "图鉴",
        "体长", "尺寸", "重量", "长度",
        "特大", "超大", "大号", "巨型", "迷你",
    };
    for (std::string_view lbl : kAttrLabels) {
        if (trimmed.find(lbl) != std::string_view::npos) {
            // 仅当整行不含水生物种词根时视为纯属性副行，避免无图鉴下将「巨型黃貂魚」等误当副行。
            if (looks_like_aquatic_fish_suffix(HarvestCatalog::normalize_lookup_text(trimmed))) {
                return false;
            }
            return true;
        }
    }
    const std::string lower = common::to_lower_ascii(trimmed);
    if (contains_whole_ascii_word(lower, "new") || lower.find("new record") != std::string::npos) {
        return is_pure_new_catch_badge_line(trimmed);
    }
    if (has_numeric_measurement_unit(lower)) return true;
    if (has_star_or_quality_cue(trimmed, lower)) return true;
    return false;
}

bool row_has_self_catch_verb(std::string_view raw) noexcept {
    static constexpr std::array<std::string_view, 6> kSelfVerbs = {
        "钓到", "钓上", "捕获", "获得", "拾取", "恭喜",
    };
    for (std::string_view v : kSelfVerbs) {
        if (raw.find(v) != std::string_view::npos) return true;
    }
    const std::string_view plus_utf8 = "＋";
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::size_t after = std::string_view::npos;
        if (raw[i] == '+') {
            after = i + 1;
        } else if (common::starts_with(raw.substr(i), plus_utf8)) {
            after = i + plus_utf8.size();
        }
        if (after != std::string_view::npos) {
            while (after < raw.size() && (raw[after] == ' ' || raw[after] == '\t')) ++after;
            if (after < raw.size() && std::isdigit(static_cast<unsigned char>(raw[after]))) {
                return true;
            }
        }
    }
    return false;
}

bool looks_like_aquatic_fish_suffix(std::string_view norm) noexcept {
    static constexpr std::array<std::string_view, 21> kFishTokens = {
        "鱼", "魚", "鳗", "鰻", "鲨", "鳐", "魟", "鲤", "鲫", "鲈", "鳟", "鲑",
        "豚", "鲀", "鲷", "鲭", "鳕", "鲳", "鲶", "鳅", "鳜",
    };
    for (std::string_view tk : kFishTokens) {
        if (norm.find(tk) != std::string_view::npos) return true;
    }
    return false;
}

bool species_exact_norm_match(const HarvestSpecies& sp, std::string_view norm) {
    if (HarvestCatalog::normalize_lookup_text(sp.name) == norm) return true;
    if (!sp.name_tw.empty() && HarvestCatalog::normalize_lookup_text(sp.name_tw) == norm) return true;
    if (!sp.name_en.empty() && HarvestCatalog::normalize_lookup_text(sp.name_en) == norm) return true;
    for (const auto& alias : sp.aliases) {
        if (HarvestCatalog::normalize_lookup_text(alias) == norm) return true;
    }
    return false;
}

// 钓鱼结算物种大类守卫：明确属于图鉴昆虫/赶海生物或已知非生物作物/料理时拒收，
// 未入库新鱼种（如「星海新斑鱼」）与已知 fish 类一律放行。
bool is_rejected_non_fish_catch_name(std::string_view candidate_name, const HarvestCatalog* catalog) {
    if (candidate_name.empty() || catalog == nullptr || catalog->empty()) {
        return false;
    }
    const std::string norm = HarvestCatalog::normalize_lookup_text(candidate_name);
    if (norm.empty()) {
        return false;
    }
    if (catalog->is_known_non_creature(norm)) {
        return true;
    }
    const HarvestMatchResult m = catalog->match(candidate_name);
    if (!m.matched || m.kind == "fish") {
        return false;
    }
    if (const HarvestSpecies* sp = catalog->find_by_id(m.id);
        sp != nullptr && species_exact_norm_match(*sp, norm)) {
        return true;
    }
    // 防误杀含鱼类词根的新鱼种；若不含鱼类词根但完整包含某已知非鱼类规范名，亦拒收。
    if (looks_like_aquatic_fish_suffix(norm)) {
        return false;
    }
    const std::string canonical_norm = HarvestCatalog::normalize_lookup_text(m.canonical_name);
    return common::utf8_codepoint_count(canonical_norm) >= 2u &&
           norm.find(canonical_norm) != std::string::npos;
}

struct ToastHitRow {
    int left = 0;
    int right = 0;
    int top = 0;
    int bottom = 0;
    int cy = 0;
    int max_bh = 0;
    double max_score = 0.0;
    bool has_valid_box = false;
    std::string joined_text;
    std::vector<OcrHit> hits;
};

struct ToastFilterResult {
    bool line_snap = false;
    bool saw_friend_toast = false;
    bool saw_non_fish_species = false;
    std::vector<ToastHitRow> kept_rows;
};

bool hit_in_strict_toast_roi(const OcrHit& hit, const Rect& roi) noexcept {
    return std::isfinite(hit.score) && hit.box.w >= 8 && hit.box.h >= 5 &&
           hit.box.x >= roi.x && hit.box.y >= roi.y &&
           hit.box.w <= roi.w && hit.box.h <= roi.h &&
           hit.box.x <= roi.right() - hit.box.w && hit.box.y <= roi.bottom() - hit.box.h;
}

// 对 catch_toast (!dialogue) 原始 OCR 命中统一执行：
// 1) 断线词与显式好友前缀快筛；
// 2) 按 10*scale 容差行聚类（保留低置信度 >=0.35 灰色副行用于双行结构检测）；
// 3) 剔除「无动词主行 + 下方紧凑玩家昵称副行」同岛联机播报双行槽位；
// 4) 剔除明确属于图鉴昆虫/赶海/非生物的行，保留合法玩家鱼获行（支持混合叠层中救回本人鱼获）。
ToastFilterResult filter_catch_toast_hits(const std::vector<OcrHit>& raw_hits,
                                          const Rect& roi,
                                          bool strict_pond,
                                          double scale,
                                          const HarvestCatalog* catalog) {
    ToastFilterResult res{};
    if (raw_hits.empty()) {
        return res;
    }

    // 1. 全量扫描断线词与显式好友/友邻前缀。
    std::vector<OcrHit> candidates;
    candidates.reserve(raw_hits.size());
    for (const auto& hit : raw_hits) {
        if (is_line_snap_texts({hit.text})) {
            res.line_snap = true;
            return res;
        }
        if (is_friend_catch_toast_text(hit.text)) {
            res.saw_friend_toast = true;
            return res;
        }
        const std::string trimmed = common::trim_ascii(hit.text);
        if (trimmed.empty()) continue;
        if (strict_pond) {
            // 保留 >=0.35 低分候选参与联机灰色副行检测，后续筛选合法行时再强制 >=0.65 主行门槛。
            if (!hit_in_strict_toast_roi(hit, roi) || hit.score < 0.35) continue;
        } else {
            if (std::isfinite(hit.score) && hit.score < 0.35) continue;
        }
        candidates.push_back(hit);
    }
    if (candidates.empty()) {
        return res;
    }

    // 2. 严格弱序排序 + 按 10*scale 行容差聚行，避免主行与下方 12..30px 玩家昵称副行被错并成同一行。
    const double s = std::max(0.25, scale);
    const int merge_tol = std::max(4, static_cast<int>(std::lround(10.0 * s)));
    auto y_mid = [](const OcrHit& h) noexcept {
        return h.box.y + h.box.h / 2;
    };
    std::stable_sort(candidates.begin(), candidates.end(), [&](const OcrHit& a, const OcrHit& b) {
        const int ya = y_mid(a);
        const int yb = y_mid(b);
        if (ya != yb) return ya < yb;
        return a.box.x < b.box.x;
    });

    std::vector<ToastHitRow> rows;
    std::size_t idx = 0;
    while (idx < candidates.size()) {
        const int anchor_y = y_mid(candidates[idx]);
        std::size_t end = idx + 1;
        while (end < candidates.size() && (y_mid(candidates[end]) - anchor_y) <= merge_tol) {
            ++end;
        }
        ToastHitRow row{};
        row.hits.assign(candidates.begin() + static_cast<std::ptrdiff_t>(idx),
                        candidates.begin() + static_cast<std::ptrdiff_t>(end));
        std::stable_sort(row.hits.begin(), row.hits.end(), [](const OcrHit& a, const OcrHit& b) {
            return a.box.x < b.box.x;
        });
        row.left = row.hits.front().box.x;
        row.right = row.hits.front().box.right();
        row.top = row.hits.front().box.y;
        row.bottom = row.hits.front().box.bottom();
        int cy_sum = 0;
        for (const auto& h : row.hits) {
            row.left = std::min(row.left, h.box.x);
            row.right = std::max(row.right, h.box.right());
            row.top = std::min(row.top, h.box.y);
            row.bottom = std::max(row.bottom, h.box.bottom());
            row.max_bh = std::max(row.max_bh, h.box.h);
            if (std::isfinite(h.score)) {
                row.max_score = std::max(row.max_score, h.score);
            }
            if (h.box.w > 0 && h.box.h > 0) {
                row.has_valid_box = true;
            }
            cy_sum += y_mid(h);
            const std::string t = common::trim_ascii(h.text);
            if (!t.empty()) {
                if (!row.joined_text.empty()) row.joined_text.push_back(' ');
                row.joined_text += t;
            }
        }
        row.cy = cy_sum / static_cast<int>(row.hits.size());
        rows.push_back(std::move(row));
        idx = end;
    }

    // 3. 识别并整槽剔除同岛联机玩家捕获播报（无自身动词主行 + 正下方紧凑堆叠的非属性副行）。
    std::vector<bool> skip_row(rows.size(), false);
    const double dy_min = 10.0 * s;
    const double dy_max = 32.0 * s;
    const double bx_tol = 40.0 * s;
    const int sub_bh_min = std::max(4, static_cast<int>(std::lround(6.0 * s)));
    const int sub_bh_pad = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const double main_min_score = strict_pond ? 0.65 : 0.50;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& main_row = rows[i];
        if (!main_row.has_valid_box || main_row.max_score < main_min_score) continue;
        if (row_has_self_catch_verb(main_row.joined_text)) continue;
        // 避免把「【焕彩】/新图鉴」等上方标签行误当主行而剔除其下方的合法鱼名。
        if (is_benign_catch_toast_subline(main_row.joined_text, catalog)) continue;

        const double max_gap = std::max(14.0 * s, static_cast<double>(main_row.max_bh) * 0.85);
        const int main_w = std::max(1, main_row.right - main_row.left);
        bool matched_friend_sub = false;
        for (std::size_t j = i + 1; j < rows.size(); ++j) {
            const auto& sub_row = rows[j];
            if (!sub_row.has_valid_box || sub_row.max_score < 0.35) continue;
            const double dy = static_cast<double>(sub_row.cy - main_row.cy);
            if (dy < dy_min) continue;
            if (dy > dy_max) break;
            const double gap = static_cast<double>(sub_row.top - main_row.bottom);
            if (gap < -4.0 * s || gap > max_gap) continue;
            if (sub_row.max_bh < sub_bh_min || sub_row.max_bh > main_row.max_bh + sub_bh_pad) continue;

            const int sub_w = std::max(1, sub_row.right - sub_row.left);
            const int overlap_x = std::min(main_row.right, sub_row.right) - std::max(main_row.left, sub_row.left);
            const bool aligned_x =
                (std::abs(sub_row.left - main_row.left) <= bx_tol) ||
                (overlap_x >= static_cast<int>(std::lround(std::min(main_w, sub_w) * 0.30)));
            if (!aligned_x) continue;

            if (row_has_self_catch_verb(sub_row.joined_text) ||
                is_benign_catch_toast_subline(sub_row.joined_text, catalog)) {
                continue;
            }
            skip_row[i] = true;
            skip_row[j] = true;
            matched_friend_sub = true;
        }
        if (matched_friend_sub) {
            res.saw_friend_toast = true;
        }
    }

    // 4. 过滤单行主行门槛，并对明确属于昆虫/赶海/非生物的行逐行拒收。
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (skip_row[i]) continue;
        ToastHitRow filtered = rows[i];
        if (strict_pond) {
            std::vector<OcrHit> kept_hits;
            kept_hits.reserve(filtered.hits.size());
            filtered.joined_text.clear();
            for (const auto& h : filtered.hits) {
                if (h.score < 0.65) continue;
                if (roi.w > 0 && roi.h > 0) {
                    if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) continue;
                    if (h.box.x - roi.x <= 4) continue;
                }
                const std::string t = common::trim_ascii(h.text);
                if (!t.empty()) {
                    if (!filtered.joined_text.empty()) filtered.joined_text.push_back(' ');
                    filtered.joined_text += t;
                }
                kept_hits.push_back(h);
            }
            if (kept_hits.empty()) continue;
            filtered.hits = std::move(kept_hits);
        }
        if (catalog != nullptr && !catalog->empty() && !is_benign_catch_toast_subline(filtered.joined_text, catalog)) {
            std::vector<std::string> row_texts;
            row_texts.reserve(filtered.hits.size());
            for (const auto& h : filtered.hits) {
                row_texts.push_back(h.text);
            }
            const CatchOcrInfo row_info = extract_catch_info(row_texts, /*dialogue_only=*/false);
            if (row_info.name.has_value() && is_rejected_non_fish_catch_name(*row_info.name, catalog)) {
                res.saw_non_fish_species = true;
                continue;
            }
        }
        res.kept_rows.push_back(std::move(filtered));
    }

    // 若整帧仅检出非水生/昆虫播报（例如灰色昵称过淡被漏检），同样阻断视觉吐司回退误判上鱼。
    if (res.kept_rows.empty() && res.saw_non_fish_species) {
        res.saw_friend_toast = true;
    }
    return res;
}

// 将 OCR 框按阅读顺序（同行按 x 从左到右，跨行按 y 从上到下）排序，
// 防止 MaaOcrProvider 按 score 降序排列导致彩色高亮拆框（如青色鱼名与棕色前文）语序颠倒。
void sort_ocr_hits_reading_order(std::vector<OcrHit>& hits) {
    if (hits.size() <= 1u) return;
    int sum_h = 0;
    int cnt_h = 0;
    for (const auto& h : hits) {
        if (h.box.h > 0) {
            sum_h += h.box.h;
            ++cnt_h;
        }
    }
    const int line_tol = (cnt_h > 0) ? std::max(8, (sum_h / cnt_h) * 6 / 10) : 12;
    const auto y_mid = [](const OcrHit& h) noexcept {
        return h.box.y + h.box.h / 2;
    };
    // 严格弱序两阶段排序：先按 (y_mid, x) 全局排序，再按行锚点分桶并对每行按 x 升序排序，
    // 避免非传递的 |ya - yb| <= line_tol 放进 std::stable_sort 比较器引发未定义行为。
    std::stable_sort(hits.begin(), hits.end(), [&](const OcrHit& a, const OcrHit& b) {
        const int ya = y_mid(a);
        const int yb = y_mid(b);
        if (ya != yb) return ya < yb;
        return a.box.x < b.box.x;
    });
    std::size_t line_begin = 0;
    while (line_begin < hits.size()) {
        const int anchor_y = y_mid(hits[line_begin]);
        std::size_t line_end = line_begin + 1;
        while (line_end < hits.size() && (y_mid(hits[line_end]) - anchor_y) <= line_tol) {
            ++line_end;
        }
        if (line_end - line_begin > 1u) {
            std::stable_sort(hits.begin() + static_cast<std::ptrdiff_t>(line_begin),
                             hits.begin() + static_cast<std::ptrdiff_t>(line_end),
                             [](const OcrHit& a, const OcrHit& b) {
                                 return a.box.x < b.box.x;
                             });
        }
        line_begin = line_end;
    }
}

// 严格鱼塘模式（strict_pond_result=true）对话/吐司 OCR 提取（基于已识别 hits，避免同帧重复调 OCR）：
// - 拒绝任何断线词、低置信/越界碎片、联机播报双行与图鉴明确非水生/昆虫物种；
// - 兼容动词前缀（钓到/钓上/捕获/获得）、焕彩生态双行台词与彩色高亮拆框、数量前缀及纯 catch_toast 鱼名，避免误杀真鱼获与焕彩。
CatchOcrInfo strict_pond_extract_ocr_hits(std::vector<OcrHit> hits,
                                          Rect roi,
                                          bool dialogue,
                                          bool& out_line_snap,
                                          bool* out_friend_toast = nullptr,
                                          double scale = 1.0,
                                          const HarvestCatalog* catalog = nullptr) {
    CatchOcrInfo info{};
    if (roi.empty() || hits.empty()) return info;
    if (!dialogue) {
        const ToastFilterResult filtered =
            filter_catch_toast_hits(hits, roi, /*strict_pond=*/true, scale, catalog);
        if (filtered.line_snap) {
            out_line_snap = true;
            return {};
        }
        if (filtered.saw_friend_toast && out_friend_toast != nullptr) {
            *out_friend_toast = true;
        }
        if (filtered.kept_rows.empty()) {
            return info;
        }
        // 名称提取优先使用非纯属性行，同时保留纯属性副行用于焕彩标记识别。
        std::vector<std::string> primary_texts;
        std::vector<std::string> all_texts;
        for (const auto& row : filtered.kept_rows) {
            const bool pure_attr = is_benign_catch_toast_subline(row.joined_text, catalog);
            for (const auto& h : row.hits) {
                all_texts.push_back(h.text);
                if (!pure_attr) {
                    primary_texts.push_back(h.text);
                }
            }
        }
        const CatchOcrInfo parsed = extract_catch_info(
            primary_texts.empty() ? all_texts : primary_texts, /*dialogue_only=*/false);
        if (parsed.name.has_value() && is_rejected_non_fish_catch_name(*parsed.name, catalog)) {
            if (out_friend_toast != nullptr) *out_friend_toast = true;
            return {};
        }
        info.name = parsed.name;
        info.is_radiant = info.name.has_value() && (parsed.is_radiant || is_radiant_catch_text(all_texts));
        return info;
    }

    sort_ocr_hits_reading_order(hits);
    std::vector<OcrHit> verified;
    std::vector<std::string> texts;
    bool any_verb_or_bracket_or_radiant = false;
    for (const auto& hit : hits) {
        if (is_line_snap_texts({hit.text})) {
            out_line_snap = true;
            return {};
        }
        constexpr double min_score = 0.70;
        if (!std::isfinite(hit.score) || hit.score < min_score || hit.box.w < 8 || hit.box.h < 5 ||
            hit.box.x < roi.x || hit.box.y < roi.y ||
            hit.box.w > roi.w || hit.box.h > roi.h ||
            hit.box.x > roi.right() - hit.box.w || hit.box.y > roi.bottom() - hit.box.h) {
            continue;
        }
        const auto& t = hit.text;
        if (!any_verb_or_bracket_or_radiant) {
            any_verb_or_bracket_or_radiant =
                t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
                t.find("捕获") != std::string::npos || t.find("获得") != std::string::npos ||
                t.find("+") != std::string::npos || t.find("＋") != std::string::npos ||
                t.find("「") != std::string::npos || t.find("《") != std::string::npos ||
                is_radiant_catch_text({t});
        }
        verified.push_back(hit);
        texts.push_back(t);
    }
    if (verified.empty()) {
        return info;
    }
    if (!any_verb_or_bracket_or_radiant && !is_radiant_catch_text(texts)) {
        return info;
    }
    // 复用与 catch_ocr_hit_usable 一致的边界过滤后，统一交由 extract_catch_info 剥离【焕彩】与形容词修饰句。
    std::vector<std::string> usable_texts;
    usable_texts.reserve(verified.size());
    for (const auto& h : verified) {
        if (roi.w > 0 && roi.h > 0) {
            if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) continue;
            if (h.box.x - roi.x <= 4) continue;
        }
        usable_texts.push_back(h.text);
    }
    if (usable_texts.empty()) {
        return info;
    }
    const CatchOcrInfo parsed = extract_catch_info(usable_texts, /*dialogue_only=*/true);
    if (parsed.name.has_value() && is_rejected_non_fish_catch_name(*parsed.name, catalog)) {
        return {};
    }
    info.name = parsed.name;
    // 对话气泡中即使青色鱼名暂未解析出，只要经置信度/边界校验的台词明确命中焕彩线索即点亮 is_radiant，避免吞掉自动截图。
    info.is_radiant = parsed.is_radiant || is_radiant_catch_text(usable_texts);
    info.has_new_cue = parsed.has_new_cue || has_new_catch_cue_text(texts);
    return info;
}

CatchOcrInfo strict_pond_extract_ocr(TaskContext& ctx,
                                     const ImageView& frame,
                                     Rect roi,
                                     bool dialogue,
                                     bool& out_line_snap,
                                     bool* out_friend_toast = nullptr,
                                     const HarvestCatalog* catalog = nullptr) {
    if (frame.empty() || !ctx.ocr || ctx.should_stop()) return {};
    roi = roi.clamped(frame.width(), frame.height());
    if (roi.empty()) return {};
    const double scale = (ctx.mapper != nullptr) ? std::max(0.25, ctx.mapper->scale()) : 1.0;
    return strict_pond_extract_ocr_hits(
        ocr_roi(ctx, frame, roi), roi, dialogue, out_line_snap, out_friend_toast, scale, catalog);
}

void scan_catch_toast_in_view(TaskContext& ctx,
                              const ImageView& view,
                              const Rect& primary_roi,
                              const Rect& wide_roi,
                              bool strict_pond,
                              bool need_radiant,
                              const HarvestCatalog* catalog,
                              std::optional<std::string>& io_fish_name,
                              bool& io_is_radiant,
                              bool& io_explicit_verb,
                              bool& io_line_snap,
                              bool* io_friend_toast = nullptr) {
    if (view.empty() || !ctx.ocr) return;
    const double scale = (ctx.mapper != nullptr) ? std::max(0.25, ctx.mapper->scale()) : 1.0;
    auto run_roi = [&](const Rect& roi) {
        const Rect cr = roi.clamped(view.width(), view.height());
        if (cr.empty()) return;
        if (strict_pond) {
            const CatchOcrInfo sinfo =
                strict_pond_extract_ocr(ctx, view, cr, /*dialogue=*/false, io_line_snap, io_friend_toast, catalog);
            if (io_line_snap) return;
            io_is_radiant = io_is_radiant || sinfo.is_radiant;
            if (sinfo.name.has_value() && !io_fish_name.has_value()) {
                io_fish_name = sinfo.name;
            }
            return;
        }
        const auto raw_hits = ocr_roi(ctx, view, cr);
        const ToastFilterResult filtered =
            filter_catch_toast_hits(raw_hits, cr, /*strict_pond=*/false, scale, catalog);
        if (filtered.line_snap) {
            io_line_snap = true;
            return;
        }
        if (filtered.saw_friend_toast && io_friend_toast != nullptr) {
            *io_friend_toast = true;
        }
        if (filtered.kept_rows.empty()) return;

        std::vector<std::string> primary_texts;
        std::vector<std::string> all_texts;
        for (const auto& row : filtered.kept_rows) {
            const bool pure_attr = is_benign_catch_toast_subline(row.joined_text, catalog);
            for (const auto& h : row.hits) {
                if (!h.text.empty()) {
                    all_texts.push_back(h.text);
                    if (!pure_attr) {
                        primary_texts.push_back(h.text);
                    }
                }
            }
        }
        if (all_texts.empty()) return;
        const CatchOcrInfo info = extract_catch_info(
            primary_texts.empty() ? all_texts : primary_texts, /*dialogue_only=*/false);
        if (info.name.has_value() && is_rejected_non_fish_catch_name(*info.name, catalog)) {
            if (io_friend_toast != nullptr) *io_friend_toast = true;
            return;
        }
        if (fishing_core::has_explicit_catch_verb_texts(all_texts)) {
            io_explicit_verb = true;
        }
        io_is_radiant = io_is_radiant || info.is_radiant ||
                        (info.name.has_value() && is_radiant_catch_text(all_texts));
        if (info.name.has_value() && !io_fish_name.has_value()) {
            io_fish_name = info.name;
        }
    };

    run_roi(primary_roi);
    if (io_line_snap) return;
    if ((!io_fish_name.has_value() || (need_radiant && !io_is_radiant)) && !(wide_roi == primary_roi)) {
        run_roi(wide_roi);
    }
}

void dismiss_new_catch_dialogue_loop(TaskContext& ctx,
                                     const SettleReelOptions& opts,
                                     const std::function<bool()>& can_run) {
    if (!opts.dismiss_new_catch_dialogue || !ctx.touch || !ctx.mapper || !ctx.clock) return;
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    const int max_clicks = opts.strict_pond_result
                               ? std::clamp(opts.max_dialogue_dismiss_clicks, 1, 4)
                               : std::max(1, opts.max_dialogue_dismiss_clicks);
    const double sleep_s = opts.strict_pond_result
                               ? std::min(0.45, opts.dialogue_dismiss_sleep_s)
                               : opts.dialogue_dismiss_sleep_s;
    int clear_cnt = 0;
    for (int k = 0; k < max_clicks && can_run(); ++k) {
        (void)ctx.touch->click(cont_pt.x, cont_pt.y);
        if (opts.strict_pond_result && (!ctx.frames || k + 1 >= max_clicks)) break;
        ctx.clock->sleep_s(sleep_s);
        if (!can_run() || !ctx.frames) break;
        auto c = ctx.frames->capture();
        if (!c.ok() || c.value.empty()) break;
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(c.value.view(), *ctx.mapper)) {
            break;
        }
        if (ctx.dialogue == nullptr || !ctx.dialogue->detect(c.value.view(), *ctx.mapper).has_value()) {
            if (opts.strict_pond_result || ++clear_cnt >= 2) break;
            ctx.clock->sleep_s(0.35);
        } else {
            clear_cnt = 0;
        }
    }
}

} // namespace

SettleReelResult settle_reel_outcome(TaskContext& ctx,
                                     const ReelResult& rr,
                                     const SettleReelOptions& opts) {
    SettleReelResult out{};
    if (!ctx.mapper || !ctx.clock) {
        out.outcome = SettledReelOutcome::Escaped;
        return out;
    }
    const auto can_run = [&]() -> bool {
        if (ctx.should_stop()) return false;
        if (ctx.clock->now_s() >= opts.deadline_s) return false;
        if (opts.can_continue && !opts.can_continue()) return false;
        return true;
    };
    const bool need_ocr =
        (ctx.ocr != nullptr) && (opts.ocr_catch_name || opts.radiant_screenshot || opts.strict_pond_result);
    const std::shared_ptr<const HarvestCatalog> cached_catalog =
        (opts.harvest_catalog == nullptr && need_ocr) ? resolve_fishing_harvest_catalog(ctx.resolver) : nullptr;
    const HarvestCatalog* const catalog =
        (opts.harvest_catalog != nullptr) ? opts.harvest_catalog : cached_catalog.get();
    const Rect primary_roi = ctx.mapper->roi("catch_toast");
    const Rect wide_roi = make_catch_toast_wide_roi(primary_roi);

    auto settle_as_new_catch_dialogue = [&](const ImageView& dlg_view) -> SettleReelResult {
        SettleReelResult nc{};
        // 10c C1：防御选项气泡（Choice）与空帧/无 OCR 空证被误结算为新图鉴上鱼并误点选项。
        if (dlg_view.empty() || ctx.ocr == nullptr) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (ctx.dialogue != nullptr) {
            if (const auto dhit = ctx.dialogue->detect(dlg_view, *ctx.mapper);
                dhit.has_value() && dhit->kind == DialogueKind::Choice) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
        }

        // 复核新图鉴/焕彩对话帧不含断线词，且在逐字打字尚未出完时执行有界补等（最多 3 拍 × 0.25s），
        // 避免首帧仅打出「呼、哈……」便直接 OCR 漏判焕彩或截下半成品文字气泡。
        const Rect droi = ctx.mapper->bottom_anchored_roi("dialogue_text", 4);
        struct DialogueEval {
            bool saw_snap = false;
            std::vector<std::string> dtexts;
            std::string joined_text;
            CatchOcrInfo info{};
            bool has_evidence = false;
        };
        auto eval_dialogue = [&](const ImageView& view) -> DialogueEval {
            DialogueEval ev{};
            auto raw_hits = ocr_roi(ctx, view, droi);
            sort_ocr_hits_reading_order(raw_hits);
            for (const auto& h : raw_hits) {
                if (!h.text.empty()) {
                    ev.dtexts.push_back(h.text);
                    ev.joined_text += h.text;
                }
            }
            if (is_line_snap_texts(ev.dtexts) || is_line_snap_in_frame(ctx, view)) {
                ev.saw_snap = true;
                return ev;
            }
            if (opts.strict_pond_result) {
                bool snap = false;
                const Rect clamped_droi = droi.clamped(view.width(), view.height());
                const double scale = std::max(0.25, ctx.mapper->scale());
                ev.info = strict_pond_extract_ocr_hits(
                    std::move(raw_hits), clamped_droi, /*dialogue=*/true, snap, nullptr, scale, catalog);
                if (snap) {
                    ev.saw_snap = true;
                    return ev;
                }
                ev.has_evidence = ev.info.name.has_value() || ev.info.is_radiant ||
                                  fishing_core::has_new_catch_dialogue_evidence(ev.dtexts);
                return ev;
            }
            ev.info = extract_catch_info(ev.dtexts, /*dialogue_only=*/true);
            if (ev.info.name.has_value() && is_rejected_non_fish_catch_name(*ev.info.name, catalog)) {
                ev.info = {};
                ev.has_evidence = false;
                return ev;
            }
            ev.has_evidence = ev.info.name.has_value() || ev.info.is_radiant ||
                              fishing_core::has_new_catch_dialogue_evidence(ev.dtexts);
            return ev;
        };

        DialogueEval best = eval_dialogue(dlg_view);
        if (best.saw_snap) {
            nc.outcome = SettledReelOutcome::Escaped;
            nc.confirmed_by_line_snap_ocr = true;
            return nc;
        }

        auto dialogue_complete = [&](const DialogueEval& ev) -> bool {
            return ev.info.name.has_value() && (!opts.radiant_screenshot || ev.info.is_radiant);
        };
        if (ctx.frames != nullptr && can_run() && !dialogue_complete(best)) {
            std::string prev_joined = best.joined_text;
            int stable_same_polls = 0;
            for (int wait_i = 0; wait_i < 3 && can_run() && !dialogue_complete(best); ++wait_i) {
                ctx.clock->sleep_s(0.25);
                if (!can_run()) break;
                auto live = ctx.frames->capture();
                if (!live.ok() || live.value.empty()) break;
                std::optional<DialogueHit> live_dhit;
                if (ctx.dialogue != nullptr) {
                    live_dhit = ctx.dialogue->detect(live.value.view(), *ctx.mapper);
                    if (!live_dhit.has_value() || live_dhit->kind == DialogueKind::Choice) {
                        break;
                    }
                }
                DialogueEval cur = eval_dialogue(live.value.view());
                if (cur.saw_snap) {
                    nc.outcome = SettledReelOutcome::Escaped;
                    nc.confirmed_by_line_snap_ocr = true;
                    return nc;
                }
                const bool gained_rad = cur.info.is_radiant && !best.info.is_radiant;
                const bool gained_name = cur.info.name.has_value() && !best.info.name.has_value();
                const bool gained_ev = cur.has_evidence && !best.has_evidence;
                const bool text_grew = cur.joined_text.size() > best.joined_text.size();
                if (gained_rad || gained_name || gained_ev || text_grew) {
                    if (cur.info.name.has_value()) best.info.name = cur.info.name;
                    best.info.is_radiant = best.info.is_radiant || cur.info.is_radiant;
                    best.info.has_new_cue = best.info.has_new_cue || cur.info.has_new_cue;
                    best.has_evidence = best.has_evidence || cur.has_evidence;
                    if (text_grew || best.dtexts.empty()) {
                        best.dtexts = std::move(cur.dtexts);
                        best.joined_text = cur.joined_text;
                    }
                    if (best.info.is_radiant) {
                        nc.radiant_live_frame = live.value.clone();
                    }
                } else if (best.info.is_radiant && nc.radiant_live_frame.empty() &&
                           live_dhit.has_value() && live_dhit->kind == DialogueKind::Teardrop) {
                    nc.radiant_live_frame = live.value.clone();
                }

                if (cur.joined_text == prev_joined) {
                    ++stable_same_polls;
                    const bool teardrop_ready =
                        live_dhit.has_value() && live_dhit->kind == DialogueKind::Teardrop;
                    if ((!cur.joined_text.empty() && (teardrop_ready || stable_same_polls >= 2)) ||
                        (cur.joined_text.empty() && stable_same_polls >= 2 && !best.has_evidence)) {
                        break;
                    }
                } else {
                    prev_joined = cur.joined_text;
                    stable_same_polls = 0;
                }
            }
        }

        if (opts.strict_pond_result) {
            const bool flavor_new_catch =
                (rr.outcome == ReelOutcome::NewCatch) && !best.dtexts.empty() &&
                (ctx.dialogue != nullptr && ctx.dialogue->detect(dlg_view, *ctx.mapper).has_value());
            if (!best.info.name.has_value() && !best.info.is_radiant && !flavor_new_catch) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
            nc.outcome = SettledReelOutcome::Caught;
            nc.fish_name = best.info.name;
            nc.is_radiant = best.info.is_radiant;
            const bool has_new_cue = best.info.has_new_cue || has_new_catch_cue_text(best.dtexts);
            nc.is_new_catch = (!nc.is_radiant) || has_new_cue;
            dismiss_new_catch_dialogue_loop(ctx, opts, can_run);
            if (opts.radiant_screenshot && !nc.is_radiant && can_run()) {
                bool dummy_verb = false;
                bool dummy_snap = false;
                for (const auto& tf : rr.catch_toast_frames) {
                    if (tf.empty()) continue;
                    scan_catch_toast_in_view(ctx, tf.img.view(),
                                             roi_in_crop(primary_roi, tf.origin),
                                             roi_in_crop(wide_roi, tf.origin),
                                             /*strict_pond=*/false, opts.radiant_screenshot, catalog,
                                             nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                    if (nc.is_radiant) break;
                }
            }
            return nc;
        }
        if (!best.has_evidence) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (need_ocr) {
            nc.fish_name = best.info.name;
            nc.is_radiant = best.info.is_radiant;
        }

        nc.outcome = SettledReelOutcome::Caught;
        nc.is_new_catch = (!best.info.is_radiant) || best.info.has_new_cue;
        dismiss_new_catch_dialogue_loop(ctx, opts, can_run);

        if (need_ocr && can_run() && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
            bool dummy_verb = false;
            bool dummy_snap = false;
            for (const auto& tf : rr.catch_toast_frames) {
                if (tf.empty()) continue;
                scan_catch_toast_in_view(ctx, tf.img.view(),
                                         roi_in_crop(primary_roi, tf.origin),
                                         roi_in_crop(wide_roi, tf.origin),
                                         /*strict_pond=*/false, opts.radiant_screenshot, catalog,
                                         nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                if (nc.fish_name.has_value() && (!opts.radiant_screenshot || nc.is_radiant)) {
                    break;
                }
            }
            if (ctx.frames && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
                if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
                    const bool prev_rad = nc.is_radiant;
                    scan_catch_toast_in_view(ctx, c.value.view(), primary_roi, wide_roi,
                                             /*strict_pond=*/false, opts.radiant_screenshot, catalog,
                                             nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                    if (nc.is_radiant && !prev_rad) {
                        nc.radiant_live_frame = std::move(c.value);
                    }
                }
            }
        }
        return nc;
    };

    if (rr.outcome == ReelOutcome::NewCatch) {
        return settle_as_new_catch_dialogue(rr.dialogue_frame.view());
    }

    // ---- ReelOutcome::Caught（收线回空闲 HUD）：正向获鱼证据 + 断线硬否决，彻底废除空证默认上鱼 ----
    bool saw_explicit_verb = false;
    bool saw_line_snap = false;
    bool saw_friend_toast = false;
    const bool stale_end_frame_blocked = rr.had_stale_baseline_toast && !rr.saw_toast_visual_pop_in;
    auto try_scan_toast = [&](const ImageView& view, const Rect& p_roi, const Rect& w_roi,
                              const Image* live_for_radiant = nullptr) -> bool {
        const bool prev_rad = out.is_radiant;
        scan_catch_toast_in_view(ctx, view, p_roi, w_roi,
                                 opts.strict_pond_result, opts.radiant_screenshot, catalog,
                                 out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                 &saw_friend_toast);
        if (saw_line_snap) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return true;
        }
        if (live_for_radiant != nullptr && out.is_radiant && !prev_rad) {
            out.radiant_live_frame = live_for_radiant->clone();
        }
        // scan_catch_toast_in_view 已在同帧（need_radiant 且未命中时）同时覆盖 primary_roi 与 wide_roi；
        // 一旦读出具体鱼名或显式上鱼动词即可立即早退，杜绝开启 radiant_screenshot 时每条普通鱼扫完所有帧+断线大框+补等窗口导致卡顿 2-3 秒。
        if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
            out.outcome = SettledReelOutcome::Caught;
            return true;
        }
        return false;
    };

    if (need_ocr) {
        for (const auto& tf : rr.catch_toast_frames) {
            if (tf.empty() || !can_run()) continue;
            if (try_scan_toast(tf.img.view(), roi_in_crop(primary_roi, tf.origin),
                               roi_in_crop(wide_roi, tf.origin))) {
                return out;
            }
        }
        if (!stale_end_frame_blocked && !rr.end_frame.empty() && can_run() &&
            try_scan_toast(rr.end_frame.view(), primary_roi, wide_roi)) {
            return out;
        }
    }

    // 2. 关闭鱼名识别且未开焕彩截图（或无 OCR）时，若收线期已相对基线新弹出左栏暗底白字且非红线爆张力退出，零 OCR 零延时放行真鱼获。
    bool visual_pop_in = rr.saw_toast_visual_pop_in;
    if (!need_ocr && !opts.strict_pond_result && visual_pop_in && !rr.ended_near_red_tension) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }

    // 3. 未在快速路径确认鱼获：零延时核查过渡裁剪帧（snap_check_crops 已含 end_frame 扩展裁剪，避免重复扫 end_frame）。
    if (ctx.ocr != nullptr) {
        const bool snap_hit = !rr.snap_check_crops.empty()
                                  ? is_line_snap_in_frames(ctx, rr.snap_check_crops)
                                  : (!rr.end_frame.empty() && is_line_snap_in_frame(ctx, rr.end_frame.view()));
        if (snap_hit) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
    }

    // 4. 尚未见鱼名也未见断线词：进入有界补等窗口（最多 1.2s，每 150ms 轮询一次），
    //    并发捕获延迟弹出的新图鉴、延迟浮现的鱼名（含未入库新鱼种）或延迟出现的断线横幅。
    const double end_toast_score =
        rr.end_frame.empty() ? 0.0 : fishing_core::score_catch_toast_frame(rr.end_frame.view(), *ctx.mapper);
    Image end_toast_crop;
    if (!rr.end_frame.empty()) {
        const Rect cr = primary_roi.clamped(rr.end_frame.width(), rr.end_frame.height());
        if (!cr.empty()) {
            end_toast_crop = rr.end_frame.crop(cr);
        }
    }
    const bool allow_visual_fallback =
        ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
        opts.allow_visual_toast_fallback;
    const double wait_t0 = ctx.clock->now_s();
    const double poll_s = std::clamp(opts.post_wait_poll_s, 0.05, 0.30);
    const double max_wait_s = std::clamp(opts.max_post_wait_s, 0.0, 2.5);
    while (ctx.frames && can_run() && (ctx.clock->now_s() - wait_t0) < max_wait_s) {
        const double remain = max_wait_s - (ctx.clock->now_s() - wait_t0);
        const double step_s = std::min(poll_s, std::max(0.0, remain));
        if (step_s > 1e-4) {
            ctx.clock->sleep_s(step_s);
        }
        if (!can_run()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView lv = cap.value.view();

        if (fishing_core::is_non_choice_dialogue(ctx.dialogue, lv, *ctx.mapper)) {
            return settle_as_new_catch_dialogue(lv);
        }
        if (ctx.ocr != nullptr && is_line_snap_in_frame(ctx, lv)) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
        if (need_ocr && try_scan_toast(lv, primary_roi, wide_roi, &cap.value)) {
            return out;
        }
        if (allow_visual_fallback && !visual_pop_in && !rr.ended_near_red_tension) {
            const double live_ts = fishing_core::score_catch_toast_frame(lv, *ctx.mapper);
            const Rect cr = primary_roi.clamped(lv.width(), lv.height());
            if (live_ts > 0.0 && !cr.empty()) {
                const Image live_crop = cap.value.crop(cr);
                if (fishing_core::is_new_catch_toast_pop_in(live_ts, live_crop.view(),
                                                            end_toast_score, end_toast_crop.view())) {
                    visual_pop_in = true;
                    if (!need_ocr) {
                        out.outcome = SettledReelOutcome::Caught;
                        out.confirmed_by_visual_toast = true;
                        return out;
                    }
                }
            }
        }
    }

    if (ctx.should_stop()) {
        out.outcome = SettledReelOutcome::Stopped;
        return out;
    }
    if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
        out.outcome = SettledReelOutcome::Caught;
        return out;
    }
    if (allow_visual_fallback && visual_pop_in && !rr.ended_near_red_tension && !saw_friend_toast) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }
    // Fail-Closed：有界窗口内无鱼名、无明确战利品词、无视觉吐司弹出 -> 一律判 Escaped，绝不产出「未知渔获」！
    out.outcome = SettledReelOutcome::Escaped;
    return out;
}

SettleReelResult settle_reel_outcome_offline_ocr(TaskContext& ctx,
                                                 const ReelResult& rr,
                                                 const SettleReelOptions& opts) {
    SettleReelResult out{};
    if (!ctx.mapper) {
        out.outcome = SettledReelOutcome::Escaped;
        return out;
    }
    const bool need_ocr =
        (ctx.ocr != nullptr) && (opts.ocr_catch_name || opts.radiant_screenshot || opts.strict_pond_result);
    const std::shared_ptr<const HarvestCatalog> cached_catalog =
        (opts.harvest_catalog == nullptr && need_ocr) ? resolve_fishing_harvest_catalog(ctx.resolver) : nullptr;
    const HarvestCatalog* const catalog =
        (opts.harvest_catalog != nullptr) ? opts.harvest_catalog : cached_catalog.get();
    const Rect primary_roi = ctx.mapper->roi("catch_toast");
    const Rect wide_roi = make_catch_toast_wide_roi(primary_roi);
    bool saw_explicit_verb = false;
    bool saw_line_snap = false;
    bool saw_friend_toast = false;
    const bool stale_end_frame_blocked = rr.had_stale_baseline_toast && !rr.saw_toast_visual_pop_in;
    auto try_scan = [&](const ImageView& view, const Rect& p_roi, const Rect& w_roi) -> bool {
        scan_catch_toast_in_view(ctx, view, p_roi, w_roi,
                                 opts.strict_pond_result, opts.radiant_screenshot, catalog,
                                 out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                 &saw_friend_toast);
        if (saw_line_snap) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return true;
        }
        if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
            out.outcome = SettledReelOutcome::Caught;
            return true;
        }
        return false;
    };

    if (need_ocr) {
        for (const auto& tf : rr.catch_toast_frames) {
            if (tf.empty()) continue;
            if (try_scan(tf.img.view(), roi_in_crop(primary_roi, tf.origin), roi_in_crop(wide_roi, tf.origin))) {
                return out;
            }
        }
        if (!stale_end_frame_blocked && !rr.end_frame.empty() &&
            try_scan(rr.end_frame.view(), primary_roi, wide_roi)) {
            return out;
        }
    }

    if (ctx.ocr != nullptr) {
        const bool snap_hit = !rr.snap_check_crops.empty()
                                  ? is_line_snap_in_frames(ctx, rr.snap_check_crops)
                                  : (!rr.end_frame.empty() && is_line_snap_in_frame(ctx, rr.end_frame.view()));
        if (snap_hit) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
    }

    const bool allow_visual_fallback =
        ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
        opts.allow_visual_toast_fallback;
    if (allow_visual_fallback && rr.saw_toast_visual_pop_in && !rr.ended_near_red_tension && !saw_friend_toast) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }
    out.outcome = SettledReelOutcome::Escaped;
    return out;
}

} // namespace petit::detail

namespace petit::fishing_core {

std::string apply_settled_catch_record(TaskContext& ctx,
                                       bool ocr_catch_name,
                                       const RadiantScreenshotConfig& rcfg,
                                       const ReelResult& rr,
                                       const detail::SettleReelResult& settled,
                                       std::string_view mode_tag,
                                       int& total_catches,
                                       int& new_catches,
                                       int& radiant_catches,
                                       std::map<std::string, int>& harvest_counts,
                                       std::optional<std::string>* out_recorded_name) {
    ++total_catches;
    if (settled.is_new_catch) ++new_catches;
    const std::optional<std::string> recorded_name = ocr_catch_name ? settled.fish_name : std::nullopt;
    if (recorded_name.has_value()) {
        harvest_counts[*recorded_name] += 1;
    }
    if (out_recorded_name != nullptr) {
        *out_recorded_name = recorded_name;
    }
    if (settled.is_radiant) {
        ++radiant_catches;
        save_settled_radiant_screenshot(ctx, rcfg, rr, settled, recorded_name, mode_tag);
    }
    std::string display = recorded_name.has_value()
                              ? *recorded_name
                              : std::string(ocr_catch_name ? "已上鱼（待图鉴识别）" : "已上鱼（未开启鱼名识别）");
    if (settled.is_radiant) display += "【焕彩】";
    if (settled.is_new_catch) display += "（新图鉴！）";
    return display;
}

} // namespace petit::fishing_core
