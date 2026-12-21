#include "petit/shop_craft.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

namespace {

constexpr int kMaxScrollStepsPerTab = 6;
constexpr double kModalOpenTimeoutS = 2.8;
constexpr double kBuySettleTimeoutS = 5.0;
constexpr double kRewardGraceAfterCloseS = 2.2;
constexpr int kCardRecheckRetries = 4;
constexpr double kCardRecheckSleepS = 0.22;
constexpr double kCardCacheMaxAgeS = 0.35;
constexpr double kCardCacheMaxMeanAbsDiff = 2.0;
constexpr double kAutoNavTimeoutS = 90.0;
constexpr double kAutoNavDialogueTimeoutS = 35.0;

std::string trim_ascii(std::string_view s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= 0x20u) ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= 0x20u) --b;
    return std::string(s.substr(a, b - a));
}

ShopTab infer_builtin_tab_for_item(std::string_view item_name) {
    const std::string n = normalize_shop_text(item_name);
    if (n == "肉" || n == "meat" || n == "蛋" || n == "egg" || n == "奶" || n == "milk" ||
        n == "色彩罐头" || n == "花叶拼布地板" || n == "朝芒拼接墙板" || n == "田园木隔板" ||
        n == "灌木围栏" || n == "石园方门墙") {
        return ShopTab::Groceries;
    }
    if (n.find("种子") != std::string::npos || n == "水稻种子" || n == "白雏菊种子" || n == "黄雏菊种子") {
        return ShopTab::Garden;
    }
    if (n == "盗火恐龙睡衣" || n == "学院黑衬衣" || n == "蓝色格纹裤" || n == "绿色厚底帆布鞋" ||
        n == "海浪听声短袜" || n == "酷黑双肩包" || n == "手工仙人掌帽" || n == "蓝色拼花瓷浴缸" ||
        n == "深木三角边柜") {
        return ShopTab::Fashion;
    }
    if (n == "大理石方桌") {
        return ShopTab::Memo;
    }
    return ShopTab::All;
}

constexpr std::size_t kMaxShopItemNameCodepoints = 40;

std::string sanitize_item_name(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t codepoints = 0;
    bool prev_space = false;

    std::size_t i = 0;
    while (i < raw.size() && codepoints < kMaxShopItemNameCodepoints) {
        const unsigned char b0 = static_cast<unsigned char>(raw[i]);
        if (b0 < 0x80u) {
            ++i;
            if (b0 < 0x20u || b0 == 0x7Fu) continue;
            const char c = static_cast<char>(b0);
            if (c == ',' || c == ';' || c == '|' || c == ':' || c == '"' || c == '\'' ||
                c == '\\' || c == '<' || c == '>' || c == '{' || c == '}' || c == '[' ||
                c == ']' || c == '`') {
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!prev_space && !out.empty()) {
                    out.push_back(' ');
                    ++codepoints;
                    prev_space = true;
                }
                continue;
            }
            out.push_back(c);
            ++codepoints;
            prev_space = false;
            continue;
        }

        // 按 UTF-8 码点边界解码并截断至 <=40 字符（对齐移动端 MAX_SHOP_ITEM_NAME_LENGTH），严禁切半截码点。
        std::size_t seq_len = 0;
        if ((b0 & 0xE0u) == 0xC0u) seq_len = 2;
        else if ((b0 & 0xF0u) == 0xE0u) seq_len = 3;
        else if ((b0 & 0xF8u) == 0xF0u) seq_len = 4;
        else {
            ++i;
            continue;
        }
        if (i + seq_len > raw.size()) break;
        bool valid_seq = true;
        for (std::size_t k = 1; k < seq_len; ++k) {
            if ((static_cast<unsigned char>(raw[i + k]) & 0xC0u) != 0x80u) {
                valid_seq = false;
                break;
            }
        }
        if (!valid_seq) {
            ++i;
            continue;
        }
        const std::string_view cp = raw.substr(i, seq_len);
        i += seq_len;
        if (cp == "\xEF\xBC\x9A") continue; // 全角冒号
        if (cp == "\xE3\x80\x80") {         // 全角空格
            if (!prev_space && !out.empty()) {
                out.push_back(' ');
                ++codepoints;
                prev_space = true;
            }
            continue;
        }
        out.append(cp);
        ++codepoints;
        prev_space = false;
    }

    return trim_ascii(out);
}

void push_unique_target(std::vector<ShopBuyItemTarget>& dst,
                        std::set<std::string>& seen_keys,
                        ShopTab tab,
                        std::string_view raw_name) {
    const std::string cleaned = sanitize_item_name(raw_name);
    if (cleaned.empty()) return;
    std::string canonical_name = cleaned;
    const std::string norm = normalize_shop_text(cleaned);
    if (norm.empty()) return;
    if (norm == "meat") canonical_name = "肉";
    else if (norm == "egg") canonical_name = "蛋";
    else if (norm == "milk") canonical_name = "奶";

    const ShopTab resolved_tab = (tab == ShopTab::All) ? infer_builtin_tab_for_item(canonical_name) : tab;
    const std::string dedup_key = std::string(shop_tab_to_id(resolved_tab)) + ":" + normalize_shop_text(canonical_name);
    if (seen_keys.insert(dedup_key).second) {
        dst.push_back({canonical_name, resolved_tab});
    }
}

std::vector<ShopBuyItemTarget> default_grocery_items() {
    return {
        {"肉", ShopTab::Groceries},
        {"蛋", ShopTab::Groceries},
        {"奶", ShopTab::Groceries},
    };
}

bool cancel_modal_if_safe(TaskContext& ctx,
                          const ImageView& frame,
                          NetworkReconnectGuard* guard = nullptr,
                          bool* out_net_aborted = nullptr,
                          NetworkRecoveryResult* out_net_res = nullptr) {
    if (out_net_aborted != nullptr) *out_net_aborted = false;
    if (frame.empty() || !ctx.touch || !ctx.mapper) return false;
    const auto modal = ShopVision::detect_purchase_modal(frame, *ctx.mapper);
    const auto cancel_pt =
        modal.has_value() ? std::optional<Point>{} : ShopVision::detect_unexpected_dialog_cancel(frame, *ctx.mapper);
    if (!modal.has_value() && (!cancel_pt.has_value() || cancel_pt->x < 0)) {
        return false;
    }
    // 即将点击模态框左侧取消/关闭位（在顶号弹窗上恰好是「退出游戏」）前，强制非节流复核顶号/断线守卫。
    NetworkReconnectGuard local_guard{};
    NetworkReconnectGuard& active_guard = (guard != nullptr) ? *guard : local_guard;
    const auto nr = active_guard.check_and_recover(ctx, frame, nullptr, /*require_visual_hint=*/false);
    if (!nr.ok_to_continue()) {
        if (out_net_aborted != nullptr) *out_net_aborted = true;
        if (out_net_res != nullptr) *out_net_res = nr;
        return false;
    }
    if (nr.recovered()) {
        return true;
    }
    if (modal.has_value()) {
        (void)ctx.touch->click(modal->cancel_xy.x, modal->cancel_xy.y);
        ctx.clock->sleep_s(0.35);
        return true;
    }
    (void)ctx.touch->click(cancel_pt->x, cancel_pt->y);
    ctx.clock->sleep_s(0.35);
    return true;
}

bool is_reward_visible(TaskContext& ctx, const ImageView& frame) {
    const CookingDetector* cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
    if (ShopVision::is_reward_overlay(frame, *ctx.mapper, cook, nullptr)) {
        return true;
    }
    if (ctx.ocr != nullptr) {
        const Rect roi = detail::map_720(*ctx.mapper, 260.0, 80.0, 760.0, 620.0);
        const auto hits = detail::ocr_roi(ctx, frame, roi);
        return ShopVision::is_reward_overlay(frame, *ctx.mapper, nullptr, &hits);
    }
    return false;
}

