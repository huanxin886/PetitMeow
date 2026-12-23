#include "routine_common.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/json_lite.hpp"

namespace petit::routine {

bool is_fp_header_frame(TaskContext& ctx, const ImageView& fv, const Rect& header_roi) {
    return detail::find_ocr_roi(ctx, fv, header_roi, {"足迹手册", "络米足迹", "常驻"}).has_value();
}

bool is_fp_daily_frame(TaskContext& ctx, const ImageView& fv, const Rect& daily_banner_roi) {
    return detail::find_ocr_roi(ctx, fv, daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
}

// 统一退出足迹手册并正向确认返回大世界 HUD（防误点主世界「背包」，仅命中 close_x 或确认仍在手册内才点关闭）。
bool close_footprints_to_world_hud(TaskContext& ctx,
                                   const std::function<bool(const ImageView&)>& in_fp,
                                   double poll_s,
                                   ClaimTaskResult* res) {
    auto is_world_hud = [&](const ImageView& fv) {
        return !in_fp(fv) && detail::is_main_world_hud(ctx, fv);
    };
    for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
        auto ec = ctx.frames->capture();
        if (!ec.ok() || ec.value.empty()) return false;
        const ImageView efv = ec.value.view();
        if (res != nullptr && is_world_hud(efv)) return true;
        if (res != nullptr && detail::is_phone_menu_open(ctx, efv)) {
            (void)detail::close_phone_menu(ctx);
            ctx.clock->sleep_s(poll_s);
            continue;
        }
        const int exit_pop = (res != nullptr)
                                 ? dismiss_reward_popup(ctx, *res, "络米足迹退出时", 2, false)
                                 : dismiss_reward_popup(ctx, 2, false);
        if (exit_pop < 0) return false;
        if (exit_pop > 0) {
            ctx.clock->sleep_s(poll_s);
            continue;
        }
        if (is_world_hud(efv)) return true;

        if (in_fp(efv)) {
            routine::click_close_x_or_fallback(ctx, efv, 0.78);
        } else if (ctx.vision != nullptr) {
            if (const auto close_pt = ctx.vision->claim.find_close_x(efv, *ctx.mapper, 0.78); close_pt.has_value()) {
                (void)ctx.touch->click(close_pt->x, close_pt->y);
            }
        }
        ctx.clock->sleep_s(poll_s);
    }
    if (!ctx.should_stop()) {
        if (auto fc_end = ctx.frames->capture(); fc_end.ok() && !fc_end.value.empty()) {
            return is_world_hud(fc_end.value.view());
        }
    }
    return false;
}

} // namespace petit::routine

