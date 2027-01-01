#include "album_sync_internal.hpp"
#include "routine_common.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

using namespace album_sync_detail;

struct AlbumMatchOutcome {
    std::string canonical_name;
    bool guessed = false;
};

bool is_exact_species_match(const HarvestCatalog& catalog,
                            std::string_view raw_text,
                            std::string_view kind_hint,
                            std::string& out_name) {
    const std::string norm = fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(raw_text));
    if (norm.empty() || is_album_ui_stopword(norm)) return false;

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
            if (kind_hint.empty() || sp.kind == kind_hint) {
                out_name = sp.name;
                return true;
            }
            if (cross_exact.empty()) cross_exact = sp.name;
        }
    }
    if (!cross_exact.empty()) {
        out_name = std::move(cross_exact);
        return true;
    }
    return false;
}

// 区分精确/繁简/确定别名命中（guessed=false）与 1 字编辑距离或模糊回退命中（guessed=true）
AlbumMatchOutcome resolve_album_species_with_guess(const HarvestCatalog& catalog,
                                                   std::string_view raw_text,
                                                   std::string_view normalized_text,
                                                   std::string_view kind_hint) {
    std::string exact_name;
    if (is_exact_species_match(catalog, normalized_text, kind_hint, exact_name)) {
        return AlbumMatchOutcome{std::move(exact_name), /*guessed=*/false};
    }
    if (normalized_text != raw_text && is_exact_species_match(catalog, raw_text, kind_hint, exact_name)) {
        return AlbumMatchOutcome{std::move(exact_name), /*guessed=*/false};
    }
    std::string fuzzy = match_album_species(catalog, normalized_text, kind_hint);
    if (fuzzy.empty() && normalized_text != raw_text) {
        fuzzy = match_album_species(catalog, raw_text, kind_hint);
    }
    if (!fuzzy.empty()) {
        return AlbumMatchOutcome{std::move(fuzzy), /*guessed=*/true};
    }
    return {};
}

// 从顶栏 OCR 命中解析唯一合法的「collected/total」比例；出现多组不同比例时视为歧义并拒绝解析
bool parse_unique_header_ratio(const std::vector<OcrHit>& hits, int& out_collected, int& out_total) {
    std::string joined;
    for (const auto& h : hits) {
        if (h.text.empty()) continue;
        if (!joined.empty()) joined.push_back(' ');
        joined += h.text;
    }
    if (joined.empty()) return false;

    std::vector<std::pair<int, int>> pairs;
    std::size_t i = 0;
    const std::size_t n = joined.size();
    while (i < n) {
        if (!std::isdigit(static_cast<unsigned char>(joined[i]))) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && std::isdigit(static_cast<unsigned char>(joined[j]))) ++j;
        std::size_t k = j;
        while (k < n && common::is_ascii_space(static_cast<unsigned char>(joined[k]))) ++k;
        if (k < n && joined[k] == '/') {
            ++k;
            while (k < n && common::is_ascii_space(static_cast<unsigned char>(joined[k]))) ++k;
            const std::size_t rhs_start = k;
            while (k < n && std::isdigit(static_cast<unsigned char>(joined[k]))) ++k;
            if (k > rhs_start) {
                const auto lhs = common::parse_int(std::string_view(joined).substr(i, j - i));
                const auto rhs = common::parse_int(std::string_view(joined).substr(rhs_start, k - rhs_start));
                if (lhs.has_value() && rhs.has_value() && *rhs > 0 && *lhs >= 0 && *lhs <= *rhs) {
                    pairs.emplace_back(*lhs, *rhs);
                }
                i = k;
                continue;
            }
        }
        i = j;
    }
    if (pairs.size() != 1) return false;
    out_collected = pairs[0].first;
    out_total = pairs[0].second;
    return true;
}

