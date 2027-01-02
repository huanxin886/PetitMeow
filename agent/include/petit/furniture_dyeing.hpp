#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// 家具染色刷络米足迹任务（PetitFurnitureDyeing，对齐上游 PR #1918 并规避审阅阻塞项）
//   - 兼容两种起点：背包「家具」页签（支持无彩色品质框的普通白/灰家具卡片）或已在染色界面；
//   - 右侧深色色板面板 8 色块纯几何定位 + 四边金色描边当前色块识别，按 0..7 轮换避开当前色；
//   - 确认弹窗双帧一致核验 + 付费/商城/购买/星钻/格连商店零点击硬阻断；
//   - 顶部「色彩罐头不足」提示气泡即时安全停机，零重复点「确认」。
// ============================================================================

inline constexpr int kFurnitureDyeColorCount = 8;
inline constexpr int kFurnitureDyeDefaultRounds = 5;
inline constexpr int kFurnitureDyeMinRounds = 1;
inline constexpr int kFurnitureDyeMaxRounds = 999;
inline constexpr double kFurnitureDyeDefaultMaxDurationS = 900.0;
inline constexpr double kFurnitureDyeMinMaxDurationS = 0.1;
inline constexpr double kFurnitureDyeMaxMaxDurationS = 7200.0;
inline constexpr std::string_view kFurnitureDyeEventName = "furniture_dyeing_result";
inline constexpr int kFurnitureDyeSchemaVersion = 1;

// 家具染色 720p 基准锚定布局常量（通过 CoordMapper 适配 16:9 / 16:10 / 超宽屏安全区）。
struct FurnitureDyeLayout720 {
    static constexpr RoiSpec kPaletteSearchRoi{Anchor::CenterRight, -390.0, -280.0, 370.0, 520.0};
    static constexpr RoiSpec kPaletteConfirmRoi{Anchor::BottomRight, -390.0, -145.0, 360.0, 125.0};
    static constexpr RoiSpec kTopToastRoi{Anchor::TopCenter, -360.0, 18.0, 720.0, 140.0};
    static constexpr RoiSpec kConfirmModalRoi{Anchor::Center, -360.0, -210.0, 720.0, 420.0};
    static constexpr RoiSpec kSuccessAcceptRoi{Anchor::BottomCenter, -260.0, -165.0, 520.0, 145.0};
    static constexpr RoiSpec kSkipBadgeRoi{Anchor::TopRight, -260.0, 0.0, 260.0, 130.0};
    static constexpr RoiSpec kBackpackHeaderRoi{Anchor::TopRight, -440.0, 0.0, 300.0, 88.0};
    static constexpr RoiSpec kBackpackGridRoi{Anchor::TopRight, -440.0, 60.0, 360.0, 560.0};
    static constexpr RoiSpec kBackpackDyeButtonRoi{Anchor::BottomRight, -740.0, -220.0, 700.0, 195.0};
    static constexpr RoiSpec kShopHeaderRoi{Anchor::TopLeft, 0.0, 0.0, 300.0, 90.0};
    static constexpr PointSpec kBackpackFurnitureTabPt{Anchor::TopRight, -58.0, 447.0};
};

// ============================================================================
// 配置与结果数据结构
// ============================================================================

struct FurnitureDyeingConfig {
    int rounds = kFurnitureDyeDefaultRounds;                   // 目标染色次数（1..999，默认 5）
    std::optional<int> start_color_index;                      // 可选首轮目标色块索引（0..7）
    double max_duration_s = kFurnitureDyeDefaultMaxDurationS;  // 任务总时长硬上限（防死循环）
    double poll_interval_s = 0.25;                             // 状态轮询间隔（秒）
    double action_settle_s = 0.35;                             // 点击后界面稳定等待（秒）
    double confirm_timeout_s = 6.0;                            // 等待确认弹窗超时（秒）
    double result_timeout_s = 14.0;                            // 等待过场动画与成功页超时（秒）
    int max_step_retries = 8;                                  // 单阶段连续异常/无进展重试上限
    bool auto_switch_furniture_tab = true;                     // 已在背包其他页签时是否自动切至「家具」
    bool config_valid = true;                                  // 参数解析与范围校验是否通过
    std::string config_error;                                  // 校验失败时的明确诊断原因

    [[nodiscard]] static FurnitureDyeingConfig from_json(std::string_view json_text);
};

