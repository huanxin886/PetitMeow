#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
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
    TopRightHud,                // 主世界右上角 HUD 词表（合并原 3 份分散定义）
    TopRightHudBlocking,        // 右上角覆盖态排除词（关闭/退出/返回/跳过）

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
// - 支持通过 JSON 文本或文件动态追加词条（严禁外部配置删除/削弱内建付费与退出黑名单）。
class UiLexicon {
public:
    UiLexicon();

    // 从 JSON 文本原子追加扩展词条；返回本次实际新增的去重词条总数。
    // 顶层与可选 "categories" 对象均会合并校验并统一提交；任意分类值非法则整批拒绝（零脏写入）。
    // 未知键自动忽略，畸形 JSON 或非对象根返回 TaskInvalidConfig。
    [[nodiscard]] Result<std::size_t> load_overrides_json(std::string_view json_text);

    // 从可选 JSON 文件有界读取（<= 1 MiB）并追加扩展词条；读取失败返回 StorageIoFailed，超限返回 TaskInvalidConfig。
    [[nodiscard]] Result<std::size_t> load_overrides_file(const std::filesystem::path& path);

    // 清空所有动态追加词条，恢复纯内建词表。
    void reset_overrides();

    // 返回某分类当前的全部词条（内建 + 动态追加，按 ASCII 小写规整规则保留原词文本）。
    [[nodiscard]] const std::vector<std::string>& keywords(LexiconCategory category) const;
    [[nodiscard]] std::size_t override_count() const noexcept { return override_count_; }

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

    // 主世界右上角 HUD 判定（reject_blocking=true 时命中「关闭/退出/返回/跳过」直接否决）。
    [[nodiscard]] bool is_top_right_hud(const std::vector<std::string>& texts,
                                        bool reject_blocking = true) const;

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

    void init_builtin_tables();
    bool append_unique(LexiconCategory category, std::string_view word);
    static std::optional<LexiconCategory> parse_category_key(std::string_view key) noexcept;

    std::vector<CategoryTable> tables_;
    std::size_t override_count_ = 0;
};

// 全局只读内建默认词表实例（零可变全局状态，线程安全）。
[[nodiscard]] const UiLexicon& default_ui_lexicon() noexcept;

// 将字符串按中英文标点与空白清洗，用于敏感对话选项归一化匹配。
[[nodiscard]] std::string normalize_choice_text(std::string_view text);

// 解析逗号/顿号/分号/空白分隔的自定义对话黑名单词串（去重保序）。
[[nodiscard]] std::vector<std::string> parse_custom_blacklist(std::string_view raw);

// 便捷只读纯函数接口（委托 default_ui_lexicon()）。
[[nodiscard]] inline const std::vector<std::string>& lexicon_words(LexiconCategory category) {
    return default_ui_lexicon().keywords(category);
}

[[nodiscard]] inline bool is_monthly_card_overlay_texts(const std::vector<std::string>& texts) {
    return default_ui_lexicon().is_monthly_card_overlay(texts);
}

[[nodiscard]] inline bool is_safe_monthly_card_overlay_texts(const std::vector<std::string>& texts) {
    return default_ui_lexicon().is_safe_monthly_card_overlay(texts);
}

[[nodiscard]] inline BattlePassVerdict evaluate_battle_pass_texts(const std::vector<std::string>& texts) {
    return default_ui_lexicon().evaluate_battle_pass(texts);
}

[[nodiscard]] inline bool is_top_right_hud_texts(const std::vector<std::string>& texts,
                                                 bool reject_blocking = true) {
    return default_ui_lexicon().is_top_right_hud(texts, reject_blocking);
}

[[nodiscard]] inline bool is_bag_or_tool_stop_texts(const std::vector<std::string>& texts) {
    return default_ui_lexicon().is_bag_or_tool_stop(texts);
}

} // namespace petit::perception
