#include "petit/perception/lexicon/ui_lexicon.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <unordered_map>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/zh_text.hpp"

namespace petit::perception {

namespace {

constexpr std::size_t kCategoryCount = static_cast<std::size_t>(LexiconCategory::Count);

std::size_t to_index(LexiconCategory cat) noexcept {
    const auto idx = static_cast<std::size_t>(cat);
    return (idx < kCategoryCount) ? idx : 0u;
}

// 去除每段首尾 ASCII 空白、做繁简与地区别名归一并转小写，保持与既有跨行匹配一致。
std::string join_trimmed_lower(const std::vector<std::string>& texts) {
    std::string out;
    std::size_t total = 0;
    for (const auto& t : texts) {
        total += t.size();
    }
    out.reserve(total);
    for (const auto& t : texts) {
        const std::string_view trimmed = common::trim_ascii_view(t);
        if (!trimmed.empty()) {
            out.append(common::to_lower_ascii(normalize_zh_ocr(trimmed)));
        }
    }
    return out;
}

// 统一内建词表真源：每条词均经 ASCII 大小写不敏感匹配；UTF-8 中文原样保留。
std::span<const std::string_view> builtin_words(LexiconCategory cat) noexcept {
    // 严禁放入裸「种星月卡」/「季卡」，避免推广或续费页触发误点。
    static constexpr std::array<std::string_view, 8> kMonthlyCardTitle = {
        "种星月卡每日福利", "月卡每日福利", "每日月卡福利",
        "季卡每日赠礼", "季卡每日福利", "每日季卡赠礼", "每日季卡福利",
        "每日福利领取",
    };
    static constexpr std::array<std::string_view, 12> kMonthlyCardClaimPrompt = {
        "点击任意处领取奖励", "点击任意位置领取奖励", "点击空白处领取奖励",
        "点击任意处领取", "点击空白处领取", "点击屏幕领取",
        "tap anywhere to claim reward", "tap anywhere to claim",
        "tap to claim reward", "tap to claim",
        "tap anywhere to continue", "tap screen to continue",
    };

    static constexpr std::array<std::string_view, 10> kBattlePassTitle = {
        "星光通行证", "星海通行证", "季卡通行证", "旅途通行证", "通行证",
        "星海纪行", "纪行", "星光战令", "赛季战令", "战令",
    };
    static constexpr std::array<std::string_view, 18> kBattlePassFreeClaim = {
        "免费领取", "一键领取", "全部领取", "领取奖励", "领取免费",
        "免费奖励", "基础奖励", "基础通行证", "免费版",
        "点击任意处领取奖励", "点击任意位置领取奖励", "点击空白处领取奖励",
        "点击任意处领取", "点击空白处领取", "点击屏幕领取",
        "点击屏幕继续", "点击空白处继续", "点击任意处继续",
    };
    // 严格付费/开通/解锁/进阶/充值禁点黑名单：覆盖直接支付词、货币符号及通行证进阶升级词。
    static constexpr std::array<std::string_view, 36> kBattlePassPayForbid = {
        "购买", "续费", "充值", "支付", "付款", "开通", "订阅", "商城",
        "解锁", "进阶", "进阶版", "高级版", "典藏版", "豪华版", "尊享版",
        "升级通行证", "开通通行证", "解锁通行证", "解锁进阶", "解锁高级",
        "购买等级", "购买经验", "立即开通", "立即购买", "立即解锁",
        "付费", "直购", "特惠", "礼包", "礼盒",
        "¥", "￥", "$", "rmb", "cny", "usd",
    };

    // 常驻核心主世界右上 HUD 词表（跨季节长期稳定，不依赖单一赛季活动名）。
    static constexpr std::array<std::string_view, 9> kTopRightHud = {
        "活动中心", "星海唤舟", "星球建设", "星湾", "络米足迹",
        "足迹", "背包", "街市导览", "回家",
    };
    // 季节限定右上活动词独立分层，便于换季热更且不污染常驻核心词表。
    static constexpr std::array<std::string_view, 1> kTopRightHudSeasonal = {
        "沐雪季",
    };
    // 包含万象图鉴赛季筛选按钮「XX季生物」及子页标题，防止「沐雪季生物」与右上 HUD「沐雪季」子串误命中。
    static constexpr std::array<std::string_view, 8> kTopRightHudBlocking = {
        "关闭", "退出", "返回", "跳过", "跳過",
        "季生物", "万象收藏", "萬象收藏",
    };
    // 主世界右侧工具栏抽屉专属条目（经 normalize_zh_ocr 自动覆盖繁简体）。
    static constexpr std::array<std::string_view, 8> kToolDrawerItems = {
        "洒水桶", "捕虫网", "铲子", "钓竿", "赶海钳", "镐斧", "滚筒刷", "工具焕新",
    };

    static constexpr std::array<std::string_view, 4> kBagFull = {
        "背包已满", "背包空间不足", "背包满了", "行囊已满",
    };
    static constexpr std::array<std::string_view, 9> kToolBroken = {
        "鱼竿损坏", "工具耐久", "工具已损坏", "工具损坏",
        "耐久不足", "耐久度不足", "耐久度为0", "斧头损坏", "镐斧损坏",
    };
    static constexpr std::array<std::string_view, 4> kNoBait = {
        "鱼饵不足", "没有鱼饵", "缺少鱼饵", "无可用鱼饵",
    };
    static constexpr std::array<std::string_view, 5> kNoStamina = {
        "没有力气", "无法使用工具", "食用食物", "体力不足", "饱食度不足",
    };
    // #265: 移除过宽/过时误判词（"太远"/"不可钓鱼"/"不能钓鱼"）。
    static constexpr std::array<std::string_view, 2> kRejectCast = {
        "离水面近一点", "无法钓鱼",
    };
    static constexpr std::array<std::string_view, 15> kLineSnap = {
        "鱼线断了", "鱼线崩断", "断线", "鱼跑了", "逃走了", "脱钩",
        "线断了", "拉断", "鱼儿跑了", "跑掉了", "溜走了", "挣脱",
        "钓鱼失败", "没钓到", "太可惜",
    };
    static constexpr std::array<std::string_view, 28> kOvereatConfirm = {
        "还不是很饿", "不是很饿", "需要吃饭吗", "无法恢复", "无法完全恢复",
        "不会恢复", "溢出", "继续食用", "确定食用", "是否食用",
        "确认食用", "饱食度已满", "体力已满", "力气已满",
        "重复食用", "重复吃", "仍然食用", "仍要食用", "继续吃", "已有效果", "是否重复",
        "已经很饱", "太饱", "吃不下", "不需要吃", "效果覆盖", "体力充沛", "精力充沛",
    };
    static constexpr std::array<std::string_view, 3> kOvereatContinue = {
        "继续食用", "确定食用", "确认食用",
    };
    static constexpr std::array<std::string_view, 12> kOvereatCancel = {
        "取消", "cancel", "算了", "不了", "暂不", "不吃", "不食用",
        "否", "关闭", "返回", "no", "not now",
    };

    static constexpr std::array<std::string_view, 4> kGuideModalButton = {
        "学会了", "知道了", "我知道了", "明白了",
    };
    static constexpr std::array<std::string_view, 1> kGuideModalContextButton = {
        "好的",
    };
    static constexpr std::array<std::string_view, 6> kGuideModalContext = {
        "什么是", "紧绷红线", "教学", "指南", "小贴士", "说明",
    };
    static constexpr std::array<std::string_view, 3> kPostEntryDismissPrompt = {
        "跳过", "知道了", "不再提示",
    };
    // 「点击空白处关闭」必须走唯一候选护栏（#321），严禁混入本表。
    static constexpr std::array<std::string_view, 24> kBlockingOverlayPrompt = {
        "点击任意处领取奖励", "点击任意位置领取奖励", "点击空白处领取奖励", "点击屏幕领取奖励",
        "点击任意处领取", "点击任意位置领取", "点击任意区域领取",
        "点击空白处领取", "点击屏幕领取", "点击领取奖励", "领取今日奖励",
        "点击屏幕继续", "点击空白处继续", "点击任意位置继续", "点击任意处继续",
        "点击任意区域继续", "点击继续",
        "tap anywhere to claim reward", "tap anywhere to claim",
        "tap to claim reward", "tap to claim",
        "tap anywhere to continue", "tap screen to continue", "claim reward",
    };
    // 严禁放入裸「种星月卡」/「季卡」，避免推广或续费页触发误点。
    static constexpr std::array<std::string_view, 14> kBlockingOverlayTitle = {
        "种星月卡每日福利", "月卡每日福利", "每日月卡福利",
        "季卡每日赠礼", "季卡每日福利", "每日季卡赠礼", "每日季卡福利",
        "每日福利领取", "每日福利", "获得物品", "恭喜获得",
        "每日星光播报", "星光播报", "嗒啦",
    };
    static constexpr std::array<std::string_view, 1> kBlankClosePrompt = {
        "点击空白处关闭",
    };
    static constexpr std::array<std::string_view, 25> kBlockingOverlayForbid = {
        "购买", "续费", "充值", "支付", "付款", "消耗", "前往",
        "退出游戏", "确定退出", "退出账号", "退出登录", "登出", "注销", "切换账号",
        "¥", "￥", "$", "开通", "订阅", "商城",
        "付费", "直购", "rmb", "usd", "cny",
    };
    static constexpr std::array<std::string_view, 10> kBlockingExitForbid = {
        "退出游戏", "确定退出", "确认退出游戏", "是否退出游戏", "是否确认退出",
        "退出账号", "退出登录", "登出", "注销", "切换账号",
    };
    // 不得包含「消耗」子串，避免误杀背包合法页签「消耗品」。
    static constexpr std::array<std::string_view, 16> kPanelCloseForbid = {
        "购买", "续费", "充值", "支付", "付款",
        "退出游戏", "确定退出", "退出账号", "退出登录", "登出", "注销", "切换账号",
        "¥", "￥", "开通", "订阅",
    };

    static constexpr std::array<std::string_view, 3> kFriendSummary = {
        "好友互动总结", "难忘的互动记录", "更多卫星待解锁",
    };
    static constexpr std::array<std::string_view, 4> kIncomingCall = {
        "友邻来电", "来电", "邀请通话", "语音通话",
    };
    static constexpr std::array<std::string_view, 33> kDialogueChoiceBlacklist = {
        "星海旅行", "去星空街市", "星空街市", "前往", "传送",
        "聊一聊", "找你聊天", "闲聊", "送礼", "赠送",
        "友邻服饰", "换装", "搬家", "迁居",
        "商店", "购买", "出售", "买卖", "消费", "充值", "消耗",
        "没什么事", "没事", "再见", "下次再聊", "退出", "离开",
        "取消", "返回", "删除", "丢弃", "重置", "解散",
    };
    static constexpr std::array<std::string_view, 13> kPhoneMenuApps = {
        "奇物商城", "星海唤舟", "络米足迹", "万象收藏", "星订单",
        "小栖地", "活动中心", "穿搭", "友呼", "地图",
        "图鉴", "街市导览", "星图",
    };
    static constexpr std::array<std::string_view, 6> kPhoneMenuTrackerExclude = {
        "暂无追踪", "查看备忘", "备忘录暂无", "正在追踪", "当前追踪", "任务追踪",
    };

    switch (cat) {
    case LexiconCategory::MonthlyCardTitle: return kMonthlyCardTitle;
    case LexiconCategory::MonthlyCardClaimPrompt: return kMonthlyCardClaimPrompt;
    case LexiconCategory::BattlePassTitle: return kBattlePassTitle;
    case LexiconCategory::BattlePassFreeClaim: return kBattlePassFreeClaim;
    case LexiconCategory::BattlePassPayForbid: return kBattlePassPayForbid;
    case LexiconCategory::TopRightHud: return kTopRightHud;
    case LexiconCategory::TopRightHudSeasonal: return kTopRightHudSeasonal;
    case LexiconCategory::TopRightHudBlocking: return kTopRightHudBlocking;
    case LexiconCategory::ToolDrawerItems: return kToolDrawerItems;
    case LexiconCategory::BagFull: return kBagFull;
    case LexiconCategory::ToolBroken: return kToolBroken;
    case LexiconCategory::NoBait: return kNoBait;
    case LexiconCategory::NoStamina: return kNoStamina;
    case LexiconCategory::RejectCast: return kRejectCast;
    case LexiconCategory::LineSnap: return kLineSnap;
    case LexiconCategory::OvereatConfirm: return kOvereatConfirm;
    case LexiconCategory::OvereatContinue: return kOvereatContinue;
    case LexiconCategory::OvereatCancel: return kOvereatCancel;
    case LexiconCategory::GuideModalButton: return kGuideModalButton;
    case LexiconCategory::GuideModalContextButton: return kGuideModalContextButton;
    case LexiconCategory::GuideModalContext: return kGuideModalContext;
    case LexiconCategory::PostEntryDismissPrompt: return kPostEntryDismissPrompt;
    case LexiconCategory::BlockingOverlayPrompt: return kBlockingOverlayPrompt;
    case LexiconCategory::BlockingOverlayTitle: return kBlockingOverlayTitle;
    case LexiconCategory::BlankClosePrompt: return kBlankClosePrompt;
    case LexiconCategory::BlockingOverlayForbid: return kBlockingOverlayForbid;
    case LexiconCategory::BlockingExitForbid: return kBlockingExitForbid;
    case LexiconCategory::PanelCloseForbid: return kPanelCloseForbid;
    case LexiconCategory::FriendSummary: return kFriendSummary;
    case LexiconCategory::IncomingCall: return kIncomingCall;
    case LexiconCategory::DialogueChoiceBlacklist: return kDialogueChoiceBlacklist;
    case LexiconCategory::PhoneMenuApps: return kPhoneMenuApps;
    case LexiconCategory::PhoneMenuTrackerExclude: return kPhoneMenuTrackerExclude;
    case LexiconCategory::Count: break;
    }
    return {};
}

} // namespace

UiLexicon::UiLexicon() : state_(build_builtin_state()), override_count_(0) {}

UiLexicon::UiLexicon(const UiLexicon& other) {
    auto st = other.load_state();
    override_count_.store(st ? st->override_count : 0u, std::memory_order_release);
    state_ = std::move(st);
}

UiLexicon& UiLexicon::operator=(const UiLexicon& other) {
    if (this == &other) {
        return *this;
    }
    auto st = other.load_state();
    std::lock_guard<std::mutex> lk(mutex_);
    override_count_.store(st ? st->override_count : 0u, std::memory_order_release);
    state_ = std::move(st);
    return *this;
}

UiLexicon& UiLexicon::instance() noexcept {
    static UiLexicon g_instance;
    return g_instance;
}

std::shared_ptr<const UiLexicon::LexiconState> UiLexicon::build_builtin_state() {
    auto st = std::make_shared<LexiconState>();
    st->tables.assign(kCategoryCount, CategoryTable{});
    st->override_count = 0;
    for (std::size_t i = 0; i < kCategoryCount; ++i) {
        const auto cat = static_cast<LexiconCategory>(i);
        const auto words = builtin_words(cat);
        st->tables[i].raw.reserve(words.size());
        st->tables[i].lower.reserve(words.size());
        for (std::string_view w : words) {
            (void)append_unique_to(st->tables, cat, w);
        }
    }
    return st;
}

bool UiLexicon::append_unique_to(std::vector<CategoryTable>& tables,
                                 LexiconCategory category,
                                 std::string_view word) {
    const std::string_view trimmed = common::trim_ascii_view(word);
    if (trimmed.empty()) {
        return false;
    }
    std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
    CategoryTable& tbl = tables[to_index(category)];
    if (std::find(tbl.lower.begin(), tbl.lower.end(), lower) != tbl.lower.end()) {
        return false;
    }
    tbl.raw.emplace_back(trimmed);
    tbl.lower.push_back(std::move(lower));
    return true;
}

std::shared_ptr<const UiLexicon::LexiconState> UiLexicon::load_state() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_;
}

