#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// 手工图桌队列自动制作（对齐上游 PR #1609 / #1617 / #1635，720p 基准）
// ============================================================================

inline constexpr int kCraftQueueMaxOrders = 100;
inline constexpr int kCraftQueueMaxWanted = 999;
inline constexpr int kCraftQueueMaxCount = 99;

inline constexpr int kCraftQueueHeadY = 75;
inline constexpr int kCraftQueueListTop = 96;
inline constexpr int kCraftQueueListFoot = 93;
inline constexpr int kCraftQueueCardAbove = 60;
inline constexpr double kCraftQueueRowPitch = 226.0;
inline constexpr int kCraftQueueAllTabDx = -207;
inline constexpr int kCraftQueueAllTabY = 43;
inline constexpr int kCraftQueueCloseFromRight = 58;
inline constexpr int kCraftQueueCloseY = 38;

inline constexpr int kCraftQueueMarkX = -57;
inline constexpr int kCraftQueueMarkHalf = 16;
inline constexpr int kCraftQueueMarkLow = -31;
inline constexpr int kCraftQueueMarkHigh = -53;
inline constexpr int kCraftQueueMarkOff = 5;
inline constexpr int kCraftQueueMarkDark = 110;
inline constexpr int kCraftQueueMarkWMin = 15;
inline constexpr int kCraftQueueMarkWMax = 22;
inline constexpr int kCraftQueueMarkHMin = 9;
inline constexpr int kCraftQueueMarkHMax = 17;
inline constexpr double kCraftQueueCheckFillsMax = 0.65;
inline constexpr double kCraftQueueBagFillsMin = 0.68;

inline constexpr int kCraftQueueNameAbove = 190;
inline constexpr int kCraftQueueNameHalf = 20;
inline constexpr int kCraftQueueNameBegins = 20;
inline constexpr int kCraftQueueNameWidth = 330;
inline constexpr int kCraftQueueMaterialIconDx = 50;

inline constexpr int kCraftQueuePillDx = -70;
inline constexpr double kCraftQueuePillDarkMax = 85.0;

inline constexpr Rect kCraftQueueBubbleBandRel = {-130, -120, 230, 36};
inline constexpr int kCraftQueueBubbleWMin = 36;
inline constexpr int kCraftQueueBubbleWMax = 56;
inline constexpr int kCraftQueueBubbleHMin = 22;
inline constexpr int kCraftQueueBubbleHMax = 34;
inline constexpr int kCraftQueueBubbleMinArea = 400;
inline constexpr int kCraftQueueBubbleHsvHMin = 18;
inline constexpr int kCraftQueueBubbleHsvHMax = 28;
inline constexpr int kCraftQueueBubbleHsvSMin = 120;
inline constexpr int kCraftQueueBubbleHsvSMax = 190;
inline constexpr int kCraftQueueBubbleHsvVMin = 200;
inline constexpr int kCraftQueueBubbleHsvVMax = 255;
inline constexpr int kCraftQueueBubbleInsideSide = 6;
inline constexpr int kCraftQueueBubbleInsideTop = 2;
inline constexpr int kCraftQueueBubbleInsideH = 22;
inline constexpr double kCraftQueueHasBarGrayMax = 170.0;

inline constexpr int kCraftQueueCountRun = 30;
inline constexpr int kCraftQueueCountRuns = 10;
inline constexpr int kCraftQueueCountLooks = 8;
inline constexpr double kCraftQueueCountLookWaitS = 0.08;
inline constexpr int kCraftQueueMaxDrags = 220;
inline constexpr int kCraftQueueEndRepeats = 2;
inline constexpr int kCraftQueueFarRows = 3;
inline constexpr double kCraftQueueResultTimeoutS = 30.0;
inline constexpr double kCraftQueueNoAnswerS = 8.0;
inline constexpr double kCraftQueueMinTextScore = 0.50;
inline constexpr double kCraftQueueMinBubbleOcrScore = 0.80;

// 步进按钮相对「确认制作」文字中心偏移：默认移动端标定，可覆写为 PC (+97,-67) / (-129,-67)。
struct CraftQueueStepperOffsets {
    int plus_dx = 130;
    int plus_dy = -77;
    int minus_dx = -129;
    int minus_dy = -67;

    [[nodiscard]] static constexpr CraftQueueStepperOffsets mobile_defaults() noexcept {
        return CraftQueueStepperOffsets{130, -77, -129, -67};
    }
    [[nodiscard]] static constexpr CraftQueueStepperOffsets pc_defaults() noexcept {
        return CraftQueueStepperOffsets{97, -67, -129, -67};
    }
};

