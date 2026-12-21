#pragma once

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"

namespace petit {

constexpr int kCookMaxBatch = 5;
constexpr int kCookMaxPortions = 999;
constexpr int kCookQualityBlockLimit = 3;

// ---- #954 / #1225 料理库存扫描与行级缺漏诊断 ----

struct InventoryScanCell {
    int rank = 0; // 0=白, 1=蓝, 2=紫, 3=金
    int stars = 0;
    std::optional<std::string> name;
    std::optional<int> count;
};

struct InventoryScanStack {
    int rank = 0;
    int stars = 0;
    std::optional<std::string> name;
    std::optional<int> count;
    std::string conflict;

    void merge(const InventoryScanCell& cell);
    bool is_read() const;
};

struct InventoryScanFailure {
    std::string kind; // "icon" or "count"
    std::pair<int, int> slot{0, 0};
    std::string label;
};

struct InventoryScanPageReading {
    int page = 1;
    std::vector<InventoryScanCell> cells;
    std::vector<std::pair<int, int>> slots;
};

struct InventoryScanTally {
    std::map<std::pair<int, int>, InventoryScanStack> stacks;
    std::set<std::pair<int, int>> reported;
    int pages = 0;

    std::vector<InventoryScanFailure> add(const InventoryScanPageReading& reading);
    std::vector<std::pair<int, int>> gaps(int columns = 4) const;
};

// #1225：按行解释哪些格子未被任何一屏识别到（区分单格漏识与翻页行数错位/首尾整行漏识）。
std::vector<std::string> explain_inventory_scan_gaps(
    const std::vector<std::pair<int, int>>& gaps,
    const std::map<int, std::pair<int, int>>& spans);

// ---- #954 菜谱目录扫描完整性校验 ----

constexpr int kRecipePendingProficiency = 0;

struct RecipeTabReading {
    std::string category;
    std::string label;
    std::map<std::string, int> tiers; // 菜名 -> 熟练度（0=待掌握, 1..4=入门..完美, -1=未读清）
    int mastered = 0;
    std::optional<std::pair<int, int>> counts; // {已掌握数, 总数}
    bool ended = false;
    int missed = 0;

    bool complete() const;
};

struct RecipeScanChanges {
    std::map<std::string, int> unlocked;
    std::vector<std::string> locked;
    std::vector<std::string> notes;
};

RecipeScanChanges compute_recipe_scan_changes(
    const std::vector<RecipeTabReading>& readings,
    const std::map<std::string, std::vector<std::string>>& categories);

// ---- #955 按星级保留数量与食材预算计算 ----

struct IngredientReserve {
    std::array<int, 4> keep{0, 0, 0, 0}; // 0=无星级, 1..3=对应星级
    std::optional<std::vector<int>> stars; // 指定允许使用的星级集合；nullopt 则沿用任务上限
    int total = 0; // 兼容旧格式：全星级合计保留数量

    bool by_star() const;
    bool empty() const;
    bool allows(int star_level, int max_stars = 3) const;
    int kept(int star_level) const;
    std::string describe() const;
};

struct IngredientStackSpec {
    int stars = 0;
    int rank = 0;
    std::optional<int> units;
};

struct IngredientPoolBudget {
    std::optional<int> stars;
    int in_range = 0;
    std::optional<int> total;
    int keep = 0;
    int usable = 0;

