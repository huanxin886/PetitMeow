#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ---- 1. 自动做菜配置与品质守卫枚举 ----

enum class CookMode {
    AutoCook,   // 主动连续做菜（默认：含 5 份拉满、品质上限守卫与 2 帧稳定性复核）
    AssistOnly, // 仅辅助跳过动画与确认出锅（保留旧行为）
};

enum class CookMaxQuality {
    White,  // 仅白色普通
    Blue,   // 蓝色及以下（默认）
    Purple, // 紫色及以下
    Gold,   // 金色及以下（硬红线：永不消耗炫彩/焕彩与未知品质食材）
};

enum class MobileCookSlotRarity {
    Unknown,
    Normal,
    Blue,
    Purple,
    Gold,
    Radiant, // 炫彩/焕彩高彩多色底槽：任何品质上限下绝对禁止消耗
};

enum class CookConfirmModalKind {
    HighQualityOnly, // 明确正向确认为「高品质食材确认弹窗」，Purple/Gold 档允许自动确认
    RadiantCreature, // 明确识别为「焕彩生物确认弹窗」，任何品质上限下绝对禁止确认、必须取消
    Unknown,         // 弹窗结构命中但无法正向确认为纯高品质，Fail-Closed 严禁自动确认
};

const char* cook_mode_to_string(CookMode mode);
const char* cook_max_quality_to_string(CookMaxQuality quality);
const char* mobile_cook_slot_rarity_to_string(MobileCookSlotRarity rarity);
const char* cook_confirm_modal_kind_to_string(CookConfirmModalKind kind);

// 失败闭合解析：未知品质字符串回落至 Blue，绝不向上放宽至 Purple/Gold。
CookMode parse_cook_mode(std::string_view raw);
CookMaxQuality parse_cook_max_quality(std::string_view raw);
bool is_slot_rarity_allowed(MobileCookSlotRarity rarity, CookMaxQuality max_quality);

struct AutoCookTaskConfig {
    CookMode mode = CookMode::AutoCook;
    CookMaxQuality max_quality = CookMaxQuality::Blue;
    bool auto_max_batch = true; // 每轮自动点「+」拉满至最大数量（最多 5 份）
    int target_batch = 0;       // 0 表示沿用 auto_max_batch（拉满 5 份）；1..5 表示精确目标份数（#1687）
    int max_rounds = 0;         // [0, 9999]，0 表示不限轮数
    bool has_explicit_max_rounds = false;
    bool use_custom_rounds = false;
    int custom_rounds = 0;      // [0, 9999]（#933 自定义烹饪轮数）
    std::string recipe;         // #933 可选目标菜谱名或别名（留空则沿用当前已选菜谱）
    // PR #1689 / #1881：开启后每轮开火前检测「今日熟练度已满」，并在不限份数时按菜谱品质分批与逐份补做。
    bool stop_when_daily_full = false;
    // >0: 普通 5 / 金色 3（先做 daily 份，再逐份最多补做 kDailyMakeUpPortions 份）；<0 (-1/"always"): 紫色/未知品质逐份做；0: 禁用。
    int daily_proficiency_portions = 0;
    // 同一菜谱在计划前序步骤中已完成的份数，供跨步续算每日补做配额。
    int daily_prior_portions = 0;

    // 兼容旧配置字段（assist_only 或旧版仅传 max_dishes 的配置）。
    int max_dishes = 20; // [0, 500]
    bool has_explicit_max_dishes = false;
    bool skip_animation = true;
    bool auto_confirm = true;

    // 「奇迹的盛宴」自动脱敏截图（调用 radiant_screenshot，默认关闭，开启时默认遮挡右下角 UID）。
    bool auto_miracle_feast_screenshot = false;
    std::string miracle_feast_screenshot_dir;
    bool miracle_feast_screenshot_mask_uid = true;
    // #1601 螃蟹防误烧护栏：单菜模式下由顶层参数或计划步进透传，开启时结合神经网络拒绝消耗蟹类食材。
    bool crab_guard_enabled = false;
    // 禁用物品清单（规范 item_id、标准中文名、别名或 ingredient_token）：
    // 任一右侧槽位命中即单帧停机，优先级高于 max_quality 且无显式菜谱豁免。
    std::vector<std::string> excluded_items;

