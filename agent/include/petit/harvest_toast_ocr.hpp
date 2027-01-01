#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 拾取提示 / Toast 物种 OCR 钩子配置（仅在拾取事件已触发时按需执行，空闲帧零开销）
struct HarvestToastOcrConfig {
    double min_ocr_score = 0.55;
    double dedup_window_s = 3.0;
    bool emit_unrecognized = true;
};

// 单次识别到的生物采集记录（命中目录时填充规范名/大类/稀有度；未命中保留 raw_text 供后续补词）
struct HarvestObservation {
    bool matched = false;
    std::string species_id;
    std::string canonical_name;
    std::string kind;    // "fish" | "shore" | "insect"
    std::string rarity;  // "gold" | "purple" | "normal"
    bool is_radiant = false;
    bool is_new = false;
    std::string raw_text;
    std::string source = "toast"; // "toast" | "dialogue" | "pickup_tag" | "reward_popup" | "backpack_item"
    float model_top1_cos = 0.0f;  // 仅 source=="backpack_item" 时填充，用于日志与遥测诊断
    float model_margin = 0.0f;
};

// 捕获后钓鱼同款生物卡片（新图鉴/焕彩气泡 + 奖励弹窗 + 左侧 Toast OCR + 背包物品模型兜底）结算选项
struct CatchCardSettleOptions {
    std::string_view kind_hint = "shore"; // "shore" | "insect" | "fish"
    std::string_view session_id = {};
    double max_wait_s = 1.35;             // 有界等待窗口（覆盖工具收招动画 + 左侧 Toast 滑入）
    double poll_interval_s = 0.15;        // 与钓鱼 settle_reel_outcome 对齐的 150ms 轮询步长
    bool dismiss_new_catch_dialogue = true;
    bool dismiss_reward_popup = true;
    bool enable_backpack_model_fallback = true;
    bool emit_metrics = true;
    // 捕获前的左侧 Toast 文本基线裁剪与视觉分值（过滤上一条残余吐司误计数）
    ImageView pre_toast_crop{};
    double pre_toast_score = 0.0;
    // 仅供离线单测注入背包物品识别器（生产路径留空，自动按需懒解析 ctx.coastal_ai）
    const BackpackItemRecognizer* backpack_recognizer_override = nullptr;
};

struct CatchCardSettleResult {
    bool feedback_detected = false;
    bool dismissed_dialogue = false;
    bool dismissed_reward_popup = false;
    std::optional<HarvestObservation> observation;
};

// 联机好友获得提示哨兵前缀（对齐上游 #811：标识被过滤的好友 Toast，禁止计入房主收获）
inline constexpr std::string_view kFriendToastSentinel = "__friend__:";

// 被动采集 Toast / 拾取标签 OCR 解析与去重上报器（对齐上游 #450 / #811）
class HarvestToastOcr {
public:
    explicit HarvestToastOcr(HarvestToastOcrConfig cfg = {});

    bool load_default_catalog(const ResourceResolver& resolver);
    void set_catalog(HarvestCatalog catalog);
    const HarvestCatalog& catalog() const { return catalog_; }

    // 左侧获得物品 Toast 叠层区域（1280x720 基准 (64, 326, 450, 128)，按左下安全区锚定缩放）
    static Rect toast_stack_roi(const CoordMapper& mapper);

    // 左侧获得物品主 Toast 单行文字区（1280x720 基准 (64, 386, 450, 52)，对齐上游 CATCH_TOAST_ROI）
    static Rect toast_primary_roi(const CoordMapper& mapper);

    // 左侧获得物品主 Toast 基线差分紧凑区（1280x720 基准 (64, 386, 216, 52)，抗右侧背景运动）
    static Rect toast_diff_roi(const CoordMapper& mapper);

    // 左侧获得物品圆形生物图标徽章框（1280x720 基准 center=(43, center_y_720), 42x42）
    static Rect toast_icon_roi(const CoordMapper& mapper, double center_y_720 = 411.0);

    // 零 OCR 极速评估左侧获得物品 Toast 视觉存在度（<0.1ms），用于捕后基线差分与峰值清晰帧选取
    static double score_left_toast_visual(const ImageView& frame,
                                          const CoordMapper& mapper,
                                          double center_y_720 = 411.0);

    // 对比捕获前后左栏 Toast 紧凑区像素，确认是新弹出提示条而非上一轮残余吐司
    static bool is_fresh_left_toast(const ImageView& cur_crop,
                                    double cur_score,
                                    const ImageView& pre_crop,
                                    double pre_score);

    static bool is_radiant_text(std::string_view text);
    static bool is_new_catch_text(std::string_view text);
    static bool is_trailing_qty_text(std::string_view text);
    static bool is_generic_gain_toast_line(std::string_view text);
    static bool has_catch_dialogue_cue(std::string_view text);

    // 格式化钓鱼同款捕获展示名（如 "螯龙虾【焕彩】（新图鉴！）（模型识别）"）
    static std::string format_catch_display_name(const std::optional<HarvestObservation>& obs);

    // 联机好友 Toast 像素级判定（对齐上游 #811：主行白字上移且下方存在暗灰好友昵称副行）
    static bool is_friend_catch_toast(const ImageView& frame,
                                      const CoordMapper& mapper,
                                      double center_y_720 = 411.0);

    // 联机好友 Toast OCR 副行判定（对齐上游 #811：同一槽位主行正下方 12..28px 出现非数量/非焕彩副行）
    static bool has_friend_subline_in_slot(const std::vector<OcrHit>& hits,
                                           int main_bx,
                                           int main_cy,
                                           int main_bh,
                                           double scale = 1.0,
                                           double min_sub_score = 0.35);

