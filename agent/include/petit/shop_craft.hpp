#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// 1. 手工制作视觉与任务（PetitAssistCrafting + 探索辅助联动）
//    - 3 张移动端无损模板：craft_confirm_btn / craft_done_title / craft_continue_btn
//    - 跳过动画 100% 复用既有 exploration/cook_skip_icon.png（实机 CCoeff=0.999）
//    - 支持主动连续制作（可选自动点击 + 拉满至最大 5 次）与仅辅助跳过/继续双模式
// ============================================================================

enum class CraftingHitKind {
    None,
    Confirm,
    Skip,
    Complete,
    DoneAcceptOnly,
};

struct CraftingHit {
    CraftingHitKind kind = CraftingHitKind::None;
    Point click_point{};
    Point accept_point{};
    Rect box{};
    double primary_score = 0.0;
    double secondary_score = 0.0;
};

enum class CraftingActionKind {
    None,
    ClickSkip,
    ClickContinue,
    ClickAccept,
};

enum class CraftingPhase {
    Idle,
    PostSkip,
    CompleteClosing,
};

struct CraftingStepDecision {
    CraftingActionKind action = CraftingActionKind::None;
    std::string kind = "idle";
    Point click_point{};
    double cooldown_s = 0.0;
    double primary_score = 0.0;
    double secondary_score = 0.0;
};

struct CraftProfile {
    int max_plus_clicks = 5;
    double plus_settle_s = 0.12;
    double post_confirm_settle_s = 0.35;
    double wait_confirm_timeout_s = 8.0;
    double round_timeout_s = 24.0;
    double confirm_cc = 0.76;
    double done_title_cc = 0.76;
    double continue_cc = 0.76;

    [[nodiscard]] static CraftProfile from_view(common::TaskProfileView view);
    [[nodiscard]] static CraftProfile load(const ResourceResolver* resolver);
};

class CraftingVision {
public:
    static constexpr double kConfirmCcThreshold = 0.76;
    static constexpr double kDoneTitleCcThreshold = 0.76;
    static constexpr double kContinueCcThreshold = 0.76;

    static constexpr double kDarkPillMinRatio = 0.40;
    static constexpr double kDarkPillBrightTextMinRatio = 0.04;
    static constexpr double kDarkPillMinStd = 18.0;

    static constexpr double kDoneBannerYellowMinRatio = 0.40;
    static constexpr double kDoneBannerMinStd = 16.0;

    // 实机 craft_02_detail.png 实测：启用态 + 钮 vdark=0.602/grey=0.026，禁用态 - 钮 vdark=0.000/grey=0.646。
    static constexpr double kPlusEnabledDarkMinRatio = 0.30;
    static constexpr double kPlusEnabledBrightMinRatio = 0.12;
    static constexpr double kPlusEnabledGreyMaxRatio = 0.25;

    Result<bool> load_from_resolver(const ResourceResolver& resolver,
                                    const CookingDetector* shared_cooking = nullptr,
                                    const CraftProfile* profile = nullptr);

    void apply_profile(const CraftProfile& profile);
    [[nodiscard]] double confirm_cc_threshold() const noexcept { return confirm_cc_threshold_; }
    [[nodiscard]] double done_title_cc_threshold() const noexcept { return done_title_cc_threshold_; }
    [[nodiscard]] double continue_cc_threshold() const noexcept { return continue_cc_threshold_; }

    void set_confirm_template(const Image& img, double scale_factor = 1.0);
    void set_done_title_template(const Image& img, double scale_factor = 1.0);
    void set_continue_template(const Image& img, double scale_factor = 1.0);
    void set_skip_icon(const Image& bgra_or_bgr);
    void set_shared_cooking(const CookingDetector* cooking);

    bool confirm_ready() const { return !confirm_gray_.empty(); }
    bool done_title_ready() const { return !done_title_gray_.empty(); }
    bool complete_ready() const { return !done_title_gray_.empty() && !continue_gray_.empty(); }
    bool skip_ready() const;
    bool ready() const { return skip_ready() && confirm_ready() && complete_ready(); }

    static Point accept_button_point(const CoordMapper& mapper);
    static Point continue_button_point(const CoordMapper& mapper);
    static Point confirm_button_point(const CoordMapper& mapper);
    static Point quantity_plus_point(const CoordMapper& mapper);

