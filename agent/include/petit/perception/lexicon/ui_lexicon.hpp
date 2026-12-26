#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/error.hpp"

namespace petit::perception {

// 单一真源 UI 词表分类枚举（L1 纯只读，供 L2 守卫/服务与 L3 任务共享）。
enum class LexiconCategory : std::uint8_t {
    // 月卡/季卡福利弹窗
    MonthlyCardTitle = 0,       // 仅完整福利标题（严禁放入裸 "种星月卡"/"季卡"）
    MonthlyCardClaimPrompt,     // 月卡/奖励领取提示词

    // 通行证 / 战令弹窗（支持数据驱动 JSON 热追加）
    BattlePassTitle,            // 通行证/纪行/战令标题词
    BattlePassFreeClaim,        // 免费领取/基础奖励提示词
    BattlePassPayForbid,        // 严格的付费/开通/解锁/进阶/充值禁点黑名单

    // 主世界右上角 HUD 与覆盖排除词
    TopRightHud,                // 主世界右上角常驻核心 HUD 词表（跨季节稳定）
    TopRightHudSeasonal,        // 主世界右上角季节限定活动词表（换季热更独立隔离）
    TopRightHudBlocking,        // 右上角覆盖态排除词（关闭/退出/返回/跳过/图鉴筛选）
    ToolDrawerItems,            // 主世界右侧工具栏抽屉专属条目词表

    // 停机/状态提示词表（背包满、工具耐久损坏、无鱼饵、体力、抛竿/断线、过食）
    BagFull,                    // 背包满（含砍树独有词 "行囊已满"）
    ToolBroken,                 // 工具/鱼竿/斧头耐久损坏
    NoBait,                     // 无鱼饵停机词
    NoStamina,                  // 体力/饱食度不足
    RejectCast,                 // 拒绝抛竿提示
    LineSnap,                   // 断线/脱钩提示
    OvereatConfirm,             // 过食/重复食用确认提示
    OvereatContinue,            // 过食继续确认按钮词
    OvereatCancel,              // 过食取消按钮词

    // 教学/确认/强阻塞弹窗与通用付费/退出禁词
    GuideModalButton,           // 严格教学单按钮（「学会了」「知道了」等）
    GuideModalContextButton,    // 需教学上下文佐证的确认钮（「好的」）
    GuideModalContext,          // 教学说明上下文词
    PostEntryDismissPrompt,     // 进游轻弹窗提示（「跳过」「知道了」「不再提示」）
    BlockingOverlayPrompt,      // 强阻塞弹窗领取/继续提示（不含「点击空白处关闭」）
    BlockingOverlayTitle,       // 强阻塞安全弹窗标题
    BlankClosePrompt,           // 需唯一候选护栏的「点击空白处关闭」
    BlockingOverlayForbid,      // 通用强阻断付费/退出/消费禁词
    BlockingExitForbid,         // 纯退出游戏确认禁词
    PanelCloseForbid,           // 面板关闭禁词（不含「消耗」以防误杀背包「消耗品」）

    // 友邻社交与手机菜单
    FriendSummary,              // 好友互动总结弹窗词
    IncomingCall,               // 友邻来电可选文本佐证词
    DialogueChoiceBlacklist,    // 敏感/功能对话选项黑名单
    PhoneMenuApps,              // 手机面板内部应用标签
    PhoneMenuTrackerExclude,    // 主世界左侧常驻备忘录追踪排除词

    Count,
};

// 通行证 / 战令弹窗只读安全评估结果。
struct BattlePassVerdict {
    bool is_battle_pass = false;
    bool has_free_claim = false;
    bool blocked_by_pay_forbid = false;
    std::string matched_title;
    std::string matched_free_claim;
    std::string matched_forbid;

    // 仅当明确为通行证弹窗、存在免费领取线索且完全未命中付费/解锁/开通禁点黑名单时放行。
    [[nodiscard]] bool safe_to_claim() const noexcept {
        return is_battle_pass && has_free_claim && !blocked_by_pay_forbid;
    }
};

// 单一真源 UI 词表中心：
// - 内建全部静态默认词表；
// - 支持通过 JSON 文本动态追加或热更自由覆写词条（仅缺失字段安全回退内建默认值）。
class UiLexicon {
public:
    UiLexicon();
    UiLexicon(const UiLexicon& other);
    UiLexicon& operator=(const UiLexicon& other);

    // 全局运行期单例（默认与内建词表一致，AgentRuntime 初始化时按 l2_guards.json 同步热更覆写）。
    [[nodiscard]] static UiLexicon& instance() noexcept;

    // 从 JSON 文本原子加载覆盖词条：
    // - replace_categories=false（默认）：追加去重词条，返回新增条数；
    // - replace_categories=true（或 JSON 含 "replace": true / "mode": "replace"）：
    //   允许自由覆写该分类词表（含删减或显式空数组 [] 清空），返回写入词条总数。
    // 顶层与可选 "categories" 对象均会合并校验并统一提交；任意分类值非法则整批拒绝（零脏写入）。
    // 未知键自动忽略，畸形 JSON 或非对象根返回 TaskInvalidConfig。
    [[nodiscard]] Result<std::size_t> load_overrides_json(std::string_view json_text,
                                                          bool replace_categories = false);