bool has_shop_ui_visible(TaskContext& ctx, const ImageView& frame, std::vector<ShopTabDetection>* out_tabs = nullptr) {
    if (!ctx.mapper) return false;
    // #932 优先识别 3D 大世界 HUD 标记（活动中心 / 络米足迹 / 背包），严禁将大世界误判为商店界面。
    if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(frame, *ctx.mapper)) {
        if (out_tabs != nullptr) out_tabs->clear();
        return false;
    }
    const auto hud_hits = detail::ocr_roi(ctx, frame, ctx.mapper->roi("top_right_hud"));
    for (const auto& h : hud_hits) {
        if (is_shop_overworld_hud_text(h.text)) {
            if (out_tabs != nullptr) out_tabs->clear();
            return false;
        }
    }
    const auto tab_hits = detail::ocr_roi(ctx, frame, ShopVision::tabs_bar_roi(*ctx.mapper));
    for (const auto& h : tab_hits) {
        if (is_shop_overworld_hud_text(h.text)) {
            if (out_tabs != nullptr) out_tabs->clear();
            return false;
        }
    }
    const auto tabs = ShopVision::detect_tabs(frame, tab_hits, *ctx.mapper);
    if (out_tabs != nullptr) *out_tabs = tabs;
    if (!tabs.empty()) return true;
    const auto hdr_hits = detail::ocr_roi(ctx, frame, ShopVision::header_roi(*ctx.mapper));
    for (const auto& h : hdr_hits) {
        if (h.text.find("商店") != std::string::npos || h.text.find("格连") != std::string::npos) {
            return true;
        }
    }
    return false;
}

// #1095 单次卡片位置缓存：仅在同一商品、<=0.35s、且局部卡片像素平均绝对差 <2.0 时命中，取出即销毁。
struct ShopCardCache {
    std::string item_name;
    ShopCardHit card{};
    Image frame_snapshot;
    double captured_at_s = 0.0;
    bool valid = false;

    void store(std::string_view name, const ShopCardHit& hit, const Image& frame, double now_s) {
        item_name = std::string(name);
        card = hit;
        frame_snapshot = frame.clone();
        captured_at_s = now_s;
        valid = true;
    }

    void clear() {
        valid = false;
        item_name.clear();
        frame_snapshot = Image{};
    }

    std::optional<ShopCardHit> take(std::string_view target_name,
                                    const ImageView& cur_frame,
                                    double now_s) {
        const bool was_valid = valid;
        valid = false; // 严格单次消费
        if (!was_valid || item_name != target_name) {
            return std::nullopt;
        }
        if (now_s < captured_at_s || (now_s - captured_at_s) > kCardCacheMaxAgeS) {
            return std::nullopt;
        }
        const double mad = ShopVision::compute_card_crop_mean_abs_diff(
            frame_snapshot.view(), cur_frame, card.estimated_card_box);
        if (mad >= kCardCacheMaxMeanAbsDiff) {
            return std::nullopt;
        }
        return card;
    }
};

// #932 自动寻路到格连室内商店并通过对话选项安全打开商店界面（严禁误点出售/送礼/聊天/离开）。
bool try_auto_navigate_to_shop(TaskContext& ctx,
                               const ShopBulkBuyConfig& cfg,
                               Image& cur_frame,
                               std::vector<ShopTabDetection>& visible_tabs,
                               NetworkReconnectGuard& net_guard,
                               std::string& fatal_abort,
                               ShopBulkBuyResult& res) {
    const std::string npc_name = cfg.shop_npc_name.empty() ? "格连" : cfg.shop_npc_name;
    detail::emit_info(ctx, "未检测到商店界面，启动自动寻路前往「" + npc_name + "」商店");

    AutoNavigateConfig nav_cfg{};
    nav_cfg.target_name = npc_name;
    nav_cfg.target_type = "npc";
    nav_cfg.timeout_s = kAutoNavTimeoutS;
    nav_cfg.auto_open_map_track = true;
    const auto nav_res = run_auto_navigate(ctx, nav_cfg);
    if (ctx.should_stop()) {
        return false;
    }
    if (!nav_res.ok && !nav_res.arrived) {
        detail::emit_warn(ctx, "自动寻路前往「" + npc_name + "」未成功：" + nav_res.message);
    }

    const double dlg_deadline = ctx.clock->now_s() + kAutoNavDialogueTimeoutS;
    while (!ctx.should_stop() && ctx.clock->now_s() < dlg_deadline) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        cur_frame = std::move(cap.value);

        const auto nr = net_guard.check_throttled(ctx, cur_frame.view(), nullptr, 2.0, true, 8.0);
        if (nr.outcome != NetworkRecoveryOutcome::Ok) {
            if (nr.recovered()) {
                continue;
            }
            res.ok = false;
            res.error_code = nr.error_code;
            fatal_abort = nr.is_fatal() ? "network_fatal" : "manual_stop";
            res.stop_reason = fatal_abort;
            if (nr.is_fatal()) res.interrupt_reason = "network_fatal";
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        }

        if (has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs)) {
            detail::emit_ok(ctx, "已通过自动寻路成功打开「" + npc_name + "」商店");
            return true;
        }

        // 检查右侧对话选项（优先 Shop，其次 Submenu，严格跳过 Forbidden）
        const auto choices = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::goodbye_choices_roi(*ctx.mapper));
        std::optional<Point> shop_pt;
        std::optional<Point> submenu_pt;
        for (const auto& h : choices) {
            const auto kind = classify_shop_dialogue_choice(h.text);
            if (kind == ShopDialogueChoiceKind::Shop && !shop_pt.has_value()) {
                shop_pt = h.box.center();
            } else if (kind == ShopDialogueChoiceKind::Submenu && !submenu_pt.has_value()) {
                submenu_pt = h.box.center();
            }
        }
        if (shop_pt.has_value()) {
            (void)ctx.touch->click(shop_pt->x, shop_pt->y);
            ctx.clock->sleep_s(0.60);
            continue;
        }
        if (submenu_pt.has_value()) {
            (void)ctx.touch->click(submenu_pt->x, submenu_pt->y);
            ctx.clock->sleep_s(0.55);
            continue;
        }

        // 若处于对白气泡中，点击推进对白
        if (DialogueDetector::has_cream_bubble_body(cur_frame.view(), *ctx.mapper) ||
            (ctx.dialogue != nullptr && ctx.dialogue->detect(cur_frame.view(), *ctx.mapper).has_value())) {
            const Point adv = ShopVision::dialogue_advance_point(*ctx.mapper);
            (void)ctx.touch->click(adv.x, adv.y);
            ctx.clock->sleep_s(0.45);
            continue;
        }

        // 若在大世界且附近出现交互胶囊（如“交谈”/NPC名），点击交互按钮
        const Rect interact_roi = ctx.mapper->roi("interact_prompt");
        if (!interact_roi.empty()) {
            const auto ihits = detail::ocr_roi(ctx, cur_frame.view(), interact_roi);
            std::optional<Point> talk_pt;
            for (const auto& h : ihits) {
                if (h.text.find(npc_name) != std::string::npos ||
                    h.text.find("交谈") != std::string::npos ||
                    h.text.find("对话") != std::string::npos ||
                    h.text.find("商店") != std::string::npos) {
                    talk_pt = h.box.center();
                    break;
                }
            }
            if (talk_pt.has_value()) {
                (void)ctx.touch->click(talk_pt->x, talk_pt->y);
                ctx.clock->sleep_s(0.55);
                continue;
            }
        }

        ctx.clock->sleep_s(0.40);
    }

    if (auto cap = ctx.frames->capture(); cap.ok()) {
        cur_frame = std::move(cap.value);
        if (has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs)) {
            return true;
        }
    }
    return false;
}