    static Rect confirm_btn_roi(const CoordMapper& mapper);
    static Rect done_title_roi(const CoordMapper& mapper);
    static Rect continue_btn_roi(const CoordMapper& mapper);
    static Rect accept_btn_roi(const CoordMapper& mapper);
    static Rect quantity_plus_roi(const CoordMapper& mapper);

    static bool verify_dark_pill_patch(const ImageView& patch_bgr, double* out_dark_ratio = nullptr);
    static bool verify_gold_banner_patch(const ImageView& patch_bgr, double* out_yellow_ratio = nullptr);
    static bool is_plus_button_enabled_patch(const ImageView& patch_bgr);

    std::optional<CraftingHit> detect_confirm_button(const ImageView& frame_bgr,
                                                     const CoordMapper& mapper) const;
    std::optional<CraftingHit> detect_skip(const ImageView& frame_bgr,
                                           const CoordMapper& mapper) const;
    std::optional<CraftingHit> detect_complete(const ImageView& frame_bgr,
                                               const CoordMapper& mapper) const;
    // 材料耗尽后制作完成页若仅保留「收下」胶囊，则回落点击「收下」(490,626)。
    std::optional<CraftingHit> detect_done_accept_only(const ImageView& frame_bgr,
                                                       const CoordMapper& mapper) const;
    std::optional<Point> detect_quantity_plus_enabled(const ImageView& frame_bgr,
                                                      const CoordMapper& mapper,
                                                      const CraftingHit* confirm_hit = nullptr) const;

private:
    Image confirm_gray_;
    Image done_title_gray_;
    Image continue_gray_;
    double confirm_tpl_scale_ = 1.0;
    double done_title_tpl_scale_ = 1.0;
    double continue_tpl_scale_ = 1.0;
    double confirm_cc_threshold_ = kConfirmCcThreshold;
    double done_title_cc_threshold_ = kDoneTitleCcThreshold;
    double continue_cc_threshold_ = kContinueCcThreshold;

    const CookingDetector* shared_cooking_ = nullptr;
    CookingDetector own_cooking_;
};

// 菜单门控手工制作辅助控制器：仅在观察到「确认制作」详情页后武装，
// 回到大世界 HUD 或超时立即解除，严禁误跳无关剧情/过场动画。
class CraftingSkipController {
public:
    struct Options {
        bool require_menu_gate = true;
        bool skip_animation = true;
        bool auto_continue = true;
        bool prefer_accept = false;
        double craft_menu_arm_window_s = 10.0;
        double post_skip_window_s = 8.0;
        double complete_close_window_s = 4.0;
        double skip_cooldown_s = 0.18;
        double continue_cooldown_s = 0.40;
        int max_continue_presses = 4;
    };

    explicit CraftingSkipController(const CraftingVision& vision);
    CraftingSkipController(const CraftingVision& vision, Options opts);

    bool active() const { return phase_ != CraftingPhase::Idle; }
    CraftingPhase phase() const { return phase_; }

    void arm_from_craft_menu(double now_s);
    bool is_menu_armed(double now_s) const;
    void reset();

    CraftingStepDecision step(const ImageView& frame_bgr,
                              const CoordMapper& mapper,
                              double now_s,
                              bool hud_idle = false,
                              bool dialogue_active = false);
    void on_acted(const CraftingStepDecision& decision, double now_s);

private:
    void disarm_sequence();

    const CraftingVision& vision_;
    Options opts_;
    CraftingPhase phase_ = CraftingPhase::Idle;
    double craft_menu_armed_until_s_ = 0.0;
    double armed_until_s_ = 0.0;
    int complete_miss_ = 0;
    int continue_presses_ = 0;
};

struct AssistCraftingConfig {
    std::string mode = "auto_craft"; // "auto_craft" | "assist_only"
    bool auto_max_batch = true;      // 每轮自动点 + 拉满至最大 5 次（或材料上限）
    int max_rounds = 0;              // 0 = 不限次数，[0, 500]
    bool skip_animation = true;
    bool auto_continue = true;
    bool prefer_accept = false;      // false=点击「继续制作」(813,626)，true=点击「收下」(490,626)
    double idle_timeout_s = 0.0;     // 可选空闲超时（0 表示等待手动停止）
    int max_ticks = 0;               // 仅离线单测限帧

    static AssistCraftingConfig from_json(std::string_view json_text);
};