const UiLexicon::LexiconState& UiLexicon::pin_state_for_thread() const {
    // 不可变快照按调用线程钉住，确保并发热更替换 state_ 时，已返回的 const vector& / string_view 零悬空引用。
    thread_local std::unordered_map<const UiLexicon*, std::shared_ptr<const LexiconState>> tls_pinned;
    auto st = load_state();
    auto& slot = tls_pinned[this];
    slot = std::move(st);
    return *slot;
}

std::optional<LexiconCategory> UiLexicon::parse_category_key(std::string_view key) noexcept {
    if (key == "monthly_card_titles" || key == "monthly_card_title") return LexiconCategory::MonthlyCardTitle;
    if (key == "monthly_card_prompts" || key == "monthly_card_claim_prompt") {
        return LexiconCategory::MonthlyCardClaimPrompt;
    }
    if (key == "battle_pass_titles" || key == "battle_pass_title") return LexiconCategory::BattlePassTitle;
    if (key == "battle_pass_free_claims" || key == "battle_pass_free_claim") {
        return LexiconCategory::BattlePassFreeClaim;
    }
    if (key == "battle_pass_pay_forbid" || key == "battle_pass_forbid") {
        return LexiconCategory::BattlePassPayForbid;
    }
    if (key == "top_right_hud") return LexiconCategory::TopRightHud;
    if (key == "top_right_hud_seasonal") return LexiconCategory::TopRightHudSeasonal;
    if (key == "top_right_hud_blocking") return LexiconCategory::TopRightHudBlocking;
    if (key == "tool_drawer_items" || key == "tool_drawer") return LexiconCategory::ToolDrawerItems;
    if (key == "bag_full") return LexiconCategory::BagFull;
    if (key == "tool_broken") return LexiconCategory::ToolBroken;
    if (key == "no_bait") return LexiconCategory::NoBait;
    if (key == "no_stamina") return LexiconCategory::NoStamina;
    if (key == "reject_cast") return LexiconCategory::RejectCast;
    if (key == "line_snap") return LexiconCategory::LineSnap;
    if (key == "overeat_confirm") return LexiconCategory::OvereatConfirm;
    if (key == "overeat_continue") return LexiconCategory::OvereatContinue;
    if (key == "overeat_cancel") return LexiconCategory::OvereatCancel;
    if (key == "guide_modal_buttons" || key == "guide_modal_button") return LexiconCategory::GuideModalButton;
    if (key == "guide_modal_context_buttons" || key == "guide_modal_context_button") {
        return LexiconCategory::GuideModalContextButton;
    }
    if (key == "guide_modal_context") return LexiconCategory::GuideModalContext;
    if (key == "post_entry_dismiss_prompts" || key == "post_entry_dismiss_prompt") {
        return LexiconCategory::PostEntryDismissPrompt;
    }
    if (key == "blocking_overlay_prompts" || key == "blocking_overlay_prompt") {
        return LexiconCategory::BlockingOverlayPrompt;
    }
    if (key == "blocking_overlay_titles" || key == "blocking_overlay_title") {
        return LexiconCategory::BlockingOverlayTitle;
    }
    if (key == "blank_close_prompt") return LexiconCategory::BlankClosePrompt;
    if (key == "blocking_overlay_forbid") return LexiconCategory::BlockingOverlayForbid;
    if (key == "blocking_exit_forbid") return LexiconCategory::BlockingExitForbid;
    if (key == "panel_close_forbid") return LexiconCategory::PanelCloseForbid;
    if (key == "friend_summary") return LexiconCategory::FriendSummary;
    if (key == "incoming_call") return LexiconCategory::IncomingCall;
    if (key == "dialogue_choice_blacklist") return LexiconCategory::DialogueChoiceBlacklist;
    if (key == "phone_menu_apps") return LexiconCategory::PhoneMenuApps;
    if (key == "phone_menu_tracker_exclude") return LexiconCategory::PhoneMenuTrackerExclude;
    return std::nullopt;
}