    // 状态机节拍与超时参数（#968 放慢展示/结算节拍，确保完整获得物品渲染后再关闭；单测可按需缩短）。
    double start_wait_s = 3.0;
    double settle_s = 0.35;
    double double_check_s = 0.14;
    double poll_s = 0.10;
    double stage2_poll_s = 0.05;
    double skip_cooldown_s = 1.2;
    double stage2_cooldown_s = 1.2;
    double reward_cooldown_s = 0.8;
    double reward_fade_hold_s = 0.70;
    double post_click_timeout_s = 4.5;
    double retry_after_s = 1.8;
    double disabled_confirm_s = 0.80;
    double hq_confirm_retry_s = 0.50;
    double round_clear_timeout_s = 22.0;
    double quantity_click_delay_s = 0.12;
    double miracle_feast_pause_s = 1.5;
    double idle_timeout_s = 0.0; // assist_only 单测可选

    int effective_max_rounds() const;
    int effective_assist_max_dishes() const;

    static AutoCookTaskConfig from_json(std::string_view json_text);
};

struct AutoCookTaskResult {
    bool ok = true;
    int rounds_completed = 0;
    int dishes_completed = 0;
    int quantity_clicks = 0;
    int hq_cancels = 0;
    int hq_confirms = 0;
    int skips = 0;
    int stage2_clicks = 0;
    int rewards = 0;
    int showcases = 0;
    int miracle_feast_detected = 0;
    int miracle_feast_screenshots = 0;
    std::string stop_reason;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

// ---- 2. 移动端实机标定视觉检测器 ----

enum class CookButtonKind {
    Start,
    Insufficient,
};

struct CookStartButtonHit {
    Point click_pt{};
    Rect box{};
    double score = 0.0;
    double yellow_ratio = 0.0;
    double dimmed_yellow_ratio = 0.0;
    bool enabled = false;
    CookButtonKind kind = CookButtonKind::Start;

    // 活跃黄色「开始烹饪」被弹窗暗幕或过场淡入临时压暗时为真，禁止误判为材料耗尽。
    bool dimmed() const;
};

struct QuantityPlusButtonHit {
    Point click_pt{};
    Rect box{};
    double contrast = 0.0;
    double diag_v = 0.0;
    double cross_v = 0.0;
};

// 数量滑块上方黄色份数气泡检测结果（#1687：双档饱和/亮度优先分离气泡与黄棕背景）。
struct QuantityBubbleHit {
    Rect box{};
    Rect inner_ocr_box{};
    int area_px = 0;
    double area_720 = 0.0;
    double width_720 = 0.0;
    bool readable = false;
};

enum class BatchQuantityState {
    None,
    Read,
    Unread,
};

struct MobileIngredientSlot {
    Point center{};
    double rim_score = 0.0;
    MobileCookSlotRarity rarity = MobileCookSlotRarity::Unknown;
    double normal_ratio = 0.0;
    double blue_ratio = 0.0;
    double purple_ratio = 0.0;
    double gold_ratio = 0.0;
    double chromatic_other_ratio = 0.0;
    int distinct_hue_buckets = 0;
    bool neural_vetoed = false; // 神经品质头触发更严格拦截（如炫彩或品质上调）
    bool crab_blocked = false;  // 开启螃蟹护栏时由神经识别拦截蟹类食材
    bool excluded_blocked = false; // 命中用户配置的禁用物品清单（高优先一票否决）
    int matched_item_id = 0;       // 命中禁用物品时的目录 item_id
    std::string matched_item_name; // 命中禁用物品时的目录标准中文名
    float matched_item_cos = -1.0f; // 命中禁用物品时的原型余弦相似度
    std::string matched_excluded_rule; // 命中的用户禁用规则原文
};

struct MobileSlotSafetyReport {
    std::vector<MobileIngredientSlot> slots;
    bool allowed = false;
    std::string blocked_reason; // "", "no_slots", "blue_slot", "purple_slot", "gold_slot", "radiant_slot", "unknown_slot", "crab_slot", "excluded_item_slot", "excluded_item_model_unavailable"
    CookMaxQuality max_quality = CookMaxQuality::Blue;
    // 仅用于 no_slots/unknown_slot 结构化诊断留痕（纯几何/像素统计，无隐私信息）。
    double best_probe_rim_ratio = 0.0;
    double best_probe_contrast = 0.0;
    Point best_probe_center{};
    std::array<int, 3> sample_p0_bgr{0, 0, 0};
    int p0_pass_count = 0;
    // 命中禁用物品时的槽位与识别诊断详情（1-based 槽位序号，未命中时为 -1）。
    int excluded_slot_index = -1;
    int excluded_item_id = 0;
    std::string excluded_item_name;
    float excluded_item_cos = -1.0f;
    std::string excluded_rule;
};

struct HighQualityWarningHit {
    Point cancel_pt{};
    Point confirm_pt{};
    double title_score = 0.0;
    double cancel_score = 0.0;
    double confirm_score = 0.0;
    bool structural_match = false;
    CookConfirmModalKind kind = CookConfirmModalKind::Unknown;
    bool has_warning_badge = false;
    int warning_badge_count = 0;
    std::string title_ocr_text;
};

struct CookExploreButtonHit {
    Point click_pt{};
    Rect box{};
    double score = 0.0;
    double teal_ratio = 0.0;
};

// 烹饪结算页左上角结果标题视觉分类（#759 叉子图标与英文标题模板）。
enum class CookResultTitleKind {
    None,
    MiracleFeast,
    Perfect,
};

// #812/#822 菜谱目录卡片检测结果（支持亮卡、待掌握飘带、已掌握缺料灰暗卡与等级锁排除）。
struct RecipeCatalogCard {
    Point center{};
    Rect box{};
    bool pending = false;
    bool dimmed = false;
};

struct RecipeSelectionResult {
    bool ok = true;
    std::string resolved_name;
    std::string stop_reason; // "", "already_selected", "selected", "recipe_unmastered", "recipe_not_found", "stopped"
};

struct CookProfile {
    double settle_s = 0.35;
    double double_check_s = 0.14;
    double poll_s = 0.10;
    double stage2_poll_s = 0.05;
    double skip_cd_s = 1.2;
    double reward_cd_s = 0.8;
    double post_click_timeout_s = 4.5;
    double retry_after_s = 1.8;
    double round_clear_timeout_s = 22.0;
    double qty_click_delay_s = 0.12;
    double miracle_feast_pause_s = 1.5;
    double start_cc = 0.72;
    double reward_cont_cc = 0.72;
    double reward_title_cc = 0.72;

