#include "petit/glen_sell.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/shop_craft.hpp"

namespace petit {

namespace {

constexpr double kMinOcrConfidence = 0.72;
constexpr int kMinSliderAdjustSteps = 12;
constexpr int kMaxSliderAdjustStepsCap = 100;

std::string trim_ascii_str(std::string_view s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= 0x20u) ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20u) --b;
    return std::string(s.substr(a, b - a));
}

std::string lower_ascii_str(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

// 严格解析正整数：仅允许可选前导 x/X/× 与空白，随后必须是纯 ASCII [0-9]{1,7}，夹杂任意杂字一律 fail-closed。
std::optional<int> parse_strict_positive_int(std::string_view raw) {
    std::string t = trim_ascii_str(raw);
    if (t.empty()) return std::nullopt;
    if (t[0] == 'x' || t[0] == 'X') {
        t = trim_ascii_str(std::string_view(t).substr(1));
    } else if (t.size() >= 2 && static_cast<unsigned char>(t[0]) == 0xC3u &&
               static_cast<unsigned char>(t[1]) == 0x97u) {
        // UTF-8 乘号 '×'
        t = trim_ascii_str(std::string_view(t).substr(2));
    }
    if (t.empty() || t.size() > 7) return std::nullopt;
    int val = 0;
    for (char ch : t) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        val = val * 10 + (ch - '0');
    }
    return (val > 0) ? std::optional<int>(val) : std::nullopt;
}

// 严格解析滑块数量文案：支持 "selected/total"（如 "1/5"）或纯整数（如 "5"）。
std::optional<GlenSliderQty> parse_slider_fraction_text(std::string_view raw) {
    const std::string t = trim_ascii_str(raw);
    if (t.empty()) return std::nullopt;
    const std::size_t slash = t.find('/');
    if (slash != std::string::npos) {
        if (t.find('/', slash + 1) != std::string::npos) {
            return std::nullopt; // 多个斜杠，拒绝
        }
        const auto left = parse_strict_positive_int(std::string_view(t).substr(0, slash));
        const auto right = parse_strict_positive_int(std::string_view(t).substr(slash + 1));
        if (!left.has_value() || !right.has_value() || *left > *right) {
            return std::nullopt;
        }
        return GlenSliderQty{*left, *right};
    }
    const auto single = parse_strict_positive_int(t);
    if (!single.has_value()) return std::nullopt;
    return GlenSliderQty{*single, *single};
}

bool rect_contains_pt(const Rect& r, Point pt) noexcept {
    return pt.x >= r.x && pt.x < r.right() && pt.y >= r.y && pt.y < r.bottom();
}

// 将自 1970-01-01 起的天数转为公历 YYYY-MM-DD（线程安全、零 locale 依赖）
std::string format_civil_date_from_days(std::int64_t z) {
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const std::uint64_t doe = static_cast<std::uint64_t>(z - era * 146097);
    const std::uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const std::uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::uint64_t mp = (5 * doy + 2) / 153;
    const std::uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::uint64_t m = mp + (mp < 10 ? 3 : -9);
    if (m <= 2) ++y;

    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04lld-%02llu-%02llu",
                  static_cast<long long>(y),
                  static_cast<unsigned long long>(m),
                  static_cast<unsigned long long>(d));
    return std::string(buf);
}

Point map_pt_720(const CoordMapper& mapper, double x720, double y720) {
    const Rect r = detail::map_720(mapper, x720, y720, 1.0, 1.0);
    return {r.x, r.y};
}

} // namespace

// ============================================================================
// QuotaMode / SkipReason / Config / Account & Game Day Helpers
// ============================================================================

GlenQuotaMode parse_glen_quota_mode(std::string_view raw) {
    const std::string s = lower_ascii_str(trim_ascii_str(raw));
    if (s == "unlimited" || s == "today_unlimited") return GlenQuotaMode::Unlimited;
    if (s == "all_species" || s == "all") return GlenQuotaMode::AllSpecies;
    return GlenQuotaMode::TodayQuota;
}

const char* glen_quota_mode_to_id(GlenQuotaMode mode) {
    switch (mode) {
        case GlenQuotaMode::TodayQuota: return "today_quota";
        case GlenQuotaMode::Unlimited: return "unlimited";
        case GlenQuotaMode::AllSpecies: return "all_species";
    }
    return "today_quota";
}

const char* glen_skip_reason_to_id(GlenSkipReason reason) {
    switch (reason) {
        case GlenSkipReason::None: return "none";
        case GlenSkipReason::AlreadySelected: return "already_selected";
        case GlenSkipReason::Undonated: return "undonated";
        case GlenSkipReason::Radiant: return "radiant";
        case GlenSkipReason::NotAquatic: return "not_aquatic";
        case GlenSkipReason::UnknownSpecies: return "unknown_species";
        case GlenSkipReason::InvalidStars: return "invalid_stars";
        case GlenSkipReason::StockMismatch: return "stock_mismatch";
        case GlenSkipReason::LowConfidence: return "low_confidence";
        case GlenSkipReason::NotCaughtToday: return "not_caught_today";
        case GlenSkipReason::ReserveLimit: return "reserve_limit";
        case GlenSkipReason::QuotaExhausted: return "quota_exhausted";
        case GlenSkipReason::QuantityVerifyFailed: return "quantity_verify_failed";
        case GlenSkipReason::DeselectFailed: return "deselect_failed";
    }
    return "unknown";
}

