#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// ---- 1. 自动烹饪检测器（仅 4 张无 PC 键帽模板，严禁使用 cook_skip_esc.png） ----
enum class CookStage {
    None,
    Skip,
    RewardContinue,
    RewardTitle,
    ShowcaseLeaves,
};

struct CookHit {
    CookStage stage = CookStage::None;
    Point click_pt{};
    Rect box{};
    double score = 0.0;
    double contrast = 0.0;
};

enum class CookSlotRarity {
    Unknown,
    Normal,
    Blue,
    Purple,
    Gold,
};

const char* cook_slot_rarity_to_string(CookSlotRarity rarity);

struct IngredientSlotInspection {
    Point center{};
    double rim_score = 0.0;
    CookSlotRarity rarity = CookSlotRarity::Unknown;
    double normal_ratio = 0.0;
    double blue_ratio = 0.0;
    double purple_ratio = 0.0;
    double gold_ratio = 0.0;
};

struct CookSlotSafetyReport {
    std::vector<IngredientSlotInspection> slots;
    bool safe_to_cook = false;  // true 仅当全部检出槽位均为 Normal 或 Blue（严禁 Purple/Gold/Unknown）
    std::string blocked_reason; // "", "no_slots", "purple_slot", "gold_slot", "unknown_slot"
};

// 烹饪界面中性空白落点（1280x720: (590, 660)），用于安全推进 Stage 2 展示与 Stage 3 领奖，绝不发 keyevent 4。
inline constexpr PointSpec kCookSafeContinueSpec{Anchor::BottomCenter, -50.0, -60.0};

class CookingDetector {
public:
    static constexpr double kSkipCcThreshold = 0.76;
    static constexpr double kSkipContrastMin = 40.0;
    static constexpr double kRewardContinueCcThreshold = 0.72;
    static constexpr double kRewardTitleCcThreshold = 0.72;
    static constexpr double kRewardTitleCharCcThreshold = 0.80;
    static constexpr double kRewardTitleGoldMinRatio = 0.08;
    static constexpr double kShowcaseLeavesCcThreshold = 0.76;
    static constexpr double kShowcaseLeavesMinStd = 6.0;

    static constexpr std::array<double, 3> kSlotSwatchNormalBgr{198.0, 203.0, 203.0};
    static constexpr std::array<double, 3> kSlotSwatchBlueBgr{187.0, 181.0, 132.0};
    static constexpr std::array<double, 3> kSlotSwatchPurpleBgr{165.0, 133.0, 159.0};
    static constexpr std::array<double, 3> kSlotSwatchGoldBgr{60.0, 166.0, 207.0};
    static constexpr double kSlotNormalMinRatio = 0.45;
    static constexpr double kSlotRareBlockRatio = 0.20;
    static constexpr double kSlotRareContaminationMax = 0.08;

    static Point safe_continue_point(const CoordMapper& mapper);
    static IngredientSlotInspection classify_slot_bg_pixels(
        const std::vector<std::array<double, 3>>& bgr_pixels);
    static CookSlotSafetyReport inspect_ingredient_slots(const ImageView& frame_bgr,
                                                         const CoordMapper& mapper);

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_skip_icon(const Image& bgra_or_bgr);
    void set_reward_continue(const Image& img);
    void set_reward_title(const Image& img);
    void set_showcase_leaves(const Image& img);

    bool has_any_template() const {
        return !skip_gray_.empty() || !reward_cont_gray_.empty() ||
               !reward_title_gray_.empty() || !showcase_gray_.empty();
    }