struct AssistCraftingResult {
    bool ok = true;
    int rounds_completed = 0;
    int craft_starts = 0;
    int plus_clicks = 0;
    int skips = 0;
    int continues = 0;
    int accepts = 0;
    std::string stop_reason;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

AssistCraftingResult run_assist_crafting(TaskContext& ctx,
                                         const AssistCraftingConfig& cfg,
                                         const CraftingVision* injected_vision = nullptr);

// ============================================================================
// 2. 商店批量采购视觉与状态机（PetitShopBulkBuy）
//    - 移动端 100% PP-OCR 商品名识别 + 4 页签严格下划线边界防碰撞
//    - 绝不用旧基线 teal_ratio；以结构 + 暖米灰圆盘 + OCR 校验弹窗与价格/金币
//    - 滑块按实机 171px 动态拉满各商品独立限购上限（绝不写死 99）
//    - 支持自定义多商品列表与安全 4 步退出链回大世界
// ============================================================================

enum class ShopTab {
    All,
    Memo,
    Groceries,
    Garden,
    Fashion,
};

ShopTab parse_shop_tab(std::string_view raw);
const char* shop_tab_to_id(ShopTab tab);
const char* shop_tab_to_cn(ShopTab tab);

std::string normalize_shop_text(std::string_view raw);
int utf8_edit_distance(std::string_view a, std::string_view b);
double score_shop_item_name_match(std::string_view ocr_text, std::string_view target_name);
bool shop_item_name_matches(std::string_view ocr_text, std::string_view target_name);
// 商店购买确认弹窗专用严格匹配：规范化与繁简/食材别名折叠后必须完全一致，禁止近似编辑距离或子串误买。
bool shop_item_name_exact_matches(std::string_view ocr_text, std::string_view target_name);

struct ShopProfile {
    common::Rect720 tabs_bar_roi{450, 76, 800, 76};
    common::Rect720 header_roi{20, 15, 260, 68};
    common::Rect720 coin_balance_roi{980, 16, 200, 62};
    common::Rect720 grid_roi{485, 138, 735, 580};
    common::Rect720 goodbye_choices_roi{820, 95, 420, 425};
    common::Point720 goodbye_option_pt{985.0, 386.0};
    int max_scroll_steps_per_tab = 6;
    double modal_open_timeout_s = 2.8;
    double buy_settle_timeout_s = 5.0;
    double reward_grace_after_close_s = 2.2;
    std::vector<std::string> sold_out_keywords = {
        "售罄", "已售罄", "售完", "已售完", "已购完",
        "缺货", "库存不足", "已达上限", "sold out", "soldout",
    };
    std::vector<std::string> insufficient_keywords = {
        "金币不足", "货币不足", "余额不足", "不足",
        "insufficient", "not enough", "cannot afford",
    };
    std::vector<std::string> shop_pay_supplement = {
        "兑换", "星钻", "星石", "点券", "结晶", "祈愿", "抽取", "解锁", "补足",
        "top up", "top-up", "recharge", "exchange", "convert", "payment", "subscribe",
    };
    std::vector<std::string> reward_overlay_keywords = {
        "获得物品", "点击屏幕继续", "点击继续",
        "item obtained", "items obtained", "tap to continue", "click to continue",
    };
    std::vector<std::string> exit_overworld_keywords = {"活动中心", "足迹"};
    std::vector<std::string> exit_menu_keywords = {"下次再来", "我想买", "我要卖"};
    std::vector<std::string> exit_dialogue_keywords = {"格连", "再想想", "随时再来"};

