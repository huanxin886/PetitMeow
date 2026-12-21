#include "petit/glen_sell.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"

namespace petit {

namespace {

constexpr double kMinOcrConfidence = 0.72;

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
    const int written = std::snprintf(buf, sizeof(buf), "%04lld-%02llu-%02llu",
                                      static_cast<long long>(y),
                                      static_cast<unsigned long long>(m),
                                      static_cast<unsigned long long>(d));
    if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(buf)) {
        return {};
    }
    return std::string(buf, static_cast<std::size_t>(written));
}

} // namespace

// ============================================================================
// QuotaMode / SkipReason / Config / Account & Game Day Helpers
// ============================================================================

GlenQuotaMode parse_glen_quota_mode(std::string_view raw) {
    const std::string s = common::to_lower_ascii(common::trim_ascii_view(raw));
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
    const std::string t = common::trim_ascii(raw);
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
            if (const auto parsed_int = common::parse_int(v->as_string()); parsed_int.has_value()) {
                cfg.reserve_count = std::clamp(*parsed_int, 0, 99);
            }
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
        const std::string s = common::trim_ascii(v->as_string());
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
    if (common::trim_ascii_view(raw_name).empty()) {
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

} // namespace petit