    [[nodiscard]] static CookProfile from_view(common::TaskProfileView view);
    [[nodiscard]] static CookProfile load(const ResourceResolver* resolver);
    void apply_defaults_to(AutoCookTaskConfig& cfg) const noexcept;
};

class MobileCookingVision {
public:
    // 全部几何常量均依据移动端 1280x720 实机标定清单校准，按 CoordMapper 等比映射至 1080P/异形屏。
    static constexpr RoiSpec kStartBtnRoi720{Anchor::BottomRight, -264.0, -104.0, 256.0, 88.0};
    static constexpr RoiSpec kResultTitleRoi720{Anchor::TopLeft, 20.0, 12.0, 330.0, 80.0};
    static constexpr RoiSpec kBackpackToastRoi720{Anchor::TopCenter, -275.0, 115.0, 550.0, 135.0};
    static constexpr double kResultTitleCcThreshold = 0.80;
    static constexpr RoiSpec kHqTitleRoi720{Anchor::TopCenter, -240.0, 82.0, 480.0, 64.0};
    // 1280x720 虚拟屏实测深褐顶栏 x=[160..1119], y=[73..149]，中文标题 x=[460..810], y=[104..122]；
    // 宽幅 860x72 OCR 区域同时完整覆盖简中/繁中/英文长标题，且避开 y=149 下方米白主体。
    static constexpr RoiSpec kCookConfirmTitleOcrRoi720{Anchor::TopCenter, -430.0, 76.0, 860.0, 72.0};
    // 弹窗食材预览行列表区（覆盖每行食材圆形图标与左下角黄三角警告角标，避开左侧品类胶囊与底部双按钮）。
    static constexpr RoiSpec kCookConfirmBodyRoi720{Anchor::TopCenter, -280.0, 160.0, 720.0, 415.0};
    static constexpr RoiSpec kHqCancelRoi720{Anchor::BottomCenter, -270.0, -140.0, 285.0, 84.0};
    static constexpr RoiSpec kHqConfirmRoi720{Anchor::BottomCenter, -10.0, -140.0, 285.0, 84.0};
    static constexpr PointSpec kHqCancelFallback720{Anchor::BottomCenter, -128.0, -98.0};
    static constexpr PointSpec kHqConfirmFallback720{Anchor::BottomCenter, 128.0, -98.0};
    static constexpr double kHqConfirmDx720 = 255.0;