enum class FurnitureDyeingStopReason : std::uint8_t {
    Completed = 0,
    InsufficientDyeCans,
    PaymentOrShopModalBlocked,
    StoppedByUser,
    DurationLimitReached,
    InvalidConfig,
    MissingDependencies,
    CaptureFailed,
    FurnitureNotFoundOrLocked,
    StateTimeout,
};

struct FurnitureDyeingResult {
    bool ok = false;
    bool stopped = false;
    bool insufficient_cans = false;
    bool safety_blocked = false;
    int target_rounds = 0;
    int completed_rounds = 0;
    std::optional<int> last_color_index;
    FurnitureDyeingStopReason reason = FurnitureDyeingStopReason::StateTimeout;
    std::string stop_reason;
    std::string message;
};

// ============================================================================
// 纯视觉与几何感知结果（零触控、无状态，供离线单测直接覆盖）
// ============================================================================

struct DyeSwatchSlot {
    int index = 0;                  // 0..7（行优先：左→右、上→下）
    Rect box{};                     // 色块本体矩形
    Point center{};                 // 推荐点击中心
    double gold_border_ratio = 0.0; // 外环四边金色描边像素占比
    int gold_sides_hit = 0;         // 命中金色描边的边数（0..4）
    double mean_luma = 0.0;         // 色块内部平均亮度
    bool present = true;            // PR #1918：当前家具是否实际存在该色块（跳过 <8 空槽）
    bool selected = false;          // 是否为当前金色描边选中色块
};

struct DyePaletteDetection {
    bool valid = false;
    Rect panel_rect{};
    double panel_dark_ratio = 0.0;
    std::array<DyeSwatchSlot, kFurnitureDyeColorCount> slots{};
    std::vector<int> present_blocks; // PR #1918：当前实际存在的色块索引（升序，元素在 0..7）
    std::optional<int> selected_index;
    std::optional<Point> confirm_button;
    bool confirm_enabled = false;
};

struct BackpackFurnitureCard {
    Rect box{};
    Point center{};
    int row = 0;
    int col = 0;
    bool has_colored_quality_border = false; // 普通白/灰家具卡为 false，彩色品质框为 true
    bool selected_ring = false;
};

struct BackpackDyeEntryDetection {
    bool in_backpack_panel = false;
    bool in_furniture_tab = false;
    std::vector<BackpackFurnitureCard> cards; // 行优先排序，cards[0] 为第 1 格家具卡片
    std::optional<Point> dye_button;
    bool dye_button_lit = false;
};

struct DyeToastDetection {
    bool visible = false;
    bool insufficient_cans = false;
    bool same_color_notice = false;
    Rect box{};
    std::string text;
};

struct DyeSafetyCheckResult {
    bool safe = true;
    std::string matched_keyword;
};

struct DyeConfirmModalDetection {
    bool visible = false;
    bool blocked_unsafe = false;
    std::string unsafe_keyword;
    Point apply_button{};
    Rect modal_box{};
};

struct DyeSuccessPageDetection {
    bool visible = false;
    bool blocked_unsafe = false;
    std::string unsafe_keyword;
    Point accept_button{};
};

// ============================================================================
// 导出纯视觉 / 安全门 / 状态辅助函数
// ============================================================================

[[nodiscard]] std::string_view furniture_dyeing_stop_reason_to_string(
    FurnitureDyeingStopReason reason) noexcept;

// 判断单像素是否为当前选中色块的金色描边（HSV 暖金区间 + RGB 高红绿低蓝约束）。
[[nodiscard]] bool is_dye_gold_border_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept;

// 给定右侧深色色板面板外接矩形，纯几何切分 8 个色块位置（竖排 2×4，宽面板自动兼容 4×2）。
[[nodiscard]] std::array<DyeSwatchSlot, kFurnitureDyeColorCount> compute_dye_palette_slots(
    const Rect& panel_rect) noexcept;

// 识别染色界面的右侧深色色板面板、8 个色块几何位置、金色描边当前选中色及底部「确认」按钮。
[[nodiscard]] DyePaletteDetection detect_dye_palette(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<OcrHit>* confirm_ocr_hits = nullptr);

// 按有效色块（present_blocks）顺序轮换选择下一个非当前选中色块；跳过 <8 色家具空槽。
// 若无可用其他色块返回 -1。
[[nodiscard]] int pick_next_dye_color_index(std::optional<int> current_selected,
                                            std::optional<int> last_target,
                                            std::optional<int> start_color_index,
                                            bool is_first_round,
                                            const std::vector<int>& present_blocks) noexcept;

