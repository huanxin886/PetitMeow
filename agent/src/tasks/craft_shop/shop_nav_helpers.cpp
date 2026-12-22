#include "shop_nav_internal.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"
#include "../task_service_bundle.hpp"

namespace petit {

namespace {

constexpr int kCardRecheckRetries = 4;
constexpr double kCardRecheckSleepS = 0.22;
constexpr double kAutoNavTimeoutS = 90.0;
constexpr double kAutoNavDialogueTimeoutS = 35.0;

} // namespace

// ============================================================================
// ShopProfile
// ============================================================================

const ShopProfile& ShopProfile::defaults() {
    static const ShopProfile kDefaults{};
    return kDefaults;
}

ShopProfile ShopProfile::from_view(common::TaskProfileView view) {
    ShopProfile p{};
    p.tabs_bar_roi = view.read_rect720("tabs_bar_roi", 450, 76, 800, 76);
    p.header_roi = view.read_rect720("header_roi", 20, 15, 260, 68);
    p.coin_balance_roi = view.read_rect720("coin_balance_roi", 980, 16, 200, 62);
    p.grid_roi = view.read_rect720("grid_roi", 485, 138, 735, 580);
    p.goodbye_choices_roi = view.read_rect720("goodbye_choices_roi", 820, 95, 420, 425);
    p.goodbye_option_pt = view.read_point720("goodbye_option_pt", 985.0, 386.0);
    p.max_scroll_steps_per_tab = view.read_int("max_scroll_steps_per_tab", p.max_scroll_steps_per_tab, 0, 30);
    p.modal_open_timeout_s = view.read_double("modal_open_timeout_s", p.modal_open_timeout_s, 0.2, 30.0);
    p.buy_settle_timeout_s = view.read_double("buy_settle_timeout_s", p.buy_settle_timeout_s, 0.2, 60.0);
    p.reward_grace_after_close_s = view.read_double("reward_grace_after_close_s", p.reward_grace_after_close_s, 0.0, 30.0);
    p.sold_out_keywords = view.read_string_list("sold_out_keywords", p.sold_out_keywords, /*allow_empty=*/true);
    p.insufficient_keywords = view.read_string_list("insufficient_keywords", p.insufficient_keywords, /*allow_empty=*/true);
    p.shop_pay_supplement = view.read_string_list("shop_pay_supplement", p.shop_pay_supplement, /*allow_empty=*/true);
    p.reward_overlay_keywords = view.read_string_list("reward_overlay_keywords", p.reward_overlay_keywords, /*allow_empty=*/true);
    p.exit_overworld_keywords = view.read_string_list("exit_overworld_keywords", p.exit_overworld_keywords, /*allow_empty=*/true);
    p.exit_menu_keywords = view.read_string_list("exit_menu_keywords", p.exit_menu_keywords, /*allow_empty=*/true);
    p.exit_dialogue_keywords = view.read_string_list("exit_dialogue_keywords", p.exit_dialogue_keywords, /*allow_empty=*/true);
    return p;
}

ShopProfile ShopProfile::load(const ResourceResolver* resolver) {
    const auto profile = common::TaskProfile::load(resolver, "task_profiles/craft_shop.json");
    return from_view(profile.root().section("shop"));
}

// ============================================================================
// #932 对话选项分类与大世界 HUD 识别 + #1095 持有量提取与卡片局部帧差
// ============================================================================

ShopDialogueChoiceKind classify_shop_dialogue_choice(std::string_view raw) {
    const std::string n = normalize_shop_text(raw);
    if (n.empty()) return ShopDialogueChoiceKind::Other;

    // 严禁项优先于买东西/子菜单分支，防止"我想卖东西"/"下次再买"/"购买礼包"等短语误触。
    static constexpr std::array<std::string_view, 45> kForbidden = {
        "卖", "出售", "收购", "回收", "变卖", "售出", "卖掉", "换购", "回购", "交易", "寄售",
        "菜价", "菜市", "补签", "充值", "兑换", "付费", "续费", "订阅", "礼包", "商城",
        "抽卡", "许愿", "扭蛋", "删除", "丢弃", "分解", "销毁",
        "赠送", "送礼", "聊天", "聊聊", "闲聊", "没事", "再见", "回见",
        "离开", "取消", "先不", "晚点", "下次", "拍照", "搬家", "改造", "扩建",
    };
    for (const auto kw : kForbidden) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Forbidden;
        }
    }

    static constexpr std::array<std::string_view, 13> kShop = {
        "我想买东西", "买东西", "买点什么", "我想买点", "看看商品", "逛逛商店",
        "购买商品", "格连商店", "杂货商店", "杂货小物", "商店", "逛街", "购买",
    };
    for (const auto kw : kShop) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Shop;
        }
    }

    static constexpr std::array<std::string_view, 6> kSubmenu = {
        "找你有点事", "有点事找你", "有事找你", "找你有事", "有事想找你", "有点事",
    };
    for (const auto kw : kSubmenu) {
        if (n.find(kw) != std::string::npos) {
            return ShopDialogueChoiceKind::Submenu;
        }
    }

    return ShopDialogueChoiceKind::Other;
}

