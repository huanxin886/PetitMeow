#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cooking_plan_runner.hpp"
#include "petit/cooking_task.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/tasks.hpp"

namespace petit {

// ============================================================================
// Wave 4 料理只读扫描与独立菜谱探索模块
//   1) PetitCookingInventoryScan : 只读翻页扫描自由烹饪食材库存，发射
//      @@PETIT:METRIC@@ phase="cooking_inventory_scan_result"
//   2) PetitCookingRecipeScan    : 只读扫描 4 类菜谱解锁/熟练度/精通态，发射
//      @@PETIT:METRIC@@ phase="cooking_recipe_scan_result"
//   3) PetitRecipeExplore        : 独立菜谱探索任务，支持 hint/current/pending/catalog
//      四模式；严禁消耗炫彩/未知/超品质食材，hint 模式严格零消耗仅发射
//      @@PETIT:METRIC@@ phase="recipe_explore_hint"
// ============================================================================

inline constexpr int kCookingScanExploreSchemaVersion = 1;
inline constexpr std::string_view kCookingInventoryScanResultPhase = "cooking_inventory_scan_result";
inline constexpr std::string_view kCookingRecipeScanResultPhase = "cooking_recipe_scan_result";
inline constexpr std::string_view kRecipeExploreHintPhase = "recipe_explore_hint";

inline constexpr int kCookingScanMaxScrollPagesHardCap = 60;
inline constexpr int kRecipeScanMaxScrollPagesHardCap = 30;
inline constexpr int kRecipeExploreMaxRunsHardCap = 100;
inline constexpr int kRecipeExploreMaxReserveHardCap = 999;

// ---- 1. 扫描料理库存（PetitCookingInventoryScan） ----

struct CookingInventoryScanConfig {
    std::string session;
    std::string account_key;
    int max_scroll_pages = 18;      // [1, 60] 翻页硬上限，防止异常界面无限滚动
    int columns = 4;                // [1, 8] 食材网格列数（移动端 4 列）
    bool read_unknown_card_ocr = true; // 未识别图标时可点选读名称卡片后立即退槽（零消耗）
    bool allow_all_tab_click = true;   // 扫描前尝试切换至「全部」分类
    double scroll_settle_s = 0.28;
    double tap_settle_s = 0.16;
    int end_repeats = 2;            // 连续静止翻页次数达到该值判定到达底部
    bool emit_metric = true;

    bool valid = true;
    std::string invalid_reason;

    [[nodiscard]] static CookingInventoryScanConfig from_json(std::string_view json_text);
};

struct CookingInventoryScanUnresolved {
    std::string material_id;
    std::string name;
    std::optional<int> rank; // 0=白, 1=蓝, 2=紫, 3=金, nullopt=缺格
    int stars = 0;           // 0..3
    int row = 0;
    int col = 0;
    std::optional<int> count;
    std::string reason; // "icon_unrecognized" / "count_unreadable" / "conflict" / "star_unverified" / "gap" / "unknown_material_id"
};

struct CookingInventoryScanResult {
    bool ok = false;
    bool stopped = false;
    bool complete = false;  // 已翻到底且未截断，可用于全量覆盖同步
    bool truncated = false; // 命中 max_scroll_pages 硬上限提前收口
    int pages_scanned = 0;
    int named_stacks = 0;
    std::string session;
    std::string account_key;
    // material_id（或离线无目录时的规范中文名）-> [count]（无星级）或 [1★, 2★, 3★]
    std::map<std::string, std::vector<int>> items;
    std::vector<CookingInventoryScanUnresolved> unresolved;
    std::vector<std::string> warnings;
    std::string stop_reason;
    std::string message;
};

[[nodiscard]] JsonValue build_cooking_inventory_scan_result_json(
    const CookingInventoryScanResult& result);

bool emit_cooking_inventory_scan_result_metric(TaskContext& ctx,
                                               const CookingInventoryScanResult& result);

// 只读翻页扫描自由烹饪食材库存（绝不点击开始烹饪或探索菜肴，零食材消耗）。
[[nodiscard]] CookingInventoryScanResult run_cooking_inventory_scan(
    TaskContext& ctx,
    const CookingInventoryScanConfig& cfg,
    const BackpackItemRecognizer* recognizer_override = nullptr);

// ---- 2. 扫描料理菜谱（PetitCookingRecipeScan） ----

struct CookingRecipeScanConfig {
    std::string session;
    std::string account_key;
    // 需扫描的 4 类页签索引（0=简单, 1=招牌, 2=宴客, 3=秘制）；空表示全扫 0..3。
    std::vector<int> tabs;
    int max_scroll_pages_per_tab = 8; // [1, 30]
    double tab_settle_s = 0.40;
    double card_tap_settle_s = 0.24;
    double scroll_settle_s = 0.35;
    bool emit_metric = true;