const char* glen_skip_reason_to_zh(GlenSkipReason reason) {
    switch (reason) {
        case GlenSkipReason::None: return "无";
        case GlenSkipReason::AlreadySelected: return "已预选";
        case GlenSkipReason::Undonated: return "未捐赠";
        case GlenSkipReason::Radiant: return "焕彩";
        case GlenSkipReason::NotAquatic: return "非水产";
        case GlenSkipReason::UnknownSpecies: return "未知物种";
        case GlenSkipReason::InvalidStars: return "星级异常";
        case GlenSkipReason::StockMismatch: return "堆叠数不一致";
        case GlenSkipReason::LowConfidence: return "识别置信度低";
        case GlenSkipReason::NotCaughtToday: return "非今日渔获";
        case GlenSkipReason::ReserveLimit: return "触发单格保留";
        case GlenSkipReason::QuotaExhausted: return "今日配额已满";
        case GlenSkipReason::QuantityVerifyFailed: return "数量核对失败";
        case GlenSkipReason::DeselectFailed: return "反选回退失败";
    }
    return "未知";
}

std::string sanitize_glen_account_hash(std::string_view raw) {
    const std::string t = trim_ascii_str(raw);
    if (t.empty() || t == "default") {
        return "default";
    }
    if (t.size() == 21 && t.rfind("acct_", 0) == 0) {
        bool valid_hex = true;
        for (std::size_t i = 5; i < 21; ++i) {
            const char ch = t[i];
            const bool is_lower_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
            if (!is_lower_hex) {
                valid_hex = false;
                break;
            }
        }
        if (valid_hex) {
            return t;
        }
    }
    return "default";
}

std::string glen_game_day_key_utc8(std::int64_t epoch_sec) {
    // UTC+8 每日 06:00 跨日：等同于 (epoch_sec + 8h - 6h) / 86400 = (epoch_sec + 7200) / 86400
    constexpr std::int64_t kShiftSec = 2 * 3600;
    const std::int64_t shifted = epoch_sec + kShiftSec;
    const std::int64_t days = (shifted >= 0) ? (shifted / 86400) : ((shifted - 86399) / 86400);
    return format_civil_date_from_days(days);
}

int GlenSellConfig::effective_reserve_count() const noexcept {
    const int clamped = std::clamp(reserve_count, 0, 99);
    if (quota_mode == GlenQuotaMode::AllSpecies) {
        return std::max(1, clamped);
    }
    return clamped;
}

GlenSellConfig GlenSellConfig::from_json(std::string_view json_text) {
    GlenSellConfig cfg{};
    if (json_text.empty()) return cfg;
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("quota_mode"); v && v->is_string()) {
        cfg.quota_mode = parse_glen_quota_mode(v->as_string());
    }
    if (const auto* v = o.find("exclude_undonated"); v && v->is_bool()) {
        cfg.exclude_undonated = v->as_bool();
    }
    if (const auto* v = o.find("exclude_radiant"); v && v->is_bool()) {
        cfg.exclude_radiant = v->as_bool();
    }
    if (const auto* v = o.find("reserve_count"); v) {
        if (v->is_number()) {
            cfg.reserve_count = std::clamp(v->as_int(1), 0, 99);
        } else if (v->is_string()) {
            try {
                cfg.reserve_count = std::clamp(std::stoi(v->as_string()), 0, 99);
            } catch (...) {}
        }
    }
    if (const auto* v = o.find("auto_confirm_sell"); v && v->is_bool() && v->as_bool()) {
        // 硬安全红线：禁止自动点击出售按钮，直接置 valid=false 拒绝执行
        cfg.auto_confirm_sell = false;
        cfg.valid = false;
        cfg.invalid_reason = "auto_confirm_sell_forbidden";
    }
    if (const auto* v = o.find("account_hash"); v && v->is_string()) {
        cfg.account_hash = sanitize_glen_account_hash(v->as_string());
    }
    if (const auto* v = o.find("stats_file"); v && v->is_string()) {
        const std::string s = trim_ascii_str(v->as_string());
        if (!s.empty()) cfg.stats_file = std::filesystem::path(s);
    }
    if (const auto* v = o.find("now_epoch_sec_override"); v && v->is_number()) {
        cfg.now_epoch_sec_override = static_cast<std::int64_t>(v->as_double(0.0));
    }
    if (const auto* v = o.find("max_scroll_pages"); v && v->is_number()) {
        cfg.max_scroll_pages = std::clamp(v->as_int(8), 1, 20);
    }
    return cfg;
}

// ============================================================================
// TodayFishingRecord
// ============================================================================

int TodayFishingRecord::count_for(std::string_view canonical_species) const {
    const auto it = species_counts.find(std::string(canonical_species));
    return (it == species_counts.end()) ? 0 : std::max(0, it->second);
}

int TodayFishingRecord::total_caught() const {
    int sum = 0;
    for (const auto& [k, v] : species_counts) {
        (void)k;
        if (v > 0) sum += v;
    }
    return sum;
}

