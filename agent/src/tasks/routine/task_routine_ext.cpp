#include "petit/task_routine_ext.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/json/json_extract.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/services/overlay_guard.hpp"
#include "routine_common.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

bool is_frame_or_hits_blocked_by_payment_or_exit(TaskContext& ctx,
                                                 std::string_view subtask_id,
                                                 const ImageView& frame,
                                                 const std::vector<OcrHit>& hits) {
    if (ctx.mapper != nullptr && !frame.empty()) {
        services::ServiceContext sctx = detail::make_service_context(ctx);
        services::GuardPolicy policy = services::GuardPolicy::standard();
        policy.release_joystick_before_act = false;
        perception::FramePerception fp;
        fp.reset_for_frame(frame, 1);
        services::OverlayEvalOptions opts{};
        opts.check_network_modal = false;
        opts.check_incoming_call = false;
        opts.check_friend_summary = false;
        services::OverlayGuard guard{};
        const double now_s = ctx.clock ? ctx.clock->now_s() : 0.0;
        const auto v = guard.evaluate_overlay(fp, sctx, policy, now_s, opts);
        if (v.kind == services::OverlayKind::PaymentRiskBlocked ||
            v.kind == services::OverlayKind::NetworkFatalRisk) {
            detail::emit_warn(ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 扩展日常[" + std::string(subtask_id) +
                                       "]命中付费/战令/退出风险弹窗，已零点击阻断");
            return true;
        }
    }
    const auto texts = perception::extract_ocr_texts(hits);
    if (!routine::is_popup_texts_payment_or_exit_safe(texts)) {
        detail::emit_warn(ctx, "[GUARD_PAYMENT_RISK_BLOCKED] 扩展日常[" + std::string(subtask_id) +
                                   "]命中付费/战令/退出风险弹窗，已零点击阻断");
        return true;
    }
    return false;
}

bool is_completed_today_hits(const std::vector<OcrHit>& hits) {
    return perception::find_ocr_any(hits, {"今日已完成", "今日已达上限", "已达上限", "Completed today"})
        .has_value();
}

/// 在全屏交互区识别并点击目标按钮，最多重复 max_clicks 次；点击前强制校验防付费护栏与断网守卫。
int tap_ocr_action_loop(TaskContext& ctx,
                        NetworkReconnectGuard& net_guard,
                        ExtendedDailyResult& res,
                        bool& out_network_aborted,
                        std::string_view subtask_id,
                        std::initializer_list<std::string_view> keywords,
                        int max_clicks,
                        bool skip_completed_today,
                        std::initializer_list<std::string_view> required_context = {}) {
    int clicks = 0;
    const Rect action_roi = detail::map_720(*ctx.mapper, 80, 60, 1120, 620);
    for (int i = 0; i < max_clicks; ++i) {
        if (ctx.should_stop()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (const int net_rc = routine::check_network_result(
                ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
            net_rc < 0) {
            out_network_aborted = true;
            break;
        } else if (net_rc > 0) {
            --i;
            continue;
        }

        const auto hits = detail::ocr_roi(ctx, fv, action_roi);
        if (is_frame_or_hits_blocked_by_payment_or_exit(ctx, subtask_id, fv, hits)) {
            break;
        }
        if (required_context.size() > 0 && !perception::find_ocr_any(hits, required_context).has_value()) {
            PETIT_DBG_LOG(ctx, "[DAILY_EXT] context_miss subtask=" + std::string(subtask_id));
            break;
        }
        if (skip_completed_today && is_completed_today_hits(hits)) {
            detail::emit_info(ctx, "扩展日常[" + std::string(subtask_id) + "]检测到今日已完成，安全跳过");
            break;
        }

        const auto hit = perception::find_ocr_any(hits, keywords);
        if (!hit.has_value() || hit->box.empty()) break;

        const Point pt = hit->box.center();
        if (!ctx.touch->click(pt.x, pt.y)) break;
        ++clicks;
        PETIT_DBG_LOG(ctx, "[DAILY_EXT] tap subtask=" + std::string(subtask_id) + " clicks=" +
                               std::to_string(clicks) + " pt=(" + std::to_string(pt.x) + "," +
                               std::to_string(pt.y) + ")");
        ctx.clock->sleep_s(0.35);
    }
    return clicks;
}

bool execute_single_subtask(TaskContext& ctx,
                            NetworkReconnectGuard& net_guard,
                            ExtendedDailyResult& res,
                            bool& out_network_aborted,
                            const ExtendedDailyConfig& cfg,
                            const std::string& id) {
    if (id == "star_anchor_limit") {
        const int cap = clamp_star_anchor_buy_count(cfg.star_anchor_limit, 0, 10);
        if (cap <= 0) return false;
        // 严禁裸匹配「购买」「Buy」：必须先命中星锚页面上下文且通过完整防付费护栏。
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"兑换星锚", "领取星锚", "星锚"}, cap,
                                   cfg.skip_completed_today, {"星锚"}) > 0;
    }
    if (id == "yunguo_commission") {
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"云果委托", "提交订单", "交付", "领取奖励"},
                                   cfg.yunguo_max_orders, cfg.skip_completed_today) > 0;
    }
    if (id == "crop_market_compare") {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return false;
        const ImageView fv = cap.value.view();
        if (const int net_rc = routine::check_network_result(
                ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
            net_rc < 0) {
            out_network_aborted = true;
            return false;
        } else if (net_rc > 0) {
            cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) return false;
        }
        const Rect market_roi = detail::map_720(*ctx.mapper, 120, 80, 1040, 560);
        const auto hits = detail::ocr_roi(ctx, cap.value.view(), market_roi);
        if (is_frame_or_hits_blocked_by_payment_or_exit(ctx, id, cap.value.view(), hits)) {
            return false;
        }
        if (cfg.skip_completed_today && is_completed_today_hits(hits)) {
            return false;
        }
        const auto high_hit = perception::find_ocr_any(hits, {"高价收购", "溢价", "今日高价", "全部出售"});
        if (!high_hit.has_value() || high_hit->box.empty()) return false;
        const Point pt = high_hit->box.center();
        if (!ctx.touch->click(pt.x, pt.y)) return false;
        PETIT_DBG_LOG(ctx, "[DAILY_EXT] crop_market_click pt=(" + std::to_string(pt.x) + "," +
                               std::to_string(pt.y) + ")");
        ctx.clock->sleep_s(0.35);
        return true;
    }
    if (id == "photo_78") {
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"七八照相", "小角落", "下一个", "浏览"},
                                   cfg.photo_78_browse_count, cfg.skip_completed_today) > 0;
    }
    if (id == "rebel_stone") {
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"反叛石", "采集", "收集"}, 1,
                                   cfg.skip_completed_today) > 0;
    }
    if (id == "npc_gift") {
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"赠礼", "赠送", "送礼"}, 1,
                                   cfg.skip_completed_today) > 0;
    }
    if (id == "luca_tree") {
        return tap_ocr_action_loop(ctx, net_guard, res, out_network_aborted, id,
                                   {"露卡树", "浇水", "收获", "互动"}, 1,
                                   cfg.skip_completed_today) > 0;
    }
    return false;
}

} // namespace

