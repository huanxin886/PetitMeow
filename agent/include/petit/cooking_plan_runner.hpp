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
#include "petit/json_lite.hpp"

namespace petit {

constexpr int kCookMaxBatch = 5;
constexpr int kCookMaxPortions = 999;
constexpr int kCookUnlimitedPortions = -1; // #1494: -1 表示 ∞ 用完为止，0 表示跳过
constexpr int kCookKeepAll = -1;           // #1494: 保留数量 -1 表示 ∞ 全部保留该星级
constexpr int kCookQualityBlockLimit = 3;
constexpr double kCrabRimShareMin = 0.68;  // #1601: 螃蟹螯/腿遮挡外圈残余底色占比下限
constexpr int kInventoryConflictEnoughNamed = 6; // #1601: 滑块已校准时单格读错容忍所需的最小已识别数
inline constexpr std::string_view kCookAllFishReserveKey = "all_fish";
inline constexpr std::string_view kCookGroupRefPrefix = "group:";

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

// ---- #955 / #1494 按星级保留数量、所有鱼类逐星保留与食材预算计算 ----

struct IngredientReserve {
    std::array<int, 4> keep{0, 0, 0, 0}; // 0=无星级, 1..3=对应星级；kCookKeepAll(-1) 表示该星级全部保留
    std::optional<std::vector<int>> stars; // 指定允许使用的星级集合；nullopt 则沿用任务上限
    int total = 0; // 兼容旧格式：全星级合计保留数量

    bool by_star() const;
    bool empty() const;
    bool is_keep_all(int star_level) const;
    bool allows(int star_level, int max_stars = 3) const;
    int kept(int star_level) const;
    std::string describe() const;
};

// #1494：合并单种鱼类与 all_fish 的逐星保留规则（任一为 kCookKeepAll 即全部保留，否则取较大值）。
IngredientReserve merge_fish_reserve(const IngredientReserve& own,
                                     const IngredientReserve& all_fish,
                                     bool is_fish);

// ---- #1446 食材分组与多选槽位展开 ----

struct IngredientGroupMember {
    std::string material_id;
    std::optional<int> max_stars; // 可选单成员星级上限 [1..3]
};

struct IngredientGroupDef {
    std::string id;
    std::string name;
    std::vector<IngredientGroupMember> items;
};

// 按顺序展开槽位中的单品 ID 与 `group:<id>` 引用，去重并保留紧束星级上限。
std::vector<IngredientGroupMember> expand_slot_materials(
    const std::vector<std::string>& slot_refs,
    const std::map<std::string, IngredientGroupDef>& custom_groups,
    const std::map<std::string, std::vector<std::string>>& preset_tag_members);

// ---- #1601 螃蟹防误烧护栏与库存扫描抗遮挡判定 ----

bool is_crab_material_token(std::string_view token_or_name);

// 螃蟹防误烧与厨具槽位准入校验：榨汁机永禁鱼/肉/蟹/非贝类海鲜；
// 开启 crab_guard_enabled 时，泛用槽位（未显式指定 crab）禁止自动选用螃蟹防止误烧。
bool is_ingredient_allowed_for_slot(std::string_view token_or_name,
                                    std::string_view appliance,
                                    bool is_generic_slot,
                                    bool slot_explicitly_accepts_crab = false,
                                    bool crab_guard_enabled = true);

struct CrabOccludedDiscMetrics {
    double rim_share = 0.0;
    double outside_share = 0.0;
};

// #1601：螃蟹/寄居蟹螯腿切断圆圈时，按圆环残余底色占比与外缘干净度补找格子。
bool is_crab_occluded_disc_present(const CrabOccludedDiscMetrics& metrics,
                                   double min_rim_share = kCrabRimShareMin,
                                   double max_outside_share = 0.15);

enum class QuantityDigitCheck {
    HasDigit,
    NoDigit,
    Uncertain,
};

// #1601：区分真实数字墨迹与鱼尾/蟹钳残留的 1..4 像素深色噪点。
QuantityDigitCheck classify_quantity_digit_ink(int dark_ink_px, int panel_px, int disc_px);

// #1601：滑块已校准且仅单格矛盾、已有足够多已识别格时容忍该格记为未知而非中断整次扫描。
bool can_tolerate_single_scan_conflict(bool slider_calibrated,
                                       int conflict_count,
                                       int matching_named_stacks);

// ---- #1492 / #1516 分星级库存增量盘点合并与烹后扣减写回 ----

struct StarredInventoryRecord {
    std::map<std::string, std::vector<int>> items; // 长度 3=[1★,2★,3★]，长度 1=[无星级]
    std::map<std::string, std::set<int>> unread_levels; // 未盘点星级集合，与确认零库存区分
    bool partial_coverage = true;
};

// 仅刷新本次选料盘点读到的星级，不覆盖未读星级，明确区分未读库存与确认零库存。
bool merge_inventory_levels(StarredInventoryRecord& record,
                            const std::map<std::string, std::map<int, int>>& readings,
                            std::string* error_out = nullptr);

// 判断某食材的指定星级（0=无星级, 1..3=对应星级）是否已经核实（非 unread）。
bool is_inventory_level_verified(const StarredInventoryRecord& record,
                                 const std::string& material_id,
                                 int star_level);

// 按实际成菜消耗扣减分星级库存（下限夹紧至 0，未建档/未读星级跳过不制造负库存），返回各食材总扣减数。
std::map<std::string, int> consume_starred_inventory(
    StarredInventoryRecord& record,
    const std::map<std::string, std::map<int, int>>& used);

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
    int target_count = 0; // 0 表示跳过，>0 表示目标轮数/份数，unlimited=true 时做到材料用完
    bool unlimited = false; // #1494: portions/rounds == -1 表示 ∞ 用完为止
    bool mastered = false;
    bool unlock_first = false;
    std::vector<PlanIngredientReq> ingredients;
    std::vector<std::vector<std::string>> slot_materials; // #1408/#1446 每槽位候选食材 ID 或 group:<id>
    std::vector<int> follow_previous; // #1494 持续跟随前一相同候选槽位的槽位索引
    // 区分轮数语义（JSON 显式含 "rounds" 或旧紧凑串 pot:id:rounds）与份数语义（"portions" 或仅 "target_count"）。
    bool target_is_rounds = false;
};