// 会话内右下角 UID 确权跟踪器（对齐上游 PR #1683 _look_at_account）：
// 仅在内存内比对严格 9 位 UID，绝不输出明文 UID；需两帧独立观测完全一致才置 account_certain=true。
// 一旦检测到同对或跨页签 UID 冲突，conflict_ 粘滞置 true，本轮永久禁止确权并清空 account_hash_。
class AccountUidTracker {
public:
    void observe_pair(TaskContext& ctx, const ImageView& primary, const ImageView& secondary) {
        if (conflict_) return;
        const auto uid1 = read_uid(ctx, primary);
        const auto uid2 = !secondary.empty() ? read_uid(ctx, secondary) : std::nullopt;
        if (!uid1.has_value() && !uid2.has_value()) return;

        if (uid1.has_value() && uid2.has_value() && *uid1 != *uid2) {
            mark_conflict();
            return;
        }
        if (!candidate_uid_.empty()) {
            if ((uid1.has_value() && *uid1 != candidate_uid_) ||
                (uid2.has_value() && *uid2 != candidate_uid_)) {
                mark_conflict();
                return;
            }
            certain_ = true;
            compute_account_hash(ctx);
            return;
        }

        if (uid1.has_value() && uid2.has_value()) {
            candidate_uid_ = *uid1;
            certain_ = true;
            compute_account_hash(ctx);
        } else {
            candidate_uid_ = uid1.has_value() ? *uid1 : *uid2;
        }
    }

    bool certain() const noexcept { return !conflict_ && certain_; }
    const std::string& account_hash() const noexcept { return account_hash_; }

private:
    void mark_conflict() noexcept {
        conflict_ = true;
        certain_ = false;
        account_hash_.clear();
    }

    void compute_account_hash(TaskContext& ctx) {
        if (conflict_ || !certain_ || candidate_uid_.empty() || !account_hash_.empty()) {
            return;
        }
        const std::filesystem::path salt_path = AccountUidReader::resolve_salt_path(ctx.debug_root);
        if (salt_path.empty()) {
            return;
        }
        const std::string salt = AccountUidReader::load_or_create_local_salt(salt_path);
        if (salt.empty()) {
            return;
        }
        const std::string hashed = AccountUidReader::hash_uid_with_salt(candidate_uid_, salt);
        if (!hashed.empty() && hashed != "unrecognized") {
            account_hash_ = hashed;
        }
    }

    static std::optional<std::string> read_uid(TaskContext& ctx, const ImageView& fv) {
        if (fv.empty() || ctx.ocr == nullptr || ctx.mapper == nullptr || ctx.should_stop()) {
            return std::nullopt;
        }
        const Rect roi = AccountUidReader::uid_ocr_roi(*ctx.mapper);
        if (roi.empty()) return std::nullopt;
        const auto hits = ctx.ocr->recognize(fv, roi);
        std::vector<std::pair<int, std::string>> ordered;
        for (const auto& h : hits) {
            if (h.text.empty() || h.score < AccountUidReader::kMinOcrScore) continue;
            ordered.emplace_back(h.box.x, h.text);
        }
        if (ordered.empty()) return std::nullopt;
        std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        std::vector<std::string> texts;
        texts.reserve(ordered.size());
        for (const auto& item : ordered) {
            texts.push_back(item.second);
        }
        return AccountUidReader::extract_uid_from_texts(texts);
    }

    std::string candidate_uid_;
    std::string account_hash_;
    bool certain_ = false;
    bool conflict_ = false;
};

void emit_album_category_done_with_telemetry(TaskContext& ctx,
                                             std::string_view major,
                                             std::string_view sub_name,
                                             int collected,
                                             int total,
                                             const std::vector<std::string>& unlocked_names,
                                             bool overwrite,
                                             bool guessed,
                                             bool account_certain,
                                             std::string_view account_hash) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_category_done"));
    obj.set("major", std::string(major));
    obj.set("sub", std::string(sub_name));
    obj.set("collected", static_cast<double>(collected));
    obj.set("total", static_cast<double>(total));
    obj.set("names", join_delim(unlocked_names, '|'));
    obj.set("overwrite", overwrite);
    obj.set("guessed", guessed);
    obj.set("account_certain", account_certain);
    if (!account_hash.empty()) {
        obj.set("account_hash", std::string(account_hash));
    }
    ctx.emit_metric_json(obj);
}

