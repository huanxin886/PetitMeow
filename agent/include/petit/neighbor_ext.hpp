#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/task_daily_neighbor.hpp"
#include "petit/tasks.hpp"

namespace petit {

inline constexpr std::string_view kNeighborDailyReportPhase = "neighbor_daily_report";
inline constexpr int kNeighborDailyReportSchemaVersion = 1;

inline constexpr std::string_view kNeighborPrefScanPhase = "neighbor_pref_scan_result";
inline constexpr int kNeighborPrefScanSchemaVersion = 1;

inline constexpr int kRebeierMaxDailyStones = 3;

// 友邻特殊能力自动化类型（目前支持 4 位友邻的可自动交互能力）。
enum class NeighborAbilityKind {
    None,
    DollExchange, // 绵朵莉：玩偶兑换
    HatBlindBox,  // 多杰朗：帽子盲盒
    LuckyStone,   // 热贝尔：好运猜猜石（每日最多 3 次）
    TrafficQuiz,  // 哈佩诺：交通问答
};

// 友邻单日分项任务执行状态（ASCII 线协议与客户端 NeighborReportStore 严格对齐）。
enum class NeighborTaskStatus {
    Pending,      // pending
    Done,         // done
    Failed,       // failed
    NeedsVerify,  // verify
    LimitReached, // limit
    Skipped,      // skipped
    Accepted,     // accepted（仅 request 使用）
    NotRefreshed, // no_refresh（仅 request 使用）
    Unavailable,  // unavailable（无特殊能力的友邻）
};

struct NeighborTaskOutcome {
    NeighborTaskStatus status = NeighborTaskStatus::Pending;
    std::string reason_code;
    std::string detail;
    std::string item_name;
    std::optional<int> stone_count;
};

struct NeighborDailyReportRow {
    std::string neighbor_id;
    std::string neighbor_name;
    NeighborTaskOutcome request;
    NeighborTaskOutcome chat;
    NeighborTaskOutcome gift;
    NeighborTaskOutcome special;
    NeighborTaskOutcome companion;
};

struct NeighborDailyReport {
    std::string day_key;
    std::vector<NeighborDailyReportRow> rows;
};

// 每日友邻扩展任务配置（向后兼容 DailyNeighborConfig，全部扩展子开关默认关闭）。
struct NeighborExtConfig {
    DailyNeighborConfig base;
    bool accept_requests = false;
    bool use_special_ability = false;
    bool invite_companion = false;

    // use_special_ability 开启时的分友邻细粒度控制（默认全开）。
    bool ability_doll_exchange = true;
    bool ability_hat_blindbox = true;
    bool ability_lucky_stone = true;
    bool ability_traffic_quiz = true;
    int rebeier_max_stones = kRebeierMaxDailyStones;

    // 可选：指定唯一邀请同行的友邻名称或 ID；留空表示按访问顺序邀请首位可用友邻。
    std::string companion_target;

    // 是否在结束时发射 phase = "neighbor_daily_report" 结构化日报事件。
    bool emit_daily_report = true;
    // 仅供离线单测覆盖游戏日键（YYYY-MM-DD）；运行时留空自动按 06:00 边界计算。
    std::string day_key_override;