struct CookingPlanSpec {
    std::vector<CookingPlanEntry> entries;
    std::map<std::string, IngredientReserve> reserves;
    std::map<std::string, IngredientGroupDef> ingredient_groups;
    int max_stars = 3;
    bool explore_mode = false; // #1233: 自动探索模式（仅此模式执行探索）
    bool fallback_to_selected = true;
    bool explore_unmastered = false;
    bool crab_guard_enabled = true; // #1601: 螃蟹防误烧护栏（默认开启）
    bool has_fallback_to_selected = false;
    bool has_explore_unmastered = false;
    bool has_crab_guard_enabled = false;
    // 禁用物品清单（与账号级 cooking_backpack.json 同步透传；has_excluded_items 区分显式声明/清空与省略）。
    std::vector<std::string> excluded_items;
    bool has_excluded_items = false;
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

// ---- Wave 2 菜谱工作台双向实时同步指标契约（@@PETIT:METRIC@@） ----

enum class CookingInventorySyncMode {
    Merge,
    Replace,
};

struct CookingInventoryUnresolvedSlot {
    std::string material_id;
    int stars = 0; // 0..3
    int row = 0;   // >= 0
    int col = 0;   // >= 0
    std::string reason;
};

struct CookingInventorySyncPayload {
    CookingInventorySyncMode mode = CookingInventorySyncMode::Merge;
    bool complete = false;
    // mode == Replace: material_id -> [c0]（无星级）或 [c1, c2, c3]（1★..3★）
    std::map<std::string, std::vector<int>> items;
    // mode == Merge: material_id -> {star(0 或 1..3) -> count(>=0)}
    std::map<std::string, std::map<int, int>> readings;
    std::vector<CookingInventoryUnresolvedSlot> unresolved;
};

struct CookingInventorySnapshot {
    std::map<std::string, int> ingredient_counts;
    std::map<std::string, int> proficiency_levels;
    std::vector<std::string> unmastered_recipes;
    bool recognized = false;
    // P2 网格识别扩展：已核实分星级库存、规范名到 material_id 映射与未解析格位（保留旧聚合初始化兼容）。
    StarredInventoryRecord starred_inventory{};
    std::map<std::string, std::string> name_to_material_id;
    std::vector<CookingInventoryUnresolvedSlot> unresolved_slots;
    bool grid_scanned = false;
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
    int rounds_completed = 0;
    int dishes_completed = 0;
    std::map<std::string, int> cooked_counts;
    std::map<std::string, int> consumed_ingredients;
    std::string stop_reason;
    std::string message;
};

struct AutoCookingActionResult {
    bool ok = true;
    bool used_plan_runner = false;
    bool used_fallback = false;
    int recipes_attempted = 0;
    int rounds_completed = 0;
    int dishes_completed = 0;
    std::map<std::string, int> cooked_counts;
    std::map<std::string, int> consumed_ingredients;
    std::string stop_reason;
    std::string message;
};

// 解析 Cooking_Plan JSON 字符串（支持对象或数组及 Kotlin/C++ 双向字段别名；空串返回空计划）。
Result<CookingPlanSpec> parse_cooking_plan_json(std::string_view json_text);

// 统一解析 Cooking_Plan：优先严格 JSON（以 '{' 或 '[' 开头时 fail-closed），同时向后兼容旧 `pot:id:rounds` 紧凑串。
Result<CookingPlanSpec> parse_cooking_plan(std::string_view raw_plan);

// 从 OCR 文本行解析食材库存数量（支持 "番茄 x12" / "番茄 12" / "12/99" 等常见格式）。
std::map<std::string, int> parse_inventory_counts_from_texts(const std::vector<std::string>& lines);

// 从 OCR 文本行解析熟练度与未熟练菜谱列表。
void parse_proficiency_from_texts(const std::vector<std::string>& lines,
                                  std::map<std::string, int>& proficiency_out,
                                  std::vector<std::string>& unmastered_out);

// 构造并校验 phase="cooking_inventory_sync" 协议 JSON（无有效条目时 fail-closed 返回 std::nullopt）。
[[nodiscard]] std::optional<JsonValue> build_cooking_inventory_sync_metric_json(
    const CookingInventorySyncPayload& payload);

// 发射 @@PETIT:METRIC@@ phase="cooking_inventory_sync"（与 Android CookingBackpackStore 契约对齐）。
bool emit_cooking_inventory_sync_metric(TaskContext& ctx,
                                        const CookingInventorySyncPayload& payload);

// 构造并校验 phase="cooking_consumed" 协议 JSON（actual_dishes<=0 或无有效正数消耗时返回 std::nullopt）。
[[nodiscard]] std::optional<JsonValue> build_cooking_consumed_metric_json(
    std::string_view recipe_id,
    int actual_dishes,
    const std::map<std::string, std::map<int, int>>& used_by_mat_star);

// 发射 @@PETIT:METRIC@@ phase="cooking_consumed"（仅在真实成菜且具备已核实 material_id 与星级桶时发射）。
bool emit_cooking_consumed_metric(TaskContext& ctx,
                                  std::string_view recipe_id,
                                  int actual_dishes,
                                  const std::map<std::string, std::map<int, int>>& used_by_mat_star);

// 使用 BackpackItemRecognizer + only_rec 数字 OCR 扫描右侧食材网格；至少识别出一格时返回 true。
bool scan_cooking_inventory_grid(TaskContext& ctx,
                                 const ImageView& frame_bgr,
                                 const BackpackItemRecognizer& recognizer,
                                 CookingInventorySnapshot& snapshot_out,
                                 int cols = 4,
                                 int rows = 4);

// 查询离线菜谱目录（data/cuisine_recipes.json）判断指定菜谱是否显式要求蟹类食材（任意槽位 accepts 含 "crab"）。
// resolver 为空或数据文件缺失时优雅返回 false（失败闭合，不放宽螃蟹护栏）。
[[nodiscard]] bool recipe_explicitly_uses_crab(std::string_view id_or_name,
                                               const ResourceResolver* resolver);

// 当计划条目同时缺少 ingredients 与 slot_materials 时，从离线 cuisine_recipes.json 回填：
// 单一具体食材槽位（如苹果/蛋/奶/肉等 9 项）写入 ingredients 以支持精确扣减，多候选/大类槽位写入 slot_materials。
void hydrate_cooking_plan_entry(CookingPlanEntry& entry, const ResourceResolver* resolver);

// 通过当前画面（优先神经网络食材网格 + 优雅降级 OCR）识别食材库存与菜谱熟练度。
// allow_grid_scan=false 用于烹饪主界面（右侧为 3D 场景与单列圆弧，非 4x4 选料抽屉），仅保留扁平 OCR 与熟练度识别。
CookingInventorySnapshot recognize_inventory_and_proficiency(
    TaskContext& ctx,
    const ImageView& frame_bgr,
    const BackpackItemRecognizer* recognizer_override = nullptr,
    bool allow_grid_scan = true);

// 根据计划、库存、已完成计数与已跳过菜谱集合，挑选下一道可执行菜谱。
std::optional<CookingPlanStepChoice> select_next_planned_recipe(
    const CookingPlanSpec& spec,
    const CookingInventorySnapshot& inventory,
    const std::map<std::string, int>& cooked_counts,
    const std::set<std::string>& skipped_recipes = {});

// 执行多菜谱烹饪计划；识别/切菜失败时按 fallback_to_selected 决定是否回退到当前选中菜谱。
CookingPlanRunResult run_cooking_plan(TaskContext& ctx,
                                      const CookingPlanSpec& spec,
                                      const AutoCookTaskConfig& base_cfg,
                                      const MobileCookingVision* vision_override = nullptr,
                                      const BackpackItemRecognizer* recognizer_override = nullptr);

// PetitAutoCooking 统一路由入口（P1-01）：检测到非空 cooking_plan 时路由至 run_cooking_plan，否则直调 run_auto_cook_task。
AutoCookingActionResult run_auto_cooking_action(TaskContext& ctx,
                                                std::string_view action_param_json,
                                                const MobileCookingVision* vision_override = nullptr,
                                                const BackpackItemRecognizer* recognizer_override = nullptr);

} // namespace petit