Result<std::size_t> UiLexicon::load_overrides_json(std::string_view json_text, bool replace_categories) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<std::size_t>::failure(
            ErrorCode::TaskInvalidConfig,
            "ui_lexicon: invalid override json: " + parsed.error);
    }
    if (!parsed.value.is_object()) {
        return Result<std::size_t>::failure(
            ErrorCode::TaskInvalidConfig,
            "ui_lexicon: override json root must be an object");
    }

    bool effective_replace = replace_categories;
    if (const JsonValue* rep = parsed.value.find("replace"); rep != nullptr && rep->is_bool()) {
        effective_replace = rep->as_bool();
    } else if (const JsonValue* mode = parsed.value.find("mode"); mode != nullptr && mode->is_string()) {
        const std::string mode_lc = common::to_lower_ascii(mode->as_string());
        if (mode_lc == "replace") {
            effective_replace = true;
        } else if (mode_lc == "append") {
            effective_replace = false;
        }
    }

    // 两阶段原子校验与暂存：任意分类格式非法即整批拒绝，杜绝部分脏写入。
    std::array<bool, kCategoryCount> touched{};
    std::vector<std::pair<LexiconCategory, std::string>> staged;
    auto collect_object = [&](const JsonValue::Object& obj, bool skip_categories_key) -> Result<void> {
        for (const auto& [key, val] : obj) {
            const std::string lower_key = common::to_lower_ascii(key);
            if (skip_categories_key && lower_key == "categories") {
                continue;
            }
            const auto cat = parse_category_key(lower_key);
            if (!cat.has_value()) {
                continue;
            }
            if (!val.is_array()) {
                return Result<void>::failure(
                    ErrorCode::TaskInvalidConfig,
                    "ui_lexicon: category '" + key + "' must be an array of strings");
            }
            touched[to_index(*cat)] = true;
            for (const JsonValue& item : val.as_array()) {
                if (!item.is_string()) {
                    return Result<void>::failure(
                        ErrorCode::TaskInvalidConfig,
                        "ui_lexicon: category '" + key + "' contains non-string element");
                }
                staged.emplace_back(*cat, item.as_string());
            }
        }
        return Result<void>::success();
    };

    if (const auto top_res = collect_object(parsed.value.as_object(), /*skip_categories_key=*/true);
        !top_res.ok()) {
        return Result<std::size_t>::failure(top_res.code, top_res.error);
    }

    if (const JsonValue* nested = parsed.value.find("categories"); nested != nullptr) {
        if (!nested->is_object()) {
            return Result<std::size_t>::failure(
                ErrorCode::TaskInvalidConfig,
                "ui_lexicon: 'categories' field must be an object");
        }
        if (const auto nested_res = collect_object(nested->as_object(), /*skip_categories_key=*/false);
            !nested_res.ok()) {
            return Result<std::size_t>::failure(nested_res.code, nested_res.error);
        }
    }

    // 写时复制（Copy-on-Write）发布新不可变快照，读端完全无锁并发安全。
    std::size_t added = 0;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        auto next = std::make_shared<LexiconState>(*state_);
        if (effective_replace) {
            // 自由覆写语义：允许热更 JSON 替换、删减或以 [] 清空被声明的分类，未声明分类保持原样。
            for (std::size_t i = 0; i < kCategoryCount; ++i) {
                if (touched[i]) {
                    next->tables[i].raw.clear();
                    next->tables[i].lower.clear();
                }
            }
        }
        for (const auto& [cat, word] : staged) {
            if (append_unique_to(next->tables, cat, word)) {
                ++added;
                ++next->override_count;
            }
        }
        override_count_.store(next->override_count, std::memory_order_release);
        state_ = std::move(next);
    }
    return Result<std::size_t>::success(added);
}