ExtendedDailyConfig ExtendedDailyConfig::from_json(std::string_view json) {
    ExtendedDailyConfig cfg;
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    cfg.star_anchor_enabled = common::json_bool(obj, "star_anchor_enabled", cfg.star_anchor_enabled);
    cfg.star_anchor_limit = std::clamp(
        common::json_int(obj, "star_anchor_limit", cfg.star_anchor_limit), 0, 10);
    if (cfg.star_anchor_limit > 0 && !obj.contains("star_anchor_enabled")) {
        cfg.star_anchor_enabled = true;
    }

    cfg.yunguo_commission_enabled = common::json_bool(obj, "yunguo_commission_enabled", cfg.yunguo_commission_enabled);
    cfg.yunguo_max_orders = std::clamp(
        common::json_int(obj, "yunguo_max_orders", cfg.yunguo_max_orders), 1, 5);

    cfg.crop_market_enabled = common::json_bool(obj, "crop_market_enabled", cfg.crop_market_enabled);
    cfg.crop_market_min_ratio = std::clamp(
        common::json_int(obj, "crop_market_min_ratio", cfg.crop_market_min_ratio), 100, 500);

    cfg.photo_78_enabled = common::json_bool(obj, "photo_78_enabled", cfg.photo_78_enabled);
    cfg.photo_78_browse_count = std::clamp(
        common::json_int(obj, "photo_78_browse_count", cfg.photo_78_browse_count), 1, 20);

    cfg.rebel_stone_enabled = common::json_bool(obj, "rebel_stone_enabled", cfg.rebel_stone_enabled);
    cfg.npc_gift_enabled = common::json_bool(obj, "npc_gift_enabled", cfg.npc_gift_enabled);
    cfg.luca_tree_enabled = common::json_bool(obj, "luca_tree_enabled", cfg.luca_tree_enabled);
    cfg.skip_completed_today = common::json_bool(obj, "skip_completed_today", cfg.skip_completed_today);
    return cfg;
}