struct CraftOrder {
    std::string id;
    std::string name;
    int count = 0;
    int made = 0;
    // "waiting" | "working" | "done" | "short" | "missing" | "failed" | "unknown"
    std::string state = "waiting";
    std::map<std::string, int> lacking;

    [[nodiscard]] int left() const noexcept {
        return (count > made) ? (count - made) : 0;
    }
};

struct CraftPlan {
    std::string session;
    std::vector<CraftOrder> orders;

    [[nodiscard]] static Result<CraftPlan> parse_json(std::string_view json_text);
    [[nodiscard]] static Result<CraftPlan> parse_value(const JsonValue& root);
};

struct CraftCard {
    std::string name;
    double x = 0.0;
    double y = 0.0;
    bool crafted = false; // 左侧打勾标记（曾制作过）
    bool carried = false; // 左侧小背包标记（当前在背包中）
};

struct CraftListPage {
    std::vector<CraftCard> cards;
    std::string tab;
    std::vector<std::string> unread;

    [[nodiscard]] const CraftCard* find_card(std::string_view name) const noexcept;
};

struct CraftMaterial {
    std::string name;
    int held = 0;
    int need = 0;

    bool operator==(const CraftMaterial& other) const = default;
};

struct CraftDetailPage {
    std::string name;
    std::vector<CraftMaterial> materials;
    Point confirm_center{};
    bool enabled = false;

    // 材料支持的最大单次制作数，受 MAX_COUNT=99 与确认按钮可用态约束。
    [[nodiscard]] int limit() const noexcept;
};

struct CraftResultPage {
    std::optional<std::string> name;
    std::optional<int> count;
    Point more_center{};
};

enum class CraftPageKind : std::uint8_t {
    None = 0,
    List,
    Detail,
    Result,
};

struct CraftPageSnapshot {
    CraftPageKind kind = CraftPageKind::None;
    CraftListPage list;
    CraftDetailPage detail;
    CraftResultPage result;
};

// 家具/材料规范词表（严格精确名称匹配，杜绝截断子串误制作）。
class CraftQueueCatalog {
public:
    void add_furniture_name(std::string_view name, std::string_view id = {});
    void add_material_name(std::string_view name);

    [[nodiscard]] bool load_from_catalog_json(std::string_view json_text);
    [[nodiscard]] bool load_from_resolver(const ResourceResolver* resolver);

    [[nodiscard]] bool has_furniture_names() const noexcept { return !furniture_by_key_.empty(); }
    [[nodiscard]] std::optional<std::string> match_furniture(std::string_view normalized_key) const;
    [[nodiscard]] std::optional<std::string> lookup_id_by_name(std::string_view name) const;
    [[nodiscard]] std::string resolve_material(std::string_view normalized_key) const;

private:
    std::unordered_map<std::string, std::string> furniture_by_key_;
    std::unordered_map<std::string, std::string> furniture_id_by_key_;
    std::unordered_set<std::string> ambiguous_furniture_id_keys_;
    std::unordered_map<std::string, std::string> material_by_key_;
};

// ---- 视觉原语（craft_queue_vision.cpp） ----

// 文本归一化键：繁简归一 + 去空白 + MISREAD 错字映射。
[[nodiscard]] std::string craft_queue_text_key(std::string_view raw);

// 严格匹配 [1-9]\d? 数量气泡文本（1..99，拒绝 0、前导零与三位以上噪声）。
[[nodiscard]] std::optional<int> parse_craft_bubble_quantity(std::string_view text) noexcept;

// 检测家具卡片左侧打勾（crafted）与小背包（carried）暗色连通域标记。
[[nodiscard]] std::pair<bool, bool> detect_craft_card_marks(const ImageView& frame_bgr,
                                                            double name_x,
                                                            double name_y);

// 检测详情页「确认制作」按钮是否启用（confirm + (-70, 0) 处 5x5 灰度中位数 <= 85）。
[[nodiscard]] bool is_craft_detail_confirm_enabled(const ImageView& frame_bgr, Point confirm_center);

// HSV 黄色气泡隔离，精确命中唯一面积 >400、宽 (36,56)、高 (22,34) 气泡并返回内部数字裁框。
[[nodiscard]] std::optional<Rect> detect_craft_quantity_bubble_roi(const ImageView& frame_bgr,
                                                                   Point confirm_center);

// 从黄色数量气泡 ROI 执行 OCR 并解析 [1-9]\d? 数量。
[[nodiscard]] std::optional<int> read_craft_bubble_count(TaskContext& ctx,
                                                         const ImageView& frame_bgr,
                                                         const CraftDetailPage& detail);