void UiLexicon::reset_overrides() {
    auto next = build_builtin_state();
    std::lock_guard<std::mutex> lk(mutex_);
    override_count_.store(0u, std::memory_order_release);
    state_ = std::move(next);
}

const std::vector<std::string>& UiLexicon::keywords(LexiconCategory category) const {
    return pin_state_for_thread().tables[to_index(category)].raw;
}

bool UiLexicon::contains_any(std::string_view text, LexiconCategory category) const {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return false;
    }
    const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
    const auto st = load_state();
    return common::contains_any(lower, st->tables[to_index(category)].lower);
}

bool UiLexicon::contains_any(const std::vector<std::string>& texts, LexiconCategory category) const {
    const std::string joined = join_trimmed_lower(texts);
    if (joined.empty()) {
        return false;
    }
    const auto st = load_state();
    return common::contains_any(joined, st->tables[to_index(category)].lower);
}

std::optional<std::string_view> UiLexicon::find_first_match(std::string_view text,
                                                            LexiconCategory category) const {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
    const CategoryTable& tbl = pin_state_for_thread().tables[to_index(category)];
    for (std::size_t i = 0; i < tbl.lower.size(); ++i) {
        if (!tbl.lower[i].empty() && lower.find(tbl.lower[i]) != std::string::npos) {
            return std::string_view(tbl.raw[i]);
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> UiLexicon::find_first_match(const std::vector<std::string>& texts,
                                                            LexiconCategory category) const {
    const std::string joined = join_trimmed_lower(texts);
    if (joined.empty()) {
        return std::nullopt;
    }
    const CategoryTable& tbl = pin_state_for_thread().tables[to_index(category)];
    for (std::size_t i = 0; i < tbl.lower.size(); ++i) {
        if (!tbl.lower[i].empty() && joined.find(tbl.lower[i]) != std::string::npos) {
            return std::string_view(tbl.raw[i]);
        }
    }
    return std::nullopt;
}

bool UiLexicon::is_monthly_card_overlay(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::MonthlyCardTitle) ||
           contains_any(texts, LexiconCategory::MonthlyCardClaimPrompt);
}

bool UiLexicon::is_safe_monthly_card_overlay(const std::vector<std::string>& texts) const {
    return is_monthly_card_overlay(texts) &&
           !has_payment_or_forbid_risk(texts) &&
           !contains_any(texts, LexiconCategory::BattlePassPayForbid) &&
           !has_exit_forbid(texts);
}

BattlePassVerdict UiLexicon::evaluate_battle_pass(const std::vector<std::string>& texts) const {
    BattlePassVerdict verdict{};
    const std::string joined = join_trimmed_lower(texts);
    if (joined.empty()) {
        return verdict;
    }

    const auto st = load_state();
    auto find_in_joined = [&](LexiconCategory cat) -> std::optional<std::string_view> {
        const CategoryTable& tbl = st->tables[to_index(cat)];
        for (std::size_t i = 0; i < tbl.lower.size(); ++i) {
            if (!tbl.lower[i].empty() && joined.find(tbl.lower[i]) != std::string::npos) {
                return std::string_view(tbl.raw[i]);
            }
        }
        return std::nullopt;
    };

    if (const auto title = find_in_joined(LexiconCategory::BattlePassTitle); title.has_value()) {
        verdict.is_battle_pass = true;
        verdict.matched_title = std::string(*title);
    }
    if (const auto free_hit = find_in_joined(LexiconCategory::BattlePassFreeClaim); free_hit.has_value()) {
        verdict.has_free_claim = true;
        verdict.matched_free_claim = std::string(*free_hit);
    }
    // 严格先检通行证专属付费禁词，再叠检通用付费/退出禁词，绝不放行任何含付费升级线索的弹窗。
    if (const auto bp_forbid = find_in_joined(LexiconCategory::BattlePassPayForbid); bp_forbid.has_value()) {
        verdict.blocked_by_pay_forbid = true;
        verdict.matched_forbid = std::string(*bp_forbid);
    } else if (const auto gen_forbid = find_in_joined(LexiconCategory::BlockingOverlayForbid);
               gen_forbid.has_value()) {
        verdict.blocked_by_pay_forbid = true;
        verdict.matched_forbid = std::string(*gen_forbid);
    } else if (const auto exit_forbid = find_in_joined(LexiconCategory::BlockingExitForbid);
               exit_forbid.has_value()) {
        verdict.blocked_by_pay_forbid = true;
        verdict.matched_forbid = std::string(*exit_forbid);
    }
    return verdict;
}

bool UiLexicon::is_battle_pass_button_safe(std::string_view button_text) const {
    const std::string_view trimmed = common::trim_ascii_view(button_text);
    if (trimmed.empty()) {
        return false;
    }
    if (contains_any(trimmed, LexiconCategory::BattlePassPayForbid) ||
        contains_any(trimmed, LexiconCategory::BlockingOverlayForbid) ||
        contains_any(trimmed, LexiconCategory::BlockingExitForbid)) {
        return false;
    }
    return contains_any(trimmed, LexiconCategory::BattlePassFreeClaim);
}

bool UiLexicon::has_top_right_hud_blocking_in_any_box(const std::vector<std::string>& texts) const {
    const auto st = load_state();
    const auto& blocking = st->tables[to_index(LexiconCategory::TopRightHudBlocking)].lower;
    if (blocking.empty()) {
        return false;
    }
    // 严格逐框匹配，禁止无分隔符整区拼接产生跨框伪词（如「活动开关」+「闭幕」拼出「关闭」）。
    for (const auto& t : texts) {
        const std::string_view trimmed = common::trim_ascii_view(t);
        if (trimmed.empty()) continue;
        const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
        if (common::contains_any(lower, blocking)) {
            return true;
        }
    }
    return false;
}

std::optional<std::string_view> UiLexicon::find_first_top_right_hud_match(
    const std::vector<std::string>& texts) const {
    const LexiconState& st = pin_state_for_thread();
    auto find_in_category = [&](LexiconCategory cat) -> std::optional<std::string_view> {
        const CategoryTable& tbl = st.tables[to_index(cat)];
        for (const auto& t : texts) {
            const std::string_view trimmed = common::trim_ascii_view(t);
            if (trimmed.empty()) continue;
            const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
            for (std::size_t i = 0; i < tbl.lower.size(); ++i) {
                if (!tbl.lower[i].empty() && lower.find(tbl.lower[i]) != std::string::npos) {
                    return std::string_view(tbl.raw[i]);
                }
            }
        }
        return std::nullopt;
    };
    if (auto core = find_in_category(LexiconCategory::TopRightHud); core.has_value()) {
        return core;
    }
    return find_in_category(LexiconCategory::TopRightHudSeasonal);
}

std::size_t UiLexicon::count_distinct_matches(const std::vector<std::string>& texts,
                                              LexiconCategory category,
                                              std::string* out_first_match) const {
    if (out_first_match != nullptr) {
        out_first_match->clear();
    }
    const auto st = load_state();
    const CategoryTable& tbl = st->tables[to_index(category)];
    if (tbl.lower.empty() || texts.empty()) {
        return 0u;
    }
    std::vector<std::uint8_t> seen(tbl.lower.size(), 0u);
    std::size_t distinct = 0u;
    for (const auto& t : texts) {
        const std::string_view trimmed = common::trim_ascii_view(t);
        if (trimmed.empty()) continue;
        const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
        for (std::size_t i = 0; i < tbl.lower.size(); ++i) {
            if (seen[i] || tbl.lower[i].empty()) continue;
            if (lower.find(tbl.lower[i]) != std::string::npos) {
                seen[i] = 1u;
                ++distinct;
                if (out_first_match != nullptr && out_first_match->empty()) {
                    *out_first_match = tbl.raw[i];
                }
            }
        }
    }
    return distinct;
}

bool UiLexicon::is_top_right_hud(const std::vector<std::string>& texts, bool reject_blocking) const {
    if (reject_blocking && has_top_right_hud_blocking_in_any_box(texts)) {
        return false;
    }
    return find_first_top_right_hud_match(texts).has_value();
}

bool UiLexicon::is_bag_full(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::BagFull);
}

bool UiLexicon::is_tool_broken(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::ToolBroken);
}

