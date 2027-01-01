#include "petit/value_cook.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cooking_task.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace {

constexpr std::size_t kMaxPlanLogLines = 20;
constexpr int kPerfectProficiencyTier = 4;

std::string trim_ascii(std::string_view raw) {
    std::size_t start = 0;
    while (start < raw.size() &&
           (raw[start] == ' ' || raw[start] == '\t' || raw[start] == '\r' || raw[start] == '\n')) {
        ++start;
    }
    std::size_t end = raw.size();
    while (end > start &&
           (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
        --end;
    }
    return std::string(raw.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view raw) {
    std::string out(raw);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

std::optional<int> parse_non_negative_int(const JsonValue& val) {
    if (val.is_bool()) {
        return std::nullopt;
    }
    if (val.is_number()) {
        const double d = val.as_double(-1.0);
        if (!std::isfinite(d) || d < 0.0 || d > 999999.0 || std::floor(d) != d) {
            return std::nullopt;
        }
        return static_cast<int>(d);
    }
    if (val.is_string()) {
        const std::string t = trim_ascii(val.as_string());
        if (t.empty() || t.size() > 6) {
            return std::nullopt;
        }
        std::int64_t acc = 0;
        for (char ch : t) {
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            acc = acc * 10 + (ch - '0');
        }
        if (acc > 999999) {
            return std::nullopt;
        }
        return static_cast<int>(acc);
    }
    return std::nullopt;
}

std::optional<bool> parse_bool_option(const JsonValue& val) {
    if (val.is_bool()) {
        return val.as_bool();
    }
    if (val.is_string()) {
        const std::string norm = to_lower_ascii(trim_ascii(val.as_string()));
        if (norm == "true" || norm == "yes" || norm == "1") {
            return true;
        }
        if (norm == "false" || norm == "no" || norm == "0") {
            return false;
        }
    }
    return std::nullopt;
}

std::optional<CookMaxQuality> parse_strict_quality(std::string_view raw) {
    const std::string norm = to_lower_ascii(trim_ascii(raw));
    if (norm == "white" || norm == "normal") return CookMaxQuality::White;
    if (norm == "blue") return CookMaxQuality::Blue;
    if (norm == "purple") return CookMaxQuality::Purple;
    if (norm == "gold") return CookMaxQuality::Gold;
    return std::nullopt;
}

std::string strip_leading_plus(std::string s) {
    if (!s.empty() && s.front() == '+') {
        s.erase(s.begin());
    }
    return s;
}

std::string format_takings_summary(int portions,
                                   int total_cost,
                                   int total_sale,
                                   int total_rounding_tenths,
                                   bool bought) {
    const std::string value_label =
        bought ? "食材成本（肉、蛋、奶按买价，其余按回收价）" : "食材回收价";
    return std::to_string(portions) + " 份，" + value_label + "共 " + std::to_string(total_cost) +
           " 碎钱，成品共卖 " + std::to_string(total_sale) + " 碎钱，凑整多赚 " +
           strip_leading_plus(format_value_cook_signed_tenths(total_rounding_tenths));
}

void log_looser_threshold_hints(TaskContext& ctx,
                                const std::vector<std::vector<ValueUnit>>& slots,
                                const std::map<ValueUnit, int>& stock,
                                int least,
                                const std::set<std::string>& twice) {
    struct LooserOption {
        int threshold;
        const char* label;
    };
    const LooserOption options[2] = {
        {kValueCookLeastGood, "+0.2 及以上"},
        {kValueCookLeastEven, "不少卖就做"},
    };
    bool any_looser = false;
    std::string joined;
    int prev_count = 0;
    for (const auto& opt : options) {
        if (opt.threshold >= least) {
            continue;
        }
        any_looser = true;
        const auto plan = build_value_cook_schedule(slots, stock, opt.threshold, twice);
        int count = 0;
        for (const auto& combo : plan) {
            count += combo.portions;
        }
        if (count > prev_count) {
            if (!joined.empty()) {
                joined += "，";
            }
            joined += std::string("放宽到「") + opt.label + "」还能做 " + std::to_string(count) + " 份";
            prev_count = count;
        }
    }
    if (any_looser) {
        ctx.emit_log("「凑整要求」" + (joined.empty() ? std::string("放宽了也没有能做的搭配") : joined) + "。");
    }
}

std::string kind_display_name(std::string_view kind) {
    if (kind == "fruit") return "水果";
    if (kind == "vegetable") return "蔬菜";
    if (kind == "fish") return "鱼和海鲜";
    if (kind == "flower") return "花";
    return std::string(kind);
}

ValueCookTaskResult run_pantry_value_cook(TaskContext& ctx,
                                          const ValueCookConfig& cfg,
                                          const IngredientTierTable& tiers,
                                          const std::map<std::string, int>& kind_limits,
                                          int least,
                                          const MobileCookingVision* vision_override) {
    ValueCookTaskResult res{};
    const auto& pantry = *cfg.pantry;

    if (pantry.proficiency_tier != kPerfectProficiencyTier) {
        res.ok = false;
        res.stop_reason = "not_perfect";
        res.message = "性价比做饭未完成：「" + pantry.dish_name +
                      "」无法获取最佳收益，请先将熟练度提升至完美。";
        ctx.emit_log(res.message);
        return res;
    }

    if (pantry.units_by_slot.empty()) {
        res.ok = false;
        res.stop_reason = "no_slot_data";
        res.message = "性价比做饭未完成：没有「" + pantry.dish_name + "」的槽位资料。";
        ctx.emit_log(res.message);
        return res;
    }

    // 过滤各槽位允许使用的食材分档与星级上限，并构造 twice 集合（only_choice | 无星级自动续料）。
    std::vector<std::vector<std::string>> raw_accepts = pantry.slot_accepts;
    if (raw_accepts.size() != pantry.units_by_slot.size()) {
        raw_accepts.clear();
        raw_accepts.reserve(pantry.units_by_slot.size());
        for (const auto& slot_units : pantry.units_by_slot) {
            std::vector<std::string> names;
            std::set<std::string> seen;
            for (const auto& u : slot_units) {
                if (seen.insert(u.name).second) {
                    names.push_back(u.name);
                }
            }
            raw_accepts.push_back(std::move(names));
        }
    }

    std::set<std::string> twice = value_cook_only_choice(raw_accepts);
    std::vector<std::vector<ValueUnit>> filtered_slots;
    filtered_slots.reserve(pantry.units_by_slot.size());

    for (std::size_t idx = 0; idx < pantry.units_by_slot.size(); ++idx) {
        std::vector<std::string> slot_names;
        std::set<std::string> seen_names;
        for (const auto& u : pantry.units_by_slot[idx]) {
            if (seen_names.insert(u.name).second) {
                slot_names.push_back(u.name);
            }
        }
        const auto tier_filter = filter_allowed_by_tier(slot_names, tiers, kind_limits);
        const std::set<std::string> allowed_names(tier_filter.names.begin(), tier_filter.names.end());
        if (tier_filter.forced && !tier_filter.names.empty()) {
            ctx.emit_log("第 " + std::to_string(idx + 1) +
                         " 格不收放开的食材，使用其最容易得到的一档。");
        }

        std::vector<ValueUnit> units;
        for (const auto& raw_u : pantry.units_by_slot[idx]) {
            if (allowed_names.count(raw_u.name) == 0) {
                continue;
            }
            if (raw_u.stars > cfg.max_stars) {
                continue;
            }
            ValueUnit adjusted = raw_u;
            if (const IngredientTierInfo* info = tiers.find(raw_u.name); info != nullptr) {
                adjusted.tier = info->level;
            }
            if (value_cook_stays_in_several(adjusted.starred())) {
                twice.insert(adjusted.name);
            }
            units.push_back(std::move(adjusted));
        }
        if (units.empty()) {
            res.ok = false;
            res.stop_reason = "slot_empty";
            res.message = "性价比做饭未完成：第 " + std::to_string(idx + 1) + " 格没有符合条件的可用食材。";
            ctx.emit_log(res.message);
            return res;
        }
        filtered_slots.push_back(std::move(units));
    }

    // 扣除每星级保留量 keep，生成可用库存。
    std::map<ValueUnit, int> usable_stock;
    for (const auto& [unit, count] : pantry.stock) {
        const int usable = std::max(0, count - cfg.keep);
        if (usable > 0) {
            usable_stock[unit] = usable;
        }
    }

    const auto schedule =
        build_value_cook_schedule(filtered_slots, usable_stock, least, twice, cfg.max_portions);
    res.planned_schedule = schedule;

    int plan_portions = 0;
    int plan_cost = 0;
    int plan_sale = 0;
    int plan_rounding = 0;
    bool plan_bought = false;
    for (const auto& combo : schedule) {
        plan_portions += combo.portions;
        plan_cost += combo.total_cost() * combo.portions;
        plan_sale += combo.sale() * combo.portions;
        plan_rounding += combo.rounding() * combo.portions;
        for (const auto& u : combo.units) {
            if (u.bought > 0) {
                plan_bought = true;
            }
        }
    }

    if (!schedule.empty()) {
        ctx.emit_log("搭配方案" +
                     std::string(cfg.max_portions > 0 ? "" : "（做到没有划算的搭配为止）") +
                     "：" + std::to_string(schedule.size()) + " 种搭配，共 " +
                     format_takings_summary(plan_portions, plan_cost, plan_sale, plan_rounding, plan_bought) +
                     "。");
        const std::size_t shown = std::min(schedule.size(), kMaxPlanLogLines);
        for (std::size_t i = 0; i < shown; ++i) {
            ctx.emit_log(std::to_string(i + 1) + ". " + format_value_combo_summary(schedule[i]) +
                         "× " + std::to_string(schedule[i].portions) + " 份");
        }
        if (schedule.size() > kMaxPlanLogLines) {
            ctx.emit_log("……还有 " + std::to_string(schedule.size() - kMaxPlanLogLines) + " 种搭配");
        }
    }

    if (cfg.preview) {
        res.preview_only = true;
        res.portions_completed = plan_portions;
        res.total_cost = plan_cost;
        res.total_sale = plan_sale;
        res.total_rounding_tenths = plan_rounding;
        res.used_bought_ingredient = plan_bought;
        if (schedule.empty()) {
            log_looser_threshold_hints(ctx, filtered_slots, usable_stock, least, twice);
            res.stop_reason = "no_pair";
            res.message = "性价比做饭结束：没有划算的搭配了。";
        } else {
            res.stop_reason = "preview_done";
            res.message = "性价比做饭结束：只看方案，没有做菜。";
        }
        ctx.emit_log(res.message);
        return res;
    }

    if (schedule.empty()) {
        log_looser_threshold_hints(ctx, filtered_slots, usable_stock, least, twice);
        res.ok = true;
        res.stop_reason = "no_pair";
        res.message = "性价比做饭结束：没有划算的搭配了。";
        ctx.emit_log(res.message);
        return res;
    }

    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        res.ok = false;
        res.stop_reason = "stove_unavailable";
        res.message = "性价比做饭未完成：缺少灶台运行依赖（截帧/触控/时钟/坐标映射）。";
        ctx.emit_log(res.message);
        return res;
    }

    for (const auto& combo : schedule) {
        int remaining = combo.portions;
        ctx.emit_log("现在做 " + format_value_combo_summary(combo) + "，" +
                     std::to_string(remaining) + " 份。");
        while (remaining > 0) {
            if (ctx.should_stop()) {
                res.ok = false;
                res.stop_reason = "manual_stop";
                res.message = "性价比做饭已手动停止（已完成 " +
                              std::to_string(res.portions_completed) + " 份）。";
                ctx.emit_log(res.message);
                return res;
            }
            const int batch = std::min(remaining, kValueCookBatch);
            AutoCookTaskConfig cook_cfg{};
            cook_cfg.mode = CookMode::AutoCook;
            cook_cfg.max_quality = cfg.max_quality;
            cook_cfg.auto_max_batch = (batch == kValueCookBatch);
            cook_cfg.target_batch = batch;
            cook_cfg.max_rounds = 1;
            cook_cfg.has_explicit_max_rounds = true;
            if (!pantry.dish_name.empty() && res.rounds_completed == 0) {
                cook_cfg.recipe = pantry.dish_name;
            }

            const AutoCookTaskResult cook_res = run_auto_cook_task(ctx, cook_cfg, vision_override);
            res.rounds_completed += cook_res.rounds_completed;
            const int cooked_portions =
                (cook_res.dishes_completed > 0) ? cook_res.dishes_completed
                                                : (cook_res.rounds_completed * batch);
            res.portions_completed += cooked_portions;
            res.total_cost += combo.total_cost() * cooked_portions;
            res.total_sale += combo.sale() * cooked_portions;
            res.total_rounding_tenths += combo.rounding() * cooked_portions;
            for (const auto& u : combo.units) {
                if (u.bought > 0) {
                    res.used_bought_ingredient = true;
                }
            }

            if (!cook_res.ok || cook_res.rounds_completed == 0) {
                res.ok = cook_res.ok;
                res.stop_reason =
                    cook_res.stop_reason.empty() ? "cook_failed" : cook_res.stop_reason;
                res.message = cook_res.message.empty()
                                  ? "性价比做饭未完成：灶台烹饪中断。"
                                  : cook_res.message;
                ctx.emit_log(res.message);
                return res;
            }
            remaining -= cooked_portions;
        }
    }

    res.ok = true;
    res.stop_reason = (cfg.max_portions > 0 && res.portions_completed >= cfg.max_portions)
                          ? "portions_reached"
                          : "completed";
    res.message = "性价比做饭结束：「" + pantry.dish_name + "」做了 " +
                  format_takings_summary(res.portions_completed, res.total_cost, res.total_sale,
                                         res.total_rounding_tenths, res.used_bought_ingredient) +
                  "。";
    ctx.emit_log(res.message);
    return res;
}

} // namespace

// ---- ValueCookConfig ----

std::optional<int> ValueCookConfig::least_tenths() const noexcept {
    if (least == "best") return kValueCookLeastBest;
    if (least == "good") return kValueCookLeastGood;
    if (least == "even") return kValueCookLeastEven;
    return std::nullopt;
}

ValueCookConfig ValueCookConfig::from_json(const JsonValue& obj) {
    ValueCookConfig cfg{};
    if (!obj.is_object()) {
        cfg.valid = false;
        cfg.invalid_reason = "config_not_object";
        return cfg;
    }

    auto fail = [&](std::string reason) {
        if (cfg.valid) {
            cfg.valid = false;
            cfg.invalid_reason = std::move(reason);
        }
    };

    if (const auto* v = obj.find("least"); v != nullptr) {
        if (!v->is_string()) {
            fail("invalid_least");
        } else {
            const std::string norm = to_lower_ascii(trim_ascii(v->as_string()));
            if (norm == "best" || norm == "good" || norm == "even") {
                cfg.least = norm;
            } else {
                fail("unknown_least:" + v->as_string());
            }
        }
    }

    const JsonValue* portions_val = obj.find("max_portions");
    if (portions_val == nullptr) {
        portions_val = obj.find("portions");
    }
    if (portions_val != nullptr) {
        const auto parsed = parse_non_negative_int(*portions_val);
        if (!parsed.has_value()) {
            fail("invalid_max_portions");
        } else {
            cfg.max_portions = *parsed;
        }
    }

    auto parse_kind_tier = [&](const char* key, std::string& target) {
        if (const auto* v = obj.find(key); v != nullptr) {
            if (!v->is_string()) {
                fail(std::string("invalid_") + key);
            } else {
                const std::string t = trim_ascii(v->as_string());
                if (t.empty()) {
                    fail(std::string("empty_") + key);
                } else {
                    target = t;
                }
            }
        }
    };
    parse_kind_tier("fruit", cfg.fruit);
    parse_kind_tier("vegetable", cfg.vegetable);
    parse_kind_tier("fish", cfg.fish);
    parse_kind_tier("flower", cfg.flower);

    if (const auto* v = obj.find("max_quality"); v != nullptr) {
        if (!v->is_string()) {
            fail("invalid_max_quality");
        } else {
            const auto q = parse_strict_quality(v->as_string());
            if (!q.has_value()) {
                fail("unknown_max_quality:" + v->as_string());
            } else {
                cfg.max_quality = *q;
            }
        }
    }

    if (const auto* v = obj.find("max_stars"); v != nullptr) {
        const auto parsed = parse_non_negative_int(*v);
        if (!parsed.has_value() || *parsed < 1 || *parsed > 3) {
            fail("invalid_max_stars");
        } else {
            cfg.max_stars = *parsed;
        }
    }

    if (const auto* v = obj.find("keep"); v != nullptr) {
        const auto parsed = parse_non_negative_int(*v);
        if (!parsed.has_value()) {
            fail("invalid_keep");
        } else {
            cfg.keep = *parsed;
        }
    }

    if (const auto* v = obj.find("preview"); v != nullptr) {
        const auto parsed = parse_bool_option(*v);
        if (!parsed.has_value()) {
            fail("invalid_preview");
        } else {
            cfg.preview = *parsed;
        }
    }

    return cfg;
}

ValueCookConfig ValueCookConfig::from_json(std::string_view json_text) {
    const std::string trimmed = trim_ascii(json_text);
    if (trimmed.empty()) {
        return ValueCookConfig{};
    }
    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        ValueCookConfig cfg{};
        cfg.valid = false;
        cfg.invalid_reason = "invalid_json";
        return cfg;
    }
    return from_json(parsed.value);
}

