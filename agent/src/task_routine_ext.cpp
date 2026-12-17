#include "petit/task_routine_ext.hpp"

#include <algorithm>
#include <cstdint>

#include "petit/json_lite.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

bool read_bool_field(const JsonValue& obj, std::string_view key, bool fallback) {
    if (const auto* v = obj.find(key); v != nullptr) {
        if (v->is_bool()) return v->as_bool(fallback);
        if (v->is_number()) return v->as_int(0) != 0;
    }
    return fallback;
}

int read_int_field(const JsonValue& obj, std::string_view key, int fallback) {
    if (const auto* v = obj.find(key); v != nullptr && v->is_number()) {
        return v->as_int(fallback);
    }
    return fallback;
}

} // namespace

ExtendedDailyConfig ExtendedDailyConfig::from_json(std::string_view json) {
    ExtendedDailyConfig cfg;
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    cfg.star_anchor_enabled = read_bool_field(obj, "star_anchor_enabled", cfg.star_anchor_enabled);
    cfg.star_anchor_limit = std::clamp(
        read_int_field(obj, "star_anchor_limit", cfg.star_anchor_limit), 0, 10);
    if (cfg.star_anchor_limit > 0 && !obj.contains("star_anchor_enabled")) {
        cfg.star_anchor_enabled = true;
    }

    cfg.yunguo_commission_enabled = read_bool_field(obj, "yunguo_commission_enabled", cfg.yunguo_commission_enabled);
    cfg.yunguo_max_orders = std::clamp(
        read_int_field(obj, "yunguo_max_orders", cfg.yunguo_max_orders), 1, 5);

    cfg.crop_market_enabled = read_bool_field(obj, "crop_market_enabled", cfg.crop_market_enabled);
    cfg.crop_market_min_ratio = std::clamp(
        read_int_field(obj, "crop_market_min_ratio", cfg.crop_market_min_ratio), 100, 500);

    cfg.photo_78_enabled = read_bool_field(obj, "photo_78_enabled", cfg.photo_78_enabled);
    cfg.photo_78_browse_count = std::clamp(
        read_int_field(obj, "photo_78_browse_count", cfg.photo_78_browse_count), 1, 20);

    cfg.rebel_stone_enabled = read_bool_field(obj, "rebel_stone_enabled", cfg.rebel_stone_enabled);
    cfg.npc_gift_enabled = read_bool_field(obj, "npc_gift_enabled", cfg.npc_gift_enabled);
    cfg.luca_tree_enabled = read_bool_field(obj, "luca_tree_enabled", cfg.luca_tree_enabled);
    cfg.skip_completed_today = read_bool_field(obj, "skip_completed_today", cfg.skip_completed_today);
    return cfg;
}

bool ExtendedDailyConfig::any_enabled() const noexcept {
    return (star_anchor_enabled && star_anchor_limit > 0) ||
           yunguo_commission_enabled ||
           crop_market_enabled ||
           photo_78_enabled ||
           rebel_stone_enabled ||
           npc_gift_enabled ||
           luca_tree_enabled;
}

int compute_crop_price_ratio_pct(int base_price, int market_price) noexcept {
    if (base_price <= 0 || market_price <= 0) return 0;
    const std::int64_t scaled = static_cast<std::int64_t>(market_price) * 100;
    return static_cast<int>(scaled / static_cast<std::int64_t>(base_price));
}

bool should_sell_crop(const CropMarketQuote& quote, int min_ratio_pct) noexcept {
    if (quote.base_price <= 0 || quote.market_price <= 0) return false;
    const int clamped_threshold = std::clamp(min_ratio_pct, 100, 500);
    return compute_crop_price_ratio_pct(quote.base_price, quote.market_price) >= clamped_threshold;
}

int clamp_star_anchor_buy_count(int requested_limit, int owned_today, int max_daily_cap) noexcept {
    if (requested_limit <= 0 || max_daily_cap <= 0) return 0;
    const int safe_owned = std::max(0, owned_today);
    const int effective_cap = std::min(requested_limit, max_daily_cap);
    return std::max(0, effective_cap - safe_owned);
}

std::vector<std::string> resolve_enabled_subtasks(const ExtendedDailyConfig& cfg) {
    std::vector<std::string> ids;
    if (cfg.star_anchor_enabled && cfg.star_anchor_limit > 0) ids.emplace_back("star_anchor_limit");
    if (cfg.yunguo_commission_enabled) ids.emplace_back("yunguo_commission");
    if (cfg.crop_market_enabled) ids.emplace_back("crop_market_compare");
    if (cfg.photo_78_enabled) ids.emplace_back("photo_78");
    if (cfg.rebel_stone_enabled) ids.emplace_back("rebel_stone");
    if (cfg.npc_gift_enabled) ids.emplace_back("npc_gift");
    if (cfg.luca_tree_enabled) ids.emplace_back("luca_tree");
    return ids;
}

ExtendedDailyResult run_extended_daily(TaskContext& ctx, const ExtendedDailyConfig& cfg) {
    ExtendedDailyResult res;
    const auto planned = resolve_enabled_subtasks(cfg);
    res.subtasks_planned = static_cast<int>(planned.size());

    if (planned.empty()) {
        res.ok = true;
        res.message = "扩展日常未启用任何子项（默认全部关闭），已安全跳过";
        detail::emit_info(ctx, res.message);
        return res;
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
        return res;
    }

    // 安全分支仅完成配置校验与计划编排；具体游戏界面交互在实机分支实现。
    for (const auto& id : planned) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
            return res;
        }
        ++res.subtasks_skipped;
        detail::emit_info(ctx, "扩展日常子项[" + id + "]当前为仅配置模式（待实机分支交互接入）");
    }
    res.ok = true;
    res.message = "扩展日常计划编排完成（计划 " + std::to_string(res.subtasks_planned) + " 项）";
    return res;
}

} // namespace petit