    static NeighborExtConfig from_json(std::string_view json);
};

struct DailyNeighborExtResult {
    bool ok = false;
    std::string message;
    DailyNeighborResult base;
    int requests_accepted = 0;
    int abilities_used = 0;
    int companions_invited = 0;
    NeighborDailyReport report;
};

// 友邻名称/图鉴 ID 规范化与能力映射。
[[nodiscard]] std::string neighbor_name_to_id(std::string_view name);
[[nodiscard]] std::string neighbor_id_to_name(std::string_view id);
[[nodiscard]] NeighborAbilityKind lookup_neighbor_ability(std::string_view neighbor_name) noexcept;
[[nodiscard]] bool neighbor_has_automated_ability(std::string_view neighbor_name) noexcept;
[[nodiscard]] bool neighbor_supports_any_ability(std::string_view neighbor_name) noexcept;
[[nodiscard]] std::string_view neighbor_ability_to_wire(NeighborAbilityKind kind) noexcept;
[[nodiscard]] std::string_view neighbor_task_status_to_wire(NeighborTaskStatus status) noexcept;
[[nodiscard]] std::string current_neighbor_game_day_key();

// 安全护栏：识别付费/充值/星钻购买相关高危词，严禁自动点击任何付费确认弹窗。
[[nodiscard]] bool is_neighbor_payment_risk_text(std::string_view text) noexcept;
[[nodiscard]] bool are_neighbor_texts_payment_safe(const std::vector<std::string>& texts) noexcept;
[[nodiscard]] bool are_neighbor_ocr_hits_payment_safe(const std::vector<OcrHit>& hits) noexcept;

// ---- 友邻委托状态机与入口识别 ----

[[nodiscard]] bool is_neighbor_request_entry(std::string_view text) noexcept;
[[nodiscard]] bool is_neighbor_request_accept_choice(std::string_view text) noexcept;
[[nodiscard]] bool is_neighbor_request_unavailable_text(std::string_view text) noexcept;

enum class RequestDialogStep {
    Accept,
    Advance,
    AlreadyAccepted,
    NotRefreshed,
    PaymentBlocked,
    Exit,
};

[[nodiscard]] RequestDialogStep decide_neighbor_request_step(const std::vector<OcrHit>& choice_hits,
                                                             const std::vector<OcrHit>& body_hits,
                                                             std::optional<OcrHit>& out_click);

// ---- 友邻特殊能力状态机（玩偶兑换 / 帽子盲盒 / 好运猜猜石 / 交通问答） ----

[[nodiscard]] bool is_neighbor_ability_entry(std::string_view text, NeighborAbilityKind kind) noexcept;

enum class DollExchangeStep {
    Exchange,
    Confirm,
    ClaimReward,
    LimitReached,
    MaterialInsufficient,
    PaymentBlocked,
    Advance,
    Exit,
};

[[nodiscard]] DollExchangeStep decide_doll_exchange_step(const std::vector<OcrHit>& ocr_hits,
                                                         std::optional<OcrHit>& out_click);

enum class BlindBoxStep {
    OpenFree,
    Confirm,
    ClaimReward,
    LimitReached,
    PaymentBlocked,
    Advance,
    Exit,
};

[[nodiscard]] BlindBoxStep decide_hat_blindbox_step(const std::vector<OcrHit>& ocr_hits,
                                                    std::optional<OcrHit>& out_click);

enum class LuckyStoneStep {
    CrackStone,
    ContinueNext,
    ClaimReward,
    LimitReached,     // 游戏提示今日开石次数已用完（3/3 耗尽）
    MaxStonesReached, // 已达用户配置的 rebeier_max_stones 上限
    PaymentBlocked,
    Advance,
    Exit,
};

[[nodiscard]] LuckyStoneStep decide_lucky_stone_step(const std::vector<OcrHit>& ocr_hits,
                                                     int stones_opened,
                                                     int max_stones,
                                                     std::optional<OcrHit>& out_click);

struct TrafficQuizDecision {
    bool matched = false;
    int choice_index = -1;
    std::string reason;
};

// 根据哈佩诺交通问答题目与选项文本选择最安全的正确选项（绝不选择含付费风险词的选项）。
[[nodiscard]] TrafficQuizDecision choose_traffic_quiz_answer(std::string_view question_text,
                                                             const std::vector<std::string>& options);

// ---- 邀请同行识别 ----

[[nodiscard]] bool is_neighbor_companion_entry(std::string_view text) noexcept;
[[nodiscard]] bool is_neighbor_companion_already_active(std::string_view text) noexcept;

// ---- 扩展子流程执行器与日报事件序列化 ----

NeighborTaskOutcome execute_neighbor_accept_request(TaskContext& ctx,
                                                    std::string_view target_name,
                                                    const std::vector<OcrHit>& submenu_hits);

NeighborTaskOutcome execute_neighbor_special_ability(TaskContext& ctx,
                                                     std::string_view target_name,
                                                     const NeighborExtConfig& cfg,
                                                     const std::vector<OcrHit>& submenu_hits);

NeighborTaskOutcome execute_neighbor_invite_companion(TaskContext& ctx,
                                                      std::string_view target_name,
                                                      const std::vector<OcrHit>& submenu_hits);

[[nodiscard]] JsonValue build_neighbor_daily_report_event_json(const NeighborDailyReport& report);
void emit_neighbor_daily_report_event(TaskContext& ctx, const NeighborDailyReport& report);

// 每日友邻完整扩展主流程（包含闲聊/送礼 + 可选委托/能力/同行 + 结构化日报事件发射）。
DailyNeighborExtResult run_daily_neighbor_ext(TaskContext& ctx, const NeighborExtConfig& cfg);

// ============================================================================
// PetitNeighborPreferenceScan：星湾友邻资料页喜好/忌口自动扫描
// ============================================================================

struct NeighborPrefMark {
    bool is_item = false; // true = 圆形点名物品，false = 宽胶囊标签
    bool shown = false;   // true = 已解锁显示，false = 未解锁问号（? / ???）
    std::string name;     // 已解锁物品名或标签名；物品图标未认准时为空串
    int left_720 = 0;
    int width_720 = 0;
};

struct NeighborPrefCatalogEntry {
    std::string id;
    std::string name;
    std::map<std::string, std::int64_t> love_items;
    std::vector<std::string> love_tags;
    std::map<std::string, std::int64_t> like_items;
    std::vector<std::string> like_tags;
    std::map<std::string, std::int64_t> dislike_items;
    std::vector<std::string> dislike_tags;
};

struct NeighborPrefSectionDiff {
    std::map<std::string, bool> found; // giftKey -> true(已解锁)/false(确定未解锁)
    std::vector<std::string> odd;      // 页面显示但不在内置目录内的名称，或 "" 表示图标未认准
};

struct NeighborPrefReading {
    std::string name;
    std::string neighbor_id;
    // reaction ("love" | "like" | "dislike") -> giftKey -> unlocked
    std::map<std::string, std::map<std::string, bool>> found;
    std::optional<bool> settled; // true=已入住(见交换日记)，false=正在星海旅行，nullopt=不确定
    std::vector<std::string> odd;
    int left_open = 0;
    bool clear = true;
};

struct NeighborPrefScanConfig {
    int max_neighbors = 16;
    double timeout_s = 120.0;
    bool auto_open_starbay = true;
    bool close_after_scan = true;