void emit_album_done_with_telemetry(
    TaskContext& ctx,
    const std::vector<std::string>& all_names,
    const std::vector<std::string>& scanned_categories,
    const std::vector<std::string>& skipped_categories,
    const std::vector<std::string>& unmatched_names,
    bool overwrite,
    bool account_certain,
    std::string_view account_hash,
    const std::unordered_map<std::string, AlbumTabTelemetry>& tab_telemetry) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_done"));
    obj.set("names", join_delim(all_names, '|'));
    obj.set("categories", join_delim(scanned_categories, ','));
    obj.set("skipped", join_delim(skipped_categories, ','));
    obj.set("unmatched", join_delim(unmatched_names, '|'));
    obj.set("overwrite", overwrite);
    obj.set("total_matched", static_cast<double>(all_names.size()));
    obj.set("account_certain", account_certain);
    if (!account_hash.empty()) {
        obj.set("account_hash", std::string(account_hash));
    }

    bool any_guessed = false;
    bool all_have_total = !scanned_categories.empty();
    int sum_total = 0;
    JsonValue tabs_obj = JsonValue::object();
    for (const auto& cat : scanned_categories) {
        const auto it = tab_telemetry.find(cat);
        if (it == tab_telemetry.end()) {
            all_have_total = false;
            continue;
        }
        const auto& t = it->second;
        any_guessed = any_guessed || t.guessed;
        if (t.total >= 0) {
            sum_total += t.total;
        } else {
            all_have_total = false;
        }
        JsonValue tab_json = JsonValue::object();
        if (t.count >= 0) {
            tab_json.set("count", static_cast<double>(t.count));
        }
        if (t.total >= 0) {
            tab_json.set("total", static_cast<double>(t.total));
        }
        tab_json.set("guessed", t.guessed);
        JsonValue names_arr = JsonValue::array();
        for (const auto& n : t.names) {
            names_arr.push_back(n);
        }
        tab_json.set("names", std::move(names_arr));
        tabs_obj.set(cat, std::move(tab_json));
    }
    obj.set("guessed", any_guessed);
    if (all_have_total) {
        obj.set("total", static_cast<double>(sum_total));
    }
    if (!tabs_obj.as_object().empty()) {
        obj.set("tabs", std::move(tabs_obj));
    }
    ctx.emit_metric_json(obj);
}

Point album_category_tab_point_legacy_top(const CoordMapper& mapper, std::string_view category) {
    // PC 端顶部横排大类标签回退：水生(582, 44) / 陆地(640, 44) / 海岸(696, 44)
    double dx = 0.0;
    if (category == "fish") dx = -58.0;
    else if (category == "shore") dx = 56.0;
    return mapper.map_point(PointSpec{Anchor::TopCenter, dx, 44.0});
}

bool is_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& fv, std::string_view major) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = album_sub_header_roi(*ctx.mapper);
    if (major == "creature") {
        if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "水生生物", "陆地生物", "海岸生物"}).has_value()) {
            return true;
        }
        const Rect tabs_roi = ctx.mapper->map_roi(RoiSpec{Anchor::TopCenter, -120.0, 15.0, 240.0, 60.0})
                                  .clamped(fv.width(), fv.height());
        return routine::find_ocr_roi_vec(ctx, fv, tabs_roi, ap.creature_tabs).has_value();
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

bool is_album_hub_header(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect hub_hdr_roi = detail::map_720(*ctx.mapper, 20, 15, 240, 75);
    return detail::find_ocr_roi(ctx, fv, hub_hdr_roi, {"万象收藏", "萬象收藏"}).has_value();
}

bool is_album_hub_page(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect full_roi{0, 0, fv.width(), fv.height()};
    const auto hits = ctx.ocr->recognize(fv, full_roi);
    int matched_majors = 0;
    for (const auto& kw : ap.major_keywords) {
        if (kw.empty()) continue;
        for (const auto& h : hits) {
            if (h.text.find(kw) != std::string::npos) {
                ++matched_majors;
                break;
            }
        }
    }
    return matched_majors >= 2;
}

bool wait_for_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, std::string_view major,
                               int attempts = 3, double interval_s = 0.50) {
    for (int i = 0; i < attempts && !ctx.should_stop(); ++i) {
        if (i > 0) ctx.clock->sleep_s(interval_s);
        auto verify = ctx.frames->capture();
        if (verify.ok() && !verify.value.empty() && is_major_album_page(ctx, ap, verify.value.view(), major)) {
            return true;
        }
    }
    return false;
}