    [[nodiscard]] static const ShopProfile& defaults();
    [[nodiscard]] static ShopProfile from_view(common::TaskProfileView view);
    [[nodiscard]] static ShopProfile load(const ResourceResolver* resolver);
};

std::optional<int> parse_shop_price_or_coin(std::string_view raw);
bool is_shop_sold_out_text(std::string_view raw, const ShopProfile* profile = nullptr);
bool is_shop_insufficient_text(std::string_view raw, const ShopProfile* profile = nullptr);
bool is_shop_forbidden_modal_text(std::string_view raw, const ShopProfile* profile = nullptr);

// #932 格连商店自动寻路对话选项分类（严禁误触出售/送礼/聊天/离开等非买东西分支）
enum class ShopDialogueChoiceKind {
    Other,
    Shop,
    Submenu,
    Forbidden,
};

ShopDialogueChoiceKind classify_shop_dialogue_choice(std::string_view raw);
bool is_shop_overworld_hud_text(std::string_view raw);

struct ShopBuyItemTarget {
    std::string name;
    ShopTab tab = ShopTab::All;
};

struct ShopTabDetection {
    ShopTab tab = ShopTab::All;
    Rect box{};
    bool active = false;
    double underline_max_row = 0.0;
    double underline_mean = 0.0;
};

struct ShopCardHit {
    std::string item_name;
    std::string matched_ocr_text;
    Rect name_box{};
    Point click_pt{};
    Rect estimated_card_box{};
    double score = 0.0;
    bool sold_out = false;
};

struct ShopPurchaseModal {
    Rect cream_bbox{};
    Rect full_bbox{};
    Point slider_left_xy{};
    Point slider_right_xy{};
    Point plus_btn_xy{};
    Point cancel_xy{};
    Point buy_xy{};
    Rect header_roi{};
    Rect title_roi{};
    Rect total_cost_roi{};
    Rect cancel_btn_roi{};
    Rect buy_btn_roi{};
    bool warm_plate_detected = false;
};

enum class ShopModalCheckStatus {
    Valid,
    OcrEmpty,
    ForbiddenPopup,
    InsufficientCoins,
    HeaderMismatch,
    ItemNameMismatch,
    ButtonMismatch,
};

struct ShopModalValidation {
    ShopModalCheckStatus status = ShopModalCheckStatus::OcrEmpty;
    std::string reason;
    std::optional<int> total_cost;
    std::optional<int> buy_qty;
    std::optional<int> owned_stock;
    Point resolved_cancel_xy{};
    Point resolved_buy_xy{};
};

struct ShopExitResult {
    bool exited = false;
    int steps_taken = 0;
    std::string stop_reason;
};

class ShopVision {
public:
    // 移动端 4 页签下划线纠偏（实机验证：active=0.688..0.702 vs inactive=0.000..0.001）。
    // 严禁扫至 dy=+36px，否则会撞上 y=161 的 Row-1 奶油卡片顶边产生假阳性。
    static constexpr double kUnderlineDyMin720 = 2.0;
    static constexpr double kUnderlineDyMax720 = 18.0;
    static constexpr double kUnderlineYCap720 = 152.0;
    static constexpr double kUnderlineMaxRowMin = 0.55;
    static constexpr double kUnderlineMeanMin = 0.22;

    // 实机 26 张卡片名称 OCR 中心到卡片中心精确中位偏移 (0, -50)。
    static constexpr double kNameOcrToCardCenterDx720 = 0.0;
    static constexpr double kNameOcrToCardCenterDy720 = -50.0;

    static Rect tabs_bar_roi(const CoordMapper& mapper, const ShopProfile* profile = nullptr);
    static Rect header_roi(const CoordMapper& mapper, const ShopProfile* profile = nullptr);
    static Rect coin_balance_roi(const CoordMapper& mapper, const ShopProfile* profile = nullptr);
    static Rect grid_roi(const CoordMapper& mapper, const ShopProfile* profile = nullptr);
    static Rect goodbye_choices_roi(const CoordMapper& mapper, const ShopProfile* profile = nullptr);

    static Point shop_close_x_point(const CoordMapper& mapper);
    static Point dialogue_advance_point(const CoordMapper& mapper);
    static Point goodbye_option_point(const CoordMapper& mapper, const ShopProfile* profile = nullptr);
    static Point reward_dismiss_point(const CoordMapper& mapper);

    static std::optional<ShopTab> match_tab_label(std::string_view ocr_text);
    static bool is_tab_underlined(const ImageView& frame_bgr,
                                  const Rect& tab_box,
                                  const CoordMapper& mapper,
                                  double* out_max_row = nullptr,
                                  double* out_mean = nullptr);
    static std::vector<ShopTabDetection> detect_tabs(const ImageView& frame_bgr,
                                                     const std::vector<OcrHit>& tab_ocr_hits,
                                                     const CoordMapper& mapper);

    static bool is_card_visually_sold_out(const ImageView& frame_bgr,
                                          const Rect& estimated_card_box,
                                          const CoordMapper& mapper);
    static std::optional<ShopCardHit> find_item_card_in_ocr(
        const ImageView& frame_bgr,
        const std::vector<OcrHit>& grid_ocr_hits,
        std::string_view target_name,
        const CoordMapper& mapper,
        const ShopProfile* profile = nullptr);