Result<TodayFishingRecord> TodayFishingRecord::load_from_json(
    std::string_view json_text,
    std::string_view expected_account_hash,
    std::string_view expected_day_key) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<TodayFishingRecord>::failure("invalid_today_fishing_json");
    }

    TodayFishingRecord rec{};
    rec.account_hash = sanitize_glen_account_hash(expected_account_hash);
    rec.day_key = std::string(expected_day_key);

    const auto& root = parsed.value;
    // 兼容两种结构：
    // 1) 多账号多日结构：{ "accounts": { "<acct>": { "days": { "YYYY-MM-DD": { "species": { ... } } } } } }
    // 2) 扁平单日结构：{ "account_hash": "...", "day_key": "YYYY-MM-DD", "species": { ... } }
    const JsonValue* species_obj = nullptr;
    if (const auto* accounts = root.find("accounts"); accounts && accounts->is_object()) {
        if (const auto* acct_node = accounts->find(rec.account_hash); acct_node && acct_node->is_object()) {
            if (const auto* days = acct_node->find("days"); days && days->is_object()) {
                if (const auto* day_node = days->find(rec.day_key); day_node && day_node->is_object()) {
                    if (const auto* sp = day_node->find("species"); sp && sp->is_object()) {
                        species_obj = sp;
                    } else {
                        species_obj = day_node;
                    }
                }
            }
        }
    } else {
        std::string file_acct = "default";
        if (const auto* av = root.find("account_hash"); av && av->is_string()) {
            file_acct = sanitize_glen_account_hash(av->as_string());
        }
        std::string file_day;
        if (const auto* dv = root.find("day_key"); dv && dv->is_string()) {
            file_day = dv->as_string();
        }
        if (file_acct == rec.account_hash && !file_day.empty() && file_day == rec.day_key) {
            if (const auto* sp = root.find("species"); sp && sp->is_object()) {
                species_obj = sp;
            }
        }
    }

    if (species_obj != nullptr && species_obj->is_object()) {
        for (const auto& [name, val] : species_obj->as_object()) {
            if (!name.empty() && val.is_number()) {
                const int cnt = val.as_int(0);
                if (cnt > 0) {
                    rec.species_counts[name] += cnt;
                }
            }
        }
    }
    return Result<TodayFishingRecord>::success(std::move(rec));
}

Result<TodayFishingRecord> TodayFishingRecord::load_from_file(
    const std::filesystem::path& path,
    std::string_view expected_account_hash,
    std::string_view expected_day_key) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<TodayFishingRecord>::failure("today_fishing_file_not_found");
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return load_from_json(oss.str(), expected_account_hash, expected_day_key);
}

// ============================================================================
// GlenSellSummary & GlenSellPlanner
// ============================================================================

std::string GlenSellSummary::format_zh() const {
    std::ostringstream oss;
    oss << "已检查 " << slots_inspected << " 格，选中 " << slots_selected << " 格共 "
        << total_selected_qty << " 条鱼";
    if (!selected_by_species.empty()) {
        oss << "（";
        bool first = true;
        for (const auto& [sp, qty] : selected_by_species) {
            if (!first) oss << "、";
            first = false;
            oss << sp << "×" << qty;
        }
        oss << "）";
    }
    if (!skip_counts.empty()) {
        oss << "；跳过：";
        bool first = true;
        for (const auto& [reason, cnt] : skip_counts) {
            if (cnt <= 0 || reason == GlenSkipReason::None) continue;
            if (!first) oss << "、";
            first = false;
            oss << glen_skip_reason_to_zh(reason) << "×" << cnt;
        }
    }
    return oss.str();
}

GlenSellPlanner::GlenSellPlanner(GlenSellConfig cfg,
                                 const HarvestCatalog& catalog,
                                 TodayFishingRecord today_record)
    : cfg_(std::move(cfg)),
      catalog_(catalog),
      today_record_(std::move(today_record)),
      remaining_quota_(today_record_.species_counts) {}

GlenSkipReason GlenSellPlanner::canonicalize_known_fish(std::string_view raw_name,
                                                        std::string& out_canonical) const {
    out_canonical.clear();
    if (trim_ascii_str(raw_name).empty()) {
        return GlenSkipReason::UnknownSpecies;
    }
    // 先按无 kind 限制匹配，明确区分「赶海/昆虫（NotAquatic）」与「未知物种（UnknownSpecies）」
    const auto m = catalog_.match(raw_name);
    if (!m.matched) {
        return GlenSkipReason::UnknownSpecies;
    }
    if (m.kind != "fish") {
        return GlenSkipReason::NotAquatic;
    }
    out_canonical = m.canonical_name;
    return GlenSkipReason::None;
}

std::optional<int> GlenSellPlanner::reconcile_stock_count(std::optional<int> tile_stock,
                                                          std::optional<int> bubble_stock) {
    if (tile_stock.has_value() && *tile_stock <= 0) return std::nullopt;
    if (bubble_stock.has_value() && *bubble_stock <= 0) return std::nullopt;
    if (tile_stock.has_value() && bubble_stock.has_value()) {
        if (*tile_stock != *bubble_stock) {
            return std::nullopt; // 两者不一致，fail-closed
        }
        return *tile_stock;
    }
    if (bubble_stock.has_value()) return *bubble_stock;
    if (tile_stock.has_value()) return *tile_stock;
    return std::nullopt;
}