bool enter_major_from_hub(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& hub_fv, std::string_view major) {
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
    return wait_for_major_album_page(ctx, ap, major, 3, 0.45);
}

bool return_to_album_hub(TaskContext& ctx, const AlbumSyncProfile& ap) {
    const Point back_pt = album_back_button_point(*ctx.mapper);
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        (void)ctx.touch->click(back_pt.x, back_pt.y);
        ctx.clock->sleep_s(0.75);
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty() &&
            (is_album_hub_header(ctx, cap.value.view()) || is_album_hub_page(ctx, ap, cap.value.view()))) {
            return true;
        }
    }
    return false;
}

// 入口确认与自动导航：已在目标大类页直接放行；在其它大类页先点返回回主桌；在主桌点目标卡片；否则开手机进万象收藏。
bool ensure_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, std::string_view major) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    if (is_major_album_page(ctx, ap, cap.value.view(), major)) return true;

    if (is_any_major_album_page(ctx, cap.value.view())) {
        if (return_to_album_hub(ctx, ap)) {
            auto hc = ctx.frames->capture();
            if (hc.ok() && !hc.value.empty() && enter_major_from_hub(ctx, ap, hc.value.view(), major)) {
                return true;
            }
        }
    } else if (is_album_hub_page(ctx, ap, cap.value.view())) {
        if (enter_major_from_hub(ctx, ap, cap.value.view(), major)) return true;
    }

    if (major == "creature") {
        const Rect home_creature_roi = ctx.mapper->map_roi(RoiSpec{Anchor::Center, -180.0, 80.0, 360.0, 160.0})
                                           .clamped(ctx.mapper->frame_width(), ctx.mapper->frame_height());
        if (const auto hit = detail::find_ocr_roi(ctx, cap.value.view(), home_creature_roi, {"生物"}); hit.has_value()) {
            const Point pt = !hit->box.empty() ? hit->box.center() : album_creature_card_point(*ctx.mapper);
            (void)ctx.touch->click(pt.x, pt.y);
            ctx.clock->sleep_s(0.85);
            if (wait_for_major_album_page(ctx, ap, major, 3, 0.45)) return true;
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
                    if (is_major_album_page(ctx, ap, home_cap.value.view(), major)) return true;
                    return enter_major_from_hub(ctx, ap, home_cap.value.view(), major);
                }
            }
        }
    }
    return false;
}