    static Image compute_grid_signature(const ImageView& frame_bgr,
                                        const CoordMapper& mapper,
                                        const ShopProfile* profile = nullptr);
    static bool is_same_grid_signature(const ImageView& a, const ImageView& b);

    static std::optional<Rect> find_cream_dialog_bbox(const ImageView& frame_bgr,
                                                      const CoordMapper& mapper,
                                                      int min_w_720 = 450,
                                                      int max_w_720 = 1050,
                                                      int min_h_720 = 260,
                                                      int max_h_720 = 650);
    static bool has_two_separated_buttons(const ImageView& frame_bgr, const Rect& bbox);
    static bool has_header_wings(const ImageView& frame_bgr, const Rect& bbox);
    // 移动端左侧圆盘为暖米灰 BGR≈[173,193,198]（旧基线 teal_ratio=0），用于辅助确认而非硬拒绝。
    static bool has_warm_preview_plate(const ImageView& frame_bgr, const Rect& bbox);

    static std::optional<ShopPurchaseModal> detect_purchase_modal(const ImageView& frame_bgr,
                                                                  const CoordMapper& mapper);
    static std::optional<Point> detect_unexpected_dialog_cancel(const ImageView& frame_bgr,
                                                                const CoordMapper& mapper);
    static bool has_red_insufficient_price(const ImageView& frame_bgr, const Rect& total_cost_roi);

    static ShopModalValidation validate_modal_ocr(const ImageView& frame_bgr,
                                                  const ShopPurchaseModal& modal,
                                                  const std::vector<OcrHit>& modal_ocr_hits,
                                                  std::string_view target_name,
                                                  std::optional<int> coin_balance = std::nullopt,
                                                  const ShopProfile* profile = nullptr);
    // #1095 从购买确认弹窗持有量区域精确提取唯一持有数量（score>=0.90，[0-9]{1,7}，多重命中 fail-closed）
    static std::optional<int> extract_modal_owned_stock(const std::vector<OcrHit>& modal_ocr_hits,
                                                        const ShopPurchaseModal& modal);
    // #1095 计算两帧在指定卡片局部区域的平均绝对像素差（用于单次卡片位置缓存有效性核验）
    static double compute_card_crop_mean_abs_diff(const ImageView& frame_a,
                                                  const ImageView& frame_b,
                                                  const Rect& roi);
    static bool is_plus_button_disabled(const ImageView& frame_bgr, const ShopPurchaseModal& modal);
    static bool is_slider_at_max(const ImageView& frame_bgr, const ShopPurchaseModal& modal);
    static bool is_reward_overlay(const ImageView& frame_bgr,
                                  const CoordMapper& mapper,
                                  const CookingDetector* cooking = nullptr,
                                  const std::vector<OcrHit>* ocr_hits = nullptr,
                                  const ShopProfile* profile = nullptr);
    static std::optional<int> extract_coin_balance(const std::vector<OcrHit>& header_hits);
};

struct ShopBulkBuyConfig {
    std::vector<ShopBuyItemTarget> items;
    bool max_batch = true;
    int loops = 10;
    bool use_custom_loops = false;
    int custom_loops = 15;
    bool auto_close = true;
    bool auto_navigate = false;
    std::string shop_npc_name = "格连";

    int effective_loops() const;

    // 同时支持规范 `tab:商品名,tab:商品名`、纯商品名逗号分隔、中文页签前缀及 JSON 数组。
    static std::vector<ShopBuyItemTarget> parse_items_spec(std::string_view raw);
    static ShopBulkBuyConfig from_json(std::string_view json_text);
};

struct ShopBulkBuyResult {
    bool ok = true;
    int loops = 0;
    int total_deals = 0;
    int inventory_verified_deals = 0;
    bool auto_navigated = false;
    std::map<std::string, int> item_deals;
    std::vector<std::string> skipped_sold_out;
    std::vector<std::string> skipped_insufficient;
    std::vector<std::string> skipped_not_found;
    bool exited_shop = false;
    int exit_steps = 0;
    std::string stop_reason;
    std::string error_code;
    std::string interrupt_reason;
    std::string message;
};

ShopExitResult exit_shop_safely(TaskContext& ctx, const ShopProfile* profile = nullptr);
ShopBulkBuyResult run_shop_bulk_buy(TaskContext& ctx, const ShopBulkBuyConfig& cfg);

} // namespace petit