GlenSlotDecision GlenSellPlanner::evaluate(const GlenSlotObservation& obs) const {
    GlenSlotDecision dec{};

    if (obs.already_selected) {
        dec.skip_reason = GlenSkipReason::AlreadySelected;
        return dec;
    }
    if (obs.ocr_score < kMinOcrConfidence) {
        dec.skip_reason = GlenSkipReason::LowConfidence;
        return dec;
    }
    if (cfg_.exclude_undonated && obs.is_undonated) {
        dec.skip_reason = GlenSkipReason::Undonated;
        return dec;
    }
    if (cfg_.exclude_radiant && obs.is_radiant) {
        dec.skip_reason = GlenSkipReason::Radiant;
        return dec;
    }

    std::string canonical;
    const auto species_rc = canonicalize_known_fish(obs.raw_name, canonical);
    if (species_rc != GlenSkipReason::None) {
        dec.skip_reason = species_rc;
        return dec;
    }
    dec.canonical_species = canonical;

    if (obs.star_count < 1 || obs.star_count > 3) {
        dec.skip_reason = GlenSkipReason::InvalidStars;
        return dec;
    }

    const auto stock = reconcile_stock_count(obs.tile_stock, obs.bubble_stock);
    if (!stock.has_value() || *stock <= 0) {
        dec.skip_reason = GlenSkipReason::StockMismatch;
        return dec;
    }
    dec.reconciled_stock = *stock;

    // 今日渔获门槛：TodayQuota / Unlimited 模式仅允许出售今日钓获物种
    if (cfg_.quota_mode != GlenQuotaMode::AllSpecies) {
        if (today_record_.count_for(canonical) <= 0) {
            dec.skip_reason = GlenSkipReason::NotCaughtToday;
            return dec;
        }
    }

    // 单格独立保留件数（严禁跨格池化）
    const int reserve = cfg_.effective_reserve_count();
    const int sellable_in_slot = *stock - reserve;
    if (sellable_in_slot <= 0) {
        dec.skip_reason = GlenSkipReason::ReserveLimit;
        return dec;
    }

    int target_qty = sellable_in_slot;
    if (cfg_.quota_mode == GlenQuotaMode::TodayQuota) {
        const int rem = remaining_quota_for(canonical);
        if (rem <= 0) {
            dec.skip_reason = GlenSkipReason::QuotaExhausted;
            return dec;
        }
        target_qty = std::min(sellable_in_slot, rem);
    }

    dec.should_select = true;
    dec.target_qty = target_qty;
    dec.skip_reason = GlenSkipReason::None;
    return dec;
}

void GlenSellPlanner::commit_selection(const GlenSlotDecision& decision) {
    ++summary_.slots_inspected;
    if (!decision.should_select || decision.target_qty <= 0) {
        if (decision.skip_reason != GlenSkipReason::None) {
            summary_.skip_counts[decision.skip_reason] += 1;
        }
        return;
    }
    ++summary_.slots_selected;
    summary_.total_selected_qty += decision.target_qty;
    summary_.selected_by_species[decision.canonical_species] += decision.target_qty;
    if (cfg_.quota_mode == GlenQuotaMode::TodayQuota) {
        auto it = remaining_quota_.find(decision.canonical_species);
        if (it != remaining_quota_.end()) {
            it->second = std::max(0, it->second - decision.target_qty);
        }
    }
}

void GlenSellPlanner::note_preselected_quota(std::string_view canonical_species, int preselected_qty) {
    if (preselected_qty <= 0 || cfg_.quota_mode != GlenQuotaMode::TodayQuota) return;
    auto it = remaining_quota_.find(std::string(canonical_species));
    if (it != remaining_quota_.end()) {
        it->second = std::max(0, it->second - preselected_qty);
    }
}

void GlenSellPlanner::record_skip(GlenSkipReason reason) {
    ++summary_.slots_inspected;
    if (reason != GlenSkipReason::None) {
        summary_.skip_counts[reason] += 1;
    }
}

int GlenSellPlanner::remaining_quota_for(std::string_view canonical_species) const {
    const auto it = remaining_quota_.find(std::string(canonical_species));
    return (it == remaining_quota_.end()) ? 0 : std::max(0, it->second);
}

// ============================================================================
// GlenSellVision
// ============================================================================

Rect GlenSellVision::forbidden_sell_button_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, kForbiddenSellX720, kForbiddenSellY720,
                           kForbiddenSellW720, kForbiddenSellH720);
}

Rect GlenSellVision::bag_grid_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 880.0, 35.0, 315.0, 610.0);
}

Rect GlenSellVision::undonated_badge_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 545.0, 80.0, 105.0, 45.0);
}

Rect GlenSellVision::stars_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 555.0, 115.0, 60.0, 75.0);
}

Rect GlenSellVision::slider_qty_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 625.0, 424.0, 220.0, 48.0);
}

Rect GlenSellVision::bubble_name_roi(const CoordMapper& mapper) {
    return detail::map_720(mapper, 540.0, 120.0, 310.0, 120.0);
}

Point GlenSellVision::slider_minus_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 623.0, 455.0);
}

Point GlenSellVision::slider_plus_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 845.0, 455.0);
}

Point GlenSellVision::slider_min_point(const CoordMapper& mapper) {
    return map_pt_720(mapper, 658.0, 480.0);
}