    std::optional<CookHit> detect_skip(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<CookHit> detect_reward(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<CookHit> detect_showcase(const ImageView& frame, const CoordMapper& mapper) const;
    std::optional<CookHit> detect(const ImageView& frame, const CoordMapper& mapper, bool armed) const;

private:
    Image skip_gray_;
    Image skip_alpha_;
    Image skip_fill_mask_;
    Image skip_outline_mask_;
    int skip_fill_count_ = 0;
    int skip_outline_count_ = 0;

    Image reward_cont_gray_;
    Image reward_title_gray_;
    Image showcase_gray_;
    double skip_tpl_scale_ = 1.0;
    double reward_cont_tpl_scale_ = 1.0;
    double reward_title_tpl_scale_ = 1.0;
    double showcase_tpl_scale_ = 1.0;
};

// ---- 2. 自动拾取检测器 & 赶海物品分类（触发模式 + 细分开关 + 雪球屏蔽 + 黑白名单 + 签名缓存） ----
enum class PickupTriggerMode {
    Tap,         // 点按自动拾取（海滩珊瑚/贝壳等常规掉落，默认）
    Hold,        // 长按自动拾取（花卉采集）
    StepForward, // 向前一步自动拾取（砍树后拾取散落掉落物）
};

PickupTriggerMode parse_pickup_trigger_mode(std::string_view raw);
const char* pickup_trigger_mode_to_string(PickupTriggerMode mode);

enum class CoastalItemKind {
    Unknown,
    Shell,
    Coral,
    NonTarget,
    PierNpc,
};

struct PickupHit {
    Point click_pt{};
    Rect pill_box{};
    double cc_score = 0.0;
    double sq_score = 0.0;
    bool has_trailing_text = false;
    Image signature_36x10;
};

struct PickupFilterConfig {
    bool allow_pick = true;      // 常规拾取（拾取/采集/摇树/挖掘等）
    bool allow_harvest = true;   // 成熟作物采摘（C++ 默认 true 兼容既有单测；pipeline/interface 默认 false 对齐电脑端）
    bool allow_snowball = false; // 雪球拾取（默认关闭，防雪球塞满背包）
    bool allow_open = false;     // 宝箱打开（精确匹配「打开」，不误匹配「打开冰箱」等复合词）
    bool block_snowball = true;  // 向后兼容旧字段，与 allow_snowball 协同控制雪球开关
    std::vector<std::string> extra_whitelist;
    std::vector<std::string> extra_blacklist;

    bool snowball_enabled() const noexcept { return allow_snowball || !block_snowball; }
};

std::vector<std::string> split_keyword_list(std::string_view raw);
bool is_pickup_text_allowed(std::string_view text, const PickupFilterConfig& cfg);
CoastalItemKind classify_coastal_item(std::string_view text, bool block_snowball = true);
bool coastal_item_matches_filter(CoastalItemKind kind, std::string_view filter_mode);

class PickupDetector {
public:
    static constexpr double kCcThreshold = 0.86;
    static constexpr double kSqThreshold = 0.88;
    static constexpr double kRejectSigL1Threshold = 4.5;
    static constexpr double kRejectCacheTtlS = 1.5;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_pickup_template(const Image& img);
    bool has_template() const { return !tpl_gray_.empty(); }

    // 移动端不依赖 PC interact_f.png，直接在 pickup_prompt ROI 内匹配 pickup_text.png。
    std::optional<PickupHit> detect(const ImageView& frame, const CoordMapper& mapper) const;

    // 手机端无 [F] 键帽替代方案：扫描 pickup_prompt 内不透明炭棕交互胶囊（BGR≈[43,47,54]），
    // 返回全部含奶白文字的候选胶囊矩形（支持多行堆叠），供局部 OCR 放行「采摘/摇树/挖掘」等词。
    static std::vector<Rect> detect_dark_interact_pills(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper);

    // 零 OCR 区分裸「拾取」与「拾取雪球」等长词。
    static bool has_trailing_pill_text(const ImageView& frame_bgr, const Rect& text_box, double ui_scale);
    static Image compute_pill_signature(const ImageView& frame_bgr, const Rect& pill_box);

    bool is_signature_rejected(const ImageView& sig_36x10, double now_s) const;
    void remember_rejected(const Image& sig_36x10, double now_s);
    void clear_rejected() { rejected_.clear(); }

private:
    struct RejectedEntry {
        Image sig;
        double expires_at_s = 0.0;
    };

    Image tpl_gray_;
    double tpl_scale_ = 1.0;
    std::vector<RejectedEntry> rejected_;
};

// ---- 3. 赶海钳子 & 捕虫共享黄标检测器（0.5x HSV 预筛 + 5 尺度 Alpha 掩膜匹配） ----
struct YellowCatchHit {
    Point center{};
    Rect box{};
    double score = 0.0;
    double scale = 1.0;
};

class YellowIconCatchDetector {
public:
    static constexpr double kMatchThreshold = 0.82;
    // 双模板同时加载时，目标模板同框得分须领先对向模板至少 0.015，防止赶海钳与捕虫网串触发。
    static constexpr double kRivalMargin = 0.015;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_tongs_template(const Image& bgra);
    void set_bug_template(const Image& bgra);
    bool has_tongs_template() const { return !tongs_bgr_.empty(); }
    bool has_bug_template() const { return !bug_bgr_.empty(); }

    // 提取半分辨率 HSV 黄色候选框并回算为全分辨率矩形（供赶海与捕虫同帧共享）。
    static std::vector<Rect> find_yellow_candidates(const ImageView& frame_bgr, const CoordMapper& mapper);

    std::optional<YellowCatchHit> detect_tongs(const ImageView& frame_bgr,
                                               const CoordMapper& mapper,
                                               const std::vector<Rect>* shared_candidates = nullptr) const;
    std::optional<YellowCatchHit> detect_bug(const ImageView& frame_bgr,
                                             const CoordMapper& mapper,
                                             const std::vector<Rect>* shared_candidates = nullptr) const;

private:
    static double max_score_in_crop(const ImageView& crop_bgr,
                                    double ui_scale,
                                    const Image& tpl_bgr,
                                    const Image& tpl_alpha);
    static std::optional<YellowCatchHit> match_icon(const ImageView& frame_bgr,
                                                    double tpl_ui_scale,
                                                    double rival_ui_scale,
                                                    const Image& tpl_bgr,
                                                    const Image& tpl_alpha,
                                                    const Image& rival_bgr,
                                                    const Image& rival_alpha,
                                                    const std::vector<Rect>& candidates);

    Image tongs_bgr_;
    Image tongs_alpha_;
    Image bug_bgr_;
    Image bug_alpha_;
    double tongs_tpl_scale_ = 1.0;
    double bug_tpl_scale_ = 1.0;
};

// ---- 4. 自动跳跃提示检测器（真实跳跃图标模板 + 同心金黄环盘 + 中心小人剪影校验） ----
class JumpPromptDetector {
public:
    static constexpr double kMinRatio = 0.15;
    static constexpr double kMaxRatio = 0.72;
    static constexpr double kTemplateThreshold = 0.62;
    static constexpr double kExternalTemplateThreshold = 0.65;

    static Result<bool> load_from_resolver(const ResourceResolver& resolver);
    static void set_icon_template(const Image& bgra, double tpl_scale = 1.0);
    static void clear_icon_template();
    static bool has_icon_template();

    static double yellow_ratio(const ImageView& frame_bgr, const CoordMapper& mapper);
    static double icon_match_score(const ImageView& frame_bgr, const CoordMapper& mapper);
    static bool is_visible(const ImageView& frame_bgr, const CoordMapper& mapper);

    // 单元测试辅助：在 jump_prompt ROI 居中渲染真实比例的同心金黄环 + 跳跃小人图标。
    static void draw_test_icon(Image& frame_bgr, const CoordMapper& mapper);
};

// ---- 5. 日常领奖 & 兑换码视觉辅助（红点 / 礼物角标 / 箭头 / 关闭 X / 签名 / 安全词） ----
enum class RedeemStatus {
    Unknown,
    Success,
    TerminalFailed, // 已兑换 / 失效 / 过期 / 不存在 -> 跳过不重试
    Retryable,      // 频繁 / 网络 / 未开启 -> 不拉黑
};

struct BadgeHit {
    Point center{};
    Rect box{};
    double score = 0.0;
};

// 「络米足迹·每日」右下奖励气泡双重就绪核验结果：
// 必须同时具备礼盒角标与亮金黄可点击云朵底泡，才允许点击领取。
struct DailyRewardReadyStatus {
    bool has_gift_badge = false;
    bool has_yellow_bubble = false;
    std::optional<Point> click_point;
    int yellow_bubble_pixels = 0;
    double badge_score = 0.0;

    bool is_ready() const noexcept {
        return has_gift_badge && has_yellow_bubble && click_point.has_value();
    }
};

class ClaimVision {
public:
    static constexpr int kRedDotMinPixels720 = 24;
    static constexpr double kSevenDayClaimedRatio = 0.45;
    static constexpr double kGiftBadgeCcThreshold = 0.63;
    static constexpr int kOrangeArrowMinPixels720 = 220;
    static constexpr double kCloseXCcThreshold = 0.78;
    static constexpr double kHeaderSigSameL1 = 4.0;
    static constexpr int kRedeemInlineErrMinPixels720 = 300;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_gift_badge(const Image& img);
    void set_close_x(const Image& img);
    void set_phone_mail(const Image& img);
    void set_phone_settings(const Image& img);
    void set_settings_account(const Image& img);

    static bool has_red_dot(const ImageView& frame_bgr, const Rect& pill_box, double ui_scale = 1.0);
    static bool is_seven_day_card_claimed(const ImageView& frame_bgr, const Point& card_center, double ui_scale = 1.0);
    static bool has_orange_jump_arrow(const ImageView& frame_bgr, const Rect& roi, double ui_scale = 1.0);
    // 0-OCR 检测「络米足迹·常驻」已达成可领奖的亮金黄色整卡（实机 17 帧 0 误检），按从上到下从左到右返回矩形。
    static std::vector<Rect> find_footprints_yellow_cards(const ImageView& frame_bgr,
                                                          const Rect& cards_roi,
                                                          double ui_scale = 1.0);
    // 0-OCR 检测「络米足迹·每日」右下角金色奖励气泡 + 右上红色/红橙礼物小圆标（如 400/200/100/25/20/10 奖励球）。
    static std::optional<Point> find_daily_reward_bubble(const ImageView& frame_bgr,
                                                         const Rect& roi,
                                                         double ui_scale = 1.0);
    // 双重确认每日页右下奖励气泡是否就绪：同时校验礼盒角标 + 亮金黄色可点击云朵气泡。
    DailyRewardReadyStatus inspect_daily_reward_ready(const ImageView& frame_bgr,
                                                      const Rect& reward_roi,
                                                      double ui_scale = 1.0,
                                                      double badge_threshold = 0.56) const;
    // 紧缩独立顶栏页签/跳转钮红橙礼盒角标检测（严控 H<=18 避开选中态亮黄胶囊底色串色）。
    static bool has_footprints_tab_gift_badge(const ClaimVision* vision,
                                              const ImageView& frame_bgr,
                                              const Rect& tab_badge_roi,
                                              double ui_scale = 1.0,
                                              double threshold = 0.56);
    // 校验每日页灌注动画是否已稳定（采样左侧灌注数值、顶部轨道与右下奖励区，避开中央小屋蝴蝶飞行区）。
    static bool is_daily_footprints_settled(const ImageView& prev_bgr,
                                            const ImageView& curr_bgr,
                                            const CoordMapper& mapper);
    // 校验坐标附近是否具有亮金黄色可点击领取卡片/按钮高亮底色。
    static bool has_yellow_claim_highlight_near(const ImageView& frame_bgr,
                                                const Point& pt,
                                                double ui_scale = 1.0);
    // 识别左侧非阻塞足迹领奖 Toast（如「足迹 × 400」「露芽 × 25」「露卡」）。
    static bool is_footprints_reward_toast_texts(const std::vector<OcrHit>& hits);
    static bool has_redeem_inline_error_red(const ImageView& frame_bgr, const Rect& roi, double ui_scale = 1.0);

    std::vector<BadgeHit> find_gift_badges(const ImageView& frame_bgr,
                                           const Rect& roi,
                                           double ui_scale = 1.0,
                                           double threshold = kGiftBadgeCcThreshold) const;
    // 检测万象收藏分类页右侧大号圆形橙色分组礼盒与右下悬浮跳转按钮（约 1.75x–2.20x，按从上到下排序，对齐上游 #342）。
    std::vector<BadgeHit> find_encyclopedia_group_gifts(const ImageView& frame_bgr,
                                                        const Rect& roi,
                                                        double ui_scale = 1.0,
                                                        double threshold = 0.72) const;
    std::optional<Point> find_close_x(const ImageView& frame_bgr,
                                      const CoordMapper& mapper,
                                      double threshold = kCloseXCcThreshold) const;
    std::optional<Point> find_phone_mail(const ImageView& frame_bgr, const CoordMapper& mapper, double thr = 0.74) const;
    std::optional<Point> find_phone_settings(const ImageView& frame_bgr, const CoordMapper& mapper, double thr = 0.74) const;
    bool has_phone_settings_template() const noexcept { return !phone_settings_gray_.empty(); }
    std::optional<Point> find_settings_account(const ImageView& frame_bgr, const Rect& roi, double ui_scale, double thr = 0.72) const;

    // 32x12 灰度签名，L1 < 4.0 判定区域未变化防死循环。
    static Image header_signature(const ImageView& frame_bgr, const Rect& header_roi);
    static double signature_l1(const ImageView& a, const ImageView& b);
    static bool is_same_header(const ImageView& a, const ImageView& b);
    // 检测两帧主体画面是否处于淡入/滑入过渡动画中（对齐上游 #322/#409）。
    static bool is_frame_animating(const ImageView& prev_bgr, const ImageView& curr_bgr);

    // 按 l2_guards.json 的 claim_vision 分节覆写领奖/兑换词表（允许热更自由覆盖，缺省回退内置默认词表）。
    static void configure_from_profile(const common::TaskProfile& profile);
    static void reset_profile_defaults();

    // 严排 购买/充值/前往/去完成/解锁/兑换/抽取/祈愿（支持 l2_guards.json 自由覆写）。
    static bool is_forbidden_claim_text(std::string_view text);
    static bool is_safe_claim_text(std::string_view text);
    static bool is_reward_popup_prompt(const std::vector<OcrHit>& hits);
    static bool is_reward_popup_title(const std::vector<OcrHit>& hits);
    static RedeemStatus classify_redeem_result(std::string_view text);

    // 7 张「七日七盏茶」1280x720 基准卡片中心。
    static std::array<Point, 7> seven_day_card_points_720();

private:
    static std::optional<Point> match_gray_center(const ImageView& frame_bgr,
                                                  const Rect& roi,
                                                  const Image& tpl_gray,
                                                  double ui_scale,
                                                  double threshold);

    Image gift_badge_gray_;
    Image close_x_gray_;
    Image phone_mail_gray_;
    Image phone_settings_gray_;
    Image settings_account_gray_;
    double gift_badge_scale_ = 1.0;
    double close_x_scale_ = 1.0;
    double phone_mail_scale_ = 1.0;
    double phone_settings_scale_ = 1.0;
    double settings_account_scale_ = 1.0;
};

// ---- 6. 信标靶心检测器（圆形掩膜 >= 0.82 + min_patch_std >= 32.0） ----
struct BeaconHit {
    Point center{};
    Rect box{};
    double score = 0.0;
    double patch_std = 0.0;
};

class BeaconDetector {
public:
    static constexpr double kMatchThreshold = 0.82;
    static constexpr double kMinPatchStd = 32.0;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_template(const Image& img);
    bool has_template() const { return !tpl_bgr_.empty(); }

    std::optional<BeaconHit> detect(const ImageView& frame_bgr, const CoordMapper& mapper) const;

private:
    Image tpl_bgr_;
    Image circle_mask_;
    double tpl_scale_ = 1.0;
};

// ---- 7. 自动节拍演奏检测与 30FPS 音符解析器 ----
enum class RhythmBanner {
    None,
    Listen,
    Play,
};

enum class RhythmPose {
    Idle,
    A,
    W,
    D,
};

const char* rhythm_pose_to_string(RhythmPose pose);

struct RhythmPoseResult {
    RhythmPose pose = RhythmPose::Idle;
    double score = 0.0;
    double second_score = 0.0;
    double primary_score = 0.0;
    double margin() const { return score - second_score; }
};

struct RhythmSample {
    double t_s = 0.0;
    RhythmPose pose = RhythmPose::Idle;
    double score = 0.0;
    double margin = 0.0;
    double motion = 0.0;         // 与 ~33.3ms 参考帧的 absdiff 均值
    double primary_score = -1.0; // 主模板得分（<0 时回退至 score）
    double local_motion = -1.0;  // 局部 p90 运动量（<0 时回退至 motion）
    bool is_duplicate = false;   // 与上一帧近乎完全重复（画面卡顿帧）
    bool motion_valid = true;    // 是否存在有效 33ms 回溯参考帧
};

struct RhythmMotionMetrics {
    double mean = 0.0;
    double local_p90 = 0.0;
    bool valid = false;
    bool is_duplicate = false;
};

struct RhythmNote {
    double offset_s = 0.0; // 相对 t_listen 的偏移
    RhythmPose key = RhythmPose::Idle;
    bool is_retrig = false;
    double confidence = 0.0;
};

class RhythmDetector {
public:
    static constexpr double kBannerMatchThreshold = 0.72;
    static constexpr double kHostMinConfidence = 0.45;
    static constexpr double kMinBarSwitchS = 0.85;
    static constexpr double kNoBannerExitS = 4.2;
    static constexpr double kDefaultReplayBiasS = -0.015;
    static constexpr double kVisionCaptureLagS = 0.07; // #1237 实机截屏管线滞后补偿
    static constexpr double kPlayCaptureLockoutS = 0.095;
    static constexpr double kKeyHoldS = 0.035;
    static constexpr double kLowFpsMedDtS = 0.034; // 适配 30 FPS (dt≈33.3ms) 及轻微抖动
    static constexpr double kDuplicateFrameDiffMax = 0.5;
    static constexpr double kInitialBarCalibMinS = 2.20;
    static constexpr double kInitialBarCalibMaxEstS = 3.55;
    static constexpr double kInitialBarCalibOnsetLagS = 0.030;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_banner_templates(const Image& listen_bgra, const Image& play_bgra);
    void add_host_template(RhythmPose pose, const Image& bgr);
    bool has_host_templates() const { return !host_templates_.empty(); }

    // 颜色快速横幅检测（黄>=280 判 PLAY，白>=350 判 LISTEN，按面积比例缩放）。
    static RhythmBanner detect_banner_fast(const ImageView& frame_bgr, const CoordMapper& mapper);
    // 颜色预筛 + RGBA Alpha 掩膜精确认。
    RhythmBanner detect_banner_confirmed(const ImageView& frame_bgr, const CoordMapper& mapper) const;
    // 9 张主持人姿态单点 TM_CCOEFF_NORMED 匹配。
    RhythmPoseResult match_host_pose(const ImageView& frame_bgr, const CoordMapper& mapper) const;

    // 计算与目标 33.3ms ([22ms, 95ms]) 参考帧的归一化 absdiff 运动量。
    static double compute_pose_motion(const ImageView& cur_gray,
                                      const std::vector<std::pair<double, Image>>& history,
                                      double now_s);
    // 计算均值与局部 p90 运动量及重复帧标记（#776）。
    static RhythmMotionMetrics compute_pose_motion_metrics(
        const ImageView& cur_gray,
        const std::vector<std::pair<double, Image>>& history,
        double now_s);

    // 返回 LISTEN 小节内 parse_listen_notes 实际读取的有效时间窗（跳过首帧抖动与尾缘切换）。
    static std::pair<double, double> listen_parse_window(double t_listen, double t_play);

    // 从听音采样序列解析音符（支持 30FPS 单帧切姿确认与同键连击 RETRIG）。
    static std::vector<RhythmNote> parse_listen_notes(const std::vector<RhythmSample>& samples,
                                                      double t_listen,
                                                      double t_play);

    // 慢速曲目首轮开场 3-2-1 倒计时占位校准（bar >= 2.20s 且满足 7/8 小节节拍网格时补偿偏移）。
    static std::pair<std::vector<RhythmNote>, double> calibrate_initial_listen_notes(
        const std::vector<RhythmNote>& notes,
        double bar_dur);

private:
    struct HostTpl {
        RhythmPose pose = RhythmPose::Idle;
        Image bgr;
        double scale_factor = 1.0;
        bool is_primary = false;
    };

    Image listen_bgr_;
    Image listen_alpha_;
    Image play_bgr_;
    Image play_alpha_;
    double listen_scale_ = 1.0;
    double play_scale_ = 1.0;
    std::vector<HostTpl> host_templates_;
};

// 聚合全部 v0.2 视觉模板，便于 ActionSession 一次性加载与复用。
struct VisionBundle {
    BobberDetector bobber;
    CookingDetector cooking;
    PickupDetector pickup;
    YellowIconCatchDetector yellow_catch;
    ClaimVision claim;
    BeaconDetector beacon;
    RhythmDetector rhythm;

    void load_from_resolver(const ResourceResolver& resolver,
                            std::vector<std::string>* warnings = nullptr);
};

} // namespace petit