    static NeighborPrefScanConfig from_json(std::string_view json);
};

struct NeighborPrefScanResult {
    bool ok = false;
    int neighbors_scanned = 0;
    int neighbors_unclear = 0;
    bool complete_coverage = false;
    std::vector<NeighborPrefReading> readings;
    std::vector<std::string> not_seen;
    std::string message;
};

[[nodiscard]] const std::vector<NeighborPrefCatalogEntry>& builtin_neighbor_pref_catalog();
[[nodiscard]] std::optional<NeighborPrefCatalogEntry> lookup_neighbor_pref_catalog(std::string_view name_or_id);
[[nodiscard]] std::string neighbor_pref_gift_key(const std::map<std::string, std::int64_t>& items,
                                                 std::string_view name);

// 依据标记宽度与相对背景 BGR 色差判定（点名物品/标签, 已解锁/未解锁）；过渡渐变帧返回 nullopt。
[[nodiscard]] std::optional<std::pair<bool, bool>> classify_pref_mark_color(int width_720,
                                                                            double off_b,
                                                                            double off_g,
                                                                            double off_r) noexcept;

// 提取单行喜好/好感/反感区域的标记列表（与文本 OCR 命中合并填充标签名）。
[[nodiscard]] std::vector<NeighborPrefMark> detect_pref_row_marks(const ImageView& frame_bgr,
                                                                  const CoordMapper& mapper,
                                                                  double row_y_720,
                                                                  const std::vector<OcrHit>& panel_hits);

// 零猜测归并算法（对齐 PC l3/neighbors.py::found_out）：
// 仅当某类标记总数等于目录条数且所有已显示项均命中目录时，才将剩余问号标记记为 false。
[[nodiscard]] NeighborPrefSectionDiff resolve_pref_section_found_out(
    const std::vector<NeighborPrefMark>& marks,
    const std::map<std::string, std::int64_t>& listed_items,
    const std::vector<std::string>& listed_tags);

// 在单帧资料页上结合视觉标记与 OCR 文本解析一位友邻的喜好解锁表与入住态。
[[nodiscard]] NeighborPrefReading parse_neighbor_profile_page(std::string_view header_name,
                                                              const ImageView& frame_bgr,
                                                              const CoordMapper& mapper,
                                                              const std::vector<OcrHit>& panel_hits,
                                                              const std::vector<OcrHit>& menu_hits,
                                                              const std::vector<OcrHit>& status_hits);

// 定位星湾顶部友邻头像栏当前选中态黄色光环的中心 X 坐标（720p 坐标系）。
[[nodiscard]] std::optional<int> detect_starbay_selected_face_ring_x(const ImageView& frame_bgr,
                                                                     const CoordMapper& mapper) noexcept;

[[nodiscard]] JsonValue build_neighbor_pref_scan_event_json(const NeighborPrefScanResult& result);
void emit_neighbor_pref_scan_event(TaskContext& ctx, const NeighborPrefScanResult& result);

// 执行星湾友邻资料页喜好/忌口自动扫描（纯只读，零付费点击，结果发射 neighbor_pref_scan_result）。
NeighborPrefScanResult run_neighbor_pref_scan(TaskContext& ctx, const NeighborPrefScanConfig& cfg);

} // namespace petit