ValueCookConfig ValueCookConfig::from_json(const char* json_text) {
    return from_json(json_text != nullptr ? std::string_view(json_text) : std::string_view{});
}

ValueCookConfig ValueCookConfig::from_json(const std::string& json_text) {
    return from_json(std::string_view(json_text));
}

// ---- 配置校验与任务执行 ----

bool validate_value_cook_config(const ValueCookConfig& cfg,
                                const IngredientTierTable& tiers,
                                std::map<std::string, int>* kind_limits_out,
                                std::string* error_out) {
    if (!cfg.valid) {
        if (error_out != nullptr) {
            *error_out = "任务选项不合法（" + cfg.invalid_reason + "）";
        }
        return false;
    }
    if (!cfg.least_tenths().has_value()) {
        if (error_out != nullptr) {
            *error_out = "凑整要求「" + cfg.least + "」无法识别";
        }
        return false;
    }
    if (cfg.max_portions < 0) {
        if (error_out != nullptr) {
            *error_out = "最大份数不能为负数";
        }
        return false;
    }
    if (cfg.max_stars < 1 || cfg.max_stars > 3) {
        if (error_out != nullptr) {
            *error_out = "可用星级必须在 1..3 之间";
        }
        return false;
    }
    if (cfg.keep < 0) {
        if (error_out != nullptr) {
            *error_out = "保留个数不能为负数";
        }
        return false;
    }

    std::map<std::string, int> limits;
    const std::pair<const char*, const std::string&> kinds[4] = {
        {"fruit", cfg.fruit},
        {"vegetable", cfg.vegetable},
        {"fish", cfg.fish},
        {"flower", cfg.flower},
    };
    for (const auto& [kind, tier_id] : kinds) {
        const auto lvl = tiers.resolve_kind_limit(kind, tier_id);
        if (!lvl.has_value()) {
            if (error_out != nullptr) {
                *error_out = "「" + kind_display_name(kind) + "放开到」的「" + tier_id + "」无法识别";
            }
            return false;
        }
        limits[kind] = *lvl;
    }

    if (kind_limits_out != nullptr) {
        *kind_limits_out = std::move(limits);
    }
    return true;
}