bool UiLexicon::is_no_bait(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::NoBait);
}

bool UiLexicon::is_bag_or_tool_stop(const std::vector<std::string>& texts) const {
    return is_bag_full(texts) || is_tool_broken(texts) || is_no_bait(texts);
}

bool UiLexicon::is_no_stamina(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::NoStamina);
}

bool UiLexicon::is_reject_cast(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::RejectCast);
}

bool UiLexicon::is_line_snap(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::LineSnap);
}

bool UiLexicon::is_overeat_confirm(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::OvereatConfirm);
}

bool UiLexicon::is_overeat_continue(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::OvereatContinue);
}

bool UiLexicon::is_overeat_cancel(std::string_view text) const {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) {
        return false;
    }
    const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
    // 剥离空白与常见中英文标点得到按钮核心词，防止短词「否」/「no」误命中正文「是否食用」「normal」。
    const std::string compact = common::to_lower_ascii(normalize_choice_text(lower));
    const auto st = load_state();
    const auto& words = st->tables[to_index(LexiconCategory::OvereatCancel)].lower;
    for (const auto& kw : words) {
        if (kw.empty()) continue;
        if (kw == "否" || kw == "no") {
            if (compact == kw) {
                return true;
            }
            continue;
        }
        if (lower.find(kw) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool UiLexicon::is_guide_modal_button(std::string_view raw_text, bool has_guide_context) const {
    const std::string_view trimmed = common::trim_ascii_view(raw_text);
    if (trimmed.empty()) {
        return false;
    }
    const std::string lower = common::to_lower_ascii(normalize_zh_ocr(trimmed));
    const auto st = load_state();
    const auto& strict_btns = st->tables[to_index(LexiconCategory::GuideModalButton)].lower;
    if (std::find(strict_btns.begin(), strict_btns.end(), lower) != strict_btns.end()) {
        return true;
    }
    if (has_guide_context) {
        const auto& ctx_btns = st->tables[to_index(LexiconCategory::GuideModalContextButton)].lower;
        if (std::find(ctx_btns.begin(), ctx_btns.end(), lower) != ctx_btns.end()) {
            return true;
        }
    }
    return false;
}

bool UiLexicon::has_guide_modal_context(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::GuideModalContext);
}

bool UiLexicon::has_payment_or_forbid_risk(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::BlockingOverlayForbid);
}

