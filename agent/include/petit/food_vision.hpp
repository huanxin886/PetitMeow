#pragma once

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {

inline constexpr int kMaxEatAttempts = 2;
inline constexpr double kEatSettleTimeoutS = 5.5;
inline constexpr double kEatPollIntervalS = 0.45;
inline constexpr double kOvereatToastCooldownS = 1.2;

// 关键词表。
const std::vector<std::string_view>& no_stamina_keywords();
const std::vector<std::string_view>& coop_stamina_depleted_keywords();
const std::vector<std::string_view>& bag_full_keywords();
const std::vector<std::string_view>& reject_cast_keywords();
const std::vector<std::string_view>& line_snap_keywords();
const std::vector<std::string_view>& overeat_confirm_keywords();
const std::vector<std::string_view>& overeat_continue_keywords();
const std::vector<std::string_view>& overeat_cancel_keywords();
const std::vector<std::string_view>& miracle_food_confirm_keywords();
const std::vector<std::string_view>& miracle_confirm_button_labels();
const std::vector<std::string_view>& blocking_overlay_prompt_keywords();
const std::vector<std::string_view>& blocking_overlay_title_keywords();
const std::vector<std::string_view>& blocking_overlay_forbid_keywords();
const std::vector<std::string_view>& blocking_purchase_forbid_keywords();
const std::vector<std::string_view>& blocking_exit_forbid_keywords();
const std::vector<std::string_view>& startup_overlay_forbid_keywords();
const std::vector<std::string_view>& friend_summary_keywords();

bool contains_any_keyword(const std::vector<std::string>& texts,
                          const std::vector<std::string_view>& keywords);
// PR #1062：判定 OCR 文本是否命中月卡/季卡每日福利弹窗（支持并排合并、拆行标题及英文季卡，拒绝裸推广页）。
bool is_daily_card_overlay_texts(const std::vector<std::string>& texts);
// PR #1062：判定单行 OCR 文本是否严格匹配月卡/季卡低天数续期提示行：(有效期|当前)?剩余<数字>天可?(前往)?续费。
bool is_daily_card_low_days_renewal_line(std::string_view raw);
// 仅在命中每日福利卡弹窗时过滤严格匹配的低天数续期提示行，保留其余全部文本用于完整付费护栏复核。
std::vector<std::string> filter_daily_card_low_days_renewal_lines(const std::vector<std::string>& texts);
// PR #1062：安全禁词守卫（始终拦截付费/退出硬禁词；仅在明确每日福利卡存在时豁免低天数「续费/前往」提醒）。
bool has_blocking_overlay_forbid_texts(const std::vector<std::string>& texts);
// PR #1062：启动期登录/协议/更新/重启安全禁词守卫。
bool has_startup_unsafe_overlay_texts(const std::vector<std::string>& texts);
bool is_no_stamina_texts(const std::vector<std::string>& texts);
bool is_coop_stamina_depleted_texts(const std::vector<std::string>& texts);
bool is_bag_full_texts(const std::vector<std::string>& texts);
bool is_reject_cast_texts(const std::vector<std::string>& texts);
bool is_line_snap_texts(const std::vector<std::string>& texts);
bool is_overeat_confirm_texts(const std::vector<std::string>& texts);
bool is_overeat_continue_texts(const std::vector<std::string>& texts);
bool is_overeat_cancel_text(std::string_view text);
bool is_miracle_food_confirm_texts(const std::vector<std::string>& texts);
bool is_miracle_confirm_button_text(std::string_view text);

// PR #806 / #847 / #1025 / #1485：「成为好友」全屏遮罩金色双星视觉预检（排除瀑布旁平顶金黄鱼塘岸壁、贴边裁切岸壁及向阳橙棕土壁误判）。
bool has_friendship_completion_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

// PR #1026：返回当前帧命中的阻塞弹窗视觉线索类型（"友邻摘要" / "好友完成星标" / "友邻来电"），无则返回 nullopt。
std::optional<std::string_view> blocking_popup_cue(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper) noexcept;
bool has_blocking_popup_cue(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

struct IncomingCallHit {
    Point hangup{};      // 映射回原图物理像素的红色挂断钮中心
    Point answer{};      // 映射回原图物理像素的绿色接听钮中心
    Point hangup_720{};  // 归一化 1280x720 (TopRight 锚点) 红色挂断钮中心
    Point answer_720{};  // 归一化 1280x720 (TopRight 锚点) 绿色接听钮中心
    double cream_ratio = 0.0;
    double gap_cream = 0.0;
    int red_px = 0;
    int green_px = 0;
};

// 右上角「友邻来电」胶囊柔性检测 ROI（1280x720 下为 (820, 95, 450, 145)）。
inline constexpr RoiSpec kIncomingCallRoiSpec{Anchor::TopRight, -460.0, 95.0, 450.0, 145.0};
inline constexpr int kIncomingCallNormW = 450;
inline constexpr int kIncomingCallNormH = 145;

// 零延迟柔性连通域检测右上角「友邻来电」浮窗（适配 PC/移动端 UI 缩放与偏移，实机负样本 0 误报）。
std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr,
                                                          const CoordMapper& mapper);
std::optional<IncomingCallHit> detect_incoming_call_popup(const ImageView& frame_bgr);

// #1518 右上角好友「拜访星球申请」胶囊视觉检测结果（全图物理像素坐标，纯 L1 零 OCR）。
struct VisitRequestHit {
    Rect capsule_box{};
    Point accept_point{};   // 右侧金色同意圆钮中心
    Point decline_point{};  // 左侧灰色拒绝圆钮中心
    Rect nickname_box{};    // 顶部申请人昵称裁切框
};

// #1518 零 OCR 极速视觉预检右上角好友「拜访星球申请」奶油胶囊（720p/1080p 自适应实测按钮直径，拒绝友邻来电）。
std::optional<VisitRequestHit> detect_visit_request(const ImageView& frame_bgr) noexcept;

// #1518 拜访申请白名单规范化与精确匹配（仅按全角「；」或半角「;」分隔，忽略大小写与空白，禁止子串匹配）。
std::string normalize_visit_nickname(std::string_view raw);
std::vector<std::string> parse_visit_whitelist(std::string_view raw);
bool has_visit_whitelist(std::string_view raw);
bool match_visit_whitelist(std::string_view nickname, std::string_view whitelist);

struct FriendSummaryHit {
    Point close_pt{};      // 映射回原图物理像素的右上角关闭 X 中心
    Point close_pt_720{};  // 归一化 1280x720 坐标
    double score = 0.0;    // 亮字形与暗圆底对比分
};

// 「好友互动总结」模态框标题与右上角关闭 X 区域（1280x720，[115..640, 55..235] 完整包络左上标题 (138,68,225,38) 与副标题）。
inline constexpr RoiSpec kFriendSummaryTitleRoiSpec{Anchor::Center, -525.0, -305.0, 525.0, 180.0};
// 覆盖 720p [1020..1180, 45..190]：同时兼容 PC/历史布局 (1062,123) 与移动端 16:9 布局 (1125,86)。
inline constexpr RoiSpec kFriendSummaryCloseRoiSpec{Anchor::Center, 380.0, -315.0, 160.0, 145.0};
inline constexpr PointSpec kFriendSummaryClosePointSpec{Anchor::Center, 485.0, -274.0};

// 动态定位「好友互动总结」弹窗右上角深圆底白 X 关闭按钮（物理像素坐标）。
std::optional<Point> locate_friend_summary_close_button(const ImageView& frame_bgr,
                                                        const CoordMapper& mapper);

// 零 OCR 极速视觉预检（<0.15ms）检测好友来访弹出的「好友互动总结」弹窗；命中后需配合标题区轻量 OCR 确认。
std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr,
                                                            const CoordMapper& mapper);