    static constexpr PointSpec kQuantityPlusPoint720{Anchor::BottomRight, -339.2, -57.9};
    static constexpr PointSpec kQuantityMinusPoint720{Anchor::BottomRight, -606.1, -57.8};
    static constexpr double kQuantityPlusRelDx720 = 111.2;
    static constexpr double kQuantityPlusRelDy720 = 9.1;
    static constexpr int kCookMaxBatch = 5;
    static constexpr int kQuantityMaxClicks = 12;
    static constexpr int kQuantityPasses = 3;
    static constexpr double kCountBubbleMinArea720 = 40.0;
    static constexpr double kCountBubbleReadArea720 = 120.0;
    static constexpr double kCountBubbleMaxWidth720 = 90.0;

    // #423(0.4.3 折叠屏/自带安全区设备)：右安全区容器整组左移 18~20px 时，槽位与滑块相对开始烹饪按钮刚性同步平移。
    static constexpr double kStartBtnRefLeft720 = -228.0;
    static constexpr double kStartBtnRefRight720 = -48.0;
    static constexpr double kStartBtnRefCenterX720 = -138.0;
    static constexpr double kSlotFromBtnLeftDx720 = 141.0;
    static constexpr double kSlotFromBtnRightDx720 = -39.0;
    static constexpr double kRightHudShiftMin720 = -40.0;
    static constexpr double kRightHudShiftMax720 = 20.0;

    // 以 1280x720 实机拟合圆心 right_dx ≈ -87.0 为中心对称覆盖 ±8px 受控安全带（已实测大世界零误报），
    // 兼容真机轻度安全区/比例微偏移；内背景环收至 29..33px，距内描边(~35.9)与食材图标(~26..27)均留 >=2.5px 缓冲。
    static constexpr std::array<double, 9> kSlotRightDxCandidates720{
        -87.0, -89.0, -85.0, -91.0, -83.0, -93.0, -81.0, -95.0, -79.0};
    static constexpr double kSlotRimRadiusLo720 = 38.0;
    static constexpr double kSlotRimRadiusHi720 = 41.0;
    static constexpr double kSlotBgRadiusLo720 = 29.0;
    static constexpr double kSlotBgRadiusHi720 = 33.0;
    static constexpr double kSlotPatchRadius720 = 43.0;
    static constexpr double kSlotProbeDx720 = 39.5;
    static constexpr int kSlotScanYMin720 = 130;
    static constexpr int kSlotScanYMax720 = 590;
    static constexpr double kSlotNmsMinDy720 = 70.0;
    static constexpr double kSlotRowTolerance720 = 12.0;

    static constexpr double kStartBtnCcThreshold = 0.72;
    static constexpr double kStartBtnYellowMinRatio = 0.45;
    static constexpr int kStartBtnYellowMinSat = 75;
    static constexpr int kStartBtnDimmedMinSat = 65;
    static constexpr int kStartBtnDimmedMinVal = 45;
    static constexpr int kStartBtnBrightMinVal = 190;
    static constexpr double kExploreBtnCcThreshold = 0.72;
    static constexpr double kExploreBtnTealMinRatio = 0.30;

    static constexpr double kHqTitleCcThreshold = 0.72;
    // 无 OCR 降级时正向认定纯高品质标题的严阈值：实测焕彩生物标题对 cook_hq_title.png 最高仅 ~0.705，
    // 而真实高品质标题模板匹配 >= 0.90，0.85 在两者之间保留充裕安全鸿沟，杜绝模板误放行焕彩弹窗。
    static constexpr double kHqPureTitleCcThreshold = 0.85;
    static constexpr double kHqCancelCcThreshold = 0.72;
    static constexpr double kHqConfirmCcThreshold = 0.72;
    static constexpr double kHqStructuralTitleCc = 0.58;
    static constexpr double kHqStructuralCancelCc = 0.65;