bool UiLexicon::has_exit_forbid(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::BlockingExitForbid);
}

bool UiLexicon::has_panel_close_forbid(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::PanelCloseForbid);
}

bool UiLexicon::is_friend_summary(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::FriendSummary);
}

bool UiLexicon::is_incoming_call(const std::vector<std::string>& texts) const {
    return contains_any(texts, LexiconCategory::IncomingCall);
}

std::string normalize_choice_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (common::is_ascii_space(c) ||
            c == ':' || c == ',' || c == '.' || c == '!' || c == '?' || c == '~') {
            continue;
        }
        // 剥离常见 UTF-8 标点（·•：，。！？～…）。
        if (i + 1 < text.size() && text.substr(i, 2) == "·") {
            i += 1;
            continue;
        }
        if (i + 2 < text.size()) {
            const std::string_view sv3 = text.substr(i, 3);
            if (sv3 == "•" || sv3 == "：" || sv3 == "，" || sv3 == "。" ||
                sv3 == "！" || sv3 == "？" || sv3 == "～" || sv3 == "…") {
                i += 2;
                continue;
            }
        }
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::vector<std::string> parse_custom_blacklist(std::string_view raw) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string norm = normalize_choice_text(cur);
        cur.clear();
        if (norm.empty()) {
            return;
        }
        if (std::find(out.begin(), out.end(), norm) == out.end()) {
            out.push_back(std::move(norm));
        }
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (common::is_ascii_space(c) || c == ',' || c == ';' || c == '|') {
            flush();
            continue;
        }
        if (i + 2 < raw.size()) {
            const std::string_view sv3 = raw.substr(i, 3);
            if (sv3 == "，" || sv3 == "、" || sv3 == "；") {
                flush();
                i += 2;
                continue;
            }
        }
        cur.push_back(static_cast<char>(c));
    }
    flush();
    return out;
}