ValueCookTaskResult run_value_cook_task(TaskContext& ctx,
                                        const ValueCookConfig& cfg,
                                        const MobileCookingVision* vision_override) {
    ValueCookTaskResult res{};

    if (!cfg.valid) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "性价比做饭未启动：任务选项存在不合法配置（" + cfg.invalid_reason + "）。";
        ctx.emit_log(res.message);
        return res;
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.stop_reason = "manual_stop";
        res.message = "性价比做饭已停止。";
        ctx.emit_log(res.message);
        return res;
    }

    const auto tiers_res = load_ingredient_tiers_from_resolver(ctx.resolver);
    if (!tiers_res.ok()) {
        res.ok = false;
        res.stop_reason = "tiers_missing";
        res.message = "性价比做饭未启动：缺少或无法解析食材分档表 ingredient_tiers.json（" +
                      tiers_res.error + "）。";
        ctx.emit_log(res.message);
        return res;
    }

    std::map<std::string, int> kind_limits;
    std::string cfg_error;
    if (!validate_value_cook_config(cfg, tiers_res.value, &kind_limits, &cfg_error)) {
        res.ok = false;
        res.stop_reason = "invalid_config";
        res.message = "性价比做饭未启动：" + cfg_error + "。";
        ctx.emit_log(res.message);
        return res;
    }

    const int least = *cfg.least_tenths();
    ctx.emit_log("性价比做饭已启动：每份凑整至少 " + format_value_cook_signed_tenths(least) +
                 "，品质上限 " + std::string(cook_max_quality_to_string(cfg.max_quality)) +
                 "，星级上限 " + std::to_string(cfg.max_stars) + "★" +
                 (cfg.keep > 0 ? ("，各星级保留 " + std::to_string(cfg.keep) + " 个") : "") +
                 (cfg.max_portions > 0 ? ("，最多做 " + std::to_string(cfg.max_portions) + " 份")
                                       : "，做到没有划算搭配为止") +
                 "。");

    if (cfg.pantry.has_value()) {
        return run_pantry_value_cook(ctx, cfg, tiers_res.value, kind_limits, least, vision_override);
    }

    // 实时灶台模式：先校验截帧/映射/模板与当前灶台槽位品质，失败即闭合退出，不盲目点击。
    if (ctx.frames == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr ||
        (!cfg.preview && ctx.touch == nullptr)) {
        res.ok = false;
        res.stop_reason = "stove_unavailable";
        res.message = "性价比做饭未完成：缺少灶台运行依赖，无法检测当前烹饪界面。";
        ctx.emit_log(res.message);
        return res;
    }

    MobileCookingVision loaded_vision;
    const MobileCookingVision* vision = vision_override;
    if (vision == nullptr) {
        if (ctx.resolver == nullptr) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少资源解析器，无法加载烹饪视觉模板。";
            ctx.emit_log(res.message);
            return res;
        }
        const auto load_res = loaded_vision.load_from_resolver(*ctx.resolver);
        if (!load_res.ok() || !loaded_vision.auto_cook_ready()) {
            res.ok = false;
            res.stop_reason = "vision_unavailable";
            res.message = "性价比做饭未完成：缺少自动烹饪识别模板，任务无法启动。";
            ctx.emit_log(res.message);
            return res;
        }
        vision = &loaded_vision;
    }

    auto frame_res = ctx.frames->capture();
    if (!frame_res.ok() || frame_res.value.empty()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "性价比做饭未完成：灶台画面截帧失败。";
        ctx.emit_log(res.message);
        return res;
    }
    const ImageView fv = frame_res.value.view();

    const auto cook_btn = vision->detect_cook_button(fv, *ctx.mapper);
    if (!cook_btn.has_value()) {
        res.ok = false;
        res.stop_reason = "stove_not_found";
        res.message = "性价比做饭未完成：未检测到灶台烹饪界面，请选中一道「完美」菜谱后重试。";
        ctx.emit_log(res.message);
        return res;
    }
    if (!cook_btn->enabled) {
        res.ok = false;
        res.stop_reason = "ingredients_exhausted";
        res.message = "性价比做饭结束：当前灶台食材不足或「开始烹饪」不可用。";
        ctx.emit_log(res.message);
        return res;
    }

    const auto slot_report =
        MobileCookingVision::inspect_slots(fv, *ctx.mapper, cfg.max_quality, cook_btn);
    if (!slot_report.allowed) {
        res.ok = false;
        res.stop_reason = slot_report.blocked_reason;
        res.message = "性价比做饭未完成：灶台右侧槽位校验未通过（" + slot_report.blocked_reason + "）。";
        ctx.emit_log(res.message);
        return res;
    }

    if (cfg.preview) {
        res.ok = true;
        res.preview_only = true;
        res.stop_reason = "preview_done";
        res.message = "性价比做饭预览完成：已核验灶台界面（" +
                      std::to_string(slot_report.slots.size()) + " 个食材槽位）与食材分档配置，未执行烹饪。";
        ctx.emit_log(res.message);
        return res;
    }

    // 执行经品质护栏核验的自动烹饪轮次：按 max_portions 拆分 <=5 份批次，或无限份数模式直交 run_auto_cook_task。
    if (cfg.max_portions <= 0) {
        AutoCookTaskConfig cook_cfg{};
        cook_cfg.mode = CookMode::AutoCook;
        cook_cfg.max_quality = cfg.max_quality;
        cook_cfg.auto_max_batch = true;
        cook_cfg.max_rounds = 0;
        const AutoCookTaskResult cook_res = run_auto_cook_task(ctx, cook_cfg, vision);
        res.ok = cook_res.ok;
        res.rounds_completed = cook_res.rounds_completed;
        res.portions_completed = cook_res.dishes_completed;
        res.stop_reason = cook_res.stop_reason;
        res.message = cook_res.message;
        return res;
    }

    int remaining = cfg.max_portions;
    while (remaining > 0) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.stop_reason = "manual_stop";
            res.message = "性价比做饭已手动停止（已完成 " +
                          std::to_string(res.portions_completed) + " 份）。";
            ctx.emit_log(res.message);
            return res;
        }
        const int batch = std::min(remaining, kValueCookBatch);
        AutoCookTaskConfig cook_cfg{};
        cook_cfg.mode = CookMode::AutoCook;
        cook_cfg.max_quality = cfg.max_quality;
        cook_cfg.auto_max_batch = (batch == kValueCookBatch);
        cook_cfg.target_batch = batch;
        cook_cfg.max_rounds = 1;
        cook_cfg.has_explicit_max_rounds = true;

        const AutoCookTaskResult cook_res = run_auto_cook_task(ctx, cook_cfg, vision);
        res.rounds_completed += cook_res.rounds_completed;
        const int done =
            (cook_res.dishes_completed > 0) ? cook_res.dishes_completed
                                            : (cook_res.rounds_completed * batch);
        res.portions_completed += done;
        if (!cook_res.ok || cook_res.rounds_completed == 0) {
            res.ok = cook_res.ok;
            res.stop_reason = cook_res.stop_reason;
            res.message = cook_res.message;
            return res;
        }
        remaining -= done;
    }

    res.ok = true;
    res.stop_reason = "portions_reached";
    res.message = "性价比做饭结束：已完成目标 " + std::to_string(res.portions_completed) +
                  " 份（共 " + std::to_string(res.rounds_completed) + " 轮）。";
    ctx.emit_log(res.message);
    return res;
}

} // namespace petit