    static constexpr int kQuantityPlusWhiteMaxSat = 70;
    static constexpr int kQuantityPlusWhiteMinVal = 180;
    static constexpr double kQuantityPlusDiagMinVal = 180.0;
    static constexpr double kQuantityPlusCrossMaxVal = 175.0;
    static constexpr double kQuantityPlusContrastMin = 45.0;

    Result<bool> load_from_resolver(const ResourceResolver& resolver,
                                    const CookProfile* profile = nullptr);

    void apply_profile(const CookProfile& profile);
    [[nodiscard]] double start_cc_threshold() const noexcept { return start_cc_threshold_; }
    [[nodiscard]] double reward_cont_cc_threshold() const noexcept { return reward_cont_cc_threshold_; }
    [[nodiscard]] double reward_title_cc_threshold() const noexcept { return reward_title_cc_threshold_; }

    // 单测与内存注入接口（默认 tpl_scale = 1.0，对应 720P 模板尺度）。
    void set_start_btn(const Image& img, double tpl_scale = 1.0);
    void set_insufficient_btn(const Image& img, double tpl_scale = 1.0);
    void set_explore_btn(const Image& img, double tpl_scale = 1.0);
    void set_hq_title(const Image& img, double tpl_scale = 1.0);
    void set_hq_cancel(const Image& img, double tpl_scale = 1.0);
    void set_hq_confirm(const Image& img, double tpl_scale = 1.0);
    void set_skip_icon(const Image& bgra_or_bgr);
    void set_reward_title(const Image& img, double tpl_scale = 1.0);
    void set_reward_continue(const Image& img, double tpl_scale = 1.0);
    void set_showcase_leaves(const Image& img);

    // 多语言变体与结果标题图标追加接口（#759 英文模板与叉子图标支持）。
    void add_start_btn_variant(const Image& img, double tpl_scale = 1.0);
    void add_insufficient_btn_variant(const Image& img, double tpl_scale = 1.0);
    void add_explore_btn_variant(const Image& img, double tpl_scale = 1.0);
    void add_hq_title_variant(const Image& img, double tpl_scale = 1.0);
    void add_hq_cancel_variant(const Image& img, double tpl_scale = 1.0);
    void add_reward_title_variant(const Image& img, double tpl_scale = 1.0);
    void add_reward_continue_variant(const Image& img, double tpl_scale = 1.0);
    void add_miracle_marker(const Image& img, double tpl_scale = 1.0);
    void set_perfect_marker(const Image& img, double tpl_scale = 1.0);

    bool auto_cook_ready() const;
    bool assist_ready() const;

    CookResultTitleKind detect_result_title(const ImageView& frame,
                                            const CoordMapper& mapper) const;

    std::optional<CookStartButtonHit> detect_cook_button(const ImageView& frame,
                                                         const CoordMapper& mapper) const;
    std::optional<CookExploreButtonHit> detect_explore_button(const ImageView& frame,
                                                              const CoordMapper& mapper) const;
    std::optional<QuantityPlusButtonHit> detect_quantity_plus_button(
        const ImageView& frame,
        const CoordMapper& mapper,
        const std::optional<CookStartButtonHit>& cook_btn = std::nullopt,
        double horizontal_scale = 1.0) const;
    // #1687：双档饱和/亮度检测数量条上方黄色份数气泡（优先 (S>=120,V>=210) 避免与黄棕背景粘连，再回落 (S>=90,V>=170)）。
    std::optional<QuantityBubbleHit> detect_quantity_bubble(
        const ImageView& frame,
        const CoordMapper& mapper,
        const std::optional<CookStartButtonHit>& cook_btn = std::nullopt) const;
    // 对可读黄色气泡内框调用 OCR 解析当前份数 [1..5]；不可读或 OCR 缺失返回 nullopt。
    std::optional<int> read_batch_quantity(
        const ImageView& frame,
        const CoordMapper& mapper,
        IOcrProvider* ocr,
        const std::optional<CookStartButtonHit>& cook_btn = std::nullopt) const;
    static std::optional<int> parse_quantity_bubble_ocr_text(std::string_view text) noexcept;
    static CookConfirmModalKind classify_cook_confirm_title_text(std::string_view text);
    static std::vector<Point> detect_confirm_modal_warning_badges(const ImageView& frame_bgr,
                                                                  const CoordMapper& mapper);
    std::optional<HighQualityWarningHit> detect_high_quality_warning(
        const ImageView& frame,
        const CoordMapper& mapper,
        bool allow_structural_fallback = false,
        IOcrProvider* ocr = nullptr) const;

