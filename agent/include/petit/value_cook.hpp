#pragma once

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "petit/cooking_task.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"

namespace petit {

// ---- 1. 性价比做饭常量与凑整收益数学（上游 PR #1753 + #1879） ----

inline constexpr int kValueCookBatch = 5;
inline constexpr int kValueCookLeastBest = 4; // +0.4 碎钱/份
inline constexpr int kValueCookLeastGood = 2; // +0.2 及以上
inline constexpr int kValueCookLeastEven = 0; // 不少卖就做（0 及以上）

// 「完美」熟练度售价：floor((12 * total_price + 5) / 10)，对应 round(total_price * 1.2)。
[[nodiscard]] int value_cook_perfect_sale(int total_price) noexcept;

// 四舍五入额外收益（单位：0.1 碎钱），按 total_price % 5 周期性取 +4, +2, 0, -2, -4。
[[nodiscard]] int value_cook_rounding_tenths(int total_price) noexcept;

// 格式化带符号的 0.1 碎钱数值（如 4 -> "+0.4"，0 -> "0"，-2 -> "-0.2"）。
[[nodiscard]] std::string format_value_cook_signed_tenths(int tenths);

// ---- 2. 自动续料规则（上游 PR #1879） ----

// 同一种食材放入多个槽位时，游戏是否持续全部续回同一种：
// 无星级食材（水果/蔬菜/花）稳定留在多格；有星级鱼类可能被游戏替换，禁止同种入两格。
[[nodiscard]] bool value_cook_stays_in_several(bool starred) noexcept;

// 统计在多于一个槽位中作为唯一可选食材出现的名字（如珍蟹腌笃鲜两格均只收「竹笋」）。
[[nodiscard]] std::set<std::string> value_cook_only_choice(
    const std::vector<std::vector<std::string>>& slot_accepts);

// 判断除 shared_indices 指定的槽位外，是否没有任何其他槽位接受 name（用于判定自动续料账本是否独占）。
[[nodiscard]] bool value_cook_alone_for_refill(
    const std::vector<int>& shared_indices,
    const std::string& name,
    const std::vector<std::vector<std::string>>& slot_accepts);

// ---- 3. 食材分档表（resource/data/ingredient_tiers.json） ----

struct IngredientTierInfo {
    std::string kind;      // "fruit" / "vegetable" / "fish" / "flower"
    int level = 1;         // 1 起递增，1 为最容易获得
    std::string tier_name; // 分档 ID，如 "tree" / "crop" / "home" / "shop"
};

struct IngredientTierStep {
    std::string kind;
    std::string id;
    int level = 1;
    std::vector<std::string> names;
};

struct IngredientTierTable {
    int version = 0;
    std::map<std::string, std::vector<IngredientTierStep>> by_kind;
    std::map<std::string, IngredientTierInfo> by_name;

    [[nodiscard]] bool empty() const noexcept { return by_name.empty(); }
    [[nodiscard]] const IngredientTierInfo* find(std::string_view name) const;
    [[nodiscard]] std::optional<int> resolve_kind_limit(std::string_view kind,
                                                        std::string_view tier_id) const;
};

[[nodiscard]] Result<IngredientTierTable> load_ingredient_tiers_json(std::string_view json_text);
[[nodiscard]] Result<IngredientTierTable> load_ingredient_tiers_file(const std::filesystem::path& path);
[[nodiscard]] Result<IngredientTierTable> load_ingredient_tiers_from_resolver(
    const ResourceResolver* resolver);

struct TierFilterResult {
    std::vector<std::string> names;
    bool forced = false; // 槽位不收放开档位内的食材时被迫取其最低档位，置 true
};

// 按各品类放开档位过滤槽位候选食材；未入分档表的商店食材（肉/蛋/奶）在槽位仅收它们时原样返回。
[[nodiscard]] TierFilterResult filter_allowed_by_tier(
    const std::vector<std::string>& names,
    const IngredientTierTable& table,
    const std::map<std::string, int>& kind_limits);

// ---- 4. 性价比搭配规划核心数据结构与算法 ----

struct ValueUnit {
    int price = 0;
    std::string name;
    int stars = 0;  // 0 表示无星级，1..3 表示星级
    int tier = 1;   // 同类内获取难度档位（不参与相等/序关系比较，与上游 Unit(compare=False) 对齐）
    int bought = 0; // 商店买价（如肉/蛋/奶 = 10，其余为 0；不参与相等/序关系比较）

    [[nodiscard]] int cost() const noexcept { return std::max(price, bought); }
    [[nodiscard]] bool starred() const noexcept { return stars > 0; }
    [[nodiscard]] std::string display_name() const {
        return stars > 0 ? (name + " " + std::to_string(stars) + "★") : name;
    }

    [[nodiscard]] bool operator==(const ValueUnit& other) const noexcept {
        return price == other.price && name == other.name && stars == other.stars;
    }
    [[nodiscard]] bool operator!=(const ValueUnit& other) const noexcept {
        return !(*this == other);
    }
    [[nodiscard]] bool operator<(const ValueUnit& other) const noexcept {
        if (price != other.price) return price < other.price;
        if (name != other.name) return name < other.name;
        return stars < other.stars;
    }
};

struct ValueCombo {
    std::vector<ValueUnit> units;
    int portions = 0;

    [[nodiscard]] int total_price() const noexcept;
    [[nodiscard]] int total_cost() const noexcept;
    [[nodiscard]] int sale() const noexcept;
    [[nodiscard]] int rounding() const noexcept;
    [[nodiscard]] std::vector<ValueUnit> key() const;