    // 解析一组 OCR 命中为生物采集记录；按行聚类（10px 容差）并过滤联机好友副行，优先匹配 317 物种目录
    std::optional<HarvestObservation> parse_ocr_hits(const std::vector<OcrHit>& hits,
                                                     std::string_view kind_hint = {},
                                                     std::string_view source = "toast",
                                                     double scale = 1.0) const;

    // 当 Toast / 卡片文字 OCR 未命中物种目录时，使用共享背包物品模型（Creatures 页签 + 非目标全局否决）识别生物图标
    std::optional<HarvestObservation> recognize_icon_with_backpack_model(
        const ImageView& frame,
        const Rect& icon_roi,
        const BackpackItemRecognizer* recognizer,
        std::string_view kind_hint = {},
        std::string_view unmatched_raw = {},
        bool hint_radiant = false,
        bool hint_new = false,
        float min_top1_cos = 0.72f,
        float min_margin = 0.06f) const;

    // 仅在拾取/捕获动作发生后调用：先复用拾取标签文本，必要时对左侧 Toast ROI 做按需 OCR，文字未命中时自动回退背包物品模型识别
    std::optional<HarvestObservation> observe_pickup_result(
        TaskContext& ctx,
        const ImageView& frame,
        std::string_view pickup_tag_text = {},
        std::string_view kind_hint = "shore",
        std::string_view session_id = {},
        const BackpackItemRecognizer* backpack_override = nullptr);

    // 惰性截帧版本：若 pickup_tag_text 已直接命中目录，零截帧零 OCR；仅在未命中时按需触发一次 ctx.frames->capture()
    std::optional<HarvestObservation> observe_pickup_result_lazy(TaskContext& ctx,
                                                                 std::string_view pickup_tag_text = {},
                                                                 std::string_view kind_hint = "shore",
                                                                 std::string_view session_id = {});

    // 钓鱼同款捕后生物卡片结算：有界轮询新图鉴/焕彩对话气泡、奖励弹窗与左侧 Toast，
    // OCR 命中立即早退并自动消框；若文字 OCR 未命中则对最清晰卡片图标帧调用背包物品模型兜底识别并上报指标
    CatchCardSettleResult settle_catch_card(TaskContext& ctx,
                                            const ImageView& initial_frame = {},
                                            const CatchCardSettleOptions& opts = {});

    // 线程局部便捷入口：一行接入赶海钳/捕虫网/预判出钳等捕获路径（懒加载目录 + 卡片结算 + 指标上报）
    static CatchCardSettleResult settle_catch_event(TaskContext& ctx,
                                                    const ImageView& initial_frame = {},
                                                    const CatchCardSettleOptions& opts = {});

    // 线程局部便捷入口：一行接入各拾取/捕虫/赶海钳任务（按需懒加载目录 + 惰性截帧 + 去重上报）
    static void observe_pickup_event(TaskContext& ctx,
                                     std::string_view pickup_tag_text = {},
                                     std::string_view kind_hint = "shore",
                                     std::string_view session_id = {});

    // 输出与 Kotlin HarvestStatsStore.onMetric 对齐的 @@PETIT:METRIC@@ JSON 行
    // mode: "record"（正常新增）或 "upgrade"（迟到图鉴/焕彩补录，不新建空场次）
    static void emit_harvest_metric(TaskContext& ctx,
                                    const HarvestObservation& obs,
                                    std::string_view session_id = {},
                                    std::string_view mode = "record");

    // #1099 显式发送空场次快照（session_id="empty", caught=false），用于切号/跨日时清理同场景旧统计
    static void emit_harvest_empty_session(TaskContext& ctx, std::string_view kind);

    // #421 输出与 Kotlin PickupStatsStore.onMetric 对齐的拾取/获得物品统计指标
    static void emit_pickup_metric(TaskContext& ctx,
                                   std::string_view raw_text,
                                   std::string_view source = "pickup",
                                   int quantity = 1);

    // 赶海/采集场次生命周期快照（独立于 fish_session_*，严禁污染钓鱼统计）
    struct HarvestSessionMetric {
        std::string kind = "shore";          // "shore" | "insect"
        std::string session_id;
        std::string task = "coastal_pickup";
        std::string nav_mode;
        std::string status = "running";      // "running" | "completed" | "stopped" | "interrupted"
        double duration_s = 0.0;
        int tongs_caught = 0;
        int items_picked = 0;
        int shells_picked = 0;
        int corals_picked = 0;
        int snowballs_blocked = 0;
        int shoals_swept = 0;
        int water_evades = 0;
        int pier_npc_avoided = 0;
        int turnarounds = 0;
        int cycles_completed = 0;
    };

    static void emit_harvest_session_metric(TaskContext& ctx,
                                            std::string_view phase,
                                            const HarvestSessionMetric& metric);

    // 赶海贝壳/珊瑚枝结构化拾取上报：直入 HarvestStatsStore 贝壳/珊瑚分项计数，不落入未识别 OCR 列表。
    static void emit_shore_collectible_metric(TaskContext& ctx,
                                              std::string_view item_type,
                                              std::string_view raw_text,
                                              std::string_view session_id = {});

    void reset_dedup() { recent_seen_s_.clear(); }

private:
    bool is_duplicate_and_mark(const std::string& dedup_key, double now_s);

    HarvestToastOcrConfig cfg_{};
    HarvestCatalog catalog_{};
    bool catalog_attempted_ = false;
    std::unordered_map<std::string, double> recent_seen_s_;
};

} // namespace petit