std::optional<std::string> UiLexicon::match_dialogue_blacklist(
    const std::vector<std::string>& texts,
    bool include_default_blacklist,
    std::string_view custom_raw_blacklist) const {
    std::vector<std::pair<std::string, std::string>> rules;
    auto add_rule = [&](std::string_view raw_kw) {
        std::string norm = normalize_choice_text(raw_kw);
        if (norm.empty()) {
            return;
        }
        for (const auto& existing : rules) {
            if (existing.first == norm) {
                return;
            }
        }
        rules.emplace_back(std::move(norm), std::string(raw_kw));
    };

    if (include_default_blacklist) {
        const auto st = load_state();
        for (const auto& kw : st->tables[to_index(LexiconCategory::DialogueChoiceBlacklist)].raw) {
            add_rule(kw);
        }
    }
    for (const auto& custom_kw : parse_custom_blacklist(custom_raw_blacklist)) {
        add_rule(custom_kw);
    }
    if (rules.empty()) {
        return std::nullopt;
    }

    for (const auto& text : texts) {
        const std::string norm = normalize_choice_text(text);
        if (norm.empty()) {
            continue;
        }
        for (const auto& [nkw, raw] : rules) {
            if (norm.find(nkw) != std::string::npos) {
                return raw;
            }
        }
    }
    return std::nullopt;
}

const UiLexicon& default_ui_lexicon() noexcept {
    return UiLexicon::instance();
}

} // namespace petit::perception
