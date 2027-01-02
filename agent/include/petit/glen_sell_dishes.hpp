#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/glen_sell.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// Open #1510 格连出售页料理逐份扫价与按方案预选（PetitGlenSellDishes）
//
// 硬性安全不变量：
//   1. auto_confirm_sell 永久锁死 false（传入 true 时 config.valid=false 零点击拒绝）
//   2. 任何点击与滑动必须经由 GlenDishVision::safe_click / safe_swipe 复用
//      GlenSellVision::forbidden_sell_button_roi 硬禁区拦截，绝对不触碰「出售」按钮
//   3. 仅跳过确认的非料理材料或明确拒收物；空读与未知名称经重试仍失败时安全中止，
//      不发布缺项扫描结果、绝不死循环
//   4. 预选模式默认硬保护增益料理与奇迹盛宴，并按名称 + 逐份单价顺序核验后才勾选
// ============================================================================

enum class GlenDishMode {
    Scan,
    Preselect,
};

std::optional<GlenDishMode> parse_glen_dish_mode(std::string_view raw) noexcept;
const char* glen_dish_mode_to_id(GlenDishMode mode) noexcept;

enum class DishNameClass {
    KnownDish,
    KnownMaterial,
    RejectedItem,
    Unknown,
};

struct DishCatalogEntry {
    std::string id;
    std::string name;
    std::string category;
    int stamina = 0;
    bool is_buff = false;
    bool is_miracle = false;
};

// 离线料理与非料理材料分类目录（线程安全只读查询，严禁依赖 RTTI）
class DishCatalog {
public:
    Result<bool> load_recipes_json(std::string_view recipes_json);
    Result<bool> load_details_json(std::string_view cooking_details_json);
    void register_material_names(const HarvestCatalog& harvest_catalog);
    void register_material_name(std::string_view raw_name);
    void register_dish_entry(DishCatalogEntry entry, const std::vector<std::string>& aliases = {});

    // 经 ResourceResolver 加载 cuisine_recipes.json / cooking_details.json / harvest_catalog.json
    Result<bool> load_default(const ResourceResolver& resolver);

    DishNameClass classify(std::string_view raw_name, const DishCatalogEntry** out_entry = nullptr) const;
    const DishCatalogEntry* find_dish(std::string_view raw_name) const;

    bool empty() const noexcept { return dishes_.empty(); }
    std::size_t dish_count() const noexcept { return dishes_.size(); }
    std::size_t material_count() const noexcept { return known_materials_.size(); }

    static std::string normalize_dish_key(std::string_view raw);
    static bool looks_like_miracle_name(std::string_view raw);
    static bool looks_like_rejected_item_text(std::string_view raw);

private:
    void add_dish_alias(std::string_view alias, std::size_t index);

    std::vector<DishCatalogEntry> dishes_;
    std::unordered_map<std::string, std::size_t> dish_by_norm_key_;
    std::unordered_set<std::string> known_materials_;
};

// 预选单条目标项：按槽位粒度标识待售份数与完整原格逐份单价校验列表
struct DishPreselectItem {
    std::string name;
    int unit_price = 0;
    int sell_count = 0;
    int slot_index = -1;
    std::vector<int> expected_unit_prices;
    bool mixed_price = false;
};

struct GlenSellDishesConfig {
    GlenDishMode mode = GlenDishMode::Scan;
    bool auto_confirm_sell = false; // 永久硬锁 false：禁止自动点击「出售」
    bool protect_buff = true;       // 默认硬保护增益料理
    bool protect_miracle = true;    // 默认硬保护奇迹盛宴
    std::string scan_id;
    std::string plan_json;
    std::vector<DishPreselectItem> plan_items;
    int max_scroll_pages = 8;       // [1, 20]
    int max_slot_retries = 2;       // [0, 5] 空读/未知名称安全重试上限
    double fresh_frame_timeout_s = 1.2;
    double fresh_frame_poll_s = 0.04;
    double click_sleep_s = 0.28;
    double adj_sleep_s = 0.14;
    double deselect_sleep_s = 0.22;
    bool valid = true;
    std::string invalid_reason;

    static GlenSellDishesConfig from_json(std::string_view json_text);
};

// 单格/单价档扫价记录（与 @@PETIT:METRIC@@ glen_dish_scan_result 字段 1:1 对齐）
struct ScannedDishEntry {
    std::string name;
    int unit_price = 0;
    int stamina = 0;
    int count = 0;
    bool is_buff = false;
    bool is_miracle = false;
    int slot_index = -1;
    std::vector<int> unit_prices;
    std::vector<int> slot_unit_prices; // 完整原格按顺序逐份单价（混价格供安全前缀核验）
    bool mixed_price = false;          // true 表示该物理格含 >=2 种不同售价档
};