std::optional<FriendSummaryHit> detect_friend_summary_popup(const ImageView& frame_bgr);

struct FoodStatus {
    bool hud_visible = false;
    bool hunger_zero = false;
    bool low_stamina_toast = false;
    bool food_configured = false;
    bool zero_geometry_ok = false;
    bool food_slot_visible = false; // 移动端挥斧/挥工具期间快捷食物槽会动态隐藏
    bool food_bag_open = false;     // 当前帧检测到误开便携餐食包或普通背包
    double zero_score = 0.0;
    double toast_score = 0.0;
    double empty_score = 0.0;
};

// 移动端快捷食物槽失败诊断探针（仅用于 SlotHidden / 进食前置失败证据，严禁依赖 PC food_z_key.png）。
struct FoodSlotHudProbe {
    bool ready = false;
    bool frame_valid = false;
    bool bag_open = false;
    bool slot_visible = false;
    double zero_score = 0.0;
    bool zero_geom_ok = false;
    double toast_score = 0.0;
    double empty_score = 0.0;
    int darker_sectors = 0;
    int color_diff_sectors = 0;
    double ring_diff = 0.0;
    double dark_in_ratio = 0.0;
    double ring_in_mean = 0.0;
    Rect slot_roi{};

    [[nodiscard]] std::string format_summary() const;
};

enum class FoodBagKind {
    None,
    PortableFoodBag,             // 「便携餐食包」编辑态（消耗品页签 + 左下餐食槽或橙色移除钮）
    RegularBagWithPortableEntry, // 普通背包态（消耗品页签 + 左下 (68,646)「便携餐食包」入口）
};