namespace petit {

ClaimFootprintsConfig ClaimFootprintsConfig::from_json(std::string_view json_text) {
    ClaimFootprintsConfig cfg{};
    cfg.max_rounds = routine::parse_max_rounds(json_text, 40, 100);
    if (!json_text.empty()) {
        auto parsed = parse_json(json_text);
        if (parsed.ok() && parsed.value.is_object()) {
            if (const auto* v = parsed.value.find("daily_only"); v && v->is_bool()) {
                cfg.daily_only = v->as_bool();
            }
        }
    }
    return cfg;
}

// ---- PetitClaimFootprints（络米足迹手册：常驻 + 每日绕圈） ----
ClaimTaskResult run_claim_footprints(TaskContext& ctx, const ClaimFootprintsConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }

    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("claim_footprints");
    const double s = std::max(0.25, ctx.mapper->scale());
    const double poll_s = std::clamp(cfg.poll_interval_s, 0.2, 2.0);
    const int max_polls = std::clamp(cfg.max_page_polls, 2, 20);
    const Rect header_roi = sec.read_mapped_rect720(*ctx.mapper, "header_roi", 30, 15, 260, 75);
    const Rect top_tabs_roi = sec.read_mapped_rect720(*ctx.mapper, "top_tabs_roi", 25, 10, 495, 76);
    // 实机标定独立双页签紧缩 ROI：常驻 [242,6,38,38]、每日 [467,6,38,38]，避开选中态黄色胶囊底色串色。
    const Rect perm_tab_badge_roi = detail::map_720(*ctx.mapper, 242, 6, 38, 38);
    const Rect daily_tab_badge_roi = detail::map_720(*ctx.mapper, 467, 6, 38, 38);
    const Rect daily_banner_roi = sec.read_mapped_rect720(*ctx.mapper, "daily_banner_roi", 20, 92, 960, 198);
    const Rect left_behavior_roi = detail::map_720(*ctx.mapper, 130, 145, 235, 300);
    const Rect left_toast_roi = detail::map_720(*ctx.mapper, 0, 340, 320, 210);
    const Rect cards_roi = sec.read_mapped_rect720(*ctx.mapper, "cards_roi", 140, 100, 1030, 610);
    const Rect jump_up_roi = sec.read_mapped_rect720(*ctx.mapper, "jump_up_roi", 1130, 140, 125, 110);
    const Rect jump_down_roi = sec.read_mapped_rect720(*ctx.mapper, "jump_down_roi", 1130, 585, 125, 120);
    const Rect sidebar_roi = sec.read_mapped_rect720(*ctx.mapper, "sidebar_roi", 20, 68, 135, 640);
    const Point perm_tab_pt = sec.read_mapped_point720(*ctx.mapper, "perm_tab_pt", 155.0, 50.0);
    const Point daily_tab_pt = sec.read_mapped_point720(*ctx.mapper, "daily_tab_pt", 384.0, 50.0);
    const Point jump_down_pt = sec.read_mapped_point720(*ctx.mapper, "jump_down_pt", 1176.0, 638.0);
    const Point jump_up_pt = sec.read_mapped_point720(*ctx.mapper, "jump_up_pt", 1176.0, 185.0);
    const double badge_thr = sec.read_double("badge_thr", 0.56, 0.25, 0.99);
    const double sidebar_badge_thr = sec.read_double("sidebar_badge_thr", 0.62, 0.25, 0.99);
    const int max_jump_clicks = sec.read_int("max_jump_clicks", 6, 1, 30);
    const int daily_max_rounds = sec.read_int("daily_max_rounds", 8, 1, 30);
    const auto header_kws = sec.read_string_list("header_keywords", {"足迹手册", "络米足迹", "常驻"}, true);
    const auto daily_banner_kws = sec.read_string_list("daily_banner_keywords", {"每日足迹行为", "今日已走过星球"}, true);