    std::string describe() const;
};

struct IngredientStockBudget {
    std::vector<IngredientStackSpec> allowed;
    int in_range = 0;
    std::optional<int> total;
    int usable = 0;
    std::string problem; // "", "out_of_range", "unreadable", "reserve_unreadable"
    std::vector<IngredientPoolBudget> pools;
};

IngredientStockBudget evaluate_ingredient_stock(
    const std::vector<IngredientStackSpec>& stacks,
    int max_rank,
    int max_stars,
    const IngredientReserve& reserve);

std::vector<int> split_portions_to_batches(int portions, int max_batch = kCookMaxBatch);

// ---- #955 多菜连续烹饪结束原因分类 ----

enum class CookPlanOutcome {
    Done,
    Skipped,
    Failed,
    Unknown,
};

CookPlanOutcome classify_cook_stop_reason(std::string_view stop_reason);
bool is_quality_cap_stop(std::string_view stop_reason);

// ---- #1277 / #1317 榨汁机混合饮品排除鱼类、肉与非贝类海鲜 ----

// 判断某食材标签/分类是否允许放入指定厨具（juicer 排除鱼类、肉、crab/shrimp/lobster/sea_urchin/any_seafood，贝类/蛋/奶及其他厨具不受限）。
bool is_ingredient_allowed_for_appliance(std::string_view tag_or_category,
                                         std::string_view appliance);

// 按材料大类 + cookingTags 判断是否允许放入指定厨具（带 shellfish 标签的贝类即使含 any_seafood 也允许放入榨汁机）。
bool is_material_allowed_for_appliance(std::string_view category,
                                       const std::vector<std::string>& cooking_tags,
                                       std::string_view appliance);

// 返回自由烹饪食材栏需要检索的分类页签索引（1..7，其中 3=水产鱼类；juicer 混合饮品自动剔除页签 3）。
std::vector<int> inventory_tabs_for_slot(const std::vector<std::string>& accepts,
                                         std::string_view appliance = "");

struct PlanIngredientReq {
    std::string name;
    int count = 1;
};

struct CookingPlanEntry {
    std::string recipe_id;
    std::string recipe_name;
    std::string appliance;
    std::string category; // #1264: "free" 表示自由烹饪专属什锦菜（无菜谱列表、无批量条）
    int target_count = 0; // 0 表示不限/跳过
    bool mastered = false;
    bool unlock_first = false;
    std::vector<PlanIngredientReq> ingredients;
};

struct CookingPlanSpec {
    std::vector<CookingPlanEntry> entries;
    std::map<std::string, IngredientReserve> reserves;
    int max_stars = 3;
    bool explore_mode = false; // #1233: 自动探索模式（仅此模式执行探索）
    bool fallback_to_selected = true;
    bool explore_unmastered = false;
};

// ---- #1264 / #1233 自由烹饪混合菜与批量食谱自动探索 ----

struct CookingInventorySnapshot;

struct FreeCookPlanDecision {
    bool can_cook = false;
    bool is_free_only = false;
    std::string skip_reason; // "", "not_explored"
};

struct ExploreCandidateCheck {
    bool explorable = false;
    bool free_only = false;
    std::string skip_reason; // "", "already_learned", "quality_above_cap", "insufficient_ingredients"
};

// ---- #1303 自由烹饪解锁消耗扣减库存 ----

struct UnlockIngredientUse {
    std::string name;
    int rank = 0;  // 0=普通, 1=绿/良, 2=蓝/珍稀, 3=紫/梦幻, 4=金
    int stars = 0;
    int units = 1;
};

struct FreeCookUnlockOutcome {
    std::string status; // "unlocked", "already", "skipped", "stop"
    std::string text;
    std::string stop_reason;
    std::vector<UnlockIngredientUse> used; // 实际已投入自由烹饪的食材（未开锅时为空）
};

// 按自由烹饪解锁结果扣减库存快照（无论确认解锁还是已开锅但未确认解锁，只要 used 非空即扣减；
// 返回本次按食材名聚合的扣减数量，并可选输出日志摘要）。
std::map<std::string, int> consume_unlock_ingredients(
    CookingInventorySnapshot& inventory,
    const FreeCookUnlockOutcome& outcome,
    std::string* log_summary_out = nullptr);

FreeCookPlanDecision evaluate_free_cook_entry(const CookingPlanEntry& entry,
                                              bool in_handbook_collection,
                                              bool handbook_collection_synced);

ExploreCandidateCheck evaluate_explore_candidate(const CookingPlanEntry& entry,
                                                 int max_quality_rank,
                                                 int required_slot_max_rank,
                                                 bool already_learned_or_collected,
                                                 const CookingInventorySnapshot& inventory);

struct CookingInventorySnapshot {
    std::map<std::string, int> ingredient_counts;
    std::map<std::string, int> proficiency_levels;
    std::vector<std::string> unmastered_recipes;
    bool recognized = false;
};

struct CookingPlanStepChoice {
    std::string recipe_id;
    std::string recipe_name;
    int batch_count = 0;
    bool is_unmastered_explore = false;
};

struct CookingPlanRunResult {
    bool ok = true;
    bool used_fallback = false;
    int recipes_attempted = 0;
    int dishes_completed = 0;
    std::string stop_reason;
    std::string message;
};

// 解析 Cooking_Plan JSON 字符串（空串返回空计划）。
Result<CookingPlanSpec> parse_cooking_plan_json(std::string_view json_text);

// 从 OCR 文本行解析食材库存数量（支持 "番茄 x12" / "番茄 12" / "12/99" 等常见格式）。
std::map<std::string, int> parse_inventory_counts_from_texts(const std::vector<std::string>& lines);

// 从 OCR 文本行解析熟练度与未熟练菜谱列表。
void parse_proficiency_from_texts(const std::vector<std::string>& lines,
                                  std::map<std::string, int>& proficiency_out,
                                  std::vector<std::string>& unmastered_out);

// 通过当前画面 OCR 识别食材库存与菜谱熟练度（无 OCR 或非烹饪界面时优雅降级返回 recognized=false）。
CookingInventorySnapshot recognize_inventory_and_proficiency(TaskContext& ctx,
                                                           const ImageView& frame_bgr);

// 根据计划、库存与已完成计数，挑选下一道可执行菜谱。
std::optional<CookingPlanStepChoice> select_next_planned_recipe(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts);

// 执行多菜谱烹饪计划；识别/切菜失败时按 fallback_to_selected 决定是否回退到当前选中菜谱。
CookingPlanRunResult run_cooking_plan(TaskContext& ctx,
                                      const CookingPlanSpec& spec,
                                      const AutoCookTaskConfig& base_cfg,
                                      const MobileCookingVision* vision_override = nullptr);

} // namespace petit