bool ExtendedDailyConfig::any_enabled() const noexcept {
    return (star_anchor_enabled && star_anchor_limit > 0) ||
           yunguo_commission_enabled ||
           crop_market_enabled ||
           photo_78_enabled ||
           rebel_stone_enabled ||
           npc_gift_enabled ||
           luca_tree_enabled;
}

int compute_crop_price_ratio_pct(int base_price, int market_price) noexcept {
    if (base_price <= 0 || market_price <= 0) return 0;
    const std::int64_t scaled = static_cast<std::int64_t>(market_price) * 100;
    return static_cast<int>(scaled / static_cast<std::int64_t>(base_price));
}

bool should_sell_crop(const CropMarketQuote& quote, int min_ratio_pct) noexcept {
    if (quote.base_price <= 0 || quote.market_price <= 0) return false;
    const int clamped_threshold = std::clamp(min_ratio_pct, 100, 500);
    return compute_crop_price_ratio_pct(quote.base_price, quote.market_price) >= clamped_threshold;
}

int clamp_star_anchor_buy_count(int requested_limit, int owned_today, int max_daily_cap) noexcept {
    if (requested_limit <= 0 || max_daily_cap <= 0) return 0;
    const int safe_owned = std::max(0, owned_today);
    const int effective_cap = std::min(requested_limit, max_daily_cap);
    return std::max(0, effective_cap - safe_owned);
}

std::vector<std::string> resolve_enabled_subtasks(const ExtendedDailyConfig& cfg) {
    std::vector<std::string> ids;
    if (cfg.star_anchor_enabled && cfg.star_anchor_limit > 0) ids.emplace_back("star_anchor_limit");
    if (cfg.yunguo_commission_enabled) ids.emplace_back("yunguo_commission");
    if (cfg.crop_market_enabled) ids.emplace_back("crop_market_compare");
    if (cfg.photo_78_enabled) ids.emplace_back("photo_78");
    if (cfg.rebel_stone_enabled) ids.emplace_back("rebel_stone");
    if (cfg.npc_gift_enabled) ids.emplace_back("npc_gift");
    if (cfg.luca_tree_enabled) ids.emplace_back("luca_tree");
    return ids;
}

ExtendedDailyResult run_extended_daily(TaskContext& ctx, const ExtendedDailyConfig& cfg) {
    ExtendedDailyResult res;
    const auto planned = resolve_enabled_subtasks(cfg);
    res.subtasks_planned = static_cast<int>(planned.size());

    if (planned.empty()) {
        res.ok = true;
        res.message = "扩展日常未启用任何子项（默认全部关闭），已安全跳过";
        detail::emit_info(ctx, res.message);
        return res;
    }

    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
        return res;
    }

    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.ocr) {
        res.subtasks_skipped = res.subtasks_planned;
        res.ok = true;
        res.message = "扩展日常缺少运行时截图/OCR/触控句柄，已安全跳过 " +
                      std::to_string(res.subtasks_skipped) + " 项";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    NetworkReconnectGuard net_guard{};
    bool network_aborted = false;
    for (const auto& id : planned) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "routine_ext");
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
            return res;
        }
        if (execute_single_subtask(ctx, net_guard, res, network_aborted, cfg, id)) {
            ++res.subtasks_executed;
            res.executed_ids.push_back(id);
            detail::emit_info(ctx, "扩展日常子项[" + id + "]已完成界面交互");
        } else if (network_aborted) {
            return res;
        } else {
            ++res.subtasks_skipped;
            detail::emit_info(ctx, "扩展日常子项[" + id + "]未命中界面入口或今日已完成，已跳过");
        }
    }
    res.ok = true;
    res.message = "扩展日常完成：执行 " + std::to_string(res.subtasks_executed) +
                  " 项，跳过 " + std::to_string(res.subtasks_skipped) + " 项";
    return res;
}

} // namespace petit
