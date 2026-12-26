#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

class BackpackItemRecognizer;
class BackpackPrototypeBank;
struct BackpackSlotPrediction;

// ============================================================================
// #789 格连每日渔获自动勾选（PetitGlenSellDailyFish — MVP）
//
// 硬性安全不变量：
//   1. auto_confirm_sell 永久锁死 false（传入 true 时 config.valid=false 直接拒绝启动）
//   2. FORBIDDEN_SELL_BUTTON_ROI 默认 (620, 625, 250, 90) @ 1280x720（支持 task_profiles/craft_shop.json 热更覆写）在 safe_glen_click 中硬拦截
//   3. 保留件数按单格独立生效（严禁跨格池化），AllSpecies 模式强制 reserve >= 1
//   4. 账本账号标识严格零 PII：仅接受 "default" 或 21 字符 "acct_<16小写hex>"
// ============================================================================

enum class GlenQuotaMode {
    TodayQuota,
    Unlimited,
    AllSpecies,
};

GlenQuotaMode parse_glen_quota_mode(std::string_view raw);
const char* glen_quota_mode_to_id(GlenQuotaMode mode);

enum class GlenSkipReason {
    None,
    AlreadySelected,
    Undonated,
    Radiant,
    NotAquatic,
    UnknownSpecies,
    InvalidStars,
    StockMismatch,
    LowConfidence,
    NotCaughtToday,
    ReserveLimit,
    QuotaExhausted,
    QuantityVerifyFailed,
    DeselectFailed,
};

const char* glen_skip_reason_to_id(GlenSkipReason reason);
const char* glen_skip_reason_to_zh(GlenSkipReason reason);

struct GlenSellConfig {
    GlenQuotaMode quota_mode = GlenQuotaMode::TodayQuota;
    bool exclude_undonated = true;
    bool exclude_radiant = true;
    int reserve_count = 1;            // [0, 99]；AllSpecies 模式有效下限强制为 1
    bool auto_confirm_sell = false;   // 硬锁 false：禁止自动点击「出售」
    std::string account_hash = "default";
    std::filesystem::path stats_file; // 可选本地今日渔获账本路径
    std::int64_t now_epoch_sec_override = 0; // 仅测试注入，0 使用系统时钟
    int max_scroll_pages = 8;         // [1, 20]
    bool valid = true;
    std::string invalid_reason;

    int effective_reserve_count() const noexcept;
    static GlenSellConfig from_json(std::string_view json_text);
};

// 严格零 PII 账号哈希校验：仅允许 "default" 或 21 字符 "acct_<16 lowercase hex>"，其余回退 "default"。
std::string sanitize_glen_account_hash(std::string_view raw);

// 按 UTC+8 每日 06:00 跨日计算游戏日键（YYYY-MM-DD）。
std::string glen_game_day_key_utc8(std::int64_t epoch_sec);

struct TodayFishingRecord {
    std::string account_hash = "default";
    std::string day_key;
    std::map<std::string, int> species_counts;

    int count_for(std::string_view canonical_species) const;
    int total_caught() const;

    static Result<TodayFishingRecord> load_from_json(std::string_view json_text,
                                                     std::string_view expected_account_hash,
                                                     std::string_view expected_day_key);
    static Result<TodayFishingRecord> load_from_file(const std::filesystem::path& path,
                                                     std::string_view expected_account_hash,
                                                     std::string_view expected_day_key);
};

struct GlenSlotObservation {
    std::string raw_name;
    double ocr_score = 1.0;
    bool already_selected = false;
    bool is_undonated = false;
    bool is_radiant = false;
    int star_count = 0;                 // 合法范围 [1, 3]
    std::optional<int> tile_stock;      // 格子角标堆叠数
    std::optional<int> bubble_stock;    // 气泡详情持有数
};

struct GlenSlotDecision {
    bool should_select = false;
    int target_qty = 0;
    int reconciled_stock = 0;
    GlenSkipReason skip_reason = GlenSkipReason::None;
    std::string canonical_species;
};

struct GlenSellSummary {
    int slots_inspected = 0;
    int slots_selected = 0;
    int total_selected_qty = 0;
    std::map<std::string, int> selected_by_species;
    std::map<GlenSkipReason, int> skip_counts;

    std::string format_zh() const;
};

// 纯决策规划器：物种校验 + 堆叠一致性 + 星级/未捐赠/焕彩/保留数/今日配额裁决
class GlenSellPlanner {
public:
    GlenSellPlanner(GlenSellConfig cfg,
                    const HarvestCatalog& catalog,
                    TodayFishingRecord today_record);

    // 仅识别鱼类（kind == "fish"）；非水产返回 NotAquatic，未知返回 UnknownSpecies
    GlenSkipReason canonicalize_known_fish(std::string_view raw_name,
                                           std::string& out_canonical) const;

    // 格子堆叠数与气泡持有数一致性校验（两者并存且不一致时 fail-closed 返回 nullopt）
    static std::optional<int> reconcile_stock_count(std::optional<int> tile_stock,
                                                    std::optional<int> bubble_stock);

    GlenSlotDecision evaluate(const GlenSlotObservation& obs) const;
    void commit_selection(const GlenSlotDecision& decision);
    void note_preselected_quota(std::string_view canonical_species, int preselected_qty);
    void record_skip(GlenSkipReason reason);

    int remaining_quota_for(std::string_view canonical_species) const;
    const GlenSellSummary& summary() const noexcept { return summary_; }

private:
    GlenSellConfig cfg_;
    const HarvestCatalog& catalog_;
    TodayFishingRecord today_record_;
    std::map<std::string, int> remaining_quota_;
    GlenSellSummary summary_;
};