bool select_creature_sub_category(TaskContext& ctx,
                                  std::string_view cat,
                                  AlbumSyncResult& res,
                                  SubHeaderInfo* out_header = nullptr,
                                  Image* out_frame = nullptr) {
    const char* kw = creature_sub_header_keyword(cat);
    const Rect header_roi = album_sub_header_roi(*ctx.mapper);
    const Rect wide_header_roi = detail::map_720(*ctx.mapper, 70, 15, 760, 75);

    auto check_active = [&]() -> bool {
        if (out_header != nullptr) {
            out_header->collected = -1;
            out_header->total = -1;
        }
        if (!kw || *kw == '\0') return true;
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        const auto hdr_hits = ctx.ocr->recognize(fc.value.view(), header_roi);
        bool matched = false;
        for (const auto& h : hdr_hits) {
            if (h.text.find(kw) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (out_header != nullptr) {
            if (matched) {
                int parsed_c = -1;
                int parsed_t = -1;
                if (!parse_unique_header_ratio(hdr_hits, parsed_c, parsed_t)) {
                    const auto wide_hits = ctx.ocr->recognize(fc.value.view(), wide_header_roi);
                    (void)parse_unique_header_ratio(wide_hits, parsed_c, parsed_t);
                }
                if (parsed_t > 0) {
                    out_header->collected = parsed_c;
                    out_header->total = parsed_t;
                }
            } else {
                out_header->collected = -1;
                out_header->total = -1;
            }
        }
        if (out_frame != nullptr) {
            *out_frame = std::move(fc.value);
        }
        return matched;
    };

    const Point tab_pt = album_category_tab_point(*ctx.mapper, cat);
    (void)ctx.touch->click(tab_pt.x, tab_pt.y);
    ctx.clock->sleep_s(0.45);
    if (check_active()) return true;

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

    const Point legacy_pt = album_category_tab_point_legacy_top(*ctx.mapper, cat);
    (void)ctx.touch->click(legacy_pt.x, legacy_pt.y);
    ctx.clock->sleep_s(0.45);
    return check_active();
}

void scroll_category_to_top(TaskContext& ctx, const AlbumSyncProfile& ap) {
    const auto [from_pt, to_pt] = album_scroll_top_points(*ctx.mapper);
    Image prev;
    if (auto init = ctx.frames->capture(); init.ok() && !init.value.empty()) {
        prev = std::move(init.value);
    }
    for (int i = 0; i < ap.max_scroll_top_swipes && !ctx.should_stop(); ++i) {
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

bool wait_until_grid_settled(TaskContext& ctx, const AlbumSyncProfile& ap, double initial_settle_s, int& current_speed) {
    ctx.clock->sleep_s(initial_settle_s);
    auto a = ctx.frames->capture();
    if (!a.ok() || a.value.empty()) return false;
    Image prev = std::move(a.value);
    for (int poll = 0; poll < ap.max_settle_polls && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(ap.settle_poll_s);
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

struct SidebarCapsule {
    bool present = false;
    bool scrollable = false;
    int cx = 76;
    int y0 = 100;
    int y1 = 340;
};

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

bool scan_extended_sub_grid(TaskContext& ctx,
                            const AlbumSyncProfile& ap,
                            const AlbumSyncConfig& cfg,
                            NetworkReconnectGuard& net_guard,
                            std::string_view major,
                            const SubHeaderInfo& hdr,
                            const ImageView& secondary_uid_frame,
                            AccountUidTracker& uid_tracker,
                            int& current_speed,
                            AlbumSyncResult& res) {
    scroll_category_to_top(ctx, ap);
    std::unordered_set<std::string> sub_seen;
    std::vector<std::string> sub_unlocked;
    Image prev_frame;
    int stable_streak = 0;

    for (int page = 0; page < cfg.max_pages_per_category; ++page) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "album_scan_page");
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (const int net_rc = routine::check_network_result(
                ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
            net_rc < 0) {
            return false;
        } else if (net_rc > 0) {
            --page;
            continue;
        }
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
            if (h.text.empty() || h.score < ap.min_name_ocr_score) continue;
            if (!is_valid_generic_item_name(h.text)) continue;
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

        if (page + 1 >= cfg.max_pages_per_category) {
            break;
        }
        const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
        const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
        (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
        (void)wait_until_grid_settled(ctx, ap, prof.settle_s, current_speed);
    }

    if (!prev_frame.empty()) {
        uid_tracker.observe_pair(ctx, prev_frame.view(), secondary_uid_frame);
    }
    const int reported_collected = (hdr.collected >= 0) ? hdr.collected : static_cast<int>(sub_unlocked.size());
    const int reported_total = (hdr.total >= 0) ? hdr.total : reported_collected;
    const std::string resolved_sub = hdr.sub_name.empty() ? std::string(major) : hdr.sub_name;
    AlbumTabTelemetry sub_tel{};
    sub_tel.category = std::string(major) + "/" + resolved_sub;
    sub_tel.count = hdr.collected;
    sub_tel.total = hdr.total;
    sub_tel.guessed = false;
    sub_tel.names = sub_unlocked;
    res.tab_telemetry[sub_tel.category] = std::move(sub_tel);
    emit_album_category_done_with_telemetry(
        ctx, major, resolved_sub, reported_collected, reported_total,
        sub_unlocked, cfg.overwrite, /*guessed=*/false, uid_tracker.certain(), uid_tracker.account_hash());
    return true;
}

bool scan_extended_major_category(TaskContext& ctx,
                                  const AlbumSyncProfile& ap,
                                  const AlbumSyncConfig& cfg,
                                  NetworkReconnectGuard& net_guard,
                                  std::string_view major,
                                  AccountUidTracker& uid_tracker,
                                  int& current_speed,
                                  AlbumSyncResult& res) {
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) return true;
    if (const int net_rc = routine::check_network_result(
            ctx, net_guard, init_cap.value.view(), res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
        net_rc < 0) {
        return false;
    } else if (net_rc > 0) {
        init_cap = ctx.frames->capture();
        if (!init_cap.ok() || init_cap.value.empty()) return true;
    }

    const double s = ctx.mapper->scale();
    const SidebarCapsule sidebar = detect_left_sidebar_capsule(init_cap.value.view(), *ctx.mapper);
    std::unordered_set<std::string> visited_subs;
    bool network_aborted = false;

    auto process_current_sub = [&](bool allow_unnamed_single) -> bool {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        SubHeaderInfo hdr = read_album_sub_header(ctx, fc.value.view(), major);
        if (hdr.sub_name.empty()) {
            if (!allow_unnamed_single) {
                return false;
            }
            if (!visited_subs.insert("__single_page__").second) {
                return false;
            }
        } else if (!visited_subs.insert(hdr.sub_name).second) {
            return false;
        }
        if (is_set_overview_sub_category(hdr.sub_name)) {
            if (hdr.collected >= 0 && hdr.total >= 0) {
                emit_album_category_done_with_telemetry(
                    ctx, major, hdr.sub_name, hdr.collected, hdr.total,
                    {}, cfg.overwrite, /*guessed=*/false, uid_tracker.certain(), uid_tracker.account_hash());
            }
            return true;
        }
        if (!scan_extended_sub_grid(ctx, ap, cfg, net_guard, major, hdr,
                                    init_cap.value.view(), uid_tracker, current_speed, res)) {
            network_aborted = true;
            return false;
        }
        return true;
    };

    if (!sidebar.present) {
        (void)process_current_sub(/*allow_unnamed_single=*/true);
        return !network_aborted;
    }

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

    for (int y : build_slot_ys(first_y)) {
        if (ctx.should_stop() || network_aborted) break;
        (void)ctx.touch->click(sidebar.cx, y);
        ctx.clock->sleep_s(0.45);
        (void)process_current_sub(/*allow_unnamed_single=*/false);
    }

    if (sidebar.scrollable && !ctx.should_stop() && !network_aborted) {
        int sidebar_stuck = 0;
        for (int scroll_i = 0; scroll_i < ap.max_sidebar_scrolls && !ctx.should_stop() && !network_aborted; ++scroll_i) {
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
                PETIT_DBG_LOG(ctx, "[ALBUM] sidebar_low_delta scroll=" + std::to_string(scroll_i) +
                                       " streak=" + std::to_string(sidebar_stuck + 1));
                if (++sidebar_stuck >= 2) break;
                continue;
            }
            sidebar_stuck = 0;

            bool found_new = false;
            for (int y : build_slot_ys(first_y)) {
                if (ctx.should_stop() || network_aborted) break;
                (void)ctx.touch->click(sidebar.cx, y);
                ctx.clock->sleep_s(0.45);
                if (process_current_sub(/*allow_unnamed_single=*/false)) {
                    found_new = true;
                }
            }
            if (!found_new) {
                if (++sidebar_stuck >= 2) break;
            }
        }
    }
    return !network_aborted;
}

}  // namespace

AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog) {
    AlbumSyncResult res{};
    if (ctx.frames == nullptr || ctx.ocr == nullptr || ctx.mapper == nullptr ||
        ctx.touch == nullptr || ctx.clock == nullptr) {
        res.message = "图鉴同步上下文不完整";
        return res;
    }

    const AlbumSyncProfile ap = load_album_sync_profile(ctx.resolver);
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
    AccountUidTracker uid_tracker{};
    NetworkReconnectGuard net_guard{};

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
                if (!ensure_major_album_page(ctx, ap, target_major)) {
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
            if (!scan_extended_major_category(ctx, ap, cfg, net_guard, cat, uid_tracker, current_speed, res)) {
                return res;
            }
            continue;
        }

        SubHeaderInfo tab_header{};
        Image tab_start_frame;
        if (!select_creature_sub_category(ctx, cat, res, &tab_header, &tab_start_frame)) {
            tab_header = SubHeaderInfo{};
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
                        PETIT_DBG_LOG(ctx, "[ALBUM] skip_cached cat=" + cat + " owned=" +
                                               std::to_string(it->second.owned));
                        uid_tracker.observe_pair(ctx, hdr_cap.value.view(), tab_start_frame.view());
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

        AlbumTabTelemetry tab_tel{};
        tab_tel.category = cat;
        tab_tel.count = tab_header.collected;
        tab_tel.total = tab_header.total;
        std::unordered_set<std::string> tab_seen_names;

        scroll_category_to_top(ctx, ap);

        Image prev_frame;
        int stable_streak = 0;

        for (int page = 0; page < cfg.max_pages_per_category; ++page) {
            PETIT_OP_ROUND(ctx);
            PETIT_OP_SPAN(common::OpCategory::Action, "album_scan_page");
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
            if (const int net_rc = routine::check_network_result(
                    ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
                net_rc < 0) {
                return res;
            } else if (net_rc > 0) {
                --page;
                continue;
            }
            const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
            const auto hits = ctx.ocr->recognize(fv, grid_roi);

            if (has_reward_popup_text(hits)) {
                const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
                (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
                ++res.popups_dismissed;
                PETIT_DBG_LOG(ctx, "[ALBUM] dismiss_reward_popup total=" +
                                       std::to_string(res.popups_dismissed));
                ctx.clock->sleep_s(0.35);
                continue;
            }

            std::vector<std::string> page_names;
            const bool should_record = !(cat == cfg.resume_category && page < cfg.resume_page);
            if (should_record) {
                for (const auto& h : hits) {
                    if (h.text.empty() || h.score < ap.min_name_ocr_score) continue;
                    const std::string normalized = normalize_album_ocr_name(h.text, cat);
                    std::string resolved;
                    if (catalog != nullptr && !catalog->empty()) {
                        const auto matched = resolve_album_species_with_guess(*catalog, h.text, normalized, cat);
                        if (!matched.canonical_name.empty()) {
                            if (matched.guessed) {
                                tab_tel.guessed = true;
                            }
                            resolved = matched.canonical_name;
                        } else if (!normalized.empty()) {
                            res.unmatched_names.push_back(normalized);
                        }
                    } else {
                        resolved = normalized;
                    }
                    if (!resolved.empty()) {
                        if (tab_seen_names.insert(resolved).second) {
                            tab_tel.names.push_back(resolved);
                        }
                        if (seen_names.insert(resolved).second) {
                            page_names.push_back(resolved);
                            res.collected_names.push_back(resolved);
                        }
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

            if (page + 1 >= cfg.max_pages_per_category) {
                break;
            }
            const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
            const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
            (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
            (void)wait_until_grid_settled(ctx, ap, prof.settle_s, current_speed);
        }

        if (!prev_frame.empty()) {
            uid_tracker.observe_pair(ctx, prev_frame.view(), tab_start_frame.view());
        }
        res.tab_telemetry[cat] = std::move(tab_tel);
    }

    res.account_certain = uid_tracker.certain();
    if (!res.stopped) {
        if (!scanned_creature_cats.empty() || !res.collected_names.empty() || !res.skipped_categories.empty()) {
            emit_album_done_with_telemetry(ctx, res.collected_names, scanned_creature_cats, res.skipped_categories,
                                           res.unmatched_names, cfg.overwrite, res.account_certain,
                                           uid_tracker.account_hash(), res.tab_telemetry);
        }
        // 与万象收藏领奖任务保持一致：扫描完成后依次退出大类子页 -> 万象收藏主桌 -> 手机菜单 -> 大世界 HUD。
        if (cfg.verify_entry && !ctx.should_stop()) {
            if (auto exit_cap = ctx.frames->capture(); exit_cap.ok() && !exit_cap.value.empty()) {
                if (is_any_major_album_page(ctx, exit_cap.value.view())) {
                    (void)return_to_album_hub(ctx, ap);
                }
            }
            if (!ctx.should_stop()) {
                auto is_in_album_or_subpage = [&ctx](const ImageView& fv) {
                    return is_album_hub_header(ctx, fv) || is_any_major_album_page(ctx, fv);
                };
                (void)detail::close_subapp_and_phone_to_world(
                    ctx, is_in_album_or_subpage, /*close_phone_if_open=*/true);
            }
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

}  // namespace petit