struct FoodBagHit {
    FoodBagKind kind = FoodBagKind::None;
    double tab_score = 0.0;
    double slot_score = 0.0;
    double remove_score = 0.0;
    double remove_orange_ratio = 0.0;
    double portable_entry_score = 0.0;
    Point close_pt{};          // 右上关闭 X（1280x720 基准 (1212,46)）
    Point portable_entry_pt{}; // 左下便携餐食包入口（1280x720 基准 (68,646)）

    bool is_portable_food_bag() const noexcept { return kind == FoodBagKind::PortableFoodBag; }
    bool is_regular_bag_entry() const noexcept { return kind == FoodBagKind::RegularBagWithPortableEntry; }
    bool is_any_bag_open() const noexcept { return kind != FoodBagKind::None; }
};

// #582 便携餐食包连续误开退避与熔断器：
// 跨轮次累计误开（单轮多次关闭尝试仅计 1 次），达到上限（默认 3 次）触发熔断暂停自动进食；
// 连续 2 次观测到体力成功恢复后自动重置误开计数。
class FoodBagBackoff {
public:
    static constexpr int kDefaultLimit = 3;
    static constexpr int kResetRecoveredPolls = 2;

    explicit FoodBagBackoff(int limit = kDefaultLimit) noexcept
        : limit_(limit < 1 ? 1 : limit) {}

    bool paused() const noexcept { return openings_ >= limit_; }
    int openings() const noexcept { return openings_; }
    int limit() const noexcept { return limit_; }
    int recovered_streak() const noexcept { return recovered_streak_; }

    void set_limit(int limit) noexcept { limit_ = (limit < 1) ? 1 : limit; }

    // 记录一次误开；首次达到熔断上限时返回 true，供调用方输出中文熔断告警日志。
    bool record_opening() noexcept;

    // 观测一次体力恢复轮询；连续 2 次恢复成功时重置误开计数并返回 true。
    bool observe_recovery(bool recovered) noexcept;

    void reset() noexcept;

private:
    int openings_ = 0;
    int limit_ = kDefaultLimit;
    int recovered_streak_ = 0;
    bool tripped_reported_ = false;
};

// 单轮进食窗口内的背包关闭节流与防重复计数守卫：
// - 单轮内无论发生 1 次还是跨 attempt 多次误开/关闭，对 FoodBagBackoff 最多计入 1 次误开；
// - 每次新的关窗序列调用 begin_close_sequence() 重置关窗尝试计数，确保不会因前序用尽配额而遗留背包界面。
class FoodBagGuard {
public:
    static constexpr int kMaxCloseAttempts = 2;
    static constexpr double kCloseRetryGapS = 0.75;

    void begin_close_sequence() noexcept;
    bool should_attempt_close(bool bag_visible, double now_s) noexcept;
    bool consume_opening_credit() noexcept;
    int close_attempts() const noexcept { return close_attempts_; }
    bool saw_bag() const noexcept { return saw_bag_; }
    void reset() noexcept;

private:
    int close_attempts_ = 0;
    double next_retry_at_s_ = -1e9;
    bool saw_bag_ = false;
    bool opening_credited_ = false;
};

struct HungerZeroOffsetHit {
    bool found = false;
    double score = 0.0;
    Point zero_center{};       // 实测橙红空心 "0" 物理中心
    Point derived_eat_point{}; // 按实测固定相对间距 (+68*s, 0) 推导的真实食物圆盘中心
    Rect zero_roi{};           // 校准后的 hunger_zero ROI
    Rect slot_roi{};           // 校准后的 food_slot ROI
    int dx_px = 0;
    int dy_px = 0;
};

// 移动端零饥饿与低体力检测器。
// 注意：严禁加载或依赖 PC 键帽模板 food_z_key.png，移动端直接结合橙色空心 "0"、
// 低体力暗条吐司与 food_empty.png 区分已配置食物 vs 空槽，并支持便携餐食包误开识别与挥斧隐藏兼容。
class FoodVision {
public:
    static constexpr double kZeroMaskCcThreshold = 0.76;
    static constexpr double kEmptySlotGrayCcThreshold = 0.78;
    static constexpr double kLowStaminaToastCcThreshold = 0.78;
    static constexpr double kFoodBagCcThreshold = 0.80;
    static constexpr double kFoodBagRemoveOrangeMinRatio = 0.25;
    static constexpr double kDefaultPostEatGraceS = 3.0;

    FoodVision() = default;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_zero_mask_template(const Image& gray_mask);
    void set_empty_slot_template(const Image& image);
    void set_no_stamina_template(const Image& image);
    void set_food_bag_tab_template(const Image& image);
    void set_food_bag_slot_template(const Image& image);
    void set_food_bag_remove_template(const Image& image);
    void set_food_portable_entry_template(const Image& image);