// 默认全 8 色块兼容重载（0..7）。
[[nodiscard]] int pick_next_dye_color_index(std::optional<int> current_selected,
                                            std::optional<int> last_target,
                                            std::optional<int> start_color_index,
                                            bool is_first_round) noexcept;

// PR #1918：从背包家具卡片中提取带选中亮环（selected_ring）的唯一 (row, col) 坐标，用于跨轮点回同一件家具。
[[nodiscard]] std::optional<std::pair<int, int>> find_selected_furniture_cell(
    const std::vector<BackpackFurnitureCard>& cards) noexcept;

// PR #1918：按锁定 (row, col) 在当前背包网格中定位对应家具卡片（找不到返回 nullptr，绝不盲点 cards.front()）。
[[nodiscard]] const BackpackFurnitureCard* find_furniture_card_by_cell(
    const std::vector<BackpackFurnitureCard>& cards,
    int row,
    int col) noexcept;

// PR #1918：右侧色板面板滑入静止判定（相邻两帧面板左缘水平位移 abs(dx) <= 2）。
[[nodiscard]] constexpr bool is_dye_palette_panel_settled(std::optional<int> prev_panel_x,
                                                          int curr_panel_x,
                                                          int max_dx_px = 2) noexcept {
    if (!prev_panel_x.has_value()) {
        return false;
    }
    const int dx = curr_panel_x - *prev_panel_x;
    return (dx >= -max_dx_px) && (dx <= max_dx_px);
}

// 检测背包家具页签中的家具卡片网格（基于面板背景差分与边缘双线索，完全兼容无彩色品质框的普通家具卡）。
[[nodiscard]] std::vector<BackpackFurnitureCard> detect_backpack_furniture_cards(
    const ImageView& frame_bgr,
    const CoordMapper& mapper);

// 检测背包底部/操作区「染色」按钮及其亮起可用态（过滤灰态禁用按钮）。
[[nodiscard]] std::optional<std::pair<Point, bool>> detect_backpack_dye_button(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<OcrHit>& button_ocr_hits);

// 统一付费/商城/购买/星钻/格连商店/退出高风险词拦截（合法「消耗色彩罐头」不误杀）。
[[nodiscard]] DyeSafetyCheckResult check_dyeing_texts_safety(const std::vector<std::string>& texts);
[[nodiscard]] DyeSafetyCheckResult check_dyeing_ocr_safety(const std::vector<OcrHit>& hits);

// 检测染色确认弹窗（先过付费/商城安全门，再校验「应用/确认」按钮与弹窗上下文/卡片特征）。
[[nodiscard]] DyeConfirmModalDetection detect_dye_confirm_modal(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<OcrHit>& modal_ocr_hits);

// 双帧确认弹窗一致性核验：两帧均须安全可见且「应用/确认」按钮位置稳定，防止过渡闪帧误点。
[[nodiscard]] bool are_confirm_modals_consistent(const DyeConfirmModalDetection& prev,
                                                 const DyeConfirmModalDetection& curr,
                                                 double max_shift_px = 24.0) noexcept;

// 检测顶部提示气泡（视觉胶囊 + OCR 双通道），区分「色彩罐头不足」与「已是当前颜色」。
[[nodiscard]] DyeToastDetection detect_dye_toast(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper,
                                                 const std::vector<OcrHit>& top_ocr_hits);

// 检测染色成功页「收下」按钮（先过付费/商城安全门）。
[[nodiscard]] DyeSuccessPageDetection detect_dye_success_page(
    const ImageView& frame_bgr,
    const CoordMapper& mapper,
    const std::vector<OcrHit>& bottom_ocr_hits,
    const std::vector<OcrHit>* center_ocr_hits = nullptr);

// 构建结构化指标 JSON（phase = "furniture_dyeing_result"，零 PII）。
[[nodiscard]] JsonValue build_furniture_dyeing_metric_json(const FurnitureDyeingResult& result);

// ============================================================================
// 任务执行主入口
// ============================================================================

[[nodiscard]] FurnitureDyeingResult run_furniture_dyeing_detailed(
    TaskContext& ctx,
    const FurnitureDyeingConfig& cfg);

// 供 maa_agent_actions.cpp 挂载的标准核心入口签名。
[[nodiscard]] bool run_furniture_dyeing(TaskContext& ctx, const std::string& param_json);

} // namespace petit