    bool valid = true;
    std::string invalid_reason;

    [[nodiscard]] static CookingRecipeScanConfig from_json(std::string_view json_text);
};

struct CookingRecipeScanResult {
    bool ok = false;
    bool stopped = false;
    bool complete = false;  // 所选页签全部扫描到底且无截断
    bool truncated = false; // 任一页签命中翻页硬上限
    std::string session;
    std::string account_key;
    std::optional<int> cooking_level; // 1..99，未读出时为 std::nullopt
    std::vector<std::string> tabs_scanned;
    // 已解锁菜谱：recipe_id -> 熟练度（0=待掌握, 1..4=入门..完美, nullopt=未读清）
    std::map<std::string, std::optional<int>> unlocked;
    std::vector<std::string> mastered; // 熟练度 1..4
    std::vector<std::string> pending;  // 熟练度 0（待掌握）
    std::vector<std::string> locked;   // 仅当所在页签完整读完且无漏卡时标定未解锁
    std::vector<std::string> notes;
    std::string stop_reason;
    std::string message;
};

// 解析菜谱熟练度文案（0=待掌握/未掌握, 1=入门, 2=熟练, 3=精通, 4=完美；无法识别返回 nullopt）。
[[nodiscard]] std::optional<int> parse_recipe_proficiency_tier(std::string_view text);

// 解析烹饪界面顶部烹饪等级（如 "烹饪等级 7" / "Lv.7" / "7级"，范围 1..99）。
[[nodiscard]] std::optional<int> parse_cooking_level_from_ocr(std::string_view text);

// 解析页签收集计数（如 "已掌握 8/12" 或 "8/12"）。
[[nodiscard]] std::optional<std::pair<int, int>> parse_recipe_tab_counts_from_ocr(
    std::string_view text);

[[nodiscard]] JsonValue build_cooking_recipe_scan_result_json(
    const CookingRecipeScanResult& result);

bool emit_cooking_recipe_scan_result_metric(TaskContext& ctx,
                                            const CookingRecipeScanResult& result);

// 只读扫描菜谱解锁、熟练度与精通态（仅点击卡片查看详情，绝不烹饪或探索）。
[[nodiscard]] CookingRecipeScanResult run_cooking_recipe_scan(
    TaskContext& ctx,
    const CookingRecipeScanConfig& cfg,
    const BackpackItemRecognizer* recognizer_override = nullptr);

// ---- 3. 独立菜谱探索（PetitRecipeExplore） ----

enum class RecipeExploreMode {
    Hint,    // 零消耗仅生成并上报配方提示（默认）
    Current, // 仅探索当前选中的一道菜
    Pending, // 扫描目录中带「待掌握」飘带的未掌握菜谱并逐一探索
    Catalog, // 扫描目录中全部未锁定未掌握菜谱并逐一探索
};

[[nodiscard]] const char* recipe_explore_mode_to_string(RecipeExploreMode mode) noexcept;
[[nodiscard]] std::optional<RecipeExploreMode> parse_recipe_explore_mode(std::string_view raw);

struct RecipeExploreConfig {
    RecipeExploreMode mode = RecipeExploreMode::Hint;
    CookMaxQuality max_quality = CookMaxQuality::Blue;
    int reserve = 1;                  // [0, 999] 每种食材至少保留的数量
    int max_runs = 5;                 // [1, 100] 单次任务探索菜谱上限（current 模式自动钳位为 1）
    bool confirm_rare = false;        // 是否允许自动确认「纯高品质食材」弹窗（炫彩与未知弹窗永禁确认）
    bool one_dish = false;            // 仅处理当前一道菜（current 模式下恒为 true）
    bool rescan = false;              // catalog/pending 模式下是否从当前页签顶部重扫
    bool crab_guard_enabled = true;   // 泛用槽位螃蟹防误烧护栏
    int max_scroll_pages_per_tab = 8; // [1, 30]
    std::vector<std::string> excluded_items;
    std::string target_recipe;        // 可选聚焦菜谱名（hint/current 辅助提示）