    bool has_zero_mask() const { return !zero_mask_.empty(); }
    bool has_empty_template() const { return !empty_gray_.empty(); }
    bool has_no_stamina_template() const { return !no_stamina_gray_.empty(); }
    bool has_food_bag_templates() const {
        return !bag_tab_gray_.empty() && (!bag_slot_gray_.empty() || !bag_remove_gray_.empty());
    }
    bool has_food_portable_entry_template() const {
        return !bag_tab_gray_.empty() && !portable_entry_gray_.empty();
    }

    // 单独检测橙色空心 "0"：返回 geometry 是否通过及模板相关分数（无模板时几何通过返回 0.85）。
    // pre_eat=true（PR #1025）仅用于已确认归零后的进食前复核，放宽暗色鱼塘水面阴影下的橙色核心阈值。
    double match_hunger_zero(const ImageView& frame,
                             const CoordMapper& mapper,
                             bool* out_geometry_ok = nullptr,
                             bool pre_eat = false) const;
    double match_hunger_zero_in_roi(const ImageView& frame,
                                    const CoordMapper& mapper,
                                    const Rect& raw_roi,
                                    bool* out_geometry_ok = nullptr,
                                    bool pre_eat = false,
                                    Point* out_zero_center = nullptr) const;
    // 仅当默认 hunger_zero 未命中且怀疑右侧快捷栏贴边右移（|dx|>=18*s）时按需探测；
    // 正常未偏移用户（默认已命中或 |dx|<18*s）绝不启用，保证点击点 100% 原样零影响。
    HungerZeroOffsetHit locate_shifted_hunger_zero(const ImageView& frame,
                                                   const CoordMapper& mapper,
                                                   bool pre_eat = false) const;
    double recheck_hunger_zero(const ImageView& frame,
                               const CoordMapper& mapper,
                               bool* out_geometry_ok = nullptr) const {
        return match_hunger_zero(frame, mapper, out_geometry_ok, /*pre_eat=*/true);
    }
    double match_low_stamina_toast(const ImageView& frame, const CoordMapper& mapper) const;
    double match_empty_slot(const ImageView& frame, const CoordMapper& mapper) const;

    // 多特征组合识别便携餐食包打开态与普通背包左下便携入口（严格区分便携餐食包与普通背包）。
    FoodBagHit detect_food_bag_open(const ImageView& frame, const CoordMapper& mapper) const;

    // 校验大世界右侧快捷食物槽是否可见（严格兼容移动端挥斧/挥工具期间动态隐藏特性）。
    bool is_quick_food_slot_visible(const ImageView& frame, const CoordMapper& mapper) const;

    // 采集移动端快捷食物槽模板分、同心暗盘几何分与 ROI（仅用于 SlotHidden 失败诊断，零异常安全）。
    [[nodiscard]] FoodSlotHudProbe diagnose_food_slot(const ImageView& frame, const CoordMapper& mapper) const;

    FoodStatus inspect(const ImageView& frame, const CoordMapper& mapper) const;

    FoodBagBackoff& bag_backoff() noexcept { return bag_backoff_; }
    const FoodBagBackoff& bag_backoff() const noexcept { return bag_backoff_; }
    void reset_bag_backoff() noexcept { bag_backoff_.reset(); }

    // 跨调用记录最近一次补食成功时间戳，避免进食动画与低体力提示淡出窗口内被主循环二次误触发。
    void record_eat_succeeded(double now_s) noexcept {
        if (std::isfinite(now_s)) {
            last_eat_succeeded_s_ = now_s;
        }
    }
    [[nodiscard]] bool within_post_eat_grace(double now_s,
                                             double grace_s = kDefaultPostEatGraceS) const noexcept {
        if (!std::isfinite(now_s) || !std::isfinite(last_eat_succeeded_s_) || grace_s <= 0.0) {
            return false;
        }
        const double elapsed = now_s - last_eat_succeeded_s_;
        return elapsed >= 0.0 && elapsed < grace_s;
    }
    void reset_post_eat_grace() noexcept { last_eat_succeeded_s_ = -1e9; }

private:
    static Image scaled_template(const Image& base_gray, double ui_scale);

    Image zero_mask_;
    Image empty_gray_;
    Image no_stamina_gray_;
    Image bag_tab_gray_;
    Image bag_slot_gray_;
    Image bag_remove_gray_;
    Image portable_entry_gray_;
    double zero_tpl_scale_ = 1.0;
    double empty_tpl_scale_ = 1.0;
    double no_stamina_tpl_scale_ = 1.0;
    double bag_tab_tpl_scale_ = 1.0;
    double bag_slot_tpl_scale_ = 1.0;
    double bag_remove_tpl_scale_ = 1.0;
    double portable_entry_tpl_scale_ = 1.0;
    FoodBagBackoff bag_backoff_{};
    double last_eat_succeeded_s_ = -1e9;
};

} // namespace petit