    // 清空所有动态追加词条，恢复纯内建词表。
    void reset_overrides();

    // 返回某分类当前的全部词条（内建 + 动态追加，按 ASCII 小写规整规则保留原词文本）。
    [[nodiscard]] const std::vector<std::string>& keywords(LexiconCategory category) const;
    [[nodiscard]] std::size_t override_count() const noexcept {
        return override_count_.load(std::memory_order_acquire);
    }

    // 通用只读匹配（ASCII 字母大小写不敏感，UTF-8 中文原样保留）。
    [[nodiscard]] bool contains_any(std::string_view text, LexiconCategory category) const;
    [[nodiscard]] bool contains_any(const std::vector<std::string>& texts, LexiconCategory category) const;
    [[nodiscard]] std::optional<std::string_view> find_first_match(std::string_view text,
                                                                   LexiconCategory category) const;
    [[nodiscard]] std::optional<std::string_view> find_first_match(const std::vector<std::string>& texts,
                                                                   LexiconCategory category) const;

    // 月卡奖励弹窗判定（禁止裸「种星月卡」/「季卡」触发）。
    [[nodiscard]] bool is_monthly_card_overlay(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_safe_monthly_card_overlay(const std::vector<std::string>& texts) const;

    // 通行证 / 战令弹窗与单按钮安全判定。
    [[nodiscard]] BattlePassVerdict evaluate_battle_pass(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_battle_pass_button_safe(std::string_view button_text) const;

    // 主世界右上角 HUD 判定（reject_blocking=true 时按单框逐框拦截覆盖排除词，避免跨框无分隔符拼出伪词）。
    [[nodiscard]] bool is_top_right_hud(const std::vector<std::string>& texts,
                                        bool reject_blocking = true) const;
    // 返回主世界右上角 HUD 首个命中词（优先常驻核心词，其次季节限定词；逐框匹配）。
    [[nodiscard]] std::optional<std::string_view> find_first_top_right_hud_match(
        const std::vector<std::string>& texts) const;
    // 统计 texts 中命中的不同词条数量（逐框按词条去重，可选返回首个命中词条）。
    [[nodiscard]] std::size_t count_distinct_matches(const std::vector<std::string>& texts,
                                                     LexiconCategory category,
                                                     std::string* out_first_match = nullptr) const;
    // 判断单个 OCR 框文本是否包含主世界右上角覆盖排除词。
    [[nodiscard]] bool has_top_right_hud_blocking_in_any_box(
        const std::vector<std::string>& texts) const;

    // 背包满 / 工具耐久损坏 / 无鱼饵停机判定。
    [[nodiscard]] bool is_bag_full(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_tool_broken(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_no_bait(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_bag_or_tool_stop(const std::vector<std::string>& texts) const;

    // 体力 / 抛竿 / 断线 / 过食判定。
    [[nodiscard]] bool is_no_stamina(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_reject_cast(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_line_snap(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_overeat_confirm(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_overeat_continue(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_overeat_cancel(std::string_view text) const;

    // 教学/确认弹窗、付费/退出/面板禁点、好友总结与友邻来电判定。
    [[nodiscard]] bool is_guide_modal_button(std::string_view raw_text,
                                             bool has_guide_context = false) const;
    [[nodiscard]] bool has_guide_modal_context(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool has_payment_or_forbid_risk(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool has_exit_forbid(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool has_panel_close_forbid(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_friend_summary(const std::vector<std::string>& texts) const;
    [[nodiscard]] bool is_incoming_call(const std::vector<std::string>& texts) const;

    // 敏感/功能对话选项黑名单匹配（剥离常见中英文标点与空白后比对，可叠加用户自定义词串）。
    [[nodiscard]] std::optional<std::string> match_dialogue_blacklist(
        const std::vector<std::string>& texts,
        bool include_default_blacklist = true,
        std::string_view custom_raw_blacklist = {}) const;

private:
    struct CategoryTable {
        std::vector<std::string> raw;
        std::vector<std::string> lower;
    };

    struct LexiconState {
        std::vector<CategoryTable> tables;
        std::size_t override_count = 0;
    };

    static std::shared_ptr<const LexiconState> build_builtin_state();
    static bool append_unique_to(std::vector<CategoryTable>& tables,
                                 LexiconCategory category,
                                 std::string_view word);
    [[nodiscard]] std::shared_ptr<const LexiconState> load_state() const;
    [[nodiscard]] const LexiconState& pin_state_for_thread() const;
    static std::optional<LexiconCategory> parse_category_key(std::string_view key) noexcept;

    mutable std::mutex mutex_;
    std::shared_ptr<const LexiconState> state_;
    std::atomic<std::size_t> override_count_{0};
};

// 全局激活词表只读访问入口（委托 UiLexicon::instance()，未热更时与纯内建词表完全一致）。
[[nodiscard]] const UiLexicon& default_ui_lexicon() noexcept;

// 将字符串按中英文标点与空白清洗，用于敏感对话选项归一化匹配。
[[nodiscard]] std::string normalize_choice_text(std::string_view text);

// 解析逗号/顿号/分号/空白分隔的自定义对话黑名单词串（去重保序）。
[[nodiscard]] std::vector<std::string> parse_custom_blacklist(std::string_view raw);

} // namespace petit::perception