    double settle_s = 0.25;
    double poll_s = 0.10;
    double round_timeout_s = 18.0;
    bool emit_metric = true;

    bool valid = true;
    std::string invalid_reason;

    [[nodiscard]] int effective_max_runs() const noexcept;
    [[nodiscard]] static RecipeExploreConfig from_json(std::string_view json_text);
};

struct RecipeExploreHintItem {
    std::string recipe_id;
    std::string recipe_name;
    std::string appliance;
    std::string category;
    std::string quality = "normal";
    std::string status = "pending"; // "pending" / "already_learned" / "locked" / "unverified"
    std::vector<std::string> recommended_slots;
    std::vector<std::string> missing_or_blocked;
    bool explorable = false;
    std::string note;
};

struct RecipeExploreResult {
    bool ok = false;
    bool stopped = false;
    bool zero_consumption = true; // hint 模式或未开火前始终为 true
    RecipeExploreMode mode = RecipeExploreMode::Hint;
    CookMaxQuality max_quality = CookMaxQuality::Blue;
    int reserve = 1;
    bool confirm_rare = false;
    int runs_attempted = 0;
    int explored_count = 0;
    int already_learned_count = 0;
    int skipped_count = 0;
    int safety_blocks = 0;
    std::vector<std::string> explored_recipes;
    std::vector<RecipeExploreHintItem> hints;
    std::string stop_reason;
    std::string message;
};

// 安全护栏纯函数：校验探索槽位品质与保留件数（炫彩/未知/超品质/低于保留阈值均 fail-closed 拦截）。
[[nodiscard]] bool is_explore_slot_safe(MobileCookSlotRarity rarity,
                                        CookMaxQuality max_quality,
                                        std::optional<int> stock_count,
                                        int reserve,
                                        std::string* blocked_reason_out = nullptr) noexcept;

// 安全护栏纯函数：校验探索开火后的确认弹窗是否允许自动确认。
// 硬红线：RadiantCreature 与 Unknown 任何条件下绝对返回 false；
// HighQualityOnly 仅在 confirm_rare==true 且 max_quality 为 Purple/Gold 时允许确认。
[[nodiscard]] bool can_confirm_explore_modal(CookConfirmModalKind kind,
                                             CookMaxQuality max_quality,
                                             bool confirm_rare,
                                             std::string* deny_reason_out = nullptr) noexcept;

[[nodiscard]] JsonValue build_recipe_explore_hint_json(const RecipeExploreResult& result);

bool emit_recipe_explore_hint_metric(TaskContext& ctx, const RecipeExploreResult& result);

// 执行独立菜谱探索任务（hint 模式严格零消耗仅发提示；执行模式全程受炫彩/超品质/禁用物/保留数保护）。
[[nodiscard]] RecipeExploreResult run_recipe_explore(
    TaskContext& ctx,
    const RecipeExploreConfig& cfg,
    const MobileCookingVision* vision_override = nullptr,
    const BackpackItemRecognizer* recognizer_override = nullptr);

} // namespace petit