bool is_shop_overworld_hud_text(std::string_view raw) {
    const std::string n = normalize_shop_text(raw);
    if (n.empty()) return false;
    return n.find("活动中心") != std::string::npos ||
           n.find("络米足迹") != std::string::npos ||
           n.find("背包") != std::string::npos;
}

std::optional<int> ShopVision::extract_modal_owned_stock(const std::vector<OcrHit>& modal_ocr_hits,
                                                         const ShopPurchaseModal& modal) {
    if (modal.full_bbox.w <= 0 || modal.full_bbox.h <= 0) {
        return std::nullopt;
    }
    std::vector<int> matched_values;
    for (const auto& h : modal_ocr_hits) {
        if (h.score < 0.90) continue;
        const Point c = h.box.center();
        const double rx = static_cast<double>(c.x - modal.full_bbox.x) / static_cast<double>(modal.full_bbox.w);
        const double ry = static_cast<double>(c.y - modal.full_bbox.y) / static_cast<double>(modal.full_bbox.h);
        if (rx < 0.43 || rx > 0.61 || ry < 0.145 || ry > 0.228) {
            continue;
        }
        // 去除首尾空白后必须严格匹配 [0-9]{1,7}，严禁携带文字/符号误采。
        const std::string_view sv = common::trim_ascii_view(h.text);
        if (sv.empty() || sv.size() > 7) continue;
        bool all_digits = true;
        for (char ch : sv) {
            if (ch < '0' || ch > '9') {
                all_digits = false;
                break;
            }
        }
        if (!all_digits) continue;
        const auto parsed = common::parse_int(sv);
        if (!parsed.has_value()) continue;
        matched_values.push_back(*parsed);
    }
    if (matched_values.size() != 1) {
        return std::nullopt;
    }
    return matched_values.front();
}

double ShopVision::compute_card_crop_mean_abs_diff(const ImageView& frame_a,
                                                   const ImageView& frame_b,
                                                   const Rect& roi) {
    if (frame_a.empty() || frame_b.empty() ||
        frame_a.width() != frame_b.width() || frame_a.height() != frame_b.height() ||
        frame_a.channels() < 3 || frame_b.channels() < 3 || roi.empty()) {
        return 255.0;
    }
    return common::mean_absdiff_roi_bgr(frame_a, frame_b, roi, /*step=*/1, /*fallback=*/255.0);
}

// ============================================================================
// detail::shop 共享状态与自动寻路 / 卡片复查 / 库存核验
// ============================================================================