std::vector<Rect> GlenSellVision::compute_grid_slot_rects(const CoordMapper& mapper) {
    const Rect g = bag_grid_roi(mapper);
    std::vector<Rect> rects;
    rects.reserve(kGridCols * kGridVisibleRows);
    const double cell_w = static_cast<double>(g.w) / static_cast<double>(kGridCols);
    const double cell_h = static_cast<double>(g.h) / static_cast<double>(kGridVisibleRows);
    for (int r = 0; r < kGridVisibleRows; ++r) {
        for (int c = 0; c < kGridCols; ++c) {
            Rect cell{};
            cell.x = g.x + static_cast<int>(std::lround(c * cell_w));
            cell.y = g.y + static_cast<int>(std::lround(r * cell_h));
            cell.w = std::max(8, static_cast<int>(std::lround(cell_w)));
            cell.h = std::max(8, static_cast<int>(std::lround(cell_h)));
            rects.push_back(cell);
        }
    }
    return rects;
}

bool GlenSellVision::is_point_in_forbidden_sell_zone(Point pt, const CoordMapper& mapper) {
    return rect_contains_pt(forbidden_sell_button_roi(mapper), pt);
}

bool GlenSellVision::safe_glen_click(TaskContext& ctx, Point pt) {
    if (!ctx.touch || !ctx.mapper) return false;
    if (is_point_in_forbidden_sell_zone(pt, *ctx.mapper)) {
        detail::emit_err(ctx, "安全拦截：禁止点击格连「出售」确认按钮禁区");
        return false;
    }
    return ctx.touch->click(pt.x, pt.y);
}

bool GlenSellVision::safe_glen_swipe(TaskContext& ctx, Point from, Point to, int duration_ms) {
    if (!ctx.touch || !ctx.mapper) return false;
    const Rect f = forbidden_sell_button_roi(*ctx.mapper);
    const Rect padded{f.x - 8, f.y - 8, f.w + 16, f.h + 16};
    for (int i = 0; i <= 16; ++i) {
        const double t = static_cast<double>(i) / 16.0;
        const Point p{
            static_cast<int>(std::lround(from.x + (to.x - from.x) * t)),
            static_cast<int>(std::lround(from.y + (to.y - from.y) * t)),
        };
        if (rect_contains_pt(padded, p)) {
            detail::emit_err(ctx, "安全拦截：滑动轨迹穿越格连「出售」确认按钮禁区");
            return false;
        }
    }
    return ctx.touch->swipe(from.x, from.y, to.x, to.y, duration_ms);
}

Image GlenSellVision::compute_bag_grid_signature(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return Image{};
    const Rect r = bag_grid_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 8 || r.h < 8) return Image{};
    constexpr int kSigW = 32;
    constexpr int kSigH = 32;
    Image sig(kSigW, kSigH, PixelFormat::Gray8);
    for (int sy = 0; sy < kSigH; ++sy) {
        const int y = r.y + (sy * r.h) / kSigH;
        const std::uint8_t* src_row = frame_bgr.row(y);
        std::uint8_t* dst_row = sig.row(sy);
        for (int sx = 0; sx < kSigW; ++sx) {
            const int x = r.x + (sx * r.w) / kSigW;
            const std::uint8_t* p = src_row + x * frame_bgr.channels();
            const int luma = (29 * p[0] + 150 * p[1] + 77 * p[2]) >> 8;
            dst_row[sx] = static_cast<std::uint8_t>(std::clamp(luma, 0, 255));
        }
    }
    return sig;
}

bool GlenSellVision::is_tile_selected(const ImageView& frame_bgr,
                                      const Rect& tile_box,
                                      const CoordMapper&) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || tile_box.empty()) {
        return false;
    }
    const Rect tb = tile_box.clamped(frame_bgr.width(), frame_bgr.height());
    if (tb.w < 12 || tb.h < 12) return false;

    // 右上角橙色 '-' 徽章 + 左上角深色选中角标双重核验
    const Rect tr = Rect{tb.x + tb.w * 68 / 100, tb.y, tb.w * 32 / 100, tb.h * 32 / 100}
                        .clamped(frame_bgr.width(), frame_bgr.height());
    const Rect tl = Rect{tb.x, tb.y, tb.w * 36 / 100, tb.h * 32 / 100}
                        .clamped(frame_bgr.width(), frame_bgr.height());
    if (tr.empty() || tl.empty()) return false;

    int orange_px = 0;
    for (int y = tr.y; y < tr.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = tr.x; x < tr.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], r = p[2];
            if (r >= 200 && g >= 90 && g <= 190 && b <= 90 && (r - b) >= 120) {
                ++orange_px;
            }
        }
    }
    const double orange_ratio = static_cast<double>(orange_px) / static_cast<double>(tr.w * tr.h);

    int dark_px = 0;
    for (int y = tl.y; y < tl.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = tl.x; x < tl.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            if (p[0] < 90 && p[1] < 90 && p[2] < 90) {
                ++dark_px;
            }
        }
    }
    const double dark_ratio = static_cast<double>(dark_px) / static_cast<double>(tl.w * tl.h);
    return orange_ratio >= 0.12 && dark_ratio >= 0.15;
}

bool GlenSellVision::is_tile_occupied(const ImageView& frame_bgr, const Rect& tile_box) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || tile_box.empty()) {
        return false;
    }
    const Rect inner = Rect{tile_box.x + tile_box.w / 5, tile_box.y + tile_box.h / 5,
                            std::max(4, tile_box.w * 3 / 5), std::max(4, tile_box.h * 3 / 5)}
                           .clamped(frame_bgr.width(), frame_bgr.height());
    if (inner.empty()) return false;
    double sum = 0.0;
    double sum_sq = 0.0;
    const int n = inner.w * inner.h;
    for (int y = inner.y; y < inner.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = inner.x; x < inner.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const double luma = 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
            sum += luma;
            sum_sq += luma * luma;
        }
    }
    const double mean = sum / static_cast<double>(n);
    const double var = std::max(0.0, sum_sq / static_cast<double>(n) - mean * mean);
    return std::sqrt(var) >= 8.0;
}