    auto has_orange_gift_cue = [&](const ImageView& fv, const Rect& roi) -> bool {
        const ClaimVision* cv = ctx.vision ? &ctx.vision->claim : nullptr;
        return ClaimVision::has_footprints_tab_gift_badge(cv, fv, roi, s, badge_thr);
    };
    auto in_fp_header = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, header_roi, header_kws).has_value();
    };
    auto on_daily_page = [&](const ImageView& fv) {
        return routine::find_ocr_roi_vec(ctx, fv, daily_banner_roi, daily_banner_kws).has_value();
    };
    auto in_fp = [&](const ImageView& fv) { return in_fp_header(fv) || on_daily_page(fv); };
    auto has_left_reward_toast = [&](const ImageView& fv) -> bool {
        return ctx.ocr != nullptr && ClaimVision::is_footprints_reward_toast_texts(detail::ocr_roi(ctx, fv, left_toast_roi));
    };
    auto has_daily_pending_infusion_plus = [&](const ImageView& fv) -> bool {
        if (!ctx.ocr) return false;
        for (const auto& h : detail::ocr_roi(ctx, fv, left_behavior_roi)) {
            if (h.text.find('+') != std::string::npos) {
                for (char ch : h.text) {
                    if (ch >= '0' && ch <= '9') return true;
                }
            }
        }
        return false;
    };

    NetworkReconnectGuard net_guard{};
    auto init_frame = routine::capture_frame_checked(ctx, res, "络米足迹入口");
    if (!init_frame.has_value()) return res;
    Image cur_frame = std::move(*init_frame);

    for (int enter_try = 0; enter_try < 2 && !in_fp(cur_frame.view()); ++enter_try) {
        const double enter_t0 = ctx.clock->now_s();
        if (auto hud_hit = detail::find_ocr_roi(ctx, cur_frame.view(), ctx.mapper->roi("top_right_hud"), {"络米足迹"});
            hud_hit.has_value()) {
            detail::click_hit_or(ctx, hud_hit, hud_hit->box.center());
        } else if (detail::open_phone_menu(ctx)) {
            if (auto pc = ctx.frames->capture(); pc.ok()) {
                if (auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"络米足迹"});
                    app.has_value()) {
                    detail::click_hit_or(ctx, app, app->box.center());
                }
            }
        }
        bool entered = false;
        Image last_enter_frame;
        for (int poll = 0; poll < max_polls && !entered && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(poll_s);
            if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
                if (in_fp(c.value.view())) {
                    entered = true;
                    cur_frame = std::move(c.value);
                    detail::emit_info(ctx, "络米足迹手册已打开（等待 " +
                                               std::to_string(static_cast<int>(std::lround(
                                                   (ctx.clock->now_s() - enter_t0) * 1000.0))) +
                                               "ms）");
                } else {
                    last_enter_frame = std::move(c.value);
                }
            }
        }
        if (!entered) {
            if (!last_enter_frame.empty()) {
                const int net_rc = routine::check_network_result(ctx, net_guard, last_enter_frame.view(), res);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    auto nc = ctx.frames->capture();
                    if (!nc.ok()) { res.ok = false; return res; }
                    cur_frame = std::move(nc.value);
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能进入络米足迹手册（轮询 " + std::to_string(max_polls) + " 次仍未出现手册页）";
            return res;
        }
    }

    // 页面渲染就绪动态轮询（严禁固定盲等）：确认卡片区/页签/每日标语已渲染。
    {
        bool page_ready = false;
        const double ready_t0 = ctx.clock->now_s();
        for (int poll = 0; poll < max_polls && !page_ready && !ctx.should_stop(); ++poll) {
            if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                const ImageView rv = rc.value.view();
                page_ready = on_daily_page(rv) ||
                             !ClaimVision::find_footprints_yellow_cards(rv, cards_roi, s).empty() ||
                             detail::find_ocr_roi(ctx, rv, cards_roi, {"领取"}, /*exact=*/true).has_value() ||
                             detail::find_ocr_roi(ctx, rv, top_tabs_roi, {"常驻", "每日"}).has_value() ||
                             has_orange_gift_cue(rv, perm_tab_badge_roi) ||
                             has_orange_gift_cue(rv, daily_tab_badge_roi) ||
                             has_orange_gift_cue(rv, jump_down_roi) ||
                             has_orange_gift_cue(rv, jump_up_roi);
                if (page_ready) {
                    cur_frame = std::move(rc.value);
                    break;
                }
            }
            ctx.clock->sleep_s(poll_s);
        }
        if (!page_ready) {
            res.ok = false;
            res.message = "络米足迹手册页面未就绪（动态轮询超时）";
            return res;
        }
        detail::emit_info(ctx, "络米足迹手册页已就绪（等待 " +
                                   std::to_string(static_cast<int>(std::lround(
                                       (ctx.clock->now_s() - ready_t0) * 1000.0))) +
                                   "ms）");
    }

    // ---- 1. 常驻页签领奖闭环（仅在 !cfg.daily_only 时执行） ----
    if (!cfg.daily_only && !ctx.should_stop()) {
        bool perm_page_ready = !on_daily_page(cur_frame.view());
        if (!perm_page_ready) {
            auto perm = detail::find_ocr_roi(ctx, cur_frame.view(), top_tabs_roi, {"常驻"});
            detail::click_hit_or(ctx, perm, perm_tab_pt);
            for (int poll = 0; poll < max_polls && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(poll_s);
                auto pc = routine::capture_frame_checked(ctx, res, "络米足迹切换常驻页");
                if (!pc.has_value()) break;
                if (in_fp_header(pc->view()) && !on_daily_page(pc->view())) {
                    perm_page_ready = true;
                    cur_frame = std::move(*pc);
                    break;
                }
            }
        }

        if (perm_page_ready && res.ok) {
            int jump_clicks = 0;
            int stall_count = 0;
            Image last_jump_sig;
            std::vector<Point> visited_sidebar;
            const int max_rounds = std::clamp(cfg.max_rounds, 1, 40);
            for (int round = 0; round < max_rounds && !ctx.should_stop() && res.ok; ++round) {
                PETIT_OP_ROUND(ctx);
                PETIT_OP_SPAN(common::OpCategory::Action, "claim_footprints");
                auto fc = routine::capture_frame_checked(ctx, res, "络米足迹常驻页");
                if (!fc.has_value() || !in_fp(fc->view())) break;
                const ImageView fv = fc->view();

                const bool has_down = ClaimVision::has_orange_jump_arrow(fv, jump_down_roi, s) ||
                                      has_orange_gift_cue(fv, jump_down_roi);
                const bool has_up = ClaimVision::has_orange_jump_arrow(fv, jump_up_roi, s) ||
                                    has_orange_gift_cue(fv, jump_up_roi);
                const bool perm_badge_present =
                    has_orange_gift_cue(fv, perm_tab_badge_roi) || has_down || has_up ||
                    (ctx.vision != nullptr && !ctx.vision->claim.find_gift_badges(fv, sidebar_roi, s, sidebar_badge_thr).empty());

                std::optional<Point> claim_pt;
                std::optional<Rect> matched_card_rect;
                bool matched_yellow_card = false;
                const auto yellow_cards = ClaimVision::find_footprints_yellow_cards(fv, cards_roi, s);
                if (!yellow_cards.empty() && perm_badge_present) {
                    for (const auto& yc : yellow_cards) {
                        if (ctx.ocr != nullptr) {
                            bool blocked_done = false;
                            std::optional<Point> exact_btn;
                            for (const auto& h : detail::ocr_roi(ctx, fv, yc)) {
                                if (h.text.find("已领") != std::string::npos ||
                                    h.text.find("不可领") != std::string::npos ||
                                    h.text.find("已完成") != std::string::npos) {
                                    blocked_done = true;
                                    break;
                                }
                                if (ClaimVision::is_safe_claim_text(h.text)) exact_btn = h.box.center();
                            }
                            if (blocked_done) continue;
                            claim_pt = exact_btn.value_or(yc.center());
                        } else {
                            claim_pt = yc.center();
                        }
                        matched_card_rect = yc;
                        matched_yellow_card = true;
                        break;
                    }
                } else if (perm_badge_present && ctx.ocr != nullptr) {
                    if (auto claim_hit = detail::find_ocr_roi(ctx, fv, cards_roi, {"领取"}, /*exact=*/true);
                        claim_hit.has_value() && ClaimVision::is_safe_claim_text(claim_hit->text) &&
                        ClaimVision::has_yellow_claim_highlight_near(fv, claim_hit->box.center(), s)) {
                        claim_pt = claim_hit->box.center();
                    }
                }

                if (claim_pt.has_value()) {
                    const Point pt = *claim_pt;
                    const bool had_perm_badge_before = has_orange_gift_cue(fv, perm_tab_badge_roi);
                    const Image before_card_sig =
                        matched_card_rect.has_value() ? ClaimVision::header_signature(fv, *matched_card_rect) : Image{};
                    if (!ctx.touch->click(pt.x, pt.y)) break;

                    const int tol = std::max(18, static_cast<int>(std::lround(45.0 * s)));
                    auto yellow_card_still_present = [&](const ImageView& vfv) -> bool {
                        const Point ref = matched_card_rect.has_value() ? matched_card_rect->center() : pt;
                        for (const auto& yc : ClaimVision::find_footprints_yellow_cards(vfv, cards_roi, s)) {
                            const bool pt_inside =
                                pt.x >= yc.x && pt.x < yc.right() && pt.y >= yc.y && pt.y < yc.bottom();
                            if (pt_inside ||
                                std::hypot(static_cast<double>(yc.center().x - ref.x),
                                           static_cast<double>(yc.center().y - ref.y)) <= tol) {
                                return true;
                            }
                        }
                        return false;
                    };
                    auto claim_text_still_present = [&](const ImageView& vfv) -> bool {
                        if (!ctx.ocr) return false;
                        const int ttol = std::max(12, static_cast<int>(std::lround(28.0 * s)));
                        for (const auto& h : detail::ocr_roi(ctx, vfv, cards_roi)) {
                            if (ClaimVision::is_safe_claim_text(h.text) &&
                                std::abs(h.box.center().x - pt.x) <= ttol &&
                                std::abs(h.box.center().y - pt.y) <= ttol) {
                                return true;
                            }
                        }
                        return false;
                    };

                    bool verified = false;
                    bool left_fp = false;
                    for (int vpoll = 0; vpoll < 4 && !ctx.should_stop(); ++vpoll) {
                        ctx.clock->sleep_s(poll_s);
                        const int pop_now = routine::dismiss_reward_popup(
                            ctx, res, "络米足迹常驻领取后", 2, /*assume_clicked=*/(vpoll == 0));
                        if (pop_now < 0) break;
                        auto vc = routine::capture_frame_checked(ctx, res, "络米足迹常驻领后确认");
                        if (!vc.has_value()) break;
                        const ImageView vfv = vc->view();
                        if (!in_fp(vfv)) {
                            if (pop_now > 0) verified = true;
                            else left_fp = true;
                            break;
                        }
                        const bool card_gone =
                            matched_yellow_card ? !yellow_card_still_present(vfv) : !claim_text_still_present(vfv);
                        const bool card_changed =
                            matched_card_rect.has_value() && !before_card_sig.empty() &&
                            !ClaimVision::is_same_header(before_card_sig.view(),
                                                         ClaimVision::header_signature(vfv, *matched_card_rect).view());
                        const bool tab_cleared = had_perm_badge_before && !has_orange_gift_cue(vfv, perm_tab_badge_roi);
                        const bool state_changed =
                            card_gone || tab_cleared ||
                            (matched_yellow_card ? card_changed : !claim_text_still_present(vfv));
                        if (card_gone || (has_left_reward_toast(vfv) && state_changed)) {
                            verified = true;
                            break;
                        }
                    }
                    if (!res.ok) break;
                    if (left_fp && !verified) { res.claim_unverified = true; break; }
                    if (verified) {
                        ++res.claimed_count;
                        ++res.perm_claimed_count;
                        jump_clicks = 0;
                        stall_count = 0;
                        last_jump_sig = Image{};
                        visited_sidebar.clear();
                        auto vcap = routine::capture_frame_checked(ctx, res, "络米足迹常驻余量复核");
                        if (!vcap.has_value()) break;
                        const ImageView vfv = vcap->view();
                        const bool still_perm =
                            has_orange_gift_cue(vfv, perm_tab_badge_roi) ||
                            ClaimVision::has_orange_jump_arrow(vfv, jump_down_roi, s) ||
                            ClaimVision::has_orange_jump_arrow(vfv, jump_up_roi, s) ||
                            has_orange_gift_cue(vfv, jump_down_roi) || has_orange_gift_cue(vfv, jump_up_roi) ||
                            !ClaimVision::find_footprints_yellow_cards(vfv, cards_roi, s).empty();
                        if (!still_perm) break;
                        continue;
                    }
                    detail::emit_warn(ctx, "常驻成就点击领取后界面状态未变化，按未成功处理并重试保护");
                    if (++stall_count >= 2) { res.claim_unverified = true; break; }
                    continue;
                }

                // ② 快捷跳转：点击右下/右上橙色礼包跳转钮直达已达成成就卡。
                const Image cur_cards_sig = ClaimVision::header_signature(fv, cards_roi);
                const bool jump_stalled =
                    !last_jump_sig.empty() && ClaimVision::is_same_header(last_jump_sig.view(), cur_cards_sig.view());
                if ((has_down || has_up) && jump_clicks < max_jump_clicks && !jump_stalled) {
                    const Point p = has_down ? jump_down_pt : jump_up_pt;
                    last_jump_sig = cur_cards_sig.clone();
                    (void)ctx.touch->click(p.x, p.y);
                    ++jump_clicks;
                    ctx.clock->sleep_s(poll_s);
                    continue;
                }
                if (!has_orange_gift_cue(fv, perm_tab_badge_roi)) break;

                // ④ 切往未访问过的侧栏角标。
                bool clicked_tab = false;
                if (ctx.vision) {
                    auto badges = ctx.vision->claim.find_gift_badges(fv, sidebar_roi, s, sidebar_badge_thr);
                    const int sub_x = static_cast<int>(std::lround(ctx.mapper->safe_rect().x + 112.0 * s));
                    std::sort(badges.begin(), badges.end(), [&](const BadgeHit& a, const BadgeHit& b) {
                        const bool asub = a.center.x < sub_x;
                        const bool bsub = b.center.x < sub_x;
                        return (asub != bsub) ? (asub > bsub) : (a.center.y < b.center.y);
                    });
                    for (const auto& bh : badges) {
                        if (routine::point_in_tried(bh.center, visited_sidebar, 24.0 * s)) continue;
                        visited_sidebar.push_back(bh.center);
                        const Point click_pt{
                            std::max(static_cast<int>(std::lround(30.0 * s)),
                                     bh.center.x - static_cast<int>(std::lround(30.0 * s))),
                            std::min(static_cast<int>(std::lround(690.0 * s)),
                                     bh.center.y + static_cast<int>(std::lround(22.0 * s))),
                        };
                        (void)ctx.touch->click(click_pt.x, click_pt.y);
                        ++res.tabs_visited;
                        ctx.clock->sleep_s(poll_s);
                        auto ac = routine::capture_frame_checked(ctx, res, "络米足迹侧栏切换复核");
                        if (!ac.has_value()) break;
                        if (!ClaimVision::is_same_header(
                                cur_cards_sig.view(), ClaimVision::header_signature(ac->view(), cards_roi).view())) {
                            jump_clicks = 0;
                            last_jump_sig = Image{};
                            clicked_tab = true;
                            break;
                        }
                    }
                }
                if (!res.ok || !clicked_tab) break;
            }
        }
    }

    // ---- 2. 每日绕圈页签奖励（动态轮询 + 双重就绪确认 + 领后状态确认） ----
    if (res.ok && !ctx.should_stop()) {
        if (auto fc = routine::capture_frame_checked(ctx, res, "络米足迹每日页入口"); fc.has_value()) {
            const bool already_on_daily = on_daily_page(fc->view());
            const bool daily_has_badge =
                already_on_daily || cfg.daily_only || has_orange_gift_cue(fc->view(), daily_tab_badge_roi);
            if (daily_has_badge) {
                bool switched_daily = already_on_daily;
                Image prev_daily_frame = already_on_daily ? fc->clone() : Image{};
                if (!already_on_daily) {
                    auto daily_tab = detail::find_ocr_roi(ctx, fc->view(), top_tabs_roi, {"每日"});
                    detail::click_hit_or(ctx, daily_tab, daily_tab_pt);
                    for (int w = 0; w < max_polls && !ctx.should_stop(); ++w) {
                        ctx.clock->sleep_s(poll_s);
                        auto dchk = routine::capture_frame_checked(ctx, res, "络米足迹切换每日页");
                        if (!dchk.has_value()) break;
                        if (on_daily_page(dchk->view())) {
                            switched_daily = true;
                            prev_daily_frame = std::move(*dchk);
                            break;
                        }
                    }
                    if (res.ok && !switched_daily) {
                        detail::emit_warn(ctx, "「每日」页签动态轮询超时未就绪，本轮不盲点领奖");
                    }
                }

                if (res.ok && switched_daily && ctx.vision != nullptr) {
                    const Rect reward_roi = detail::map_720(*ctx.mapper, 830, 385, 425, 265);
                    bool daily_cap_failed = false;
                    std::string daily_cap_err;
                    auto wait_daily_double_confirmed = [&](Image& prev_ref,
                                                           Image& out_frame,
                                                           DailyRewardReadyStatus& out_ready) -> bool {
                        out_ready = {};
                        int quiet_no_reward_polls = 0;
                        for (int poll = 0; poll < max_polls && !ctx.should_stop(); ++poll) {
                            ctx.clock->sleep_s(poll_s);
                            auto cf = ctx.frames->capture();
                            if (!cf.ok() || cf.value.empty()) {
                                daily_cap_failed = true;
                                daily_cap_err = cf.error;
                                return false;
                            }
                            const ImageView fv = cf.value.view();
                            if (!on_daily_page(fv)) { prev_ref = Image{}; continue; }
                            const bool settled =
                                !prev_ref.empty() &&
                                ClaimVision::is_daily_footprints_settled(prev_ref.view(), fv, *ctx.mapper) &&
                                !has_daily_pending_infusion_plus(fv);
                            const DailyRewardReadyStatus ready =
                                ctx.vision->claim.inspect_daily_reward_ready(fv, reward_roi, s, badge_thr);
                            if (settled && ready.is_ready()) {
                                out_ready = ready;
                                out_frame = std::move(cf.value);
                                prev_ref = out_frame.clone();
                                return true;
                            }
                            const bool tab_badged = has_orange_gift_cue(fv, daily_tab_badge_roi);
                            if (!settled || tab_badged || ready.has_gift_badge || ready.has_yellow_bubble) {
                                quiet_no_reward_polls = 0;
                            } else if (++quiet_no_reward_polls >= 2) {
                                out_frame = std::move(cf.value);
                                prev_ref = out_frame.clone();
                                return false;
                            }
                            prev_ref = std::move(cf.value);
                        }
                        return false;
                    };

                    int stall_count = 0;
                    for (int r = 0; r < daily_max_rounds && !ctx.should_stop() && res.ok; ++r) {
                        Image settled_frame;
                        DailyRewardReadyStatus ready_before{};
                        if (!wait_daily_double_confirmed(prev_daily_frame, settled_frame, ready_before)) {
                            if (daily_cap_failed) routine::mark_capture_failed(res, "络米足迹每日页", daily_cap_err);
                            break;
                        }
                        const Point tp = *ready_before.click_point;
                        const bool had_daily_tab_badge =
                            has_orange_gift_cue(settled_frame.view(), daily_tab_badge_roi);
                        if (!ctx.touch->click(tp.x, tp.y)) break;

                        bool verified = false;
                        bool left_fp = false;
                        Image last_after_frame;
                        for (int vpoll = 0; vpoll < 4 && !ctx.should_stop(); ++vpoll) {
                            ctx.clock->sleep_s(poll_s);
                            const int pop_now = routine::dismiss_reward_popup(
                                ctx, res, "络米足迹每日领取后", 2, /*assume_clicked=*/(vpoll == 0));
                            if (pop_now < 0) break;
                            auto after_c = routine::capture_frame_checked(ctx, res, "络米足迹每日领后确认");
                            if (!after_c.has_value()) break;
                            const ImageView afv = after_c->view();
                            if (!in_fp(afv)) {
                                if (pop_now > 0) verified = true;
                                else left_fp = true;
                                break;
                            }
                            const DailyRewardReadyStatus after_st =
                                ctx.vision->claim.inspect_daily_reward_ready(afv, reward_roi, s, badge_thr);
                            const bool cleared = !after_st.has_gift_badge && !after_st.has_yellow_bubble;
                            const bool tab_cleared =
                                had_daily_tab_badge && !has_orange_gift_cue(afv, daily_tab_badge_roi);
                            const bool roi_changed =
                                common::mean_absdiff_roi_gray(settled_frame.view(), after_c->view(), reward_roi) >= 6.0;
                            if (cleared || tab_cleared ||
                                (has_left_reward_toast(afv) && (!after_st.is_ready() || roi_changed)) ||
                                (pop_now > 0 && !after_st.is_ready())) {
                                verified = true;
                                last_after_frame = std::move(*after_c);
                                break;
                            }
                            last_after_frame = std::move(*after_c);
                        }
                        if (!last_after_frame.empty()) prev_daily_frame = std::move(last_after_frame);
                        if (!res.ok) break;
                        if (left_fp && !verified) { res.claim_unverified = true; break; }
                        if (verified) {
                            ++res.claimed_count;
                            ++res.daily_claimed_count;
                            stall_count = 0;
                        } else {
                            detail::emit_warn(ctx, "每日足迹点击领取后礼盒角标与黄色状态未消失，按未成功处理");
                            if (++stall_count >= 2) { res.claim_unverified = true; break; }
                        }
                    }
                }
            }
        }
    }

    // ---- 3. 退出手册并正向确认返回大世界 HUD ----
    if (res.ok && !ctx.should_stop()) {
        (void)routine::dismiss_reward_popup(ctx, res, "络米足迹退出前", 2, /*assume_clicked=*/false);
    }
    if (res.ok && !ctx.should_stop()) {
        res.exited_to_hud = routine::close_footprints_to_world_hud(ctx, in_fp, poll_s, &res);
    }
    routine::finalize_claim_result(
        ctx, res, "络米足迹手册领取失败", "络米足迹手册领取完成", "络米足迹点击领取未确认状态变更");
    return res;
}

} // namespace petit