// 检测数量调节条（−/+ 圆钮底部灰环 mean < 170）是否存在，用于 limit==1 无条兜底判 1。
[[nodiscard]] bool has_craft_quantity_bar(const ImageView& frame_bgr,
                                          Point confirm_center,
                                          const CraftQueueStepperOffsets& offsets = {});

// 全帧 OCR 分类当前工作台界面（列表 / 详情 / 制作完成结果 / 无）。
[[nodiscard]] CraftPageSnapshot parse_craft_page(TaskContext& ctx,
                                                 const ImageView& frame_bgr,
                                                 const CraftQueueCatalog& catalog);

// 比较两帧工作台快照是否等价（用于双帧稳定确认与页面防篡改校验）。
[[nodiscard]] bool same_craft_page(const CraftPageSnapshot& a, const CraftPageSnapshot& b) noexcept;

// 单帧安全读取当前详情页制作数量（先复核仍在同一 CraftDetailPage，严禁在离页后误走 limit==1 兜底）。
[[nodiscard]] std::optional<int> read_craft_quantity(TaskContext& ctx,
                                                     const ImageView& frame_bgr,
                                                     const CraftDetailPage& detail,
                                                     const CraftQueueCatalog& catalog,
                                                     const CraftQueueStepperOffsets& offsets = {});

// 双帧连续一致数量读取（最多轮询 8 帧 @ 80ms，连续 2 帧在同一 CraftDetailPage 读到相同合法数量才接受）。
[[nodiscard]] std::optional<int> read_clear_craft_count(
    TaskContext& ctx,
    const CraftDetailPage& detail,
    const CraftQueueCatalog& catalog,
    const CraftQueueStepperOffsets& offsets = {},
    int max_looks = kCraftQueueCountLooks,
    double poll_wait_s = kCraftQueueCountLookWaitS,
    Image* out_last_frame = nullptr);

// 列表区帧间平均像素差（用于滚动静止判定）。
[[nodiscard]] double craft_list_frame_diff(const ImageView& a_bgr, const ImageView& b_bgr);

// 制作后材料余量判定与精确缺料表计算。
[[nodiscard]] bool has_materials_for_one_more(const std::vector<CraftMaterial>& materials,
                                              int made_in_batch) noexcept;
[[nodiscard]] std::map<std::string, int> compute_craft_lacking(const std::vector<CraftMaterial>& materials,
                                                               int made_in_batch,
                                                               int remaining_left);

// ---- 任务配置、结果、协议上报与主入口（task_craft_queue.cpp） ----

struct CraftQueueConfig {
    CraftPlan plan;
    bool plan_valid = false;
    std::string plan_error;
    std::string account_key;
    CraftQueueStepperOffsets stepper_offsets = CraftQueueStepperOffsets::mobile_defaults();
    int max_drags = kCraftQueueMaxDrags;
    int end_repeats = kCraftQueueEndRepeats;
    double result_timeout_s = kCraftQueueResultTimeoutS;
    double no_answer_s = kCraftQueueNoAnswerS;
    double count_look_wait_s = kCraftQueueCountLookWaitS;
    double step_click_wait_s = 0.04;
    double post_click_wait_s = 0.20;
    double settle_wait_s = 0.12;
    int find_page_tries = 12;

    [[nodiscard]] static CraftQueueConfig from_json(std::string_view json_text);
};

struct CraftQueueResult {
    bool ok = false;
    bool stopped = false;
    bool halted_unknown = false;
    std::string session;
    std::string account_key;
    std::vector<CraftOrder> queue;
    std::vector<std::string> crafted;
    std::vector<std::string> carried;
    int total_made = 0;
    int confirm_clicks = 0;
    int skips = 0;
    std::string stop_reason;
    std::string error_code;
    std::string message;
};

// 构造 phase="craft_queue_sync" 结构化指标 JSON。
[[nodiscard]] JsonValue build_craft_queue_sync_metric_json(const CraftQueueResult& result,
                                                           bool finished = false);

// 执行手工图桌队列自动制作任务。
[[nodiscard]] CraftQueueResult run_craft_queue(
    TaskContext& ctx,
    const CraftQueueConfig& cfg,
    const CraftQueueCatalog* catalog_override = nullptr,
    const CookingDetector* cooking_override = nullptr);

// 动作分发薄封装（供 maa_agent_actions.cpp 直接绑定）。
bool execute_craft_queue_action(TaskContext& ctx, std::string_view param_json);

} // namespace petit