namespace detail::shop {

void ShopCardCache::store(std::string_view name, const ShopCardHit& hit, const Image& frame, double now_s) {
    item_name = std::string(name);
    card = hit;
    frame_snapshot = frame.clone();
    captured_at_s = now_s;
    valid = true;
}

void ShopCardCache::clear() {
    valid = false;
    item_name.clear();
    frame_snapshot = Image{};
}

std::optional<ShopCardHit> ShopCardCache::take(std::string_view target_name,
                                               const ImageView& cur_frame,
                                               double now_s) {
    const bool was_valid = valid;
    valid = false; // 严格单次消费
    if (!was_valid || item_name != target_name) {
        return std::nullopt;
    }
    if (now_s < captured_at_s || (now_s - captured_at_s) > kMaxAgeS) {
        return std::nullopt;
    }
    const double mad = ShopVision::compute_card_crop_mean_abs_diff(
        frame_snapshot.view(), cur_frame, card.estimated_card_box);
    if (mad >= kMaxMeanAbsDiff) {
        return std::nullopt;
    }
    return card;
}

bool cancel_modal_if_safe(TaskContext& ctx,
                          const ImageView& frame,
                          NetworkReconnectGuard* guard,
                          bool* out_net_aborted,
                          NetworkRecoveryResult* out_net_res) {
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

bool is_reward_visible(TaskContext& ctx, const ImageView& frame, const ShopProfile* profile) {
    const CookingDetector* cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
    if (ShopVision::is_reward_overlay(frame, *ctx.mapper, cook, nullptr, profile)) {
        return true;
    }
    if (ctx.ocr != nullptr) {
        const Rect roi = detail::map_720(*ctx.mapper, 260.0, 80.0, 760.0, 620.0);
        const auto hits = detail::ocr_roi(ctx, frame, roi);
        return ShopVision::is_reward_overlay(frame, *ctx.mapper, nullptr, &hits, profile);
    }
    return false;
}

bool has_shop_ui_visible(TaskContext& ctx,
                         const ImageView& frame,
                         std::vector<ShopTabDetection>* out_tabs,
                         const ShopProfile* profile) {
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
    const auto tab_hits = detail::ocr_roi(ctx, frame, ShopVision::tabs_bar_roi(*ctx.mapper, profile));
    for (const auto& h : tab_hits) {
        if (is_shop_overworld_hud_text(h.text)) {
            if (out_tabs != nullptr) out_tabs->clear();
            return false;
        }
    }
    const auto tabs = ShopVision::detect_tabs(frame, tab_hits, *ctx.mapper);
    if (out_tabs != nullptr) *out_tabs = tabs;
    if (!tabs.empty()) return true;
    const auto hdr_hits = detail::ocr_roi(ctx, frame, ShopVision::header_roi(*ctx.mapper, profile));
    for (const auto& h : hdr_hits) {
        if (h.text.find("商店") != std::string::npos || h.text.find("格连") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool try_auto_navigate_to_shop(TaskContext& ctx,
                               const ShopBulkBuyConfig& cfg,
                               Image& cur_frame,
                               std::vector<ShopTabDetection>& visible_tabs,
                               NetworkReconnectGuard& net_guard,
                               std::string& fatal_abort,
                               ShopBulkBuyResult& res,
                               const ShopProfile* profile) {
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

    detail::TaskServiceBundle bundle(ctx);
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.release_joystick_before_act = false;

    detail::FramePollOptions poll_opts{};
    poll_opts.timeout_s = kAutoNavDialogueTimeoutS;
    poll_opts.poll_interval_s = 0.40;
    poll_opts.check_network = true;
    poll_opts.network_interval_s = 2.0;
    poll_opts.network_require_visual_hint = true;
    poll_opts.network_unconditional_ocr_s = 8.0;
    poll_opts.net_guard_override = &net_guard;

    bool shop_opened = false;
    bool forbid_aborted = false;
    auto poll_res = detail::poll_frame_with_guards(
        bundle,
        poll_opts,
        [&](const Image& frame, perception::FramePerception& fp) -> detail::FramePollStep {
            const ImageView fv = frame.view();
            if (has_shop_ui_visible(ctx, fv, &visible_tabs, profile)) {
                detail::emit_ok(ctx, "已通过自动寻路成功打开「" + npc_name + "」商店");
                shop_opened = true;
                return detail::FramePollStep::Done;
            }

            // 检查右侧对话选项（优先 Shop，其次 Submenu，严格跳过 Forbidden）
            const auto choices = detail::ocr_roi(ctx, fv, ShopVision::goodbye_choices_roi(*ctx.mapper, profile));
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
                return detail::FramePollStep::ContinueImmediate;
            }
            if (submenu_pt.has_value()) {
                (void)ctx.touch->click(submenu_pt->x, submenu_pt->y);
                ctx.clock->sleep_s(0.55);
                return detail::FramePollStep::ContinueImmediate;
            }

            // 若处于对白气泡中，委托 L2 DialogueService 推进对白（带禁词与防回弹守卫）
            const auto& dp = bundle.dialogue().perceive(fp, bundle.sctx());
            if (dp.has_cream_bubble || dp.has_dialogue_hit) {
                const auto adv = bundle.dialogue().advance(bundle.sctx(), fp, dlg_policy);
                if (adv.verdict.is_blocked_forbid()) {
                    res.ok = false;
                    fatal_abort = "forbid_blocked";
                    res.stop_reason = fatal_abort;
                    res.message = "商店引导对话命中付费或退出高风险禁词，已安全中止";
                    forbid_aborted = true;
                    return detail::FramePollStep::Abort;
                }
                ctx.clock->sleep_s(adv.acted ? 0.45 : 0.25);
                return detail::FramePollStep::ContinueImmediate;
            }

            // 若在大世界且附近出现交互胶囊（如“交谈”/NPC名），点击交互按钮
            const Rect interact_roi = ctx.mapper->roi("interact_prompt");
            if (!interact_roi.empty()) {
                const auto ihits = detail::ocr_roi(ctx, fv, interact_roi);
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
                    return detail::FramePollStep::ContinueImmediate;
                }
            }
            return detail::FramePollStep::Continue;
        });

    if (!poll_res.last_frame.empty()) {
        cur_frame = std::move(poll_res.last_frame);
    }
    if (shop_opened) {
        return true;
    }
    if (forbid_aborted || poll_res.status == detail::FramePollStatus::CaptureFailed) {
        return false;
    }
    if (poll_res.status == detail::FramePollStatus::NetworkFatal ||
        (poll_res.status == detail::FramePollStatus::Stopped &&
         poll_res.network_result.outcome != NetworkRecoveryOutcome::Ok)) {
        const auto& nr = poll_res.network_result;
        res.ok = false;
        res.error_code = nr.error_code;
        fatal_abort = nr.is_fatal() ? "network_fatal" : "manual_stop";
        res.stop_reason = fatal_abort;
        if (nr.is_fatal()) res.interrupt_reason = "network_fatal";
        res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
        return false;
    }
    if (poll_res.status == detail::FramePollStatus::Stopped) {
        return false;
    }

    if (auto cap = ctx.frames->capture(); cap.ok()) {
        cur_frame = std::move(cap.value);
        if (has_shop_ui_visible(ctx, cur_frame.view(), &visible_tabs, profile)) {
            return true;
        }
    }
    return false;
}

std::optional<ShopCardHit> recheck_item_card(TaskContext& ctx,
                                             std::string_view item_name,
                                             std::optional<ShopCardHit> initial_hit,
                                             Image& cur_frame,
                                             const ShopProfile* profile) {
    if (initial_hit.has_value() && !initial_hit->sold_out) {
        return initial_hit;
    }
    std::optional<ShopCardHit> latest = std::move(initial_hit);
    for (int retry = 0; retry < kCardRecheckRetries && !ctx.should_stop(); ++retry) {
        ctx.clock->sleep_s(kCardRecheckSleepS);
        auto cap = ctx.frames->capture();
        if (!cap.ok()) break;
        cur_frame = std::move(cap.value);
        const auto grid_hits = detail::ocr_roi(ctx, cur_frame.view(), ShopVision::grid_roi(*ctx.mapper, profile));
        auto rescan = ShopVision::find_item_card_in_ocr(cur_frame.view(), grid_hits, item_name, *ctx.mapper, profile);
        if (rescan.has_value() && !rescan->sold_out) {
            return rescan;
        }
        if (rescan.has_value()) {
            latest = std::move(rescan);
        }
    }
    return latest;
}

bool verify_missing_reward_by_inventory(TaskContext& ctx,
                                        std::string_view target_name,
                                        const ShopCardHit& card,
                                        std::optional<int> before_stock,
                                        int expected_delta,
                                        Image& cur_frame,
                                        NetworkReconnectGuard& net_guard,
                                        std::string& fatal_abort,
                                        ShopBulkBuyResult& res,
                                        const ShopProfile* profile) {
    if (!before_stock.has_value() || expected_delta <= 0) {
        return false;
    }
    const ShopProfile& prof = (profile != nullptr) ? *profile : ShopProfile::defaults();

    (void)ctx.touch->click(card.click_pt.x, card.click_pt.y);
    ctx.clock->sleep_s(0.35);

    std::optional<ShopPurchaseModal> modal;
    Image modal_frame;
    bool delayed_reward = false;

    detail::TaskServiceBundle poll_bundle(ctx);
    detail::FramePollOptions modal_opts{};
    modal_opts.timeout_s = prof.modal_open_timeout_s;
    modal_opts.poll_interval_s = 0.20;
    auto m_poll = detail::poll_frame_with_guards(
        poll_bundle,
        modal_opts,
        [&](const Image& chk, perception::FramePerception&) -> bool {
            if (is_reward_visible(ctx, chk.view(), &prof)) {
                delayed_reward = true;
                return true;
            }
            if (auto m = ShopVision::detect_purchase_modal(chk.view(), *ctx.mapper); m.has_value()) {
                modal = m;
                return true;
            }
            return false;
        });
    if (m_poll.status == detail::FramePollStatus::CaptureFailed) {
        fatal_abort = "capture_failed";
        res.message = "截屏失败: " + m_poll.error;
        return false;
    }
    if (delayed_reward) {
        cur_frame = std::move(m_poll.last_frame);
    } else if (modal.has_value()) {
        modal_frame = std::move(m_poll.last_frame);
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
        const auto val = ShopVision::validate_modal_ocr(
            modal_frame.view(), *modal, mhits, target_name, std::nullopt, &prof);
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

} // namespace detail::shop
} // namespace petit