// 复用移动端 FrameStamp 最新帧流，在输入提交后按单调时间戳过滤旧帧与空白占位帧
class GlenDishFrameStream {
public:
    void seed_from_stamp(const FrameStamp& stamp) noexcept;
    void mark_input_submitted(const IClock* clock) noexcept;

    [[nodiscard]] std::int64_t last_input_monotonic_ns() const noexcept { return last_input_ns_; }
    [[nodiscard]] std::int64_t last_frame_seq() const noexcept { return last_frame_seq_; }
    [[nodiscard]] int stale_frames_rejected() const noexcept { return stale_rejected_; }

    // 捕获首帧（若是已知版本帧流则自动校验非空白且记录代次/序号）
    Result<StampedFrame> capture_initial(TaskContext& ctx, double timeout_s, double poll_s);

    // 输入提交后等待新帧：若帧源提供 FrameStamp，则严格要求 monotonic_ns >= last_input_ns_ 且序号递增；
    // 超时拿不到新帧时明确报错 "stale_frame_timeout"，绝不将旧画面当成操作成功。
    Result<StampedFrame> capture_after_input(TaskContext& ctx,
                                             double legacy_settle_s,
                                             double timeout_s,
                                             double poll_s);

private:
    bool accept_stamp(const FrameStamp& stamp, bool require_after_input) const noexcept;
    void record_accepted(const FrameStamp& stamp) noexcept;

    std::int64_t last_input_ns_ = -1;
    std::int64_t last_frame_ns_ = -1;
    std::int64_t last_frame_seq_ = -1;
    std::int64_t min_generation_ = -1;
    int stale_rejected_ = 0;
};

// 格连出售页料理视觉解析、单价/体力提取与出售禁区守卫
class GlenDishVision {
public:
    static Rect bubble_price_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect bubble_stamina_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect per_portion_list_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);

    // 任何点击/滑动均委托 GlenSellVision 硬禁区校验，仅提交成功时推进帧流输入时间戳
    [[nodiscard]] static bool safe_click(TaskContext& ctx,
                                         Point pt,
                                         GlenDishFrameStream* stream = nullptr,
                                         const GlenSellProfile* profile = nullptr);
    [[nodiscard]] static bool safe_swipe(TaskContext& ctx,
                                         Point from,
                                         Point to,
                                         int duration_ms = 320,
                                         GlenDishFrameStream* stream = nullptr,
                                         const GlenSellProfile* profile = nullptr);

    static std::optional<int> parse_unit_price_hits(const std::vector<OcrHit>& hits);
    static std::optional<int> parse_stamina_hits(const std::vector<OcrHit>& hits);
    static std::vector<int> parse_portion_prices_hits(const std::vector<OcrHit>& hits);
    static bool detect_buff_hits(const std::vector<OcrHit>& hits);
    static bool detect_miracle_detail(std::string_view name, const std::vector<OcrHit>& hits);

    // 逐份核对单价及顺序：数量与顺序必须完全一致，顺序不符返回 false（即使合计相同）
    static bool verify_portion_price_order(const std::vector<int>& observed,
                                           const std::vector<int>& expected) noexcept;

    // 将同格逐份单价按相同单价聚合成有序 ScannedDishEntry 列表（保留每档 unit_price / count / unit_prices）
    static std::vector<ScannedDishEntry> split_slot_by_unit_price(
        std::string_view canonical_name,
        int stamina,
        bool is_buff,
        bool is_miracle,
        int slot_index,
        const std::vector<int>& portion_prices);
};

struct GlenSellDishesResult {
    bool ok = true;
    GlenDishMode mode = GlenDishMode::Scan;
    std::string scan_id;
    std::vector<ScannedDishEntry> scanned_dishes;
    int slots_inspected = 0;
    int skipped_non_dish = 0;
    int skipped_protected = 0;
    int skipped_mismatch = 0;
    int skipped_mixed_price_manual = 0;
    int selected_slots = 0;
    int selected_portions = 0;
    std::int64_t estimated_coins = 0;
    int stale_frames_rejected = 0;
    bool truncated = false;
    bool scan_metric_emitted = false;
    bool sold_clicked = false; // 硬不变量：始终为 false
    std::string stop_reason;
    std::string message;
};

// 构造 @@PETIT:METRIC@@ glen_dish_scan_result 结构化 JSON（独立导出便于单测校验 Schema）
JsonValue build_glen_dish_scan_metric_json(const GlenSellDishesResult& result);

// 构造 @@PETIT:METRIC@@ glen_dish_preselect_result 结构化 JSON
JsonValue build_glen_dish_preselect_metric_json(const GlenSellDishesResult& result);

GlenSellDishesResult run_glen_sell_dishes(TaskContext& ctx,
                                          const GlenSellDishesConfig& cfg,
                                          const DishCatalog* injected_catalog = nullptr);

} // namespace petit