// 确保切换到指定页签（带下划线核验，严禁漏切误买）。
bool ensure_shop_tab(TaskContext& ctx,
                     ShopTab target_tab,
                     Image& cur_frame,
                     std::vector<ShopTabDetection>& tabs_out) {
    if (target_tab == ShopTab::All) {
        const auto tab_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::tabs_bar_roi(*ctx.mapper));
        tabs_out = ShopVision::detect_tabs(cur_frame.view(), tab_hits, *ctx.mapper);
        return true;
    }
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        const auto tab_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::tabs_bar_roi(*ctx.mapper));
        tabs_out = ShopVision::detect_tabs(cur_frame.view(), tab_hits, *ctx.mapper);
        const ShopTabDetection* matched = nullptr;
        for (const auto& td : tabs_out) {
            if (td.tab == target_tab) {
                matched = &td;
                break;
            }
        }
        if (matched == nullptr) {
            return false;
        }
        if (matched->active) {
            return true;
        }
        const Point pt = matched->box.center();
        (void)ctx.touch->click(pt.x, pt.y);
        ctx.clock->sleep_s(0.55);
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        cur_frame = std::move(cap.value);
    }
    const auto tab_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::tabs_bar_roi(*ctx.mapper));
    tabs_out = ShopVision::detect_tabs(cur_frame.view(), tab_hits, *ctx.mapper);
    for (const auto& td : tabs_out) {
        if (td.tab == target_tab && td.active) return true;
    }
    return false;
}

void scroll_shop_grid(TaskContext& ctx, bool scroll_down) {
    const Rect groi = ShopVision::grid_roi(*ctx.mapper);
    const int sx = groi.x + groi.w / 2;
    const int y_low = groi.y + static_cast<int>(std::lround(groi.h * 0.78));
    const int y_high = groi.y + static_cast<int>(std::lround(groi.h * 0.24));
    if (scroll_down) {
        (void)ctx.touch->swipe(sx, y_low, sx, y_high, 320);
    } else {
        (void)ctx.touch->swipe(sx, y_high, sx, y_low, 320);
    }
    ctx.clock->sleep_s(0.45);
}

void scroll_shop_grid_to_top(TaskContext& ctx, Image& cur_frame, int max_swipes = 4) {
    Image prev_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper);
    for (int i = 0; i < max_swipes && !ctx.should_stop(); ++i) {
        scroll_shop_grid(ctx, /*scroll_down=*/false);
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return;
        cur_frame = std::move(cap.value);
        Image next_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper);
        if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
            break;
        }
        prev_sig = std::move(next_sig);
    }
}

std::optional<ShopCardHit> find_item_on_current_tab(TaskContext& ctx,
                                                    std::string_view item_name,
                                                    Image& cur_frame,
                                                    int& scroll_depth_out) {
    auto scan_once = [&]() -> std::optional<ShopCardHit> {
        const auto hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::grid_roi(*ctx.mapper));
        return ShopVision::find_item_card_in_ocr(cur_frame.view(), hits, item_name, *ctx.mapper);
    };

    if (auto hit = scan_once(); hit.has_value()) {
        return hit;
    }

    Image prev_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper);
    for (int step = 0; step < kMaxScrollStepsPerTab && !ctx.should_stop(); ++step) {
        scroll_shop_grid(ctx, /*scroll_down=*/true);
        ++scroll_depth_out;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return std::nullopt;
        cur_frame = std::move(cap.value);

        if (auto hit = scan_once(); hit.has_value()) {
            return hit;
        }
        Image next_sig = ShopVision::compute_grid_signature(cur_frame.view(), *ctx.mapper);
        if (ShopVision::is_same_grid_signature(prev_sig.view(), next_sig.view())) {
            break;
        }
        prev_sig = std::move(next_sig);
    }

    if (scroll_depth_out > 0 && !ctx.should_stop()) {
        scroll_shop_grid_to_top(ctx, cur_frame, std::min(scroll_depth_out + 1, kMaxScrollStepsPerTab));
        scroll_depth_out = 0;
        if (auto hit = scan_once(); hit.has_value()) {
            return hit;
        }
    }
    return std::nullopt;
}

// #1095 卡片缺失或瞬态变暗（售罄误判）时在当前视口复查最多 4 次（不额外翻页），避免奖励动画刚关闭导致误跳过。
std::optional<ShopCardHit> recheck_item_card(TaskContext& ctx,
                                             std::string_view item_name,
                                             std::optional<ShopCardHit> initial_hit,
                                             Image& cur_frame) {
    if (initial_hit.has_value() && !initial_hit->sold_out) {
        return initial_hit;
    }
    std::optional<ShopCardHit> latest = std::move(initial_hit);
    for (int retry = 0; retry < kCardRecheckRetries && !ctx.should_stop(); ++retry) {
        ctx.clock->sleep_s(kCardRecheckSleepS);
        auto cap = ctx.frames->capture();
        if (!cap.ok()) break;
        cur_frame = std::move(cap.value);
        const auto grid_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::grid_roi(*ctx.mapper));
        auto rescan = ShopVision::find_item_card_in_ocr(cur_frame.view(), grid_hits, item_name, *ctx.mapper);
        if (rescan.has_value() && !rescan->sold_out) {
            return rescan;
        }
        if (rescan.has_value()) {
            latest = std::move(rescan);
        }
    }
    return latest;
}

// #1095 当弹窗静默关闭且未见「获得物品」结算画面（且未在弹窗内被拒）时，
// 重新打开同一商品弹窗【仅核对持有量，严禁再次点击购买】：
// - 若遇到延迟出现的「获得物品」覆盖层，关闭它并确认成交；
// - 若连续两次读取到的持有量均精确等于 before_stock + expected_delta，安全取消弹窗并确认成交；
// - 其余一切情况 fail-closed，安全取消弹窗且不补买。
bool verify_missing_reward_by_inventory(TaskContext& ctx,
                                        std::string_view target_name,
                                        const ShopCardHit& card,
                                        std::optional<int> before_stock,
                                        int expected_delta,
                                        Image& cur_frame,
                                        NetworkReconnectGuard& net_guard,
                                        std::string& fatal_abort,
                                        ShopBulkBuyResult& res) {
    if (!before_stock.has_value() || expected_delta <= 0) {
        return false;
    }

    (void)ctx.touch->click(card.click_pt.x, card.click_pt.y);
    ctx.clock->sleep_s(0.35);

    const double deadline = ctx.clock->now_s() + kModalOpenTimeoutS;
    std::optional<ShopPurchaseModal> modal;
    Image modal_frame;
    bool delayed_reward = false;

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            fatal_abort = "capture_failed";
            res.message = "截屏失败: " + cap.error;
            return false;
        }
        Image chk = std::move(cap.value);
        if (is_reward_visible(ctx, chk.view())) {
            delayed_reward = true;
            cur_frame = std::move(chk);
            break;
        }
        if (auto m = ShopVision::detect_purchase_modal(chk.view(), *ctx.mapper); m.has_value()) {
            modal = m;
            modal_frame = std::move(chk);
            break;
        }
        if (ctx.clock->now_s() >= deadline) break;
        ctx.clock->sleep_s(0.20);
    }

    if (delayed_reward) {
        const auto nr = net_guard.check_throttled(ctx, cur_frame.view(), nullptr, 2.0, true, 8.0);
        if (nr.outcome != NetworkRecoveryOutcome::Ok && !nr.recovered()) {
            res.ok = false;
            res.error_code = nr.error_code;
            fatal_abort = nr.is_fatal() ? "network_fatal" : "manual_stop";
            res.stop_reason = fatal_abort;
            if (nr.is_fatal()) res.interrupt_reason = "network_fatal";
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        }
        const Point dismiss_pt = reward_blank_point(*ctx.mapper);
        (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
        ctx.clock->sleep_s(0.32);
        Image latest_frame;
        const auto gd = guard_post_reward_click(ctx, /*max_taps=*/4, /*allow_back_fallback=*/true, &latest_frame);
        if (!latest_frame.empty()) {
            cur_frame = std::move(latest_frame);
        }
        if (!ctx.should_stop() && !gd.cleared) {
            if (!gd.blocked_unsafe && !gd.limit_exceeded) {
                fatal_abort = "capture_failed";
                res.message = "截屏失败: " + gd.stop_reason;
            } else {
                fatal_abort = gd.blocked_unsafe ? "reward_popup_unsafe" : "reward_dismiss_timeout";
                if (gd.blocked_unsafe) {
                    res.message = gd.stop_reason;
                }
            }
            return false;
        }
        return true;
    }

    if (!modal.has_value()) {
        return false;
    }

    const int target_stock = *before_stock + expected_delta;
    int consecutive_matches = 0;
    bool modal_still_open = true;
    for (int read_idx = 0; read_idx < 2 && !ctx.should_stop(); ++read_idx) {
        if (read_idx > 0) {
            ctx.clock->sleep_s(0.18);
            auto cap2 = ctx.frames->capture();
            if (!cap2.ok()) {
                modal_still_open = false;
                break;
            }
            modal_frame = std::move(cap2.value);
            auto m2 = ShopVision::detect_purchase_modal(modal_frame.view(), *ctx.mapper);
            if (!m2.has_value()) {
                modal_still_open = false;
                break;
            }
            modal = m2;
        }
        const auto mhits = detail::ocr_roi(ctx, modal_frame.view(), modal->full_bbox);
        const auto val = ShopVision::validate_modal_ocr(modal_frame.view(), *modal, mhits, target_name, std::nullopt);
        // 即使金币不足导致 status==InsufficientCoins，只要商品名无误且持有量严格匹配，也可用于只读核对
        bool item_matches = (val.status == ShopModalCheckStatus::Valid);
        if (!item_matches && val.status != ShopModalCheckStatus::ItemNameMismatch &&
            val.status != ShopModalCheckStatus::HeaderMismatch &&
            val.status != ShopModalCheckStatus::ForbiddenPopup) {
            for (const auto& h : mhits) {
                if (shop_item_name_exact_matches(h.text, target_name)) {
                    item_matches = true;
                    break;
                }
            }
        }
        const auto after_stock = val.owned_stock.has_value()
                                     ? val.owned_stock
                                     : ShopVision::extract_modal_owned_stock(mhits, *modal);
        if (item_matches && after_stock.has_value() && *after_stock == target_stock) {
            ++consecutive_matches;
        } else {
            break;
        }
    }

    // 核对弹窗严格只读：仅当弹窗仍在屏幕时安全取消关闭，绝不点击购买！
    if (modal_still_open) {
        bool net_aborted = false;
        NetworkRecoveryResult net_res{};
        (void)cancel_modal_if_safe(ctx, modal_frame.view(), &net_guard, &net_aborted, &net_res);
        if (net_aborted) {
            res.ok = false;
            res.error_code = net_res.error_code;
            fatal_abort = net_res.is_fatal() ? "network_fatal" : "manual_stop";
            res.stop_reason = fatal_abort;
            if (net_res.is_fatal()) res.interrupt_reason = "network_fatal";
            res.message =
                net_res.error_code.empty() ? net_res.message : ("[" + net_res.error_code + "] " + net_res.message);
            return false;
        }
    }
    if (auto after_cap = ctx.frames->capture(); after_cap.ok()) {
        cur_frame = std::move(after_cap.value);
    }
    return consecutive_matches == 2;
}