    std::optional<CookHit> detect_skip(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<CookHit> detect_reward(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<double> detect_reward_title(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<CookHit> detect_showcase(const ImageView& frame, const CoordMapper& mapper) const;

    // 基于同帧命中的开始烹饪按钮估算右侧 HUD 安全区水平平移量（限幅 [-40*s, +20*s]，无按钮时为 0）。
    static double compute_right_hud_shift_px(const CoordMapper& mapper,
                                             const std::optional<CookStartButtonHit>& cook_btn) noexcept;

    static MobileIngredientSlot classify_slot_bg_pixels(
        const std::vector<std::array<double, 3>>& bgr_pixels);
    // Fail-closed 像素+神经网络四档品质融合真值表（纯函数）：
    // 1) 防焕彩已全面迁至普适的原生确认弹窗层，此处不再以烹饪槽位外观/颜色猜测 Radiant（保留显式 Radiant 兜底红线）；
    // 2) 双方已知四档（Normal/Blue/Purple/Gold）时仅允许神经以 P >= 0.75 上调至更严格品质，绝不放宽像素拦截；
    // 3) 像素 Unknown 仅在神经四档最高概率 P >= 0.90 时放行救援，否则保持 Unknown。
    [[nodiscard]] static MobileCookSlotRarity fuse_slot_rarity_fail_closed(
        MobileCookSlotRarity pixel_rarity,
        const BackpackSlotEmbedding& neural,
        bool* neural_vetoed_out = nullptr) noexcept;
    static MobileSlotSafetyReport inspect_slots(
        const ImageView& frame_bgr,
        const CoordMapper& mapper,
        CookMaxQuality max_quality = CookMaxQuality::Blue,
        const std::optional<CookStartButtonHit>& cook_btn = std::nullopt,
        const BackpackItemRecognizer* recognizer = nullptr,
        bool crab_guard_enabled = false,
        const std::vector<std::string>& excluded_items = {});
    static bool match_hq_modal_structure(const ImageView& frame_bgr, const CoordMapper& mapper);

    // #812/#822 菜谱目录三列等级锁中心与亮卡/灰暗已掌握卡检测（排除等级锁与背景杂色）。
    static std::vector<Point> detect_locked_padlocks(const ImageView& frame_bgr,
                                                     const CoordMapper& mapper);
    static std::vector<RecipeCatalogCard> detect_catalog_cards(const ImageView& frame_bgr,
                                                               const CoordMapper& mapper,
                                                               bool include_dimmed = false);

private:
    struct TplVariant {
        Image gray;
        double scale = 1.0;
    };

    std::vector<TplVariant> start_btn_variants_;
    std::vector<TplVariant> insufficient_btn_variants_;
    std::vector<TplVariant> explore_btn_variants_;
    std::vector<TplVariant> hq_title_variants_;
    std::vector<TplVariant> hq_cancel_variants_;

    Image hq_confirm_gray_;
    double hq_confirm_scale_ = 1.0;

    // 复用 CookingDetector 处理 skip_icon / reward_title / reward_continue / showcase_leaves。
    CookingDetector stage_detector_;
    std::vector<TplVariant> reward_title_variants_;
    std::vector<TplVariant> reward_cont_variants_;
    std::vector<TplVariant> miracle_marker_variants_;
    std::vector<TplVariant> perfect_marker_variants_;
    bool has_skip_tpl_ = false;
    bool has_reward_title_tpl_ = false;
    bool has_reward_cont_tpl_ = false;
    bool has_showcase_tpl_ = false;
    double start_cc_threshold_ = kStartBtnCcThreshold;
    double reward_cont_cc_threshold_ = CookingDetector::kRewardContinueCcThreshold;
    double reward_title_cc_threshold_ = CookingDetector::kRewardTitleCcThreshold;
};

// ---- 3. 奇迹盛宴与背包满 OCR 识别及任务入口 ----

// 严格匹配简体/繁体「奇迹的盛宴」「奇跡的盛宴」「奇蹟的盛宴」与英文「Miracle Feast」（忽略空白字符）。
bool is_miracle_feast_text(std::string_view text);

// 匹配顶部背包已满提示（中/繁/英，#837 防背包满后重复烹饪与误计轮数）。
bool is_cook_backpack_full_text(std::string_view text);

// PR #1689 / #1881：匹配「今日熟练度已满」提示（中/繁/英，忽略空白与标点）。
bool is_daily_proficiency_full_text(std::string_view text);

// PR #1881：菜谱品质对应的每日熟练度有效份数表（共享 resource/data/cuisine_proficiency.json）。
inline constexpr int kDailyMakeUpPortions = 5;

struct DailyProficiencyTable {
    std::optional<int> normal = 5;
    std::optional<int> purple = std::nullopt;
    std::optional<int> gold = 3;
};

DailyProficiencyTable load_daily_proficiency_table(const ResourceResolver* resolver);
std::string lookup_recipe_quality(std::string_view recipe_name, const ResourceResolver* resolver);
// 返回 >0（如普通 5 / 金色 3）或 -1（"always"，紫色或未知品质逐份制作）。
int resolve_daily_proficiency_portions(std::string_view recipe_quality,
                                       const DailyProficiencyTable& table = DailyProficiencyTable{});
// 计算本轮每日熟练度份数上限：daily_portions==0 无限制；<0 返回 1；>0 返回 max(1, daily_portions - done_portions)。
std::optional<int> compute_daily_proficiency_cap(int daily_portions, int done_portions);
// 普通/金色菜超出预期每日份数后，已补做满 kDailyMakeUpPortions (5) 份仍未检测到已满时返回 true。
bool is_daily_proficiency_unconfirmed(int daily_portions, int done_portions);

// #933 规范化菜谱名称或常见别名（如「鱼汤」「fish soup」→「时鱼汤」）。
std::string resolve_cooking_recipe_name(std::string_view raw);

// #812/#822 细化菜谱因品质上限或高品质开关未开启而被跳过时的提示语。
std::string format_recipe_quality_skip_reason(MobileCookSlotRarity detected,
                                              CookMaxQuality max_quality,
                                              bool hq_toggle_enabled);

// 识别烹饪界面顶栏 4 类手风琴展开分类页签当前激活索引（0..3）；未处于 4 页签栏界面返回 std::nullopt。
std::optional<int> detect_active_cooking_tab(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

// 计算烹饪顶栏 4 类手风琴页签从 active_tab 切换到 target_tab 时的精确点击中心坐标（1280×720 实测标定）。
Point cooking_tab_click_point(int active_tab, int target_tab, const CoordMapper& mapper) noexcept;

// #933 在已打开的烹饪界面自动选中指定已掌握菜谱（遇「待掌握/未掌握/未解锁」立即 fail-closed）。
// 支持 3×3 大卡动态检测、滚动到底指纹早停以及跨 4 类菜品页签自动搜索。
// recognizer_override 仅供离线单测注入；生产路径传 nullptr 自动经 ctx.coastal_ai 按需解析。
RecipeSelectionResult select_cooking_recipe(TaskContext& ctx,
                                            std::string_view recipe_name,
                                            int max_scroll_pages = 10,
                                            const BackpackItemRecognizer* recognizer_override = nullptr);

// 去空白、保序去重清洗禁用物品清单（空串剔除，用于判定是否配置了有效禁用规则）。
[[nodiscard]] std::vector<std::string> sanitize_excluded_items(const std::vector<std::string>& raw);

// 格式化禁用物品槽位拦截报告（包含 1-based 槽位序号、识别物品标准名/ID、相似度 cos 与命中规则）。
[[nodiscard]] std::string format_excluded_slot_block_message(const MobileSlotSafetyReport& report,
                                                             int rounds_completed = -1);

// 执行 PetitAutoCooking（支持 auto_cook 主动 5 连做菜与 assist_only 兼容模式）。
// vision_override 仅供离线单测直接注入自定义模板；生产路径传 nullptr 自动从 ctx.resolver 加载。
AutoCookTaskResult run_auto_cook_task(TaskContext& ctx,
                                      const AutoCookTaskConfig& cfg,
                                      const MobileCookingVision* vision_override = nullptr);

} // namespace petit