struct GlenSliderQty {
    int selected = 0;
    std::optional<int> total;
};

struct GlenSellProfile {
    common::Rect720 forbidden_sell_rect_hardguard{620, 625, 250, 90};
    common::Rect720 grid_roi{880, 35, 315, 610};
    common::Rect720 undonated_badge_roi{545, 80, 105, 45};
    common::Rect720 stars_roi{555, 115, 60, 75};
    common::Rect720 slider_qty_roi{625, 424, 220, 48};
    common::Rect720 bubble_name_roi{540, 120, 310, 120};
    common::Rect720 overworld_hud_roi{820, 0, 460, 140};
    common::Point720 slider_minus_pt{623.0, 455.0};
    common::Point720 slider_plus_pt{845.0, 455.0};
    common::Point720 slider_min_pt{658.0, 480.0};
    std::string undonated_keyword = "未捐赠";
    std::string radiant_keyword = "焕彩";
    double click_sleep_s = 0.32;
    double adj_sleep_s = 0.16;
    double deselect_sleep_s = 0.25;

    [[nodiscard]] static const GlenSellProfile& defaults();
    [[nodiscard]] static GlenSellProfile from_view(common::TaskProfileView view);
    [[nodiscard]] static GlenSellProfile load(const ResourceResolver* resolver);
};

// 格连出售界面视觉辅助与硬禁区点击守卫
class GlenSellVision {
public:
    // 1280x720 默认硬禁区：「出售」确认按钮，任何情况下严禁落点（支持热更 JSON 自由调整）
    static constexpr double kForbiddenSellX720 = 620.0;
    static constexpr double kForbiddenSellY720 = 625.0;
    static constexpr double kForbiddenSellW720 = 250.0;
    static constexpr double kForbiddenSellH720 = 90.0;

    static constexpr int kGridCols = 4;
    static constexpr int kGridVisibleRows = 5;

    static Rect forbidden_sell_button_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect bag_grid_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect undonated_badge_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect stars_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect slider_qty_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect bubble_name_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Rect overworld_hud_roi(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);

    static Point slider_minus_point(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Point slider_plus_point(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);
    static Point slider_min_point(const CoordMapper& mapper, const GlenSellProfile* profile = nullptr);

    static std::vector<Rect> compute_grid_slot_rects(const CoordMapper& mapper,
                                                     const GlenSellProfile* profile = nullptr);

    // 从格连高矩形格位（~79x122）裁出避开底部堆叠角标的无畸变正方形图标框（供 L1 背包物品识别器使用）。
    static Rect compute_slot_icon_crop(const Rect& tile_box) noexcept;

    static bool is_point_in_forbidden_sell_zone(Point pt,
                                                const CoordMapper& mapper,
                                                const GlenSellProfile* profile = nullptr);
    static bool safe_glen_click(TaskContext& ctx, Point pt, const GlenSellProfile* profile = nullptr);
    static bool safe_glen_swipe(TaskContext& ctx,
                                Point from,
                                Point to,
                                int duration_ms = 320,
                                const GlenSellProfile* profile = nullptr);
    static Image compute_bag_grid_signature(const ImageView& frame_bgr,
                                            const CoordMapper& mapper,
                                            const GlenSellProfile* profile = nullptr);

    static bool is_tile_selected(const ImageView& frame_bgr,
                                 const Rect& tile_box,
                                 const CoordMapper& mapper);
    static bool is_tile_occupied(const ImageView& frame_bgr, const Rect& tile_box);
    static bool detect_undonated_badge(const ImageView& frame_bgr,
                                       const std::vector<OcrHit>& bubble_ocr_hits,
                                       const CoordMapper& mapper,
                                       const GlenSellProfile* profile = nullptr);
    static int detect_golden_stars(const ImageView& frame_bgr,
                                   const CoordMapper& mapper,
                                   const GlenSellProfile* profile = nullptr);
    static std::optional<GlenSliderQty> parse_slider_qty_pair(const std::vector<OcrHit>& ocr_hits,
                                                              const CoordMapper& mapper,
                                                              const GlenSellProfile* profile = nullptr);
    static std::optional<int> parse_slider_qty(const std::vector<OcrHit>& ocr_hits,
                                               const CoordMapper& mapper,
                                               const GlenSellProfile* profile = nullptr);
    static bool detect_radiant_text(const std::vector<OcrHit>& ocr_hits,
                                    const GlenSellProfile* profile = nullptr);
};

struct GlenSellResult {
    bool ok = true;
    GlenSellSummary summary;
    std::string stop_reason;
    std::string error_code;
    std::string message;
};

// 基于 L1 背包物品识别预测做零点击前置过滤：
// 高置信炫彩鱼直接返回 Radiant，非水产/未知/非今日渔获/配额已满直接跳过，
// 目标鱼或低置信度（Uncertain）返回 None 放行至原有点击与气泡 OCR 二次核验。
GlenSkipReason prefilter_glen_slot_prediction(const BackpackSlotPrediction& pred,
                                              const GlenSellConfig& cfg,
                                              const GlenSellPlanner& planner,
                                              const TodayFishingRecord& today_record,
                                              const BackpackPrototypeBank* bank = nullptr);

GlenSellResult run_glen_sell_daily_fish(TaskContext& ctx,
                                        const GlenSellConfig& cfg,
                                        const HarvestCatalog* injected_catalog = nullptr,
                                        const TodayFishingRecord* injected_record = nullptr,
                                        const BackpackItemRecognizer* injected_recognizer = nullptr);

} // namespace petit