    [[nodiscard]] bool operator==(const ValueCombo& other) const = default;
};

// 计算当前库存在指定组合下最多能做的份数（同一 unit 占多格时按出现次数平分）。
[[nodiscard]] int value_cook_portions(const std::vector<ValueUnit>& units,
                                      const std::map<ValueUnit, int>& stock);

// 选出下一组最优搭配（精确实现上游 PR #1753 + #1879 合并规则）。
[[nodiscard]] std::optional<ValueCombo> pick_best_value_combo(
    const std::vector<std::vector<ValueUnit>>& slots,
    const std::map<ValueUnit, int>& stock,
    int least,
    const std::set<std::string>& twice = {},
    const std::vector<ValueUnit>& current = {},
    const std::set<std::vector<ValueUnit>>& skipped = {});

// 连续规划整套性价比烹饪方案（limit <= 0 表示做到没有划算搭配为止）。
[[nodiscard]] std::vector<ValueCombo> build_value_cook_schedule(
    const std::vector<std::vector<ValueUnit>>& slots,
    const std::map<ValueUnit, int>& stock,
    int least,
    const std::set<std::string>& twice = {},
    int limit = 0);

// 格式化单条搭配日志（含商店买价成本与净盈利说明）。
[[nodiscard]] std::string format_value_combo_summary(const ValueCombo& combo);

// ---- 5. 性价比做饭任务配置与执行入口 ----

struct ValueCookPantrySpec {
    std::string dish_name;
    int proficiency_tier = 4; // 4 = 完美（×1.2）；非 4 拒绝执行
    std::vector<std::vector<std::string>> slot_accepts;
    std::vector<std::vector<ValueUnit>> units_by_slot;
    std::map<ValueUnit, int> stock;
};

struct ValueCookConfig {
    std::string least = "best";      // "best" (+0.4) / "good" (+0.2) / "even" (0)
    int max_portions = 0;            // [0, 999]，0 表示不限份数
    std::string fruit = "tree";      // tree / islet_tree / crop / bred / limited
    std::string vegetable = "crop";  // bamboo / crop / mushroom / bred
    std::string fish = "home";       // home / beach / islet / limited
    std::string flower = "shop";     // shop / islet / bred / limited
    CookMaxQuality max_quality = CookMaxQuality::White;
    int max_stars = 2;               // 1..3
    int keep = 0;                    // [0, 999] 每种食材每个星级保留数量
    bool preview = false;            // true = 仅预览方案不点击烹饪

    bool valid = true;
    std::string invalid_reason;

    // 可选预扫描/单测注入的食材库存快照；生产实时灶台运行默认为空。
    std::optional<ValueCookPantrySpec> pantry;

    [[nodiscard]] std::optional<int> least_tenths() const noexcept;

    [[nodiscard]] static ValueCookConfig from_json(const JsonValue& obj);
    [[nodiscard]] static ValueCookConfig from_json(std::string_view json_text);
    [[nodiscard]] static ValueCookConfig from_json(const char* json_text);
    [[nodiscard]] static ValueCookConfig from_json(const std::string& json_text);
};

struct ValueCookTaskResult {
    bool ok = true;
    int rounds_completed = 0;
    int portions_completed = 0;
    int total_cost = 0;
    int total_sale = 0;
    int total_rounding_tenths = 0;
    bool used_bought_ingredient = false;
    bool preview_only = false;
    std::string stop_reason;
    std::string message;
    std::vector<ValueCombo> planned_schedule;
};

struct ValueCookPickerCell {
    int col = 0;               // 0..3（720p 左侧 4 列食材网格）
    int row = 0;               // 当前页行号（0 起）
    Point center{};            // 帧内像素坐标
    MobileCookSlotRarity rarity = MobileCookSlotRarity::Unknown;
    int stars = 0;             // 0 表示无星级，1..3 表示星级
    std::optional<int> count;  // 堆叠数量（读不出时为 std::nullopt）
    std::string name;          // 识别出的食材标准中文名（来自神经原型库或详情卡 OCR）
    int item_id = 0;
    bool greyed = false;       // 灰显不可选（该槽位不接受此食材）
    bool has_minus_badge = false;
    Point minus_pt{};          // 橙色去料「-」角标中心（用于清空旧选料）
};

// 检测灶台右侧槽位点开后的左侧食材选择列表是否已打开（标题 OCR 或 4 列网格特征）。
[[nodiscard]] bool is_value_cook_slot_picker_open(TaskContext& ctx,
                                                  const ImageView& frame_bgr,
                                                  const CoordMapper& mapper);

// 扫描灶台选格列表当前页的可见食材格位（复用 720p 4 列网格、品质底色分类、奶油星标与堆叠数字识别）。
[[nodiscard]] std::vector<ValueCookPickerCell> scan_value_cook_picker_page(
    TaskContext& ctx,
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const BackpackItemRecognizer* recognizer = nullptr);

// 校验候选格位是否满足性价比做饭的全部安全护栏（禁炫彩/未知、品质上限、星级上限与保留件数）。
[[nodiscard]] bool value_cook_picker_cell_allowed(const ValueCookPickerCell& cell,
                                                  const ValueCookConfig& cfg,
                                                  int required_portions = 1,
                                                  std::string* blocked_reason_out = nullptr) noexcept;

[[nodiscard]] bool validate_value_cook_config(const ValueCookConfig& cfg,
                                              const IngredientTierTable& tiers,
                                              std::map<std::string, int>* kind_limits_out = nullptr,
                                              std::string* error_out = nullptr);

[[nodiscard]] ValueCookTaskResult run_value_cook_task(
    TaskContext& ctx,
    const ValueCookConfig& cfg,
    const MobileCookingVision* vision_override = nullptr);

} // namespace petit