bool GlenSellVision::detect_undonated_badge(const ImageView& frame_bgr,
                                            const std::vector<OcrHit>& bubble_ocr_hits,
                                            const CoordMapper& mapper) {
    for (const auto& h : bubble_ocr_hits) {
        if (h.text.find("未捐赠") != std::string::npos || h.text.find("未捐贈") != std::string::npos) {
            return true;
        }
    }
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect r = undonated_badge_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;

    int green_px = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = row + x * frame_bgr.channels();
            const int b = p[0], g = p[1], red = p[2];
            if (g >= 145 && (g - red) >= 35 && (g - b) >= 25) {
                ++green_px;
            }
        }
    }
    return static_cast<double>(green_px) / static_cast<double>(r.w * r.h) >= 0.10;
}

int GlenSellVision::detect_golden_stars(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0;
    const Rect r = stars_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (r.w < 6 || r.h < 9) return 0;

    // 纵切 3 等分带，统计各带金色星标像素占比（支持 1~3 星垂直/斜向排列）
    int stars = 0;
    for (int band = 0; band < 3; ++band) {
        const int y0 = r.y + (r.h * band) / 3;
        const int y1 = r.y + (r.h * (band + 1)) / 3;
        if (y1 <= y0) continue;
        int gold_px = 0;
        const int area = r.w * (y1 - y0);
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* row = frame_bgr.row(y);
            for (int x = r.x; x < r.right(); ++x) {
                const std::uint8_t* p = row + x * frame_bgr.channels();
                const int b = p[0], g = p[1], red = p[2];
                if (red >= 210 && g >= 170 && b <= 115 && (red - b) >= 100) {
                    ++gold_px;
                }
            }
        }
        if (static_cast<double>(gold_px) / static_cast<double>(area) >= 0.08) {
            ++stars;
        }
    }
    return stars;
}

std::optional<GlenSliderQty> GlenSellVision::parse_slider_qty_pair(const std::vector<OcrHit>& ocr_hits,
                                                                   const CoordMapper& mapper) {
    const Rect roi = slider_qty_roi(mapper);
    std::optional<GlenSliderQty> best;
    double best_score = -1.0;
    for (const auto& h : ocr_hits) {
        if (!rect_contains_pt(roi, h.box.center())) continue;
        if (auto q = parse_slider_fraction_text(h.text); q.has_value() && q->selected > 0) {
            if (h.score > best_score) {
                best_score = h.score;
                best = *q;
            }
        }
    }
    return best;
}

std::optional<int> GlenSellVision::parse_slider_qty(const std::vector<OcrHit>& ocr_hits,
                                                    const CoordMapper& mapper) {
    const auto pair = parse_slider_qty_pair(ocr_hits, mapper);
    return pair.has_value() ? std::optional<int>(pair->selected) : std::nullopt;
}