std::vector<ShopTab> candidate_tabs_for_target(const ShopBuyItemTarget& target,
                                               const std::vector<ShopTabDetection>& visible_tabs) {
    if (target.tab != ShopTab::All) {
        return {target.tab};
    }
    std::vector<ShopTab> order;
    for (const auto& td : visible_tabs) {
        if (td.active) {
            order.push_back(td.tab);
            break;
        }
    }
    static constexpr std::array<ShopTab, 4> kDefaultOrder = {
        ShopTab::Groceries, ShopTab::Garden, ShopTab::Fashion, ShopTab::Memo,
    };
    for (ShopTab t : kDefaultOrder) {
        if (std::find(order.begin(), order.end(), t) == order.end()) {
            order.push_back(t);
        }
    }
    return order;
}

} // namespace

// ============================================================================
// ShopBulkBuyConfig
// ============================================================================

int ShopBulkBuyConfig::effective_loops() const {
    const int raw = use_custom_loops ? custom_loops : loops;
    return std::clamp(raw, 1, 999);
}

std::vector<ShopBuyItemTarget> ShopBulkBuyConfig::parse_items_spec(std::string_view raw) {
    std::vector<ShopBuyItemTarget> out;
    std::set<std::string> seen;
    const std::string trimmed = trim_ascii(raw);
    if (trimmed.empty()) {
        return out;
    }

    // 1. 兼容 JSON 数组格式：[{"name":"肉","tab":"groceries"}] 或 ["肉","水稻种子"]
    if (trimmed.front() == '[') {
        const auto parsed = parse_json(trimmed);
        if (parsed.ok() && parsed.value.is_array()) {
            for (const auto& elem : parsed.value.as_array()) {
                if (elem.is_string()) {
                    const std::string s = elem.as_string();
                    const auto colon = s.find(':');
                    if (colon != std::string::npos) {
                        const ShopTab t = parse_shop_tab(std::string_view(s).substr(0, colon));
                        push_unique_target(out, seen, t, std::string_view(s).substr(colon + 1));
                    } else {
                        push_unique_target(out, seen, ShopTab::All, s);
                    }
                } else if (elem.is_object()) {
                    const auto* n = elem.find("name");
                    if (n == nullptr || !n->is_string()) continue;
                    ShopTab t = ShopTab::All;
                    if (const auto* tv = elem.find("tab"); tv && tv->is_string()) {
                        t = parse_shop_tab(tv->as_string());
                    }
                    push_unique_target(out, seen, t, n->as_string());
                }
            }
            return out;
        }
    }

    // 2. 规范逗号/分号/换行分隔串：`groceries:肉,garden:水稻种子,自定义商品名`
    std::string normalized_delims;
    normalized_delims.reserve(trimmed.size());
    for (std::size_t i = 0; i < trimmed.size();) {
        const unsigned char c = static_cast<unsigned char>(trimmed[i]);
        // 中文全角逗号「，」(EF BC 8C)、顿号「、」(E3 80 81)、分号「；」(EF BC 9B)
        if (i + 2 < trimmed.size() &&
            ((c == 0xEFu && static_cast<unsigned char>(trimmed[i + 1]) == 0xBCu &&
              (static_cast<unsigned char>(trimmed[i + 2]) == 0x8Cu ||
               static_cast<unsigned char>(trimmed[i + 2]) == 0x9Bu)) ||
             (c == 0xE3u && static_cast<unsigned char>(trimmed[i + 1]) == 0x80u &&
              static_cast<unsigned char>(trimmed[i + 2]) == 0x81u))) {
            normalized_delims.push_back('\n');
            i += 3;
            continue;
        }
        if (c == ',' || c == ';' || c == '\r' || c == '\n') {
            normalized_delims.push_back('\n');
        } else {
            normalized_delims.push_back(trimmed[i]);
        }
        ++i;
    }

    std::size_t start = 0;
    while (start <= normalized_delims.size()) {
        const std::size_t end = normalized_delims.find('\n', start);
        const std::string_view token = (end == std::string::npos)
                                           ? std::string_view(normalized_delims).substr(start)
                                           : std::string_view(normalized_delims).substr(start, end - start);
        const std::string tok = trim_ascii(token);
        if (!tok.empty()) {
            std::size_t sep_pos = tok.find(':');
            std::size_t sep_len = 1;
            if (sep_pos == std::string::npos) {
                // 兼容中文全角冒号「：」(EF BC 9A)
                const std::size_t cn_colon = tok.find("\xEF\xBC\x9A");
                if (cn_colon != std::string::npos) {
                    sep_pos = cn_colon;
                    sep_len = 3;
                }
            }
            if (sep_pos != std::string::npos) {
                const std::string_view tab_sv(tok.data(), sep_pos);
                const std::string_view name_sv(tok.data() + sep_pos + sep_len, tok.size() - sep_pos - sep_len);
                const ShopTab t = parse_shop_tab(tab_sv);
                push_unique_target(out, seen, t, name_sv);
            } else {
                push_unique_target(out, seen, ShopTab::All, tok);
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}

ShopBulkBuyConfig ShopBulkBuyConfig::from_json(std::string_view json_text) {
    ShopBulkBuyConfig cfg{};
    cfg.items = default_grocery_items();
    if (json_text.empty()) return cfg;

    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;

    if (const auto* v = o.find("items_list"); v && v->is_string()) {
        cfg.items = parse_items_spec(v->as_string());
    }

    if (const auto* v = o.find("max_batch"); v && v->is_bool()) {
        cfg.max_batch = v->as_bool();
    }
    if (const auto* v = o.find("use_custom_loops"); v && v->is_bool()) {
        cfg.use_custom_loops = v->as_bool();
    }
    if (const auto* v = o.find("loops"); v) {
        if (v->is_number()) {
            cfg.loops = std::clamp(v->as_int(10), 1, 999);
        } else if (v->is_string()) {
            try {
                cfg.loops = std::clamp(std::stoi(v->as_string()), 1, 999);
            } catch (...) {}
        }
    }
    if (const auto* v = o.find("custom_loops"); v) {
        if (v->is_number()) {
            cfg.custom_loops = std::clamp(v->as_int(15), 1, 999);
        } else if (v->is_string()) {
            try {
                cfg.custom_loops = std::clamp(std::stoi(v->as_string()), 1, 999);
            } catch (...) {}
        }
    }
    if (const auto* v = o.find("auto_close"); v && v->is_bool()) {
        cfg.auto_close = v->as_bool();
    }
    if (const auto* v = o.find("auto_navigate"); v && v->is_bool()) {
        cfg.auto_navigate = v->as_bool();
    }
    if (const auto* v = o.find("shop_npc_name"); v && v->is_string()) {
        const std::string s = trim_ascii(v->as_string());
        if (!s.empty()) {
            cfg.shop_npc_name = s;
        }
    }
    return cfg;
}

// ============================================================================
// Safe 4-Step Shop Exit Chain
//   1. Close X (1219, 46) -> Glen farewell dialogue
//   2. Advance dialogue (640, 580) -> Glen 5-option menu
//   3. Click "下次再来……" (OCR or fallback (985, 386)) -> Glen closing line
//   4. Dismiss dialogue (640, 580) -> Confirm overworld HUD
// ============================================================================

ShopExitResult exit_shop_safely(TaskContext& ctx) {
    ShopExitResult out{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        out.stop_reason = "missing_dependencies";
        return out;
    }

    auto is_confirmed_overworld = [&](const ImageView& fv) -> bool {
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
            return true;
        }
        const auto hud_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("top_right_hud"));
        for (const auto& h : hud_hits) {
            if (h.text.find("活动中心") != std::string::npos ||
                h.text.find("足迹") != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    auto is_back_in_world = [&](const ImageView& fv) -> bool {
        if (is_confirmed_overworld(fv)) {
            return true;
        }
        if (ShopVision::detect_purchase_modal(fv, *ctx.mapper).has_value()) {
            return false;
        }
        if (has_shop_ui_visible(ctx, fv)) {
            return false;
        }
        if (DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper) ||
            (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value())) {
            return false;
        }
        const auto farewell_choices = detail::ocr_roi(ctx, fv, ShopVision::goodbye_choices_roi(*ctx.mapper));
        for (const auto& h : farewell_choices) {
            if (h.text.find("下次再来") != std::string::npos ||
                h.text.find("我想买") != std::string::npos ||
                h.text.find("我要卖") != std::string::npos) {
                return false;
            }
        }
        const auto dlg_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("dialogue_text"));
        for (const auto& h : dlg_hits) {
            if (h.text.find("格连") != std::string::npos ||
                h.text.find("再想想") != std::string::npos ||
                h.text.find("随时再来") != std::string::npos) {
                return false;
            }
        }
        return ctx.hud_probe == nullptr;
    };

    // 若弹窗残留，先非节流核验顶号/断线后再取消回到商店主界面。
    if (auto cap = ctx.frames->capture(); cap.ok()) {
        NetworkReconnectGuard exit_guard{};
        bool net_aborted = false;
        NetworkRecoveryResult net_res{};
        (void)cancel_modal_if_safe(ctx, cap.value.view(), &exit_guard, &net_aborted, &net_res);
        if (net_aborted) {
            out.stop_reason = net_res.is_fatal() ? "network_fatal" : "stopped";
            return out;
        }
    }

    // Step 1: 点击商店右上角关闭 X (1219, 46)
    const Point close_pt = ShopVision::shop_close_x_point(*ctx.mapper);
    (void)ctx.touch->click(close_pt.x, close_pt.y);
    ++out.steps_taken;
    ctx.clock->sleep_s(0.45);
    if (ctx.should_stop()) {
        out.stop_reason = "stopped";
        return out;
    }

    // Step 2: 推进格连告别对白 (640, 580)
    const Point adv_pt = ShopVision::dialogue_advance_point(*ctx.mapper);
    if (auto cap = ctx.frames->capture(); cap.ok()) {
        if (is_confirmed_overworld(cap.value.view())) {
            out.exited = true;
            return out;
        }
        // 若已在 5 选项菜单（直接看到「下次再来」），跳过本步推进直接去选告别。
        const auto choices = detail::ocr_roi(ctx, cap.value.view(), ShopVision::goodbye_choices_roi(*ctx.mapper));
        bool already_menu = false;
        for (const auto& h : choices) {
            if (h.text.find("下次再来") != std::string::npos) {
                already_menu = true;
                break;
            }
        }
        if (!already_menu) {
            (void)ctx.touch->click(adv_pt.x, adv_pt.y);
            ++out.steps_taken;
            ctx.clock->sleep_s(0.45);
        }
    }
    if (ctx.should_stop()) {
        out.stop_reason = "stopped";
        return out;
    }

    // Step 3: 点击「下次再来……」(OCR 精准定位或兜底 (985, 386))
    Point goodbye_pt = ShopVision::goodbye_option_point(*ctx.mapper);
    if (auto cap = ctx.frames->capture(); cap.ok()) {
        if (is_confirmed_overworld(cap.value.view())) {
            out.exited = true;
            return out;
        }
        const auto choices = detail::ocr_roi(ctx, cap.value.view(), ShopVision::goodbye_choices_roi(*ctx.mapper));
        for (const auto& h : choices) {
            if (h.text.find("下次再来") != std::string::npos) {
                goodbye_pt = h.box.center();
                break;
            }
        }
    }
    (void)ctx.touch->click(goodbye_pt.x, goodbye_pt.y);
    ++out.steps_taken;
    ctx.clock->sleep_s(0.45);
    if (ctx.should_stop()) {
        out.stop_reason = "stopped";
        return out;
    }

    // Step 4: 关闭格连结语并确认回到大世界 HUD
    for (int k = 0; k < 2 && !ctx.should_stop(); ++k) {
        (void)ctx.touch->click(adv_pt.x, adv_pt.y);
        ++out.steps_taken;
        ctx.clock->sleep_s(0.45);
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            out.stop_reason = "capture_failed";
            return out;
        }
        if (is_back_in_world(cap.value.view())) {
            out.exited = true;
            return out;
        }
    }

    out.stop_reason = "exit_not_confirmed";
    return out;
}

// ============================================================================
// run_shop_bulk_buy
// ============================================================================

ShopBulkBuyResult run_shop_bulk_buy(TaskContext& ctx, const ShopBulkBuyConfig& cfg) {
    ShopBulkBuyResult res{};
    res.loops = cfg.effective_loops();

    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.stop_reason = "missing_dependencies";
        res.message = "商店批量采购缺少必要运行依赖";
        return res;
    }
    if (ctx.ocr == nullptr) {
        res.ok = false;
        res.stop_reason = "ocr_unavailable";
        res.message = "移动端商店批量采购依赖 PP-OCR，但当前未初始化 OCR 引擎";
        return res;
    }
    if (cfg.items.empty()) {
        res.ok = true;
        res.stop_reason = "no_items_selected";
        res.message = "未配置任何待购买商品，商店批量采购安全结束";
        return res;
    }

    for (const auto& it : cfg.items) {
        res.item_deals[it.name] = 0;
    }

    std::string items_preview;
    for (std::size_t i = 0; i < cfg.items.size(); ++i) {
        if (i > 0) items_preview += "、";
        items_preview += cfg.items[i].name;
    }
    detail::emit_info(ctx, "商店批量采购启动：目标【" + items_preview + "】，每项最多 " +
                               std::to_string(res.loops) + " 轮（滑块拉满=" +
                               (cfg.max_batch ? "开" : "关") + "，买完退店=" +
                               (cfg.auto_close ? "开" : "关") + "）");

    auto cap0 = ctx.frames->capture();
    if (!cap0.ok()) {
        res.ok = false;
        res.stop_reason = "capture_failed";
        res.message = "截屏失败: " + cap0.error;
        return res;
    }
    Image cur_frame = std::move(cap0.value);
    NetworkReconnectGuard net_guard{};
    std::string fatal_abort;
    auto check_shop_net = [&](const ImageView& fv, bool require_visual_hint) -> int {
        const auto nr = require_visual_hint
                            ? net_guard.check_throttled(ctx, fv, nullptr, 2.0, true, 8.0)
                            : net_guard.check_and_recover(ctx, fv, nullptr, false);
        if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
        if (nr.recovered()) return 1;
        res.ok = false;
        res.error_code = nr.error_code;
        if (nr.is_fatal()) {
            fatal_abort = "network_fatal";
            res.stop_reason = "network_fatal";
            res.interrupt_reason = "network_fatal";
        } else {
            fatal_abort = "manual_stop";
            res.stop_reason = "manual_stop";
        }
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return -1;
    };

    // 1. 清理残留结算画面或未关闭弹窗（先过顶号/断线守卫，杜绝把顶号弹窗当普通弹窗误点取消/退出）
    for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
        if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/true); net_rc < 0) {
            return res;
        } else if (net_rc > 0) {
            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + next_cap.error;
                return res;
            }
            cur_frame = std::move(next_cap.value);
            continue;
        }
        if (is_reward_visible(ctx, cur_frame.view())) {
            const Point dismiss = reward_blank_point(*ctx.mapper);
            (void)ctx.touch->click(dismiss.x, dismiss.y);
            ctx.clock->sleep_s(0.45);
            const auto gd = guard_post_reward_click(ctx, /*max_taps=*/2, /*allow_back_fallback=*/true);
            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + next_cap.error;
                return res;
            }
            cur_frame = std::move(next_cap.value);
            if (gd.limit_exceeded || (gd.blocked_unsafe && is_reward_visible(ctx, cur_frame.view()))) {
                if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/false); net_rc < 0) {
                    return res;
                }
                res.ok = false;
                res.stop_reason = gd.blocked_unsafe ? "reward_popup_unsafe" : "reward_dismiss_timeout";
                res.message = gd.stop_reason;
                return res;
            }
            continue;
        }
        bool net_aborted = false;
        NetworkRecoveryResult net_res{};
        const bool cancelled =
            cancel_modal_if_safe(ctx, cur_frame.view(), &net_guard, &net_aborted, &net_res);
        if (net_aborted) {
            res.ok = false;
            res.error_code = net_res.error_code;
            if (net_res.is_fatal()) {
                fatal_abort = "network_fatal";
                res.stop_reason = "network_fatal";
                res.interrupt_reason = "network_fatal";
            } else {
                fatal_abort = "manual_stop";
                res.stop_reason = "manual_stop";
            }
            res.message =
                net_res.error_code.empty() ? net_res.message : ("[" + net_res.error_code + "] " + net_res.message);
            return res;
        }
        if (cancelled) {
            auto next_cap = ctx.frames->capture();
            if (!next_cap.ok()) {
                res.ok = false;
                res.stop_reason = "capture_failed";
                res.message = "截屏失败: " + next_cap.error;
                return res;
            }
            cur_frame = std::move(next_cap.value);
            continue;
        }
        break;
    }

    // 2. 确认已在商店界面（未见商店时补一次无视觉门控核验，防止顶号弹窗遮挡商店误报 shop_not_found；
    //    若开启 auto_navigate 且当前不在商店内，自动寻路至格连并打开商店）。
    std::vector<ShopTabDetection> visible_tabs;
    if (!has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs)) {
        if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/false); net_rc < 0) {
            return res;
        } else if (net_rc > 0) {
            if (auto rcap = ctx.frames->capture(); rcap.ok()) {
                cur_frame = std::move(rcap.value);
                visible_tabs.clear();
            }
        }
        if (!has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs)) {
            if (cfg.auto_navigate) {
                if (try_auto_navigate_to_shop(ctx, cfg, cur_frame, visible_tabs, net_guard, fatal_abort, res)) {
                    res.auto_navigated = true;
                } else if (!fatal_abort.empty()) {
                    return res;
                } else if (ctx.should_stop()) {
                    res.ok = false;
                    res.stop_reason = "manual_stop";
                    res.message = "商店自动寻路期间用户中止任务";
                    return res;
                }
            }
            if (!has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs)) {
                res.ok = false;
                res.stop_reason = "shop_not_found";
                res.message = cfg.auto_navigate
                                  ? "自动寻路后仍未检测到商店界面，请确认已解锁格连商店后重试"
                                  : "未检测到商店界面，请先打开格连商店后再启动商店批量采购";
                return res;
            }
        }
    }

    int current_scroll_depth = 0;
    ShopCardCache card_cache{};

    // 3. 逐个商品执行页签定位 + 多轮购买
    for (const auto& target : cfg.items) {
        if (ctx.should_stop() || !fatal_abort.empty()) break;
        if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/true); net_rc < 0) {
            break;
        }

        if (current_scroll_depth > 0) {
            scroll_shop_grid_to_top(ctx, cur_frame, std::min(current_scroll_depth + 1, kMaxScrollStepsPerTab));
            current_scroll_depth = 0;
        }

        const auto cand_tabs = candidate_tabs_for_target(target, visible_tabs);
        ShopTab located_tab = ShopTab::All;
        std::optional<ShopCardHit> first_card;

        for (ShopTab tab : cand_tabs) {
            if (ctx.should_stop()) break;
            if (!ensure_shop_tab(ctx, tab, cur_frame, visible_tabs)) {
                continue;
            }
            current_scroll_depth = 0;
            if (auto found = find_item_on_current_tab(ctx, target.name, cur_frame, current_scroll_depth);
                found.has_value()) {
                located_tab = tab;
                first_card = std::move(found);
                break;
            }
        }

        if (ctx.should_stop()) break;
        if (first_card.has_value() && first_card->sold_out) {
            first_card = recheck_item_card(ctx, target.name, std::move(first_card), cur_frame);
        }
        if (ctx.should_stop()) break;
        if (!first_card.has_value()) {
            res.skipped_not_found.push_back(target.name);
            detail::emit_warn(ctx, "商店中未识别到商品「" + target.name + "」，已跳过");
            continue;
        }
        if (first_card->sold_out) {
            res.skipped_sold_out.push_back(target.name);
            detail::emit_info(ctx, "商品「" + target.name + "」已售罄，已跳过");
            continue;
        }

        card_cache.clear();

        for (int round_idx = 1; round_idx <= res.loops && !ctx.should_stop() && fatal_abort.empty(); ++round_idx) {
            std::optional<ShopCardHit> card;
            if (round_idx == 1) {
                card = first_card;
            } else {
                auto rcap = ctx.frames->capture();
                if (!rcap.ok()) {
                    fatal_abort = "capture_failed";
                    res.message = "截屏失败: " + rcap.error;
                    break;
                }
                cur_frame = std::move(rcap.value);
                if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/true); net_rc < 0) {
                    break;
                }
                card = card_cache.take(target.name, cur_frame.view(), ctx.clock->now_s());
                if (!card.has_value()) {
                    if (located_tab != ShopTab::All) {
                        (void)ensure_shop_tab(ctx, located_tab, cur_frame, visible_tabs);
                    }
                    card = find_item_on_current_tab(ctx, target.name, cur_frame, current_scroll_depth);
                    if (!card.has_value() || card->sold_out) {
                        card = recheck_item_card(ctx, target.name, std::move(card), cur_frame);
                    }
                }
            }

            if (!card.has_value()) {
                detail::emit_warn(ctx, "第 " + std::to_string(round_idx) + " 轮未找到「" + target.name + "」，停止该商品");
                break;
            }
            if (card->sold_out) {
                res.skipped_sold_out.push_back(target.name);
                detail::emit_info(ctx, "商品「" + target.name + "」已售罄，切换下一项");
                break;
            }
            const ShopCardHit active_card = *card;

            // 读取当前金币余额，供弹窗总价安全比对。
            const auto coin_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::coin_balance_roi(*ctx.mapper));
            const auto coin_balance = ShopVision::extract_coin_balance(coin_hits);

            // 点击商品卡片中心打开购买弹窗
            (void)ctx.touch->click(card->click_pt.x, card->click_pt.y);
            ctx.clock->sleep_s(0.35);

            std::optional<ShopPurchaseModal> modal;
            Image modal_frame;
            const double open_deadline = ctx.clock->now_s() + kModalOpenTimeoutS;
            bool retried_open = false;
            bool skip_this_item = false;

            while (!ctx.should_stop()) {
                auto mcap = ctx.frames->capture();
                if (!mcap.ok()) {
                    fatal_abort = "capture_failed";
                    res.message = "截屏失败: " + mcap.error;
                    break;
                }
                Image chk = std::move(mcap.value);
                if (auto m = ShopVision::detect_purchase_modal(chk.view(), *ctx.mapper); m.has_value()) {
                    modal = m;
                    modal_frame = std::move(chk);
                    break;
                }
                if (const int net_rc = check_shop_net(chk.view(), /*require_visual_hint=*/true); net_rc < 0) {
                    break;
                }
                if (auto ucancel = ShopVision::detect_unexpected_dialog_cancel(chk.view(), *ctx.mapper);
                    ucancel.has_value()) {
                    // 即将点击非预期弹窗左侧按钮前必须走非节流复核，杜绝 2.0s 节流窗内误点顶号弹窗「退出游戏」。
                    if (const int net_rc = check_shop_net(chk.view(), /*require_visual_hint=*/false); net_rc < 0) {
                        break;
                    } else if (net_rc > 0) {
                        continue;
                    }
                    if (ucancel->x >= 0) {
                        (void)ctx.touch->click(ucancel->x, ucancel->y);
                        ctx.clock->sleep_s(0.35);
                    }
                    fatal_abort = "forbidden_modal";
                    detail::emit_warn(ctx, "点击「" + target.name + "」后出现非预期弹窗，已中止购买");
                    break;
                }
                const double now_m = ctx.clock->now_s();
                if (!retried_open && (open_deadline - now_m) <= 1.5) {
                    retried_open = true;
                    (void)ctx.touch->click(card->click_pt.x, card->click_pt.y);
                    ctx.clock->sleep_s(0.30);
                }
                if (now_m >= open_deadline) break;
                ctx.clock->sleep_s(0.20);
            }

            if (!fatal_abort.empty() || ctx.should_stop()) break;
            if (!modal.has_value()) {
                res.skipped_not_found.push_back(target.name);
                detail::emit_warn(ctx, "点击「" + target.name + "」后未弹出购买窗口，跳过该商品");
                break;
            }

            // 弹窗 OCR 全要素校验（购买物品 + 取消 + 购买 + 商品名 + 金币/禁词校验）
            const auto modal_hits = detail::ocr_roi(ctx, modal_frame.view(), modal->full_bbox);
            auto val = ShopVision::validate_modal_ocr(
                modal_frame.view(), *modal, modal_hits, target.name, coin_balance);

            if (val.status == ShopModalCheckStatus::InsufficientCoins) {
                (void)ctx.touch->click(val.resolved_cancel_xy.x, val.resolved_cancel_xy.y);
                ctx.clock->sleep_s(0.35);
                res.skipped_insufficient.push_back(target.name);
                detail::emit_warn(ctx, "购买「" + target.name + "」金币不足，已取消弹窗并跳过该商品");
                skip_this_item = true;
            } else if (val.status == ShopModalCheckStatus::ForbiddenPopup) {
                (void)ctx.touch->click(val.resolved_cancel_xy.x, val.resolved_cancel_xy.y);
                ctx.clock->sleep_s(0.35);
                fatal_abort = "forbidden_modal";
                detail::emit_err(ctx, "弹窗命中禁用付费/充值关键词，已取消弹窗并中止采购");
                break;
            } else if (val.status != ShopModalCheckStatus::Valid) {
                (void)ctx.touch->click(val.resolved_cancel_xy.x, val.resolved_cancel_xy.y);
                ctx.clock->sleep_s(0.35);
                detail::emit_warn(ctx, "商品「" + target.name + "」弹窗校验未通过（" + val.reason + "），已取消并跳过");
                skip_this_item = true;
            }
            if (skip_this_item) break;

            // 动态限购滑块拉满（171px 行程自适应各商品 5/10/20 独立上限，绝不写死 99；
            // 单件限购或仅余 1 份商品打开时 [+] 已呈置灰禁用态，无需拖滑块直接放行购买）。
            ShopPurchaseModal post_modal = *modal;
            Image post_slider_frame = modal_frame;
            const bool already_at_cap =
                ShopVision::is_slider_at_max(modal_frame.view(), *modal) ||
                (ShopVision::is_plus_button_disabled(modal_frame.view(), *modal) && val.buy_qty.value_or(1) <= 1);
            if (cfg.max_batch && !already_at_cap) {
                const double s = std::max(0.25, ctx.mapper->scale());
                const int drag_end_x = std::min(
                    modal->cream_bbox.right() - 8,
                    modal->slider_right_xy.x + static_cast<int>(std::lround(14.0 * s)));
                (void)ctx.touch->swipe(modal->slider_left_xy.x, modal->slider_left_xy.y,
                                       drag_end_x, modal->slider_right_xy.y, 220);
                ctx.clock->sleep_s(0.18);

                bool slider_ok = false;
                for (int attempt = 0; attempt < 3 && !ctx.should_stop(); ++attempt) {
                    if (attempt > 0) {
                        const Point fix_pt = (attempt == 1) ? post_modal.slider_right_xy : post_modal.plus_btn_xy;
                        (void)ctx.touch->click(fix_pt.x, fix_pt.y);
                        ctx.clock->sleep_s(0.15);
                    }
                    for (int poll = 0; poll < 3 && !ctx.should_stop(); ++poll) {
                        auto scap = ctx.frames->capture();
                        if (!scap.ok()) {
                            fatal_abort = "capture_failed";
                            res.message = "截屏失败: " + scap.error;
                            break;
                        }
                        post_slider_frame = std::move(scap.value);
                        auto pm = ShopVision::detect_purchase_modal(post_slider_frame.view(), *ctx.mapper);
                        if (pm.has_value()) {
                            post_modal = *pm;
                            if (ShopVision::is_slider_at_max(post_slider_frame.view(), post_modal) ||
                                ShopVision::is_plus_button_disabled(post_slider_frame.view(), post_modal)) {
                                slider_ok = true;
                                break;
                            }
                        }
                        ctx.clock->sleep_s(0.10);
                    }
                    if (slider_ok || !fatal_abort.empty()) break;
                }
                if (!fatal_abort.empty() || ctx.should_stop()) break;
                if (!slider_ok) {
                    if (const int net_rc = check_shop_net(post_slider_frame.view(), /*require_visual_hint=*/false);
                        net_rc < 0) {
                        break;
                    } else if (net_rc == 0) {
                        (void)cancel_modal_if_safe(ctx, post_slider_frame.view(), &net_guard);
                    }
                    detail::emit_warn(ctx, "「" + target.name + "」未能确认滑块拉满，已取消并跳过该商品");
                    break;
                }

                // 拉满后复核总价与金币余额，防止单份买得起但拉满买不起。
                const auto post_hits = detail::ocr_roi(ctx, post_slider_frame.view(), post_modal.full_bbox);
                val = ShopVision::validate_modal_ocr(
                    post_slider_frame.view(), post_modal, post_hits, target.name, coin_balance);
                if (val.status == ShopModalCheckStatus::InsufficientCoins) {
                    (void)ctx.touch->click(val.resolved_cancel_xy.x, val.resolved_cancel_xy.y);
                    ctx.clock->sleep_s(0.35);
                    res.skipped_insufficient.push_back(target.name);
                    detail::emit_warn(ctx, "「" + target.name + "」拉满后金币不足，已取消并跳过");
                    break;
                }
                if (val.status != ShopModalCheckStatus::Valid) {
                    (void)ctx.touch->click(val.resolved_cancel_xy.x, val.resolved_cancel_xy.y);
                    ctx.clock->sleep_s(0.35);
                    detail::emit_warn(ctx, "「" + target.name + "」拉满后复核失败（" + val.reason + "），已取消并跳过");
                    break;
                }
            }

            // 每轮仅点击「购买」一次，绝不连点，并等待「获得物品」结算画面确认成交。
            const std::optional<int> before_stock = val.owned_stock;
            const int expected_delta = val.buy_qty.value_or(cfg.max_batch ? 10 : 1);
            (void)ctx.touch->click(val.resolved_buy_xy.x, val.resolved_buy_xy.y);
            ctx.clock->sleep_s(0.25);

            const double buy_deadline = ctx.clock->now_s() + kBuySettleTimeoutS;
            std::optional<double> modal_closed_at;
            bool saw_reward = false;
            bool buy_rejected_in_modal = false;

            while (!ctx.should_stop()) {
                auto bcap = ctx.frames->capture();
                if (!bcap.ok()) {
                    fatal_abort = "capture_failed";
                    res.message = "截屏失败: " + bcap.error;
                    break;
                }
                Image chk = std::move(bcap.value);
                if (is_reward_visible(ctx, chk.view())) {
                    saw_reward = true;
                    break;
                }

                const double now_b = ctx.clock->now_s();
                if (auto still = ShopVision::detect_purchase_modal(chk.view(), *ctx.mapper); still.has_value()) {
                    const auto sh = detail::ocr_roi(ctx, chk.view(), still->full_bbox);
                    bool bad = ShopVision::has_red_insufficient_price(chk.view(), still->total_cost_roi);
                    for (const auto& h : sh) {
                        if (is_shop_insufficient_text(h.text) || is_shop_forbidden_modal_text(h.text)) {
                            bad = true;
                            break;
                        }
                    }
                    if (bad || now_b >= buy_deadline) {
                        (void)ctx.touch->click(still->cancel_xy.x, still->cancel_xy.y);
                        ctx.clock->sleep_s(0.35);
                        buy_rejected_in_modal = true;
                        break;
                    }
                } else {
                    if (const int net_rc = check_shop_net(chk.view(), /*require_visual_hint=*/true); net_rc < 0) {
                        break;
                    }
                    if (auto uc = ShopVision::detect_unexpected_dialog_cancel(chk.view(), *ctx.mapper);
                        uc.has_value()) {
                        // 点击购买发起服务端交易后最易触发顶号踢下线，点击左侧取消前必须非节流复核顶号/断线守卫。
                        if (const int net_rc = check_shop_net(chk.view(), /*require_visual_hint=*/false);
                            net_rc != 0) {
                            buy_rejected_in_modal = (net_rc > 0);
                            break;
                        }
                        if (uc->x >= 0) {
                            (void)ctx.touch->click(uc->x, uc->y);
                            ctx.clock->sleep_s(0.35);
                        }
                        buy_rejected_in_modal = true;
                        break;
                    }
                    if (!modal_closed_at.has_value()) {
                        modal_closed_at = now_b;
                    }
                    if (now_b >= buy_deadline || (now_b - *modal_closed_at) >= kRewardGraceAfterCloseS) {
                        break;
                    }
                }
                ctx.clock->sleep_s(0.18);
            }

            if (!fatal_abort.empty() || ctx.should_stop()) break;

            bool inventory_verified = false;
            if (!saw_reward && !buy_rejected_in_modal) {
                // #1095 弹窗静默关闭但未见结算覆盖层：只读复开弹窗用持有量增量核对是否已实际成交（严禁补买）。
                inventory_verified = verify_missing_reward_by_inventory(
                    ctx, target.name, active_card, before_stock, expected_delta,
                    cur_frame, net_guard, fatal_abort, res);
                if (!fatal_abort.empty() || ctx.should_stop()) break;
            }

            if (!saw_reward && !inventory_verified) {
                res.skipped_insufficient.push_back(target.name);
                detail::emit_warn(ctx, "商品「" + target.name + "」第 " + std::to_string(round_idx) +
                                           " 轮未确认成交（可能金币不足或达到限购），跳过该商品");
                break;
            }

            // 已确认成交！
            res.item_deals[target.name] += 1;
            ++res.total_deals;
            if (inventory_verified) {
                ++res.inventory_verified_deals;
                detail::emit_info(ctx, "商品「" + target.name + "」通过持有量增量核对确认已成交（+" +
                                           std::to_string(expected_delta) + "）");
            }

            // 仅在「获得物品」覆盖层可见时走统一防误触领奖守卫关闭（左侧空白 (160,540) + 「持有」自愈 + 返回键兜底）。
            if (saw_reward) {
                const Point dismiss_pt = reward_blank_point(*ctx.mapper);
                (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
                ctx.clock->sleep_s(0.32);
                Image latest_frame;
                const auto gd = guard_post_reward_click(ctx, /*max_taps=*/4, /*allow_back_fallback=*/true, &latest_frame);
                if (!latest_frame.empty()) {
                    cur_frame = std::move(latest_frame);
                }
                if (!ctx.should_stop() && !gd.cleared) {
                    if (!gd.blocked_unsafe && !gd.limit_exceeded) {
                        fatal_abort = "capture_failed";
                        res.message = "截屏失败: " + gd.stop_reason;
                        break;
                    }
                    if (!cur_frame.empty()) {
                        if (const int net_rc = check_shop_net(cur_frame.view(), /*require_visual_hint=*/false); net_rc < 0) {
                            break;
                        }
                    }
                    fatal_abort = gd.blocked_unsafe ? "reward_popup_unsafe" : "reward_dismiss_timeout";
                    if (gd.blocked_unsafe) {
                        res.message = gd.stop_reason;
                    } else {
                        detail::emit_warn(ctx, "关闭「获得物品」结算画面超时，安全停止");
                    }
                    break;
                }
            }
            // #1095 成交后把本轮卡片位置与最新结算后截图缓存供下一轮快速复核（单次消费，<=0.35s 且局部 MAD<2.0）
            if (!cur_frame.empty()) {
                card_cache.store(target.name, active_card, cur_frame, ctx.clock->now_s());
            }
            if (!fatal_abort.empty() || ctx.should_stop()) break;
            if (round_idx % 5 == 0 || round_idx == res.loops) {
                detail::emit_ok(ctx, "【" + target.name + "】已采购 " + std::to_string(round_idx) + "/" +
                                         std::to_string(res.loops) + " 轮");
            }
        }
    }

    // 4. 买完自动按 4 步退出链安全回大世界
    if (cfg.auto_close && !ctx.should_stop() && fatal_abort.empty()) {
        const auto ex = exit_shop_safely(ctx);
        res.exited_shop = ex.exited;
        res.exit_steps = ex.steps_taken;
        if (!ex.exited) {
            detail::emit_warn(ctx, "自动退出商店未确认回到大世界（" + ex.stop_reason + "）");
        }
    }

    if (ctx.should_stop() && fatal_abort.empty()) {
        fatal_abort = "manual_stop";
    }
    res.stop_reason = fatal_abort;
    if (!fatal_abort.empty()) {
        res.ok = false;
    }

    if (res.message.empty()) {
        std::string summary;
        for (std::size_t i = 0; i < cfg.items.size(); ++i) {
            if (i > 0) summary += "、";
            const auto& name = cfg.items[i].name;
            summary += name + "×" + std::to_string(res.item_deals[name]);
        }
        if (!fatal_abort.empty()) {
            res.message = "商店批量采购中止（" + fatal_abort + "）：" + summary +
                          "（共成交 " + std::to_string(res.total_deals) + " 次）";
        } else {
            res.message = "商店批量采购完成：" + summary +
                          "（共成交 " + std::to_string(res.total_deals) + " 次" +
                          (res.exited_shop ? "，已安全退店" : "") + "）";
        }
    }
    return res;
}

} // namespace petit