bool GlenSellVision::detect_radiant_text(const std::vector<OcrHit>& ocr_hits) {
    for (const auto& h : ocr_hits) {
        if (h.text.find("焕彩") != std::string::npos || h.text.find("煥彩") != std::string::npos) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// run_glen_sell_daily_fish
// ============================================================================

GlenSellResult run_glen_sell_daily_fish(TaskContext& ctx,
                                        const GlenSellConfig& cfg,
                                        const HarvestCatalog* injected_catalog,
                                        const TodayFishingRecord* injected_record) {
    GlenSellResult res{};
    if (cfg.auto_confirm_sell) {
        res.ok = false;
        res.stop_reason = "auto_confirm_sell_forbidden";
        res.message = "格连每日渔获自动勾选安全拦截：禁止开启 auto_confirm_sell";
        return res;
    }
    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = cfg.invalid_reason.empty() ? "invalid_config" : cfg.invalid_reason;
        res.message = "格连每日渔获自动勾选配置被安全拦截：" + res.stop_reason;
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "格连每日渔获自动勾选缺少必要运行依赖";
        return res;
    }
    if (ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "ocr_unavailable";
        res.message = "格连每日渔获自动勾选依赖 PP-OCR，当前未初始化 OCR 引擎";
        return res;
    }

    HarvestCatalog owned_catalog;
    const HarvestCatalog* catalog = injected_catalog;
    if (catalog == nullptr) {
        if (ctx.resolver != nullptr) {
            (void)owned_catalog.load_default(*ctx.resolver);
        }
        catalog = &owned_catalog;
    }
    if (catalog->empty()) {
        res.ok = false;
        res.stop_reason = "catalog_unavailable";
        res.message = "未加载生物图鉴目录（harvest_catalog.json），已安全中止";
        return res;
    }

    const std::int64_t now_epoch =
        (cfg.now_epoch_sec_override > 0)
            ? cfg.now_epoch_sec_override
            : std::chrono::duration_cast<std::chrono::seconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    const std::string day_key = glen_game_day_key_utc8(now_epoch);
    const std::string acct = sanitize_glen_account_hash(cfg.account_hash);

    TodayFishingRecord record{};
    if (injected_record != nullptr) {
        record = *injected_record;
    } else if (!cfg.stats_file.empty()) {
        auto loaded = TodayFishingRecord::load_from_file(cfg.stats_file, acct, day_key);
        if (loaded.ok()) {
            record = std::move(loaded.value);
        }
    }

    if (cfg.quota_mode != GlenQuotaMode::AllSpecies && record.total_caught() <= 0) {
        res.ok = true;
        res.stop_reason = "no_today_catch_record";
        res.message = "今日（" + day_key + "）暂无渔获记录，已安全结束（未勾选任何鱼类）";
        return res;
    }

    GlenSellPlanner planner(cfg, *catalog, std::move(record));
    detail::emit_info(ctx, "格连每日渔获自动勾选启动：模式=" +
                               std::string(glen_quota_mode_to_id(cfg.quota_mode)) +
                               "，每格保留=" + std::to_string(cfg.effective_reserve_count()) +
                               "（仅勾选，不点击出售）");

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "截屏失败: " + cap0.error;
        return res;
    }
    Image cur_frame = std::move(cap0.value);

    NetworkReconnectGuard net_guard;
    auto check_glen_net = [&](Image& frame, bool force_ocr) -> bool {
        const auto nr = force_ocr
                            ? net_guard.check_and_recover(ctx, frame.view(), nullptr, false)
                            : net_guard.check_throttled(ctx, frame.view(), nullptr, 2.0, true, 8.0);
        if (nr.outcome == NetworkRecoveryOutcome::Fatal) {
            res.ok = false;
            res.stop_reason = nr.error_code.empty() ? "network_fatal" : nr.error_code;
            res.message = nr.message.empty() ? "检测到异常弹窗或网络恢复熔断，已安全中止" : nr.message;
            return false;
        }
        if (nr.outcome == NetworkRecoveryOutcome::Stopped) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "任务已中止";
            return false;
        }
        if (nr.recovered()) {
            res.ok = false;
            res.stop_reason = "network_reconnected_left_glen";
            res.message = "断线重连后已回到主世界，格连出售页已关闭，安全中止";
            return false;
        }
        return true;
    };

    auto is_on_overworld_hud = [&](const ImageView& frame) -> bool {
        const Rect hud_roi = detail::map_720(*ctx.mapper, 820.0, 0.0, 460.0, 140.0)
                                 .clamped(frame.width(), frame.height());
        const auto hud_hits = detail::ocr_roi(ctx, frame, hud_roi);
        for (const auto& h : hud_hits) {
            if (is_shop_overworld_hud_text(h.text)) {
                return true;
            }
        }
        return false;
    };

    if (!check_glen_net(cur_frame, false)) {
        res.summary = planner.summary();
        return res;
    }
    if (is_on_overworld_hud(cur_frame.view())) {
        res.ok = false;
        res.stop_reason = "not_on_glen_sell_screen";
        res.message = "检测到当前处于 3D 大世界界面而非格连出售页，已安全中止（零点击）";
        res.summary = planner.summary();
        return res;
    }

    const auto slot_rects = GlenSellVision::compute_grid_slot_rects(*ctx.mapper);
    for (int page = 0; page < cfg.max_scroll_pages && !ctx.should_stop(); ++page) {
        if (!check_glen_net(cur_frame, false)) {
            res.summary = planner.summary();
            return res;
        }
        if (is_on_overworld_hud(cur_frame.view())) {
            res.ok = false;
            res.stop_reason = "not_on_glen_sell_screen";
            res.message = "翻页过程中检测到已退回 3D 大世界界面，已安全中止";
            res.summary = planner.summary();
            return res;
        }

        const Image prev_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper);

        for (const Rect& tile : slot_rects) {
            if (ctx.should_stop()) break;
            if (!check_glen_net(cur_frame, false)) {
                res.summary = planner.summary();
                return res;
            }
            if (!GlenSellVision::is_tile_occupied(cur_frame.view(), tile)) {
                continue;
            }
            if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                planner.record_skip(GlenSkipReason::AlreadySelected);
                continue;
            }

            // 读取格子右下角堆叠数字
            const Rect tile_num_roi = Rect{tile.x + tile.w / 2, tile.y + tile.h * 60 / 100,
                                           tile.w / 2, tile.h * 40 / 100}
                                          .clamped(cur_frame.width(), cur_frame.height());
            const auto tile_hits = detail::ocr_roi(ctx, cur_frame.view(), tile_num_roi);
            std::optional<int> tile_stock;
            for (const auto& h : tile_hits) {
                if (auto n = parse_strict_positive_int(h.text); n.has_value() && *n > 0) {
                    tile_stock = *n;
                    break;
                }
            }

            // 点击格子弹出详情与滑块（走安全禁区拦截）
            if (!GlenSellVision::safe_glen_click(ctx, tile.center())) {
                res.ok = false;
                res.stop_reason = "forbidden_sell_zone_blocked";
                res.message = "触控落点命中出售按钮禁区，已中止";
                res.summary = planner.summary();
                return res;
            }
            ctx.clock->sleep_s(0.32);

            auto cap_b = ctx.frames->capture();
            if (!cap_b.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + cap_b.error;
                res.summary = planner.summary();
                return res;
            }
            cur_frame = std::move(cap_b.value);

            const auto name_hits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::bubble_name_roi(*ctx.mapper));
            const auto qty_hits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::slider_qty_roi(*ctx.mapper));
            const auto slider_pair = GlenSellVision::parse_slider_qty_pair(qty_hits, *ctx.mapper);

            GlenSlotObservation obs{};
            obs.already_selected = false;
            obs.is_undonated = GlenSellVision::detect_undonated_badge(cur_frame.view(), name_hits, *ctx.mapper);
            obs.is_radiant = GlenSellVision::detect_radiant_text(name_hits);
            obs.star_count = GlenSellVision::detect_golden_stars(cur_frame.view(), *ctx.mapper);
            obs.tile_stock = tile_stock;
            if (slider_pair.has_value()) {
                obs.bubble_stock = slider_pair->total.value_or(slider_pair->selected);
            }

            for (const auto& h : name_hits) {
                const std::string t = trim_ascii_str(h.text);
                if (t.empty() || t.find("未捐赠") != std::string::npos) continue;
                if (obs.raw_name.empty() || h.score > obs.ocr_score) {
                    obs.raw_name = t;
                    obs.ocr_score = h.score;
                }
            }
            if (obs.raw_name.empty()) {
                obs.ocr_score = 0.0;
            }

            const GlenSlotDecision dec = planner.evaluate(obs);
            if (!dec.should_select) {
                // 反选回退：点击右上角橙色 '-' 取消选中
                const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
                if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                    (void)GlenSellVision::safe_glen_click(ctx, deselect_pt);
                    ctx.clock->sleep_s(0.25);
                    if (auto cap_d = ctx.frames->capture(); cap_d.ok()) {
                        cur_frame = std::move(cap_d.value);
                    }
                    if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                        planner.record_skip(GlenSkipReason::DeselectFailed);
                        continue;
                    }
                }
                planner.record_skip(dec.skip_reason);
                continue;
            }

            // 按目标数量调整滑块并二次核对（动态步数上限支持大堆叠，上限 100 步防死循环）
            std::optional<int> cur_qty =
                slider_pair.has_value() ? std::optional<int>(slider_pair->selected) : std::nullopt;
            const int max_steps =
                cur_qty.has_value()
                    ? std::clamp(std::abs(*cur_qty - dec.target_qty) + 4,
                                 kMinSliderAdjustSteps, kMaxSliderAdjustStepsCap)
                    : kMinSliderAdjustSteps;
            for (int step = 0; step < max_steps && cur_qty.has_value() && *cur_qty != dec.target_qty && !ctx.should_stop(); ++step) {
                const Point adj_pt = (*cur_qty > dec.target_qty)
                                         ? GlenSellVision::slider_minus_point(*ctx.mapper)
                                         : GlenSellVision::slider_plus_point(*ctx.mapper);
                (void)GlenSellVision::safe_glen_click(ctx, adj_pt);
                ctx.clock->sleep_s(0.16);
                auto cap_q = ctx.frames->capture();
                if (!cap_q.ok()) break;
                cur_frame = std::move(cap_q.value);
                const auto qhits = detail::ocr_roi(ctx, cur_frame.view(), GlenSellVision::slider_qty_roi(*ctx.mapper));
                const auto qpair = GlenSellVision::parse_slider_qty_pair(qhits, *ctx.mapper);
                cur_qty = qpair.has_value() ? std::optional<int>(qpair->selected) : std::nullopt;
            }

            if (!cur_qty.has_value() || *cur_qty != dec.target_qty) {
                const Point deselect_pt{tile.x + tile.w * 84 / 100, tile.y + tile.h * 16 / 100};
                (void)GlenSellVision::safe_glen_click(ctx, deselect_pt);
                ctx.clock->sleep_s(0.25);
                if (auto cap_d = ctx.frames->capture(); cap_d.ok()) {
                    cur_frame = std::move(cap_d.value);
                }
                if (GlenSellVision::is_tile_selected(cur_frame.view(), tile, *ctx.mapper)) {
                    planner.record_skip(GlenSkipReason::DeselectFailed);
                } else {
                    planner.record_skip(GlenSkipReason::QuantityVerifyFailed);
                }
                continue;
            }

            planner.commit_selection(dec);
        }

        if (ctx.should_stop() || page + 1 >= cfg.max_scroll_pages) break;
        const Rect groi = GlenSellVision::bag_grid_roi(*ctx.mapper);
        const int sx = groi.x + groi.w / 2;
        const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
        const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
        if (!GlenSellVision::safe_glen_swipe(ctx, Point{sx, y_low}, Point{sx, y_high}, 320)) {
            res.ok = false;
            res.stop_reason = "forbidden_sell_zone_blocked";
            res.message = "翻页滑动轨迹穿过出售按钮禁区，已中止";
            res.summary = planner.summary();
            return res;
        }
        ctx.clock->sleep_s(0.45);
        auto next_cap = ctx.frames->capture();
        if (!next_cap.ok()) break;
        cur_frame = std::move(next_cap.value);
        const Image next_sig = GlenSellVision::compute_bag_grid_signature(cur_frame.view(), *ctx.mapper);
        if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
            break;
        }
    }

    res.summary = planner.summary();
    res.stop_reason = ctx.should_stop() ? "manual_stop" : "";
    res.ok = !ctx.should_stop();
    res.message = "格连每日渔获自动勾选完成（未自动出售，请人工确认后点击出售）：" + res.summary.format_zh();
    return res;
}

} // namespace petit
