#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "petit/dialogue_detector.hpp"
#include "petit/json_lite.hpp"
#include "petit/network_recovery.hpp"

namespace petit {

namespace {

// 统一记录日常循环截屏失败状态，防止循环内 break 后沿用 ClaimTaskResult::ok 默认 true 假报成功。
void mark_routine_capture_failed(ClaimTaskResult& res, std::string_view stage, std::string_view err) {
    res.ok = false;
    res.message = std::string(stage) + "截屏失败" + (err.empty() ? std::string{} : (": " + std::string(err)));
}

// 统一关闭日常领奖弹窗并处理风险阻断/自愈超限：
// - assume_clicked=true：刚点击领取按钮/礼盒后调用，首轮即启用限定 ROI「持有」物品详情自愈；
// - 遇到付费风险弹窗或关闭/自愈超限时写明 res.ok=false 与 res.message 并返回 -1，由调用方立即中止且禁止计入领取成功。
int dismiss_routine_reward_popup(TaskContext& ctx,
                                 ClaimTaskResult& res,
                                 std::string_view stage,
                                 int max_taps = 4,
                                 bool assume_clicked = false) {
    const RewardPopupGuardResult gd = assume_clicked
                                          ? guard_post_reward_click(ctx, max_taps, /*allow_back_fallback=*/true)
                                          : guard_dismiss_reward_popup(ctx, max_taps, /*allow_back_fallback=*/true);
    const int dismissed = gd.dismissed_clicks + gd.back_fallbacks;
    res.popups_dismissed += dismissed;
    if (gd.blocked_unsafe || gd.limit_exceeded) {
        res.ok = false;
        res.message = std::string(stage) + "清弹窗异常" +
                      (gd.stop_reason.empty() ? std::string{} : (": " + gd.stop_reason));
        return -1;
    }
    return dismissed;
}

bool click_target_checked(TaskContext& ctx, const std::optional<OcrHit>& hit, const Point& fallback) {
    if (!ctx.touch || ctx.should_stop()) return false;
    const Point pt = (hit.has_value() && !hit->box.empty()) ? hit->box.center() : fallback;
    return ctx.touch->click(pt.x, pt.y);
}

bool has_reward_popup_overlay(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const auto p_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_prompt"));
    const auto t_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_title"));
    return ClaimVision::is_reward_popup_prompt(p_hits) || ClaimVision::is_reward_popup_title(t_hits);
}

// 日常任务外层异常/超时边界统一断线守卫：0=无断线，1=已自动重连恢复，-1=致命止损或已停止。
int check_routine_network_boundary(TaskContext& ctx,
                                   NetworkReconnectGuard& guard,
                                   const ImageView& fv,
                                   ClaimTaskResult& res,
                                   bool require_visual_hint) {
    if (fv.empty() || ctx.should_stop()) return 0;
    const auto nr = guard.check_and_recover(ctx, fv, nullptr, require_visual_hint);
    if (nr.outcome == NetworkRecoveryOutcome::Ok) return 0;
    if (nr.outcome == NetworkRecoveryOutcome::Recovered) return 1;
    res.ok = false;
    res.error_code = nr.error_code;
    if (nr.is_fatal()) {
        res.interrupt_reason = "network_fatal";
    }
    res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
    return -1;
}

bool is_encyclopedia_top_tab_selected(const ImageView& frame_bgr, const CoordMapper& mapper, int center_x) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const double s = std::max(0.25, mapper.scale());
    const int hw = std::max(4, static_cast<int>(std::lround(14.0 * s)));
    const Rect r = Rect{center_x - hw,
                        static_cast<int>(std::lround(mapper.safe_rect().y + 45.0 * s)),
                        hw * 2,
                        std::max(4, static_cast<int>(std::lround(18.0 * s)))}
                       .clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;
    int hit = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (h >= 15 && h <= 32 && sat >= 100 && v >= 180) ++hit;
        }
    }
    return static_cast<double>(hit) / r.area() >= 0.18;
}

bool is_encyclopedia_bar_expanded(const ImageView& frame_bgr, const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return false;
    const Rect r = mapper.map_roi({Anchor::BottomCenter, -260.0, -80.0, 780.0, 48.0})
                       .clamped(frame_bgr.width(), frame_bgr.height());
    if (r.empty()) return false;
    int dark = 0;
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t h = 0, sat = 0, v = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], h, sat, v);
            if (v < 95) ++dark;
        }
    }
    return static_cast<double>(dark) / r.area() >= 0.55;
}

int parse_max_rounds(std::string_view json_text, int def_val, int max_val) {
    if (json_text.empty()) return def_val;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return def_val;
    if (const auto* v = parsed.value.find("max_rounds"); v && v->is_number()) {
        return std::clamp(v->as_int(def_val), 1, max_val);
    }
    return def_val;
}

} // namespace

ClaimMailConfig ClaimMailConfig::from_json(std::string_view json_text) {
    ClaimMailConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    if (const auto* v = parsed.value.find("delete_read_mail"); v && v->is_bool()) {
        cfg.delete_read_mail = v->as_bool();
    }
    return cfg;
}

ClaimEventsConfig ClaimEventsConfig::from_json(std::string_view json_text) {
    return {parse_max_rounds(json_text, 6, 30)};
}
ClaimFootprintsConfig ClaimFootprintsConfig::from_json(std::string_view json_text) {
    ClaimFootprintsConfig cfg{};
    cfg.max_rounds = parse_max_rounds(json_text, 40, 100);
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
ClaimEncyclopediaConfig ClaimEncyclopediaConfig::from_json(std::string_view json_text) {
    return {parse_max_rounds(json_text, 30, 100)};
}
ClaimBazaarDailyConfig ClaimBazaarDailyConfig::from_json(std::string_view json_text) {
    return {parse_max_rounds(json_text, 12, 40)};
}

// ---- PetitClaimMail（飞件箱） ----
ClaimTaskResult run_claim_mail(TaskContext& ctx, const ClaimMailConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok()) {
        res.ok = false;
        res.message = cap.error;
        return res;
    }
    const Rect header_roi = detail::map_720(*ctx.mapper, 20, 15, 480, 120);
    auto in_mail = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, header_roi, {"飞件箱", "日常飞件", "系统飞件"}).has_value();
    };

    for (int enter_try = 0; enter_try < 2 && !in_mail(cap.value.view()); ++enter_try) {
        if (!detail::open_phone_menu(ctx)) {
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                const int net_rc = check_routine_network_boundary(ctx, net_guard, fc.value.view(), res, false);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能打开手机菜单进入飞件箱";
            return res;
        }
        auto pc = ctx.frames->capture();
        if (!pc.ok() || pc.value.empty()) {
            mark_routine_capture_failed(res, "飞件箱手机菜单", pc.error);
            return res;
        }
        Point mail_pt = detail::map_pt_720(*ctx.mapper, 436, 653);
        if (ctx.vision) {
            if (auto found = ctx.vision->claim.find_phone_mail(pc.value.view(), *ctx.mapper, 0.74); found) {
                mail_pt = *found;
            }
        }
        (void)ctx.touch->click(mail_pt.x, mail_pt.y);
        bool opened = false;
        for (int poll = 0; poll < 5; ++poll) {
            if (ctx.should_stop()) break;
            ctx.clock->sleep_s(0.35);
            cap = ctx.frames->capture();
            if (cap.ok() && in_mail(cap.value.view())) {
                opened = true;
                break;
            }
        }
        if (!opened) {
            if (cap.ok() && !cap.value.empty()) {
                const int net_rc = check_routine_network_boundary(ctx, net_guard, cap.value.view(), res, false);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "点击飞件箱后未检测到飞件箱页头";
            return res;
        }
    }

    const Rect tabs_roi = detail::map_720(*ctx.mapper, 20, 60, 460, 75);
    const Rect claim_roi = detail::map_720(*ctx.mapper, 240, 615, 260, 80);   // 手机「领取全部」(265,626,216,56)
    const Rect del_roi = detail::map_720(*ctx.mapper, 20, 615, 240, 80);      // 手机「删除已读」(34,626,216,56)
    const Rect confirm_roi = detail::map_720(*ctx.mapper, 380, 320, 520, 260);

    struct TabSpec { const char* label; double fx; double fy; };
    constexpr TabSpec kTabs[2] = {{"日常飞件", 122, 98}, {"系统飞件", 350, 98}};

    for (const auto& tab : kTabs) {
        if (ctx.should_stop() || !res.ok) break;
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "飞件箱切页", fc.error);
            break;
        }
        if (!in_mail(fc.value.view())) {
            break;
        }
        const auto th = detail::find_ocr_roi(ctx, fc.value.view(), tabs_roi, {tab.label});
        if (!click_target_checked(ctx, th, detail::map_pt_720(*ctx.mapper, tab.fx, tab.fy))) {
            break;
        }
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.5);
        if (ctx.should_stop()) break;

        auto mc = ctx.frames->capture();
        if (!mc.ok() || mc.value.empty()) {
            mark_routine_capture_failed(res, "飞件箱领取扫描", mc.error);
            break;
        }
        if (!in_mail(mc.value.view())) {
            break;
        }
        auto ch = detail::find_ocr_roi(ctx, mc.value.view(), claim_roi, {"领取全部", "一键领取"});
        if (ch.has_value() && has_reward_popup_overlay(ctx, mc.value.view())) {
            // 关键点击前核验遮挡弹窗：先清弹窗再重截帧重新定位，防穿透误点。
            if (dismiss_routine_reward_popup(ctx, res, "飞件箱领取前", 4, /*assume_clicked=*/false) < 0) {
                break;
            }
            if (ctx.should_stop()) break;
            mc = ctx.frames->capture();
            if (!mc.ok() || mc.value.empty()) {
                mark_routine_capture_failed(res, "飞件箱领取前复核", mc.error);
                break;
            }
            if (!in_mail(mc.value.view())) break;
            ch = detail::find_ocr_roi(ctx, mc.value.view(), claim_roi, {"领取全部", "一键领取"});
        }
        if (ch.has_value()) {
            const Image before_sig = ClaimVision::header_signature(mc.value.view(), claim_roi);
            if (click_target_checked(ctx, ch, detail::map_pt_720(*ctx.mapper, 326, 661))) {
                ctx.clock->sleep_s(0.55);
                const int popped = dismiss_routine_reward_popup(ctx, res, "飞件箱领取后", 4, /*assume_clicked=*/true);
                if (popped < 0) {
                    break;
                }
                if (popped > 0) {
                    ++res.claimed_count;
                } else if (!ctx.should_stop()) {
                    auto post_c = ctx.frames->capture();
                    if (!post_c.ok() || post_c.value.empty()) {
                        mark_routine_capture_failed(res, "飞件箱领后确认", post_c.error);
                        break;
                    }
                    const bool btn_gone =
                        !detail::find_ocr_roi(ctx, post_c.value.view(), claim_roi, {"领取全部", "一键领取"})
                             .has_value();
                    const bool roi_changed =
                        !ClaimVision::is_same_header(
                            before_sig.view(),
                            ClaimVision::header_signature(post_c.value.view(), claim_roi).view());
                    if (btn_gone || roi_changed) {
                        ++res.claimed_count;
                    } else {
                        res.claim_unverified = true;
                        detail::emit_warn(ctx, "飞件箱点击领取后无奖励弹窗且按钮未变化，未计入领取成功");
                    }
                }
            }
        }

        if (cfg.delete_read_mail && !ctx.should_stop() && res.ok) {
            auto dc = ctx.frames->capture();
            if (!dc.ok() || dc.value.empty()) {
                mark_routine_capture_failed(res, "飞件箱删除已读", dc.error);
                break;
            }
            if (!ctx.should_stop() && in_mail(dc.value.view())) {
                const auto dh = detail::find_ocr_roi(ctx, dc.value.view(), del_roi, {"删除已读"});
                if (dh.has_value() && !ctx.should_stop()) {
                    if (click_target_checked(ctx, dh, detail::map_pt_720(*ctx.mapper, 125, 661))) {
                        ctx.clock->sleep_s(0.45);
                        if (!ctx.should_stop()) {
                            auto cc = ctx.frames->capture();
                            if (!cc.ok() || cc.value.empty()) {
                                mark_routine_capture_failed(res, "飞件箱删除确认", cc.error);
                                break;
                            }
                            if (!ctx.should_stop()) {
                                const Rect del_dlg_roi = detail::map_720(*ctx.mapper, 320, 180, 640, 400);
                                const bool is_delete_confirm =
                                    detail::find_ocr_roi(ctx, cc.value.view(), del_dlg_roi,
                                                         {"删除", "已读", "飞件", "邮件"})
                                        .has_value();
                                const auto confirm_hits = detail::ocr_roi(ctx, cc.value.view(), confirm_roi);
                                auto ok_btn = detail::find_ocr_any(confirm_hits, {"确认", "确定"}, /*exact=*/true);
                                if (!ok_btn.has_value()) {
                                    // 兼容带轻微标点/空格的确认按钮，但排除长标题（如「确认删除已读飞件吗」）。
                                    for (const auto& h : confirm_hits) {
                                        if (!h.box.empty() && h.text.size() <= 12u &&
                                            (h.text.find("确认") != std::string::npos ||
                                             h.text.find("确定") != std::string::npos)) {
                                            ok_btn = h;
                                            break;
                                        }
                                    }
                                }
                                if (is_delete_confirm && ok_btn.has_value() && !ok_btn->box.empty() &&
                                    !ctx.should_stop()) {
                                    const Point cpt = ok_btn->box.center();
                                    (void)ctx.touch->click(cpt.x, cpt.y);
                                    ctx.clock->sleep_s(0.45);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (res.ok && !ctx.should_stop()) {
        // 退出飞件箱前先清残留领奖弹窗（含领后可能残留的纯「持有」详情卡），再关子页与手机菜单。
        const bool had_mail_claim = (res.claimed_count > 0 || res.popups_dismissed > 0);
        if (dismiss_routine_reward_popup(ctx, res, "飞件箱退出前", 3, /*assume_clicked=*/had_mail_claim) >= 0 &&
            !ctx.should_stop()) {
            if (!detail::close_subapp_and_phone_to_world(
                    ctx, in_mail, /*close_phone_if_open=*/true, 0.78, 2.0, had_mail_claim) &&
                !ctx.should_stop()) {
                detail::emit_warn(ctx, "飞件箱退出后未确认回到主世界，尝试补关残留菜单");
                (void)detail::close_subapp_and_phone_to_world(
                    ctx, in_mail, /*close_phone_if_open=*/true, 0.78, 2.0, had_mail_claim);
            }
        }
    }
    if (!res.ok) {
        if (res.message.empty()) res.message = "飞件箱领取失败";
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "飞件箱领取完成";
    }
    return res;
}

// ---- PetitClaimEvents（活动中心，含七日七盏茶 + 严排付费/跳转按钮） ----
ClaimTaskResult run_claim_events(TaskContext& ctx, const ClaimEventsConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }

    const Rect header_roi = detail::map_720(*ctx.mapper, 30, 15, 240, 85);
    auto in_events = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, header_roi, {"活动中心"}).has_value();
    };

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
    for (int enter_try = 0; enter_try < 2 && !in_events(cap.value.view()); ++enter_try) {
        if (auto top_ev = detail::find_ocr_roi(ctx, cap.value.view(), ctx.mapper->roi("top_right_hud"), {"活动中心"});
            top_ev.has_value()) {
            detail::click_hit_or(ctx, top_ev, top_ev->box.center());
            ctx.clock->sleep_s(0.75);
        } else if (detail::open_phone_menu(ctx)) {
            auto pc = ctx.frames->capture();
            if (pc.ok()) {
                auto app_ev = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"活动中心"});
                if (app_ev.has_value()) {
                    detail::click_hit_or(ctx, app_ev, app_ev->box.center());
                    ctx.clock->sleep_s(0.75);
                }
            }
        }
        cap = ctx.frames->capture();
        if (!cap.ok() || !in_events(cap.value.view())) {
            if (cap.ok() && !cap.value.empty()) {
                const int net_rc = check_routine_network_boundary(ctx, net_guard, cap.value.view(), res, false);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = cap.error; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能进入活动中心";
            return res;
        }
    }

    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect pills_roi = detail::map_720(*ctx.mapper, 25, 145, 290, 480);   // 手机左侧活动胶囊 x=37..294
    const Rect content_roi = detail::map_720(*ctx.mapper, 280, 100, 980, 600);
    const Point cats[2] = {detail::map_pt_720(*ctx.mapper, 81, 120),
                           detail::map_pt_720(*ctx.mapper, 169, 120)};
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 30);

    for (const Point& cat_pt : cats) {
        if (ctx.should_stop() || !res.ok) break;
        if (!ctx.touch->click(cat_pt.x, cat_pt.y)) break;
        ctx.clock->sleep_s(0.45);
        if (ctx.should_stop()) break;
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "活动中心分类扫描", fc.error);
            break;
        }
        if (!in_events(fc.value.view())) break;

        auto pills = detail::ocr_roi(ctx, fc.value.view(), pills_roi);
        std::sort(pills.begin(), pills.end(), [](const OcrHit& a, const OcrHit& b) {
            return a.box.y < b.box.y;
        });
        std::vector<OcrHit> dedup;
        for (const auto& p : pills) {
            if (!dedup.empty() && std::abs(p.box.y - dedup.back().box.y) < static_cast<int>(std::lround(24.0 * s))) {
                continue;
            }
            dedup.push_back(p);
        }

        for (const auto& pill : dedup) {
            if (ctx.should_stop() || !res.ok) break;
            const bool special = detail::find_ocr_any({pill}, {"七日", "七盏茶", "成长礼", "签到"}).has_value();
            const bool red_dot = ClaimVision::has_red_dot(fc.value.view(), pill.box, s);
            if (!special && !red_dot) continue;

            if (!click_target_checked(ctx, pill, pill.box.center())) break;
            ++res.tabs_visited;
            detail::emit_info(ctx, "巡检活动页签：「" + pill.text + "」");
            ctx.clock->sleep_s(0.5);
            if (ctx.should_stop()) break;

            // 七日七盏茶：跳过已领卡片，点击首个未领卡并清弹窗/核验已领状态后计入成功。
            if (pill.text.find("七日") != std::string::npos || pill.text.find("七盏茶") != std::string::npos) {
                auto sc = ctx.frames->capture();
                if (!sc.ok() || sc.value.empty()) {
                    mark_routine_capture_failed(res, "活动七日签扫描", sc.error);
                    break;
                }
                if (has_reward_popup_overlay(ctx, sc.value.view())) {
                    if (dismiss_routine_reward_popup(ctx, res, "活动七日签领取前", 4, /*assume_clicked=*/false) < 0) {
                        break;
                    }
                    if (ctx.should_stop()) break;
                    sc = ctx.frames->capture();
                    if (!sc.ok() || sc.value.empty()) {
                        mark_routine_capture_failed(res, "活动七日签清弹窗复核", sc.error);
                        break;
                    }
                }
                if (in_events(sc.value.view())) {
                    for (const Point& p720 : ClaimVision::seven_day_card_points_720()) {
                        const Point cpt = detail::map_pt_720(*ctx.mapper, p720.x, p720.y);
                        if (!ClaimVision::is_seven_day_card_claimed(sc.value.view(), cpt, s)) {
                            const int card_half = std::max(16, static_cast<int>(std::lround(36.0 * s)));
                            const Rect card_box = Rect{cpt.x - card_half, cpt.y - card_half,
                                                       card_half * 2, card_half * 2}
                                                      .clamped(sc.value.width(), sc.value.height());
                            const Image before_card = ClaimVision::header_signature(sc.value.view(), card_box);
                            if (ctx.touch->click(cpt.x, cpt.y)) {
                                ctx.clock->sleep_s(0.5);
                                const int popped = dismiss_routine_reward_popup(
                                    ctx, res, "活动七日签领取后", 4, /*assume_clicked=*/true);
                                if (popped < 0) {
                                    break;
                                }
                                if (popped > 0) {
                                    ++res.claimed_count;
                                } else if (!ctx.should_stop()) {
                                    auto post_sc = ctx.frames->capture();
                                    if (!post_sc.ok() || post_sc.value.empty()) {
                                        mark_routine_capture_failed(res, "活动七日签领后确认", post_sc.error);
                                        break;
                                    }
                                    const bool now_claimed =
                                        ClaimVision::is_seven_day_card_claimed(post_sc.value.view(), cpt, s);
                                    const bool card_changed =
                                        !ClaimVision::is_same_header(
                                            before_card.view(),
                                            ClaimVision::header_signature(post_sc.value.view(), card_box).view());
                                    if (now_claimed || card_changed) {
                                        ++res.claimed_count;
                                    } else {
                                        res.claim_unverified = true;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
            if (!res.ok || ctx.should_stop()) break;

            // 通用安全领奖循环（严排 购买/充值/前往/去完成/解锁/兑换/抽取/祈愿）。
            for (int round = 0; round < max_rounds; ++round) {
                if (ctx.should_stop() || !res.ok) break;
                auto cc = ctx.frames->capture();
                if (!cc.ok() || cc.value.empty()) {
                    mark_routine_capture_failed(res, "活动中心领奖扫描", cc.error);
                    break;
                }
                if (!in_events(cc.value.view())) break;
                const auto btns = detail::ocr_roi(ctx, cc.value.view(), content_roi);
                std::optional<OcrHit> chosen;
                for (const auto& b : btns) {
                    if (ClaimVision::is_forbidden_claim_text(b.text)) {
                        ++res.skipped_forbidden;
                        continue;
                    }
                    if (ClaimVision::is_safe_claim_text(b.text)) {
                        chosen = b;
                        // 优先「一键领取 / 全部领取 / 领取全部」。
                        if (b.text.find("一键") != std::string::npos || b.text.find("全部") != std::string::npos) {
                            break;
                        }
                    }
                }
                if (!chosen.has_value()) break;
                // 关键点击前核验是否被奖励弹窗遮挡：先清弹窗再重扫，防穿透误点。
                if (has_reward_popup_overlay(ctx, cc.value.view())) {
                    if (dismiss_routine_reward_popup(ctx, res, "活动中心领取前", 4, /*assume_clicked=*/false) < 0) {
                        break;
                    }
                    continue;
                }
                const Image before_content = ClaimVision::header_signature(cc.value.view(), content_roi);
                const Point chosen_pt = chosen->box.center();
                if (!click_target_checked(ctx, chosen, chosen_pt)) break;
                ctx.clock->sleep_s(0.5);
                const int popped = dismiss_routine_reward_popup(ctx, res, "活动中心领取后", 4, /*assume_clicked=*/true);
                if (popped < 0) {
                    break;
                }
                bool confirmed = (popped > 0);
                if (!confirmed && !ctx.should_stop()) {
                    auto post_cc = ctx.frames->capture();
                    if (!post_cc.ok() || post_cc.value.empty()) {
                        mark_routine_capture_failed(res, "活动中心领后确认", post_cc.error);
                        break;
                    }
                    const int tol = std::max(12, static_cast<int>(std::lround(28.0 * s)));
                    bool same_btn_remains = false;
                    for (const auto& nb : detail::ocr_roi(ctx, post_cc.value.view(), content_roi)) {
                        if (nb.text == chosen->text &&
                            std::abs(nb.box.center().x - chosen_pt.x) <= tol &&
                            std::abs(nb.box.center().y - chosen_pt.y) <= tol) {
                            same_btn_remains = true;
                            break;
                        }
                    }
                    const bool content_changed = !ClaimVision::is_same_header(
                        before_content.view(),
                        ClaimVision::header_signature(post_cc.value.view(), content_roi).view());
                    confirmed = (!same_btn_remains || content_changed);
                }
                if (confirmed) {
                    ++res.claimed_count;
                    detail::emit_ok(ctx, "活动「" + pill.text + "」点击「" + chosen->text + "」（累计 " +
                                             std::to_string(res.claimed_count) + "）");
                } else {
                    res.claim_unverified = true;
                    detail::emit_warn(ctx, "活动「" + pill.text + "」点击「" + chosen->text +
                                               "」后无弹窗且状态未变化，停止重复点击并按未确认处理");
                    break;
                }
            }
        }
    }

    if (res.ok && !ctx.should_stop()) {
        const bool had_event_claim = (res.claimed_count > 0 || res.popups_dismissed > 0);
        (void)detail::close_subapp_and_phone_to_world(
            ctx, in_events, /*close_phone_if_open=*/true, 0.78, 2.0, had_event_claim);
    }
    if (!res.ok) {
        if (res.message.empty()) res.message = "活动中心安全领奖失败";
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "活动中心安全领奖完成";
    }
    return res;
}

// ---- PetitClaimFootprints（络米足迹手册：常驻 + 每日绕圈） ----
ClaimTaskResult run_claim_footprints(TaskContext& ctx, const ClaimFootprintsConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }

    const double s = std::max(0.25, ctx.mapper->scale());
    const double poll_s = std::clamp(cfg.poll_interval_s, 0.2, 2.0);
    const int max_polls = std::clamp(cfg.max_page_polls, 2, 20);
    const Rect header_roi = detail::map_720(*ctx.mapper, 30, 15, 260, 75);
    const Rect top_tabs_roi = detail::map_720(*ctx.mapper, 25, 10, 495, 76);
    // 实机标定独立双页签紧缩 ROI（720P 逻辑坐标并按分辨率缩放）：
    // 常驻角标 [249,13,24,24] -> [242,6,38,38]；每日角标 [474,13,24,24] -> [467,6,38,38]，彻底避开选中态黄色胶囊底色串色。
    const Rect perm_tab_badge_roi = detail::map_720(*ctx.mapper, 242, 6, 38, 38);
    const Rect daily_tab_badge_roi = detail::map_720(*ctx.mapper, 467, 6, 38, 38);
    // 实机 720p 下「每日足迹行为」与「今日已走过星球 X圈」位于 y≈108..162。
    const Rect daily_banner_roi = detail::map_720(*ctx.mapper, 20, 92, 960, 198);
    const Rect left_behavior_roi = detail::map_720(*ctx.mapper, 130, 145, 235, 300);
    const Rect left_toast_roi = detail::map_720(*ctx.mapper, 0, 340, 320, 210);
    const Rect cards_roi = detail::map_720(*ctx.mapper, 140, 100, 1030, 610);
    const Rect jump_up_roi = detail::map_720(*ctx.mapper, 1130, 140, 125, 110);
    const Rect jump_down_roi = detail::map_720(*ctx.mapper, 1130, 585, 125, 120);
    const Rect sidebar_roi = detail::map_720(*ctx.mapper, 20, 68, 135, 640);

    auto has_orange_gift_cue = [&](const ImageView& fv, const Rect& roi) -> bool {
        const ClaimVision* cv = ctx.vision ? &ctx.vision->claim : nullptr;
        return ClaimVision::has_footprints_tab_gift_badge(cv, fv, roi, s, 0.56);
    };

    auto in_fp_header = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, header_roi, {"足迹手册", "络米足迹", "常驻"}).has_value();
    };
    auto on_daily_page = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
    };
    auto in_fp = [&](const ImageView& fv) {
        return in_fp_header(fv) || on_daily_page(fv);
    };
    auto has_left_reward_toast = [&](const ImageView& fv) -> bool {
        if (!ctx.ocr) return false;
        return ClaimVision::is_footprints_reward_toast_texts(detail::ocr_roi(ctx, fv, left_toast_roi));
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
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        mark_routine_capture_failed(res, "络米足迹入口", cap.error);
        return res;
    }
    for (int enter_try = 0; enter_try < 2 && !in_fp(cap.value.view()); ++enter_try) {
        auto hud_hit = detail::find_ocr_roi(ctx, cap.value.view(), ctx.mapper->roi("top_right_hud"), {"络米足迹"});
        const double enter_t0 = ctx.clock->now_s();
        bool entered = false;
        if (hud_hit.has_value()) {
            detail::click_hit_or(ctx, hud_hit, hud_hit->box.center());
        } else if (detail::open_phone_menu(ctx)) {
            auto pc = ctx.frames->capture();
            if (pc.ok()) {
                auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"络米足迹"});
                if (app.has_value()) {
                    detail::click_hit_or(ctx, app, app->box.center());
                }
            }
        }
        Image last_enter_frame;
        for (int poll = 0; poll < max_polls && !entered && !ctx.should_stop(); ++poll) {
            ctx.clock->sleep_s(poll_s);
            auto c = ctx.frames->capture();
            if (c.ok() && !c.value.empty()) {
                if (in_fp(c.value.view())) {
                    entered = true;
                    cap = std::move(c);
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
                const int net_rc =
                    check_routine_network_boundary(ctx, net_guard, last_enter_frame.view(), res, false);
                if (net_rc < 0) return res;
                if (net_rc > 0 && enter_try == 0) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; return res; }
                    continue;
                }
            }
            res.ok = false;
            res.message = "未能进入络米足迹手册（轮询 " + std::to_string(max_polls) + " 次仍未出现手册页）";
            return res;
        }
    }

    // 页面渲染就绪动态轮询（按 0.8s 周期检查，严禁固定盲等）：确认卡片区/页签/每日标语已渲染。
    {
        bool page_ready = false;
        const double ready_t0 = ctx.clock->now_s();
        for (int poll = 0; poll < max_polls && !page_ready && !ctx.should_stop(); ++poll) {
            auto rc = ctx.frames->capture();
            if (rc.ok() && !rc.value.empty()) {
                const ImageView rv = rc.value.view();
                page_ready =
                    on_daily_page(rv) ||
                    !ClaimVision::find_footprints_yellow_cards(rv, cards_roi, s).empty() ||
                    detail::find_ocr_roi(ctx, rv, cards_roi, {"领取"}, /*exact=*/true).has_value() ||
                    detail::find_ocr_roi(ctx, rv, top_tabs_roi, {"常驻", "每日"}).has_value() ||
                    has_orange_gift_cue(rv, perm_tab_badge_roi) ||
                    has_orange_gift_cue(rv, daily_tab_badge_roi) ||
                    has_orange_gift_cue(rv, jump_down_roi) ||
                    has_orange_gift_cue(rv, jump_up_roi);
                if (page_ready) {
                    cap = std::move(rc);
                    break;
                }
            }
            ctx.clock->sleep_s(poll_s);
        }
        if (page_ready) {
            detail::emit_info(ctx, "络米足迹手册页已就绪（等待 " +
                                       std::to_string(static_cast<int>(std::lround(
                                           (ctx.clock->now_s() - ready_t0) * 1000.0))) +
                                       "ms）");
        } else {
            res.ok = false;
            res.message = "络米足迹手册页面未就绪（动态轮询超时）";
            return res;
        }
    }

    // ---- 1. 常驻页签领奖闭环（仅在 !cfg.daily_only 时执行） ----
    if (!cfg.daily_only && !ctx.should_stop()) {
        bool perm_page_ready = !on_daily_page(cap.value.view());
        if (!perm_page_ready) {
            if (auto perm = detail::find_ocr_roi(ctx, cap.value.view(), top_tabs_roi, {"常驻"}); perm) {
                detail::click_hit_or(ctx, perm, perm->box.center());
            } else {
                const Point pp = detail::map_pt_720(*ctx.mapper, 155, 50);
                (void)ctx.touch->click(pp.x, pp.y);
            }
            for (int poll = 0; poll < max_polls && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(poll_s);
                auto pc = ctx.frames->capture();
                if (!pc.ok() || pc.value.empty()) {
                    mark_routine_capture_failed(res, "络米足迹切换常驻页", pc.error);
                    break;
                }
                if (in_fp_header(pc.value.view()) && !on_daily_page(pc.value.view())) {
                    perm_page_ready = true;
                    cap = std::move(pc);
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
            for (int round = 0; round < max_rounds; ++round) {
                if (ctx.should_stop() || !res.ok) break;
                auto fc = ctx.frames->capture();
                if (!fc.ok() || fc.value.empty()) {
                    mark_routine_capture_failed(res, "络米足迹常驻页", fc.error);
                    break;
                }
                const ImageView fv = fc.value.view();
                if (!in_fp(fv)) break;

                // ① 双重就绪确认：同时校验存在礼盒角标线索（页签/跳转/侧栏）且卡片具备亮金黄色可点击领取状态。
                const bool perm_badge_present =
                    has_orange_gift_cue(fv, perm_tab_badge_roi) ||
                    ClaimVision::has_orange_jump_arrow(fv, jump_down_roi, s) ||
                    ClaimVision::has_orange_jump_arrow(fv, jump_up_roi, s) ||
                    has_orange_gift_cue(fv, jump_down_roi) ||
                    has_orange_gift_cue(fv, jump_up_roi) ||
                    (ctx.vision != nullptr && !ctx.vision->claim.find_gift_badges(fv, sidebar_roi, s, 0.62).empty());

                std::optional<Point> claim_pt;
                std::optional<Rect> matched_card_rect;
                bool matched_yellow_card = false;
                const auto yellow_cards = ClaimVision::find_footprints_yellow_cards(fv, cards_roi, s);
                if (!yellow_cards.empty() && perm_badge_present) {
                    for (const auto& yc : yellow_cards) {
                        if (ctx.ocr != nullptr) {
                            const auto card_hits = detail::ocr_roi(ctx, fv, yc);
                            bool blocked_done = false;
                            std::optional<Point> exact_btn;
                            for (const auto& h : card_hits) {
                                if (h.text.find("已领") != std::string::npos ||
                                    h.text.find("不可领") != std::string::npos ||
                                    h.text.find("已完成") != std::string::npos) {
                                    blocked_done = true;
                                    break;
                                }
                                if (ClaimVision::is_safe_claim_text(h.text)) {
                                    exact_btn = h.box.center();
                                }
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
                        claim_hit.has_value() &&
                        ClaimVision::is_safe_claim_text(claim_hit->text) &&
                        ClaimVision::has_yellow_claim_highlight_near(fv, claim_hit->box.center(), s)) {
                        claim_pt = claim_hit->box.center();
                    }
                }

                if (claim_pt.has_value()) {
                    const Point pt = *claim_pt;
                    const bool had_perm_badge_before = has_orange_gift_cue(fv, perm_tab_badge_roi);
                    const Image before_card_sig =
                        matched_card_rect.has_value() ? ClaimVision::header_signature(fv, *matched_card_rect) : Image{};
                    if (!ctx.touch->click(pt.x, pt.y)) {
                        break;
                    }

                    // 领后复核确认已领取（每 0.8s 轮询，最多 4 轮）：
                    // 必须确认黄卡消失/「领取」按钮消失/非阻塞领奖 Toast 且状态变化/模态弹窗清除，绝不盲目计入成功！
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
                        const int pop_now = dismiss_routine_reward_popup(
                            ctx, res, "络米足迹常驻领取后", 2, /*assume_clicked=*/(vpoll == 0));
                        if (pop_now < 0) {
                            break;
                        }
                        auto vc = ctx.frames->capture();
                        if (!vc.ok() || vc.value.empty()) {
                            mark_routine_capture_failed(res, "络米足迹常驻领后确认", vc.error);
                            break;
                        }
                        const ImageView vfv = vc.value.view();
                        if (!in_fp(vfv)) {
                            if (pop_now > 0) {
                                verified = true;
                            } else {
                                left_fp = true;
                            }
                            break;
                        }
                        const bool card_gone = matched_yellow_card
                                                   ? !yellow_card_still_present(vfv)
                                                   : !claim_text_still_present(vfv);
                        const bool card_content_changed =
                            matched_card_rect.has_value() && !before_card_sig.empty() &&
                            !ClaimVision::is_same_header(before_card_sig.view(),
                                                         ClaimVision::header_signature(vfv, *matched_card_rect).view());
                        const bool tab_badge_cleared =
                            had_perm_badge_before && !has_orange_gift_cue(vfv, perm_tab_badge_roi);
                        const bool toast_hit = has_left_reward_toast(vfv);
                        const bool state_changed =
                            card_gone || tab_badge_cleared ||
                            (matched_yellow_card ? card_content_changed : !claim_text_still_present(vfv));
                        if (card_gone || (toast_hit && state_changed)) {
                            verified = true;
                            break;
                        }
                    }
                    if (!res.ok) {
                        break;
                    }
                    if (left_fp && !verified) {
                        res.claim_unverified = true;
                        break;
                    }
                    if (verified) {
                        ++res.claimed_count;
                        ++res.perm_claimed_count;
                        jump_clicks = 0;
                        stall_count = 0;
                        last_jump_sig = Image{};
                        visited_sidebar.clear();
                        auto vcap = ctx.frames->capture();
                        if (!vcap.ok() || vcap.value.empty()) {
                            mark_routine_capture_failed(res, "络米足迹常驻余量复核", vcap.error);
                            break;
                        }
                        const ImageView vfv = vcap.value.view();
                        const bool still_perm =
                            has_orange_gift_cue(vfv, perm_tab_badge_roi) ||
                            ClaimVision::has_orange_jump_arrow(vfv, jump_down_roi, s) ||
                            ClaimVision::has_orange_jump_arrow(vfv, jump_up_roi, s) ||
                            has_orange_gift_cue(vfv, jump_down_roi) ||
                            has_orange_gift_cue(vfv, jump_up_roi) ||
                            !ClaimVision::find_footprints_yellow_cards(vfv, cards_roi, s).empty();
                        if (!still_perm) break;
                        continue;
                    }
                    detail::emit_warn(ctx, "常驻成就点击领取后界面状态未变化，按未成功处理并重试保护");
                    if (++stall_count >= 2) {
                        res.claim_unverified = true;
                        break;
                    }
                    continue;
                }

                // ② 快捷跳转：点击右下/右上橙色礼包跳转钮直达已达成成就卡。
                const bool has_down =
                    ClaimVision::has_orange_jump_arrow(fv, jump_down_roi, s) || has_orange_gift_cue(fv, jump_down_roi);
                const bool has_up =
                    ClaimVision::has_orange_jump_arrow(fv, jump_up_roi, s) || has_orange_gift_cue(fv, jump_up_roi);
                const Image cur_cards_sig = ClaimVision::header_signature(fv, cards_roi);
                const bool jump_stalled =
                    !last_jump_sig.empty() && ClaimVision::is_same_header(last_jump_sig.view(), cur_cards_sig.view());
                if ((has_down || has_up) && jump_clicks < 6 && !jump_stalled) {
                    const Point p = has_down ? detail::map_pt_720(*ctx.mapper, 1176, 638)
                                             : detail::map_pt_720(*ctx.mapper, 1176, 185);
                    last_jump_sig = cur_cards_sig.clone();
                    (void)ctx.touch->click(p.x, p.y);
                    ++jump_clicks;
                    ctx.clock->sleep_s(poll_s);
                    continue;
                }

                // ③ 若独立紧缩常驻页签角标已消失，立即结束常驻循环。
                if (!has_orange_gift_cue(fv, perm_tab_badge_roi)) {
                    break;
                }

                // ④ 切往未访问过的侧栏角标。
                bool clicked_tab = false;
                if (ctx.vision) {
                    auto badges = ctx.vision->claim.find_gift_badges(fv, sidebar_roi, s, 0.62);
                    const int sub_x = static_cast<int>(std::lround(ctx.mapper->safe_rect().x + 112.0 * s));
                    std::sort(badges.begin(), badges.end(), [&](const BadgeHit& a, const BadgeHit& b) {
                        const bool asub = a.center.x < sub_x;
                        const bool bsub = b.center.x < sub_x;
                        if (asub != bsub) return asub > bsub;
                        return a.center.y < b.center.y;
                    });
                    for (const auto& bh : badges) {
                        const Point b = bh.center;
                        bool seen = false;
                        for (const auto& vp : visited_sidebar) {
                            if (std::hypot(static_cast<double>(vp.x - b.x), static_cast<double>(vp.y - b.y)) <= 24.0 * s) {
                                seen = true;
                                break;
                            }
                        }
                        if (seen) continue;
                        visited_sidebar.push_back(b);
                        const Point click_pt{
                            std::max(static_cast<int>(std::lround(30.0 * s)), b.x - static_cast<int>(std::lround(30.0 * s))),
                            std::min(static_cast<int>(std::lround(690.0 * s)), b.y + static_cast<int>(std::lround(22.0 * s))),
                        };
                        (void)ctx.touch->click(click_pt.x, click_pt.y);
                        ++res.tabs_visited;
                        ctx.clock->sleep_s(poll_s);
                        auto ac = ctx.frames->capture();
                        if (!ac.ok() || ac.value.empty()) {
                            mark_routine_capture_failed(res, "络米足迹侧栏切换复核", ac.error);
                            break;
                        }
                        if (!ClaimVision::is_same_header(cur_cards_sig.view(),
                                                         ClaimVision::header_signature(ac.value.view(), cards_roi).view())) {
                            jump_clicks = 0;
                            last_jump_sig = Image{};
                            clicked_tab = true;
                            break;
                        }
                    }
                }
                if (!res.ok) break;
                if (clicked_tab) continue;
                break;
            }
        }
    }

    // ---- 2. 每日绕圈页签奖励（0.8s 动态轮询 + 双重就绪确认 + 领后状态确认） ----
    if (res.ok && !ctx.should_stop()) {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "络米足迹每日页入口", fc.error);
        } else {
            const bool already_on_daily = on_daily_page(fc.value.view());
            const bool daily_has_badge =
                already_on_daily || cfg.daily_only || has_orange_gift_cue(fc.value.view(), daily_tab_badge_roi);
            if (daily_has_badge) {
                bool switched_daily = already_on_daily;
                Image prev_daily_frame = already_on_daily ? fc.value.clone() : Image{};
                if (!already_on_daily) {
                    if (auto daily_tab = detail::find_ocr_roi(ctx, fc.value.view(), top_tabs_roi, {"每日"}); daily_tab) {
                        detail::click_hit_or(ctx, daily_tab, daily_tab->box.center());
                    } else {
                        const Point dp = detail::map_pt_720(*ctx.mapper, 384, 50);
                        (void)ctx.touch->click(dp.x, dp.y);
                    }
                    // 严禁固定 sleep(2.5s)：改为每 0.8s 动态轮询确认进入「每日」页，超时安全退出。
                    for (int w = 0; w < max_polls && !ctx.should_stop(); ++w) {
                        ctx.clock->sleep_s(poll_s);
                        auto dchk = ctx.frames->capture();
                        if (!dchk.ok() || dchk.value.empty()) {
                            mark_routine_capture_failed(res, "络米足迹切换每日页", dchk.error);
                            break;
                        }
                        if (on_daily_page(dchk.value.view())) {
                            switched_daily = true;
                            prev_daily_frame = std::move(dchk.value);
                            break;
                        }
                    }
                    if (res.ok && !switched_daily) {
                        detail::emit_warn(ctx, "「每日」页签动态轮询超时未就绪，本轮不盲点领奖");
                    }
                }

                if (res.ok && switched_daily && ctx.vision != nullptr) {
                const Rect reward_roi = detail::map_720(*ctx.mapper, 830, 385, 425, 265);

                // 每 0.8s 动态轮询等待灌注动画落稳，并同时确认「礼盒角标 + 黄色可点击奖励泡」双重就绪。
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
                        if (!on_daily_page(fv)) {
                            prev_ref = Image{};
                            continue;
                        }
                        const bool settled =
                            !prev_ref.empty() &&
                            ClaimVision::is_daily_footprints_settled(prev_ref.view(), fv, *ctx.mapper) &&
                            !has_daily_pending_infusion_plus(fv);
                        const DailyRewardReadyStatus ready =
                            ctx.vision->claim.inspect_daily_reward_ready(fv, reward_roi, s, 0.56);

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
                for (int r = 0; r < 8 && !ctx.should_stop() && res.ok; ++r) {
                    Image settled_frame;
                    DailyRewardReadyStatus ready_before{};
                    if (!wait_daily_double_confirmed(prev_daily_frame, settled_frame, ready_before)) {
                        if (daily_cap_failed) {
                            mark_routine_capture_failed(res, "络米足迹每日页", daily_cap_err);
                        }
                        break;
                    }
                    const Point tp = *ready_before.click_point;
                    const bool had_daily_tab_badge = has_orange_gift_cue(settled_frame.view(), daily_tab_badge_roi);
                    if (!ctx.touch->click(tp.x, tp.y)) {
                        break;
                    }

                    // 领后复核确认已领取（每 0.8s 轮询，最多 4 轮）：
                    // 确认礼盒角标消失 + 黄色可点态消失 / 顶栏每日角标消失 / 非阻塞领奖 Toast 命中且状态改变 / 弹窗清除。
                    bool verified = false;
                    bool left_fp = false;
                    Image last_after_frame;
                    for (int vpoll = 0; vpoll < 4 && !ctx.should_stop(); ++vpoll) {
                        ctx.clock->sleep_s(poll_s);
                        const int pop_now = dismiss_routine_reward_popup(
                            ctx, res, "络米足迹每日领取后", 2, /*assume_clicked=*/(vpoll == 0));
                        if (pop_now < 0) {
                            break;
                        }
                        auto after_c = ctx.frames->capture();
                        if (!after_c.ok() || after_c.value.empty()) {
                            mark_routine_capture_failed(res, "络米足迹每日领后确认", after_c.error);
                            break;
                        }
                        const ImageView afv = after_c.value.view();
                        if (!in_fp(afv)) {
                            if (pop_now > 0) {
                                verified = true;
                            } else {
                                left_fp = true;
                            }
                            break;
                        }
                        const DailyRewardReadyStatus after_st =
                            ctx.vision->claim.inspect_daily_reward_ready(afv, reward_roi, s, 0.56);
                        const bool bubble_and_badge_cleared =
                            !after_st.has_gift_badge && !after_st.has_yellow_bubble;
                        const bool tab_badge_cleared =
                            had_daily_tab_badge && !has_orange_gift_cue(afv, daily_tab_badge_roi);
                        const bool toast_hit = has_left_reward_toast(afv);
                        const bool roi_changed =
                            mean_absdiff_gray(to_gray8(settled_frame.subview(reward_roi)).view(),
                                              to_gray8(after_c.value.subview(reward_roi)).view()) >= 6.0;
                        if (bubble_and_badge_cleared || tab_badge_cleared ||
                            (toast_hit && (!after_st.is_ready() || roi_changed)) ||
                            (pop_now > 0 && !after_st.is_ready())) {
                            verified = true;
                            last_after_frame = std::move(after_c.value);
                            break;
                        }
                        last_after_frame = std::move(after_c.value);
                    }
                    if (!last_after_frame.empty()) {
                        prev_daily_frame = std::move(last_after_frame);
                    }
                    if (!res.ok) {
                        break;
                    }
                    if (left_fp && !verified) {
                        res.claim_unverified = true;
                        break;
                    }
                    if (verified) {
                        ++res.claimed_count;
                        ++res.daily_claimed_count;
                        stall_count = 0;
                    } else {
                        detail::emit_warn(ctx, "每日足迹点击领取后礼盒角标与黄色状态未消失，按未成功处理");
                        if (++stall_count >= 2) {
                            res.claim_unverified = true;
                            break;
                        }
                    }
                }
            }
            }
        }
    }

    // ---- 3. 退出手册并正向确认返回大世界 HUD（彻底根治 #546 盲点退出与未确认回报成功漏洞） ----
    auto is_confirmed_world_hud = [&](const ImageView& fv) -> bool {
        if (in_fp(fv)) return false;
        return detail::is_main_world_hud(ctx, fv);
    };
    if (res.ok && !ctx.should_stop()) {
        (void)dismiss_routine_reward_popup(ctx, res, "络米足迹退出前", 2, /*assume_clicked=*/false);
    }
    if (res.ok && !ctx.should_stop()) {
        for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
            auto ec = ctx.frames->capture();
            if (!ec.ok() || ec.value.empty()) break;
            const ImageView efv = ec.value.view();
            if (is_confirmed_world_hud(efv)) {
                res.exited_to_hud = true;
                break;
            }
            if (detail::is_phone_menu_open(ctx, efv)) {
                (void)detail::close_phone_menu(ctx);
                ctx.clock->sleep_s(poll_s);
                continue;
            }
            const int exit_pop = dismiss_routine_reward_popup(ctx, res, "络米足迹退出时", 2, /*assume_clicked=*/false);
            if (exit_pop < 0) {
                break;
            }
            if (exit_pop > 0) {
                ctx.clock->sleep_s(poll_s);
                continue;
            }
            // 防误点主世界「背包」：仅在视觉模板明确命中 close_x 或确认仍在足迹手册内时才点击关闭。
            bool clicked_close = false;
            if (ctx.vision != nullptr) {
                if (const auto close_pt = ctx.vision->claim.find_close_x(efv, *ctx.mapper, 0.78);
                    close_pt.has_value()) {
                    (void)ctx.touch->click(close_pt->x, close_pt->y);
                    clicked_close = true;
                }
            }
            if (!clicked_close && in_fp(efv)) {
                const Point fb = ctx.mapper->point("close_button");
                (void)ctx.touch->click(fb.x, fb.y);
            }
            ctx.clock->sleep_s(poll_s);
        }
        if (!res.exited_to_hud && !ctx.should_stop()) {
            if (auto fc_end = ctx.frames->capture(); fc_end.ok() && !fc_end.value.empty()) {
                res.exited_to_hud = is_confirmed_world_hud(fc_end.value.view());
            }
        }
    }

    if (!res.ok) {
        if (res.message.empty()) res.message = "络米足迹手册领取失败";
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else if (res.claim_unverified && res.claimed_count == 0) {
        res.message = "络米足迹点击领取未确认状态变更";
    } else {
        res.message = "络米足迹手册领取完成";
    }
    return res;
}

namespace detail {

namespace {

struct HudBadgeScanResult {
    std::optional<Point> entry_pt;
    bool any_badge = false;
};

HudBadgeScanResult locate_hud_footprints_badge_entry(TaskContext& ctx, const ImageView& frame) {
    HudBadgeScanResult scan{};
    const int fw = frame.width();
    const int fh = frame.height();
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect badge_roi = ctx.mapper->map_roi({Anchor::TopRight, -420.0, 0.0, 420.0, 62.0});
    auto badges = ctx.vision->claim.find_gift_badges(frame, badge_roi, s, 0.62);
    if (badges.empty()) {
        const Rect fp_corner = ctx.mapper->map_roi({Anchor::TopRight, -138.0, 6.0, 40.0, 36.0})
                                   .clamped(fw, fh);
        if (!fp_corner.empty() && frame.channels() >= 3) {
            const int ch = frame.channels();
            int orange_px = 0;
            int white_px = 0;
            for (int y = fp_corner.y; y < fp_corner.bottom(); ++y) {
                const std::uint8_t* row = frame.ptr(0, y);
                for (int x = fp_corner.x; x < fp_corner.right(); ++x) {
                    const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                    const int b = px[0];
                    const int g = px[1];
                    const int r = px[2];
                    const int mx = std::max({r, g, b});
                    const int mn = std::min({r, g, b});
                    if (r > 195 && g >= 80 && g <= 185 && b < 95 && (r - b) > 110) {
                        ++orange_px;
                    } else if (mx > 210 && (mx - mn) < 50) {
                        ++white_px;
                    }
                }
            }
            const int min_orange = std::max(60, static_cast<int>(std::lround(140.0 * s * s)));
            const int min_white = std::max(20, static_cast<int>(std::lround(45.0 * s * s)));
            if (orange_px >= min_orange && white_px >= min_white) {
                badges.push_back(BadgeHit{fp_corner.center(), fp_corner, 0.70});
            }
        }
    }
    if (badges.empty()) {
        return scan;
    }
    scan.any_badge = true;

    static const std::initializer_list<std::string_view> kEntryKws = {
        "络米足迹", "足迹", "足跡", "Footprints", "Loomi",
    };
    static const std::vector<std::string_view> kForbidKws = {
        "街市导览", "导览", "活动中心", "活动", "星海唤舟", "星湾", "星球建设", "背包",
    };

    for (const auto& b : badges) {
        const int lx = std::clamp(b.center.x - static_cast<int>(std::lround(66.0 * s)), 0, std::max(0, fw - 1));
        const int ly = std::clamp(b.center.y + static_cast<int>(std::lround(22.0 * s)), 0, std::max(0, fh - 1));
        const int lw = std::min(static_cast<int>(std::lround(90.0 * s)), fw - lx);
        const int lh = std::min(static_cast<int>(std::lround(54.0 * s)), fh - ly);
        if (lw < 20 || lh < 14) continue;
        const auto hit = find_ocr_roi(ctx, frame, {lx, ly, lw, lh}, kEntryKws);
        if (!hit.has_value()) continue;
        std::vector<std::string> one_text = {hit->text};
        if (contains_any_keyword(one_text, kForbidKws)) continue;
        const int cx = std::clamp(b.center.x - static_cast<int>(std::lround(26.0 * s)), 20, std::max(20, fw - 20));
        const int cy = std::clamp(b.center.y + static_cast<int>(std::lround(20.0 * s)), 20, std::max(20, fh - 20));
        scan.entry_pt = Point{cx, cy};
        return scan;
    }
    return scan;
}

std::optional<Point> locate_hud_footprints_text_entry(TaskContext& ctx, const ImageView& frame) {
    static const std::initializer_list<std::string_view> kEntryKws = {
        "络米足迹", "足迹", "足跡", "Footprints", "Loomi",
    };
    static const std::vector<std::string_view> kForbidKws = {
        "街市导览", "导览", "活动中心", "活动", "星海唤舟", "星湾", "星球建设", "背包",
    };
    const Rect hud_roi = ctx.mapper->map_roi({Anchor::TopRight, -380.0, 0.0, 380.0, 100.0});
    const auto hit = find_ocr_roi(ctx, frame, hud_roi, kEntryKws);
    if (!hit.has_value()) return std::nullopt;
    std::vector<std::string> one_text = {hit->text};
    if (contains_any_keyword(one_text, kForbidKws)) return std::nullopt;
    return hit->box.center();
}

HudFootprintsClaimResult execute_hud_footprints_claim(TaskContext& ctx,
                                                      const ImageView& frame,
                                                      HudFootprintsClaimState& state,
                                                      bool force_open_without_badge,
                                                      bool daily_only,
                                                      bool is_scheduled_run,
                                                      double settle_wait_s) {
    HudFootprintsClaimResult out{};
    const int fw = frame.width();
    const int fh = frame.height();
    if (fh < 90 || fw < 420) {
        out.reason = "frame_too_small";
        return out;
    }

    // 阶段 1：零 OCR 预检右上角角标条（单次扫描同时返回入口坐标与是否存在角标）；若为定点兜底未见角标，再通过右上 HUD 文字直定位。
    const HudBadgeScanResult badge_scan = locate_hud_footprints_badge_entry(ctx, frame);
    std::optional<Point> entry_pt = badge_scan.entry_pt;
    const bool had_badge_candidate = entry_pt.has_value();
    if (!entry_pt.has_value() && !force_open_without_badge) {
        out.reason = badge_scan.any_badge ? "not_footprints_badge" : "no_badge";
        return out;
    }
    if (!entry_pt.has_value() && force_open_without_badge) {
        entry_pt = locate_hud_footprints_text_entry(ctx, frame);
        if (!entry_pt.has_value()) {
            // 零触控未定位到入口：未发生任何屏幕点击，绝不置 triggered=true 触发调用方“未回主世界强停钓鱼”；
            // 由上层调度器单独计入定时重试失败并在冷却（120s）后重试。
            out.triggered = false;
            out.opened = false;
            out.returned_to_hud = true;
            out.reason = "entry_not_found";
            return out;
        }
    }

    ctx.touch->release_all();
    ++state.attempts;
    out.triggered = true;

    if (settle_wait_s > 0.05 && !ctx.should_stop()) {
        emit_info(ctx, is_scheduled_run
                           ? "已到达每日定点领取窗口，准备打开「络米足迹」核查奖励……"
                           : (had_badge_candidate ? "检测到右上角「络米足迹」礼包角标，准备打开领取奖励……"
                                                  : "到达「络米足迹」检查周期，准备打开领取奖励……"));
        ctx.clock->sleep_s(std::clamp(settle_wait_s, 0.2, 1.5));
        if (ctx.should_stop()) {
            out.returned_to_hud = false;
            out.reason = "stopped";
            return out;
        }
    }

    static const std::initializer_list<std::string_view> kHeaderKws = {
        "足迹手册", "络米足迹", "常驻",
    };
    const Rect header_roi = map_720(*ctx.mapper, 30, 15, 260, 75);
    const Rect daily_hint_roi = map_720(*ctx.mapper, 20, 92, 960, 198);
    auto is_still_in_fp = [&](const ImageView& fv) {
        return find_ocr_roi(ctx, fv, header_roi, kHeaderKws).has_value() ||
               find_ocr_roi(ctx, fv, daily_hint_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
    };
    auto is_world_hud = [&](const ImageView& fv) {
        if (is_still_in_fp(fv)) return false;
        return is_main_world_hud(ctx, fv);
    };
    auto close_to_main_hud = [&]() -> bool {
        constexpr double kClosePollS = 0.8;
        for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
            auto fc = ctx.frames->capture();
            if (!fc.ok() || fc.value.empty()) return false;
            const ImageView fv = fc.value.view();
            const int exit_pop = dismiss_reward_popup(ctx, 2);
            if (exit_pop < 0) {
                return false;
            }
            if (exit_pop > 0) {
                ctx.clock->sleep_s(kClosePollS);
                continue;
            }
            if (is_world_hud(fv)) {
                return true;
            }
            // 防误点「背包」护栏：仅当模板匹配到右上角 close_x 或确认仍在足迹页时才点击关闭。
            if (ctx.vision != nullptr) {
                if (const auto x_pt = ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.78); x_pt.has_value()) {
                    (void)ctx.touch->click(x_pt->x, x_pt->y);
                    ctx.clock->sleep_s(kClosePollS);
                    continue;
                }
            }
            if (is_still_in_fp(fv)) {
                const Point fb = ctx.mapper->point("close_button");
                (void)ctx.touch->click(fb.x, fb.y);
            }
            ctx.clock->sleep_s(kClosePollS);
        }
        auto fc = ctx.frames->capture();
        return fc.ok() && !fc.value.empty() && is_world_hud(fc.value.view());
    };

    // 点击入口后改为每 0.8s 动态轮询确认进入手册页（最多 6 次 = 4.8s）。
    (void)ctx.touch->click(entry_pt->x, entry_pt->y);
    bool opened = false;
    for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(0.8);
        auto fc = ctx.frames->capture();
        if (fc.ok() && !fc.value.empty() && is_still_in_fp(fc.value.view())) {
            opened = true;
            break;
        }
    }

    if (!opened) {
        out.opened = false;
        out.returned_to_hud = !ctx.should_stop() && close_to_main_hud();
        out.reason = ctx.should_stop() ? "stopped" : "open_failed";
        return out;
    }

    out.opened = true;
    ClaimFootprintsConfig fp_cfg{};
    fp_cfg.max_rounds = 18;
    fp_cfg.daily_only = daily_only;
    fp_cfg.poll_interval_s = 0.8;
    fp_cfg.max_page_polls = 10;
    const ClaimTaskResult fp_res = run_claim_footprints(ctx, fp_cfg);
    out.claimed = fp_res.claimed_count;
    out.claimed_perm = fp_res.perm_claimed_count;
    out.claimed_daily = fp_res.daily_claimed_count;
    out.claim_unverified = fp_res.claim_unverified;
    out.returned_to_hud = !ctx.should_stop() && (fp_res.exited_to_hud || close_to_main_hud());

    state.total_claimed += out.claimed;
    state.total_claimed_perm += out.claimed_perm;
    state.total_claimed_daily += out.claimed_daily;

    if (ctx.should_stop()) {
        out.reason = "stopped";
    } else if (!out.returned_to_hud) {
        out.reason = "close_failed";
    } else if (out.claim_unverified && out.claimed == 0) {
        out.reason = "claim_unverified";
    } else if (out.claimed > 0) {
        out.reason = "claimed";
    } else {
        out.reason = "nothing_claimed";
    }
    return out;
}

} // namespace

HudFootprintsClaimResult maybe_claim_hud_footprints(TaskContext& ctx,
                                                    const ImageView& frame,
                                                    HudFootprintsClaimState& state,
                                                    double after_claim_cooldown_s,
                                                    double zero_claim_cooldown_s,
                                                    double open_fail_cooldown_s,
                                                    double settle_wait_s) {
    HudFootprintsClaimResult out{};
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.vision || frame.empty()) {
        out.reason = "not_ready";
        return out;
    }

    const double now = ctx.clock->now_s();
    if (now < state.cooldown_until) {
        out.reason = "cooldown";
        return out;
    }

    out = execute_hud_footprints_claim(ctx, frame, state,
                                       /*force_open_without_badge=*/false,
                                       /*daily_only=*/false,
                                       /*is_scheduled_run=*/false,
                                       settle_wait_s);
    if (!out.triggered) {
        return out;
    }
    if (!out.opened) {
        state.cooldown_until = ctx.clock->now_s() + open_fail_cooldown_s;
        emit_warn(ctx, "检测到右上角「络米足迹」角标但未能打开界面，已跳过并暂缓检测");
        return out;
    }
    if (!out.returned_to_hud) {
        state.cooldown_until = ctx.clock->now_s() + open_fail_cooldown_s;
        emit_warn(ctx, "「络米足迹」领奖后未能确认返回主世界 HUD，不报告恢复成功");
        return out;
    }
    if (out.claimed > 0) {
        state.cooldown_until = ctx.clock->now_s() + after_claim_cooldown_s;
        emit_ok(ctx, "「络米足迹」已快捷领取奖励 " + std::to_string(out.claimed) +
                         " 项并确认返回主世界，继续钓鱼");
    } else {
        state.cooldown_until = ctx.clock->now_s() + zero_claim_cooldown_s;
        emit_info(ctx, "「络米足迹」当前无可领奖励，已返回继续钓鱼");
    }
    return out;
}

HudFootprintsClaimResult maybe_claim_hud_footprints_scheduled(TaskContext& ctx,
                                                              const ImageView& frame,
                                                              HudFootprintsClaimState& state,
                                                              FootprintsBoundaryKind boundary,
                                                              const WallLocalTime* wall_override) {
    HudFootprintsClaimResult out{};
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.vision || frame.empty()) {
        out.reason = "not_ready";
        return out;
    }

    const double now_s = ctx.clock->now_s();
    if (!state.scheduler_initialized) {
        state.scheduler.start_session(now_s);
        state.scheduler_initialized = true;
    }
    if (state.scheduler.consume_invalid_time_warning()) {
        emit_warn(ctx, "定时领取络米足迹时间配置无效（" + state.scheduler.config().schedule_time +
                           "），已自动回退使用默认时间 05:50");
    }

    const WallLocalTime local_now = (wall_override != nullptr) ? *wall_override : WallLocalTime::now_local();
    const FootprintsDecision dec = state.scheduler.evaluate(now_s, local_now, boundary);
    if (!dec.should_check) {
        out.reason = dec.reason;
        return out;
    }

    out = execute_hud_footprints_claim(ctx, frame, state,
                                       dec.force_open_without_badge,
                                       dec.daily_only,
                                       dec.is_scheduled_run,
                                       /*settle_wait_s=*/0.8);

    FootprintsAttemptOutcome outcome{};
    // 定时窗口内零触控未定位到入口（entry_not_found）不置 out.triggered 以免误杀整夜挂机钓鱼，
    // 但仍需向调度器上报一次定点尝试失败，以触发退避冷却（120s）与有限重试而不误标本日完成。
    const bool scheduled_entry_miss = dec.is_scheduled_run && out.reason == "entry_not_found";
    outcome.triggered = out.triggered || scheduled_entry_miss;
    outcome.opened = out.opened;
    outcome.returned_to_hud = out.returned_to_hud;
    outcome.claim_unverified = out.claim_unverified;
    outcome.claimed_count = out.claimed;
    outcome.is_scheduled_run = dec.is_scheduled_run;
    outcome.reason = out.reason;

    const WallLocalTime end_local = (wall_override != nullptr) ? *wall_override : WallLocalTime::now_local();
    state.scheduler.record_attempt_result(outcome, ctx.clock->now_s(), end_local);

    if (!out.triggered) {
        if (scheduled_entry_miss) {
            emit_warn(ctx, "每日定点领取「络米足迹」本帧未定位到右上入口（未触屏），已跳过并将在冷却后重试");
        }
        return out;
    }
    if (!out.opened) {
        emit_warn(ctx, dec.is_scheduled_run
                           ? "每日定点领取「络米足迹」未能打开手册，未标记本日完成，将在冷却后重试"
                           : "检测到「络米足迹」角标但未能打开手册，已跳过并暂缓检测");
        return out;
    }
    if (!out.returned_to_hud) {
        emit_warn(ctx, dec.is_scheduled_run
                           ? "每日定点领取「络米足迹」后未能确认返回主世界 HUD，未标记本日完成"
                           : "「络米足迹」领奖后未能确认返回主世界 HUD");
        return out;
    }
    if (out.claim_unverified && out.claimed == 0) {
        emit_warn(ctx, "「络米足迹」领取点击后未确认状态变化，未标记成功/完成");
        return out;
    }
    if (out.claimed > 0) {
        emit_ok(ctx, (dec.is_scheduled_run ? std::string("每日定点领取「络米足迹」完成：")
                                           : std::string("顺手领取「络米足迹」完成：")) +
                         "共 " + std::to_string(out.claimed) + " 项（常驻 " +
                         std::to_string(out.claimed_perm) + " / 每日 " +
                         std::to_string(out.claimed_daily) + "），已确认返回继续钓鱼");
    } else if (dec.is_scheduled_run) {
        emit_info(ctx, "每日定点检查「络米足迹」当前无可领奖励，已确认返回，本日不再重复打开");
    } else {
        emit_info(ctx, "「络米足迹」当前无可领奖励，已确认返回继续钓鱼");
    }
    return out;
}

bool maybe_untrack_left_memo(TaskContext& ctx, const ImageView& frame) {
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.ocr || frame.empty()) {
        return false;
    }
    const Rect left_memo_roi = map_720(*ctx.mapper, 16, 105, 385, 215);
    const auto hits = ocr_roi(ctx, frame, left_memo_roi);
    if (hits.empty()) {
        return false;
    }
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    bool has_real_quest_text = false;
    for (const auto& h : hits) {
        if (h.text.size() < 4) continue;
        texts.push_back(h.text);
        has_real_quest_text = true;
    }
    if (!has_real_quest_text) {
        return false;
    }
    // 左侧为「备忘录暂无追踪 / 查看备忘录」或非备忘录提示（渔获/体力/背包）时直接跳过。
    static const std::vector<std::string_view> kNoTrackKws = {
        "暂无追踪", "查看备忘录", "未追踪", "获得", "钓获", "上鱼", "体力", "背包", "鱼线",
    };
    if (contains_any_keyword(texts, kNoTrackKws)) {
        return false;
    }
    // 二次确认处于主世界 HUD（右上角有星湾/络米足迹/背包），避免在弹窗或加载页误点。
    if (!is_main_world_hud(ctx, frame)) {
        return false;
    }

    // 优先处理左上角胶囊开关的右侧图钉页（「每日当季足迹」等固定列表）：
    // 实机 720p 实测左侧日志图标中心 (88, 138)（右侧图钉中心 (190, 138)），点击左侧日志图标切换收起，避免文字遮挡左侧海面与鱼影。
    static const std::vector<std::string_view> kPinnedFootprintKws = {
        "每日当季足迹", "当季足迹", "每日足迹", "每日當季足跡", "當季足跡",
        "沙滩拾取", "沙灘拾取", "今日伐木", "星空街市", "收获10朵", "收穫10朵",
    };
    if (contains_any_keyword(texts, kPinnedFootprintKws)) {
        ctx.touch->release_all();
        emit_info(ctx, "检测到左上角图钉固定任务栏（每日当季足迹），点击左侧日志图标 (88,138) 收起以避免文字遮挡……");
        const Point log_icon_pt = map_pt_720(*ctx.mapper, 88, 138);
        (void)ctx.touch->click(log_icon_pt.x, log_icon_pt.y);
        ctx.clock->sleep_s(0.45);
        // 复核是否已切换：仅当「每日当季足迹」关键词消失时才确认收起成功。
        if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
            const auto after_hits = ocr_roi(ctx, after.value.view(), left_memo_roi);
            std::vector<std::string> after_texts;
            for (const auto& h : after_hits) {
                if (h.text.size() >= 4) after_texts.push_back(h.text);
            }
            if (!contains_any_keyword(after_texts, kPinnedFootprintKws)) {
                emit_ok(ctx, "已点击左侧日志图标收起「每日当季足迹」任务栏");
                return true;
            }
            emit_warn(ctx, "点击左侧日志图标后「每日当季足迹」仍可见，跳过手机备忘录流程");
        }
        return false;
    }

    ctx.touch->release_all();
    emit_info(ctx, "检测到左侧存在备忘录任务追踪，打开手机进入「备忘录」取消追踪……");

    if (!open_phone_menu(ctx)) {
        emit_warn(ctx, "打开手机菜单失败，跳过取消备忘录追踪");
        return false;
    }
    if (ctx.should_stop()) return false;

    Point memo_pt = map_pt_720(*ctx.mapper, 408, 413);
    if (auto pc = ctx.frames->capture(); pc.ok() && !pc.value.empty()) {
        if (auto mhit = find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"备忘录", "備忘錄"}); mhit) {
            memo_pt = mhit->box.center();
            // 文字标签在图标正下方约 50px，轻移至图标中心更稳。
            const double s = std::max(0.25, ctx.mapper->scale());
            memo_pt.y = std::max(20, memo_pt.y - static_cast<int>(std::lround(36.0 * s)));
        }
    }
    (void)ctx.touch->click(memo_pt.x, memo_pt.y);
    ctx.clock->sleep_s(0.90);

    const Rect memo_tabs_roi = map_720(*ctx.mapper, 35, 15, 480, 72);
    const Rect untrack_roi = map_720(*ctx.mapper, 960, 575, 300, 100);
    auto in_memo = [&](const ImageView& fv) {
        return find_ocr_roi(ctx, fv, memo_tabs_roi, {"主要备忘", "友邻备忘", "主要備忘", "友鄰備忘"}).has_value() ||
               find_ocr_roi(ctx, fv, untrack_roi, {"取消追踪", "开始追踪"}).has_value();
    };

    bool memo_opened = false;
    for (int i = 0; i < 6 && !ctx.should_stop(); ++i) {
        if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty() && in_memo(mc.value.view())) {
            memo_opened = true;
            break;
        }
        ctx.clock->sleep_s(0.30);
    }

    bool untracked = false;
    if (memo_opened && !ctx.should_stop()) {
        auto try_click_untrack = [&]() -> bool {
            auto mc = ctx.frames->capture();
            if (!mc.ok() || mc.value.empty()) return false;
            auto uhit = find_ocr_roi(ctx, mc.value.view(), untrack_roi, {"取消追踪", "取消追蹤"});
            if (!uhit.has_value()) return false;
            (void)ctx.touch->click(uhit->box.center().x, uhit->box.center().y);
            ctx.clock->sleep_s(0.55);
            if (auto after = ctx.frames->capture(); after.ok() && !after.value.empty()) {
                return !find_ocr_roi(ctx, after.value.view(), untrack_roi, {"取消追踪", "取消追蹤"}).has_value() ||
                       find_ocr_roi(ctx, after.value.view(), untrack_roi, {"开始追踪", "開始追蹤"}).has_value();
            }
            return false;
        };
        untracked = try_click_untrack();
        if (!untracked && !ctx.should_stop()) {
            // 当前页签不是被追踪任务所在页签时，依次切「主要备忘」(158,50) 与「友邻备忘」(388,50) 检查。
            const std::array<Point, 2> tab_pts = {
                map_pt_720(*ctx.mapper, 158, 50),
                map_pt_720(*ctx.mapper, 388, 50),
            };
            for (const Point& tp : tab_pts) {
                if (ctx.should_stop()) break;
                (void)ctx.touch->click(tp.x, tp.y);
                ctx.clock->sleep_s(0.45);
                if (try_click_untrack()) {
                    untracked = true;
                    break;
                }
            }
        }
        // 关闭备忘录页面（实测退回手机应用菜单）再关闭手机菜单回到 3D 主世界。
        if (!ctx.should_stop()) {
            if (auto cc = ctx.frames->capture(); cc.ok() && !cc.value.empty()) {
                click_close_x_or_fallback(ctx, cc.value.view());
            } else {
                const Point cx = map_pt_720(*ctx.mapper, 1212, 52);
                (void)ctx.touch->click(cx.x, cx.y);
            }
            ctx.clock->sleep_s(0.75);
        }
    }

    if (!ctx.should_stop()) {
        (void)close_phone_menu(ctx);
        ctx.clock->sleep_s(0.45);
    }
    if (untracked) {
        emit_ok(ctx, "已取消左侧备忘录任务追踪并回到主世界，继续钓鱼");
    } else {
        emit_info(ctx, "备忘录中未找到待取消追踪项，已返回主世界继续钓鱼");
    }
    return untracked;
}

} // namespace detail

// ---- PetitClaimEncyclopedia（万象收藏） ----
namespace {

struct EncyclopediaMainTarget {
    std::string name;
    Point click_pt{};
};

std::optional<EncyclopediaMainTarget> map_encyclopedia_main_target_named(const Point& badge_pt,
                                                                         const CoordMapper& mapper) {
    struct Entry { const char* name; double x; double y; };
    constexpr Entry kTargets[] = {
        {"植物", 584, 238}, {"杂物", 1014, 244}, {"家具", 258, 478},
        {"服饰", 872, 399}, {"生物", 598, 535},  {"菜肴", 995, 577},
        {"当前收藏值", 147, 655},
    };
    const double s = std::max(0.25, mapper.scale());
    std::optional<EncyclopediaMainTarget> best;
    double best_dist = 150.0 * s;
    for (const auto& e : kTargets) {
        const Point pt = detail::map_pt_720(mapper, e.x, e.y);
        if (pt.x > badge_pt.x + 18.0 * s || pt.y < badge_pt.y - 18.0 * s) continue;
        const double d = std::hypot(pt.x - badge_pt.x, pt.y - badge_pt.y);
        if (d <= best_dist) {
            best_dist = d;
            best = EncyclopediaMainTarget{e.name, pt};
        }
    }
    return best;
}

bool is_encyclopedia_main_desk_frame(TaskContext& ctx, const ImageView& fv) {
    const Rect header_roi = detail::map_720(*ctx.mapper, 20, 15, 220, 75);
    for (const auto& h : detail::ocr_roi(ctx, fv, header_roi)) {
        if (h.text.find("万象收藏") != std::string::npos && h.text.find("收藏值") == std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_encyclopedia_value_header_frame(TaskContext& ctx, const ImageView& fv) {
    const Rect value_hdr_roi = detail::map_720(*ctx.mapper, 20, 15, 280, 75);
    return detail::find_ocr_roi(ctx, fv, value_hdr_roi, {"收藏值"}).has_value();
}

bool is_encyclopedia_reward_popup_frame(TaskContext& ctx, const ImageView& fv) {
    const auto p_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_prompt"));
    if (ClaimVision::is_reward_popup_prompt(p_hits)) return true;
    const auto t_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_title"));
    return ClaimVision::is_reward_popup_title(t_hits);
}

// 跳过万象收藏值入口的新增记录提示页（「有XX条新的万象记录」）、单条结算页（「跳过」/「总计收藏值」/「下一个」）与「确认」页（对齐上游 #322）。
Image settle_encyclopedia_value_intro(TaskContext& ctx, ClaimTaskResult& res, double max_wait_s = 15.0) {
    const Rect confirm_roi = detail::map_720(*ctx.mapper, 860, 610, 360, 100);
    const Rect splash_roi = detail::map_720(*ctx.mapper, 260, 180, 760, 260);
    const Rect skip_roi = detail::map_720(*ctx.mapper, 1080, 0, 200, 90);
    const Rect card_roi = detail::map_720(*ctx.mapper, 500, 350, 380, 260);
    const Point skip_fb = detail::map_pt_720(*ctx.mapper, 1195, 34);
    const Point splash_click = detail::map_pt_720(*ctx.mapper, 640, 660);

    const double deadline = ctx.clock->now_s() + max_wait_s;
    Image prev_frame;
    int quiet_polls = 0;
    int splash_polls = 0;
    int splash_clicks = 0;
    int skip_attempts = 0;
    int confirm_clicks = 0;

    auto cap = ctx.frames->capture();
    if (!cap.ok()) return {};
    Image frame = std::move(cap.value);

    while (!ctx.should_stop() && !frame.empty()) {
        const ImageView fv = frame.view();
        if (is_encyclopedia_main_desk_frame(ctx, fv) || is_encyclopedia_value_header_frame(ctx, fv)) {
            return frame;
        }
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏结算", 4, /*assume_clicked=*/false) < 0) {
                return {};
            }
            prev_frame = {};
            quiet_polls = 0;
            splash_polls = 0;
            auto nc = ctx.frames->capture();
            if (!nc.ok()) return {};
            frame = std::move(nc.value);
            continue;
        }
        if (auto confirm_hit = detail::find_ocr_roi(ctx, fv, confirm_roi, {"确认"}, /*exact=*/true);
            confirm_hit.has_value() && confirm_clicks < 4) {
            detail::click_hit_or(ctx, confirm_hit, confirm_hit->box.center());
            ++confirm_clicks;
            ctx.clock->sleep_s(0.75);
            prev_frame = {};
            quiet_polls = 0;
            splash_polls = 0;
            auto nc = ctx.frames->capture();
            if (!nc.ok()) return {};
            frame = std::move(nc.value);
            continue;
        }
        const auto skip_hit = detail::find_ocr_roi(ctx, fv, skip_roi, {"跳过", "Skip"});
        const auto card_hit = skip_hit.has_value()
                                  ? std::optional<OcrHit>{}
                                  : detail::find_ocr_roi(ctx, fv, card_roi, {"总计收藏值", "下一个"});
        if ((skip_hit.has_value() || card_hit.has_value()) && skip_attempts < 6) {
            if (skip_hit.has_value()) {
                detail::click_hit_or(ctx, skip_hit, skip_fb);
            } else if (skip_attempts >= 2 && card_hit.has_value() &&
                       card_hit->text.find("下一个") != std::string::npos) {
                detail::click_hit_or(ctx, card_hit, skip_fb);
            } else {
                (void)ctx.touch->click(skip_fb.x, skip_fb.y);
            }
            ++skip_attempts;
            ctx.clock->sleep_s(0.75);
            prev_frame = {};
            quiet_polls = 0;
            splash_polls = 0;
            auto nc = ctx.frames->capture();
            if (!nc.ok()) return {};
            frame = std::move(nc.value);
            continue;
        }
        if (detail::find_ocr_roi(ctx, fv, splash_roi, {"新的万象记录", "万象记录", "稀有记录"}).has_value()) {
            // 底部星球发光粒子动画持续变化，命中提示文案后短防抖（3 轮）即点击推进（对齐上游 #322）。
            quiet_polls = 0;
            ++splash_polls;
            if (splash_polls >= 3 && splash_clicks < 6) {
                (void)ctx.touch->click(splash_click.x, splash_click.y);
                ++splash_clicks;
                splash_polls = 0;
                ctx.clock->sleep_s(0.65);
                prev_frame = {};
                auto nc = ctx.frames->capture();
                if (!nc.ok()) return {};
                frame = std::move(nc.value);
                continue;
            }
        } else {
            splash_polls = 0;
            const bool animating = prev_frame.empty() || ClaimVision::is_frame_animating(prev_frame.view(), fv);
            if (animating) {
                quiet_polls = 0;
            } else if (++quiet_polls >= 4) {
                return frame;
            }
        }
        if (ctx.clock->now_s() >= deadline) {
            return frame;
        }
        prev_frame = frame.clone();
        ctx.clock->sleep_s(0.35);
        auto nc = ctx.frames->capture();
        if (!nc.ok()) return {};
        frame = std::move(nc.value);
    }
    return frame;
}

// 子页点击右上关闭 × 后轮询等待「万象收藏」主桌恢复（最长 2.5s，兼容淡入动画超过 0.5s，
// 防止主循环首帧误判离页直接 break 导致漏领后续分类礼盒与漏关主桌）。
bool wait_encyclopedia_main_desk_after_close(TaskContext& ctx,
                                             ClaimTaskResult& res,
                                             double timeout_s = 2.5) {
    if (!ctx.frames || !ctx.clock || !ctx.mapper || ctx.should_stop()) return false;
    const double start_t = ctx.clock->now_s();
    const double deadline = start_t + std::clamp(timeout_s, 0.5, 4.0);
    bool retried_close_x = false;
    const Rect sub_hdr_roi = detail::map_720(*ctx.mapper, 70, 15, 220, 75);
    while (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
        ctx.clock->sleep_s(0.25);
        if (ctx.should_stop()) return false;
        auto pc = ctx.frames->capture();
        if (!pc.ok() || pc.value.empty()) return false;
        const ImageView fv = pc.value.view();
        if (is_encyclopedia_main_desk_frame(ctx, fv)) {
            return true;
        }
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏回主桌", 4, /*assume_clicked=*/false) < 0) {
                return false;
            }
            continue;
        }
        if (!retried_close_x && (ctx.clock->now_s() - start_t) >= 1.25 &&
            (is_encyclopedia_value_header_frame(ctx, fv) ||
             detail::find_ocr_roi(ctx, fv, sub_hdr_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value())) {
            retried_close_x = true;
            detail::click_close_x_or_fallback(ctx, fv);
        }
    }
    return false;
}

// 领取「当前收藏值 / 万象收藏值」子页全部档位：含新增记录跳过、标题先于卡片淡入等待与离页防穿透护栏（对齐上游 #322/#409）。
// 返回 false 表示触发网络致命止损，调用方需直接返回 res。
bool claim_encyclopedia_value_page(TaskContext& ctx,
                                   ClaimTaskResult& res,
                                   NetworkReconnectGuard& net_guard,
                                   double s,
                                   int max_steps) {
    const Rect confirm_roi = detail::map_720(*ctx.mapper, 860, 610, 360, 100);
    const Rect skip_roi = detail::map_720(*ctx.mapper, 1080, 0, 200, 90);
    const Rect card_roi = detail::map_720(*ctx.mapper, 500, 350, 380, 260);
    const Rect splash_roi = detail::map_720(*ctx.mapper, 260, 180, 760, 260);
    const Rect claim_area = detail::map_720(*ctx.mapper, 100, 90, 1080, 600);
    const Rect badge_area = detail::map_720(*ctx.mapper, 80, 90, 1120, 600);

    int claimed_here = 0;
    int resettle_count = 0;
    int post_claim_settle_left = 0;
    int entry_anim_waits_left = 8;
    int quiet_empty_polls = 0;
    bool left_page = false;
    Image prev_frame;

    Image frame = settle_encyclopedia_value_intro(ctx, res);
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
        return false;
    }
    const int step_limit = std::clamp(max_steps, 4, 28);
    for (int step = 0; step < step_limit && !ctx.should_stop(); ++step) {
        if (step > 0) {
            auto nc = ctx.frames->capture();
            if (!nc.ok() || nc.value.empty()) {
                mark_routine_capture_failed(res, "万象收藏值子页", nc.error);
                return false;
            }
            frame = std::move(nc.value);
        }
        if (frame.empty()) {
            if (ctx.should_stop()) {
                res.ok = false;
                res.message = "已手动停止";
            } else {
                mark_routine_capture_failed(res, "万象收藏值子页入场", "");
            }
            return false;
        }
        const ImageView fv = frame.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        } else if (nr.recovered()) {
            prev_frame = {};
            quiet_empty_polls = 0;
            continue;
        }
        if (is_encyclopedia_main_desk_frame(ctx, fv)) {
            left_page = true;
            break;
        }
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏值页", 4, /*assume_clicked=*/false) < 0) {
                return false;
            }
            prev_frame = {};
            continue;
        }
        if (!is_encyclopedia_value_header_frame(ctx, fv)) {
            if (auto confirm_hit = detail::find_ocr_roi(ctx, fv, confirm_roi, {"确认"}, /*exact=*/true);
                confirm_hit.has_value()) {
                detail::click_hit_or(ctx, confirm_hit, confirm_hit->box.center());
                ctx.clock->sleep_s(0.75);
                frame = settle_encyclopedia_value_intro(ctx, res);
                prev_frame = {};
                quiet_empty_polls = 0;
                continue;
            }
            const bool is_settle_screen =
                detail::find_ocr_roi(ctx, fv, skip_roi, {"跳过", "Skip"}).has_value() ||
                detail::find_ocr_roi(ctx, fv, card_roi, {"总计收藏值", "下一个"}).has_value() ||
                detail::find_ocr_roi(ctx, fv, splash_roi, {"新的万象记录", "万象记录", "稀有记录"}).has_value();
            if (is_settle_screen) {
                if (resettle_count < 2) {
                    ++resettle_count;
                    frame = settle_encyclopedia_value_intro(ctx, res);
                    prev_frame = {};
                    quiet_empty_polls = 0;
                    continue;
                }
                break;
            }
            if (post_claim_settle_left > 0) {
                --post_claim_settle_left;
                prev_frame = frame.clone();
                ctx.clock->sleep_s(0.35);
                continue;
            }
            // 离页防误点护栏（#409）：既非收藏值标题也无结算页特征，禁止穿透点击其他界面角标。
            left_page = true;
            break;
        }

        auto claim = detail::find_ocr_roi(ctx, fv, claim_area, {"一键领取", "全部领取", "领取全部", "领取奖励", "领取"}, /*exact=*/true);
        if (claim.has_value() && !ClaimVision::is_forbidden_claim_text(claim->text)) {
            const Image before_sig = ClaimVision::header_signature(fv, claim_area);
            const Point claim_pt = claim->box.center();
            if (!click_target_checked(ctx, claim, claim_pt)) break;
            ctx.clock->sleep_s(0.55);
            const int popped = dismiss_routine_reward_popup(
                ctx, res, "万象收藏值领取后", 4, /*assume_clicked=*/true);
            if (popped < 0) {
                return false;
            }
            bool verified = (popped > 0);
            if (!verified && !ctx.should_stop()) {
                auto pc = ctx.frames->capture();
                if (!pc.ok() || pc.value.empty()) {
                    mark_routine_capture_failed(res, "万象收藏值领后确认", pc.error);
                    return false;
                }
                const auto after_btn = detail::find_ocr_roi(
                    ctx, pc.value.view(), claim_area, {"一键领取", "全部领取", "领取全部", "领取奖励", "领取"}, /*exact=*/true);
                const bool btn_gone = !after_btn.has_value() ||
                                      std::hypot(static_cast<double>(after_btn->box.center().x - claim_pt.x),
                                                 static_cast<double>(after_btn->box.center().y - claim_pt.y)) > 28.0 * s;
                const bool area_changed = !ClaimVision::is_same_header(
                    before_sig.view(),
                    ClaimVision::header_signature(pc.value.view(), claim_area).view());
                verified = (btn_gone || area_changed);
            }
            if (verified) {
                ++res.claimed_count;
                ++claimed_here;
            } else {
                res.claim_unverified = true;
                break;
            }
            post_claim_settle_left = 2;
            quiet_empty_polls = 0;
            prev_frame = frame.clone();
            continue;
        }
        if (ctx.vision) {
            const auto bs = ctx.vision->claim.find_gift_badges(fv, badge_area, s);
            if (!bs.empty()) {
                const Point b = bs.front().center;
                const Image before_sig = ClaimVision::header_signature(fv, badge_area);
                if (!ctx.touch->click(std::max(static_cast<int>(60 * s), b.x - static_cast<int>(24 * s)),
                                      std::min(static_cast<int>(685 * s), b.y + static_cast<int>(20 * s)))) {
                    break;
                }
                ctx.clock->sleep_s(0.55);
                const int popped = dismiss_routine_reward_popup(
                    ctx, res, "万象收藏值角标领取后", 4, /*assume_clicked=*/true);
                if (popped < 0) {
                    return false;
                }
                bool verified = (popped > 0);
                if (!verified && !ctx.should_stop()) {
                    auto pc = ctx.frames->capture();
                    if (!pc.ok() || pc.value.empty()) {
                        mark_routine_capture_failed(res, "万象收藏值角标领后确认", pc.error);
                        return false;
                    }
                    bool badge_remains = false;
                    for (const auto& ab : ctx.vision->claim.find_gift_badges(pc.value.view(), badge_area, s)) {
                        if (std::hypot(static_cast<double>(ab.center.x - b.x),
                                       static_cast<double>(ab.center.y - b.y)) <= 24.0 * s) {
                            badge_remains = true;
                            break;
                        }
                    }
                    const bool area_changed = !ClaimVision::is_same_header(
                        before_sig.view(),
                        ClaimVision::header_signature(pc.value.view(), badge_area).view());
                    verified = (!badge_remains || area_changed);
                }
                if (verified) {
                    ++res.claimed_count;
                    ++claimed_here;
                } else {
                    res.claim_unverified = true;
                    break;
                }
                post_claim_settle_left = 2;
                quiet_empty_polls = 0;
                prev_frame = frame.clone();
                continue;
            }
        }
        if (post_claim_settle_left > 0 &&
            (post_claim_settle_left == 2 || prev_frame.empty() || ClaimVision::is_frame_animating(prev_frame.view(), fv))) {
            --post_claim_settle_left;
            prev_frame = frame.clone();
            ctx.clock->sleep_s(0.35);
            continue;
        }
        if (claimed_here == 0) {
            // 标题先于里程碑卡片淡入时等待入场动画结束，静止后再确认 2 轮无新奖励才退出（#409）。
            const bool animating = prev_frame.empty() || ClaimVision::is_frame_animating(prev_frame.view(), fv);
            if (animating) {
                quiet_empty_polls = 0;
                if (entry_anim_waits_left > 0) {
                    --entry_anim_waits_left;
                    prev_frame = frame.clone();
                    ctx.clock->sleep_s(0.35);
                    continue;
                }
            } else if (++quiet_empty_polls < 2) {
                prev_frame = frame.clone();
                ctx.clock->sleep_s(0.35);
                continue;
            }
        }
        break;
    }

    if (!left_page && !ctx.should_stop()) {
        if (auto ec = ctx.frames->capture();
            ec.ok() && !ec.value.empty() && !is_encyclopedia_main_desk_frame(ctx, ec.value.view())) {
            detail::click_close_x_or_fallback(ctx, ec.value.view());
            (void)wait_encyclopedia_main_desk_after_close(ctx, res, 2.5);
        }
    }
    return true;
}

bool point_in_tried(const Point& pt, const std::vector<Point>& tried, double min_dist) {
    for (const auto& t : tried) {
        if (std::hypot(pt.x - t.x, pt.y - t.y) <= min_dist) return true;
    }
    return false;
}

// 领取 6 分类子页：使用滚动内容区签名比对（修复 header_roi 静止 2 步停滞 Bug）并覆盖双列/全网格卡片角标 + 右侧大礼盒/悬浮跳转按钮（#342）。
// 返回 false 表示触发网络致命止损，调用方需直接返回 res。
bool claim_encyclopedia_category_page(TaskContext& ctx,
                                      ClaimTaskResult& res,
                                      NetworkReconnectGuard& net_guard,
                                      double s,
                                      int max_steps) {
    const Rect milestone_roi = detail::map_720(*ctx.mapper, 280, 608, 940, 98);
    const Rect capsule_roi = detail::map_720(*ctx.mapper, 50, 605, 315, 95);
    const Rect content_gift_roi = detail::map_720(*ctx.mapper, 60, 82, 1165, 526);
    const Rect group_gift_roi = detail::map_720(*ctx.mapper, 1100, 82, 130, 540);
    const Rect top_pill_roi = detail::map_720(*ctx.mapper, 340, 6, 600, 76);
    const Rect scroll_diff_roi = detail::map_720(*ctx.mapper, 60, 85, 1160, 520);
    const Rect claim_popup_roi = detail::map_720(*ctx.mapper, 100, 90, 1080, 600);
    const Point capsule_pt = detail::map_pt_720(*ctx.mapper, 180, 656);
    const Point swipe_p1 = detail::map_pt_720(*ctx.mapper, 640, 540);
    const Point swipe_p2 = detail::map_pt_720(*ctx.mapper, 640, 180);

    std::vector<int> tried_tabs;
    std::vector<Point> tried_content_badges;
    std::vector<Point> tried_group_gifts;
    int group_jump_count = 0;
    bool expanded_bar_this_tab = false;
    int scroll_steps = 0;
    int stall_count = 0;
    Image stalled_scroll_sig;

    const int step_limit = std::clamp(max_steps, 4, 60);
    for (int step = 0; step < step_limit && !ctx.should_stop(); ++step) {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "万象收藏分类页", fc.error);
            return false;
        }
        const ImageView fv = fc.value.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        } else if (nr.recovered()) {
            stall_count = 0;
            stalled_scroll_sig = {};
            continue;
        }
        if (is_encyclopedia_main_desk_frame(ctx, fv)) break;
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏分类页", 4, /*assume_clicked=*/false) < 0) {
                return false;
            }
            continue;
        }

        const bool bar_expanded = is_encyclopedia_bar_expanded(fv, *ctx.mapper);
        bool acted = false;
        if (ctx.vision) {
            // 1. 底部里程碑进度条 / 折叠「收集度」胶囊角标。
            if (bar_expanded) {
                const auto ms = ctx.vision->claim.find_gift_badges(fv, milestone_roi, s);
                if (!ms.empty()) {
                    const Point b = ms.front().center;
                    const Image before_ms = ClaimVision::header_signature(fv, milestone_roi);
                    if (ctx.touch->click(std::max(static_cast<int>(80 * s), b.x - static_cast<int>(24 * s)),
                                         std::min(static_cast<int>(690 * s), b.y + static_cast<int>(20 * s)))) {
                        ctx.clock->sleep_s(0.45);
                        const int popped = dismiss_routine_reward_popup(
                            ctx, res, "万象收藏里程碑领取后", 4, /*assume_clicked=*/true);
                        if (popped < 0) {
                            return false;
                        }
                        bool verified = (popped > 0);
                        if (!verified && !ctx.should_stop()) {
                            auto pc = ctx.frames->capture();
                            if (!pc.ok() || pc.value.empty()) {
                                mark_routine_capture_failed(res, "万象收藏里程碑领后确认", pc.error);
                                return false;
                            }
                            bool still_there = false;
                            for (const auto& ab : ctx.vision->claim.find_gift_badges(pc.value.view(), milestone_roi, s)) {
                                if (std::hypot(static_cast<double>(ab.center.x - b.x),
                                               static_cast<double>(ab.center.y - b.y)) <= 22.0 * s) {
                                    still_there = true;
                                    break;
                                }
                            }
                            verified = (!still_there ||
                                        !ClaimVision::is_same_header(
                                            before_ms.view(),
                                            ClaimVision::header_signature(pc.value.view(), milestone_roi).view()));
                        }
                        if (verified) {
                            ++res.claimed_count;
                        } else {
                            res.claim_unverified = true;
                        }
                    }
                    acted = true;
                }
            } else if (!ctx.vision->claim.find_gift_badges(fv, capsule_roi, s).empty()) {
                expanded_bar_this_tab = true;
                (void)ctx.touch->click(capsule_pt.x, capsule_pt.y);
                acted = true;
            }

            // 2. 全内容区小角标（覆盖右侧列与多列/双列网格卡片，如服饰->套装）。
            if (!acted) {
                const auto content_badges = ctx.vision->claim.find_gift_badges(fv, content_gift_roi, s);
                for (const auto& b : content_badges) {
                    if (point_in_tried(b.center, tried_content_badges, 18.0 * s)) continue;
                    tried_content_badges.push_back(b.center);
                    const Image before_content_sig = ClaimVision::header_signature(fv, content_gift_roi);
                    if (!ctx.touch->click(std::max(static_cast<int>(70 * s), b.center.x - static_cast<int>(16 * s)),
                                          std::min(static_cast<int>(605 * s), b.center.y + static_cast<int>(16 * s)))) {
                        acted = true;
                        break;
                    }
                    ctx.clock->sleep_s(0.45);
                    const int first_pop = dismiss_routine_reward_popup(
                        ctx, res, "万象收藏内容角标领取后", 4, /*assume_clicked=*/true);
                    if (first_pop < 0) {
                        return false;
                    }
                    bool verified = false;
                    if (first_pop > 0) {
                        verified = true;
                    } else if (!ctx.should_stop()) {
                        auto pc = ctx.frames->capture();
                        if (!pc.ok() || pc.value.empty()) {
                            mark_routine_capture_failed(res, "万象收藏角标领后确认", pc.error);
                            return false;
                        }
                        auto cb = detail::find_ocr_roi(ctx, pc.value.view(), claim_popup_roi,
                                                       {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                        if (cb.has_value() && !ClaimVision::is_forbidden_claim_text(cb->text)) {
                            const Image before_popup_sig = ClaimVision::header_signature(pc.value.view(), claim_popup_roi);
                            const Point cb_pt = cb->box.center();
                            if (click_target_checked(ctx, cb, cb_pt)) {
                                ctx.clock->sleep_s(0.45);
                                const int pop2 = dismiss_routine_reward_popup(
                                    ctx, res, "万象收藏内容弹窗领取后", 4, /*assume_clicked=*/true);
                                if (pop2 < 0) {
                                    return false;
                                }
                                if (pop2 > 0) {
                                    verified = true;
                                } else if (!ctx.should_stop()) {
                                    auto pc2 = ctx.frames->capture();
                                    if (!pc2.ok() || pc2.value.empty()) {
                                        mark_routine_capture_failed(res, "万象收藏角标二次领后确认", pc2.error);
                                        return false;
                                    }
                                    const auto after_cb = detail::find_ocr_roi(
                                        ctx, pc2.value.view(), claim_popup_roi, {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                                    const bool btn_gone = !after_cb.has_value() ||
                                                          std::hypot(static_cast<double>(after_cb->box.center().x - cb_pt.x),
                                                                     static_cast<double>(after_cb->box.center().y - cb_pt.y)) > 28.0 * s;
                                    const bool popup_changed = !ClaimVision::is_same_header(
                                        before_popup_sig.view(),
                                        ClaimVision::header_signature(pc2.value.view(), claim_popup_roi).view());
                                    verified = (btn_gone || popup_changed);
                                }
                            }
                        } else {
                            bool still_there = false;
                            for (const auto& ab : ctx.vision->claim.find_gift_badges(pc.value.view(), content_gift_roi, s)) {
                                if (std::hypot(static_cast<double>(ab.center.x - b.center.x),
                                               static_cast<double>(ab.center.y - b.center.y)) <= 18.0 * s) {
                                    still_there = true;
                                    break;
                                }
                            }
                            verified = (!still_there ||
                                        !ClaimVision::is_same_header(
                                            before_content_sig.view(),
                                            ClaimVision::header_signature(pc.value.view(), content_gift_roi).view()));
                        }
                    }
                    if (verified) {
                        ++res.claimed_count;
                    } else {
                        res.claim_unverified = true;
                    }
                    acted = true;
                    break;
                }
            }

            // 3. 右侧分组大礼盒与右下角悬浮橙色跳转按钮（直接点击圆心，区分领取 vs 列表跳转，对齐上游 #342）。
            if (!acted) {
                const auto group_gifts = ctx.vision->claim.find_encyclopedia_group_gifts(fv, group_gift_roi, s);
                for (const auto& g : group_gifts) {
                    if (point_in_tried(g.center, tried_group_gifts, 22.0 * s)) continue;
                    const Image before_scroll_sig = ClaimVision::header_signature(fv, scroll_diff_roi);
                    if (!ctx.touch->click(g.center.x, g.center.y)) {
                        tried_group_gifts.push_back(g.center);
                        acted = true;
                        break;
                    }
                    ctx.clock->sleep_s(0.55);
                    const int dismissed = dismiss_routine_reward_popup(
                        ctx, res, "万象收藏分组礼盒领取后", 4, /*assume_clicked=*/true);
                    if (dismissed < 0) {
                        return false;
                    }
                    if (dismissed > 0) {
                        tried_group_gifts.push_back(g.center);
                        ++res.claimed_count;
                        group_jump_count = 0;
                        acted = true;
                        break;
                    }
                    auto pc = ctx.frames->capture();
                    if (!pc.ok() || pc.value.empty()) {
                        mark_routine_capture_failed(res, "万象收藏礼盒领后确认", pc.error);
                        return false;
                    }
                    const ImageView pfv = pc.value.view();
                    auto cb = detail::find_ocr_roi(ctx, pfv, claim_popup_roi,
                                                   {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                    if (cb.has_value() && !ClaimVision::is_forbidden_claim_text(cb->text)) {
                        const Image before_popup_sig = ClaimVision::header_signature(pfv, claim_popup_roi);
                        const Point cb_pt = cb->box.center();
                        bool verified = false;
                        if (click_target_checked(ctx, cb, cb_pt)) {
                            ctx.clock->sleep_s(0.45);
                            const int pop2 = dismiss_routine_reward_popup(
                                ctx, res, "万象收藏分组弹窗领取后", 4, /*assume_clicked=*/true);
                            if (pop2 < 0) {
                                return false;
                            }
                            if (pop2 > 0) {
                                verified = true;
                            } else if (!ctx.should_stop()) {
                                auto pc2 = ctx.frames->capture();
                                if (!pc2.ok() || pc2.value.empty()) {
                                    mark_routine_capture_failed(res, "万象收藏礼盒二次领后确认", pc2.error);
                                    return false;
                                }
                                const auto after_cb = detail::find_ocr_roi(
                                    ctx, pc2.value.view(), claim_popup_roi, {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                                const bool btn_gone = !after_cb.has_value() ||
                                                      std::hypot(static_cast<double>(after_cb->box.center().x - cb_pt.x),
                                                                 static_cast<double>(after_cb->box.center().y - cb_pt.y)) > 28.0 * s;
                                const bool popup_changed = !ClaimVision::is_same_header(
                                    before_popup_sig.view(),
                                    ClaimVision::header_signature(pc2.value.view(), claim_popup_roi).view());
                                verified = (btn_gone || popup_changed);
                            }
                        }
                        tried_group_gifts.push_back(g.center);
                        if (verified) {
                            ++res.claimed_count;
                            group_jump_count = 0;
                        } else {
                            res.claim_unverified = true;
                        }
                        acted = true;
                        break;
                    }
                    const Image after_scroll_sig = ClaimVision::header_signature(pfv, scroll_diff_roi);
                    if (!ClaimVision::is_same_header(before_scroll_sig.view(), after_scroll_sig.view())) {
                        // 点击右下悬浮跳转按钮触发了列表滚屏：清空已试点继续扫描新露出的礼盒，不误计领取数。
                        if (group_jump_count < 8) {
                            ++group_jump_count;
                            tried_group_gifts.clear();
                            tried_content_badges.clear();
                            stalled_scroll_sig = {};
                            stall_count = 0;
                        } else {
                            tried_group_gifts.push_back(g.center);
                        }
                        acted = true;
                        break;
                    }
                    const auto after_gifts = ctx.vision->claim.find_encyclopedia_group_gifts(pfv, group_gift_roi, s);
                    bool still_there = false;
                    for (const auto& ag : after_gifts) {
                        if (std::hypot(ag.center.x - g.center.x, ag.center.y - g.center.y) <= 22.0 * s) {
                            still_there = true;
                            break;
                        }
                    }
                    tried_group_gifts.push_back(g.center);
                    if (!still_there) {
                        ++res.claimed_count;
                        group_jump_count = 0;
                    }
                    acted = true;
                    break;
                }
            }
        }

        if (acted) {
            ctx.clock->sleep_s(0.40);
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏操作后", 4, /*assume_clicked=*/false) < 0) {
                return false;
            }
            stall_count = 0;
            continue;
        }

        // 4. 顶部子页签状态：若当前选中子页签仍带角标（或尚未触底），先展开底栏一次并按内容区签名滚动扫描。
        bool selected_has_badge = false;
        std::optional<Point> next_tab;
        if (ctx.vision) {
            const auto pills = ctx.vision->claim.find_gift_badges(fv, top_pill_roi, s);
            for (const auto& p : pills) {
                const int tab_x = std::max(static_cast<int>(360 * s), p.center.x - static_cast<int>(18 * s));
                const int tab_y = std::clamp(p.center.y + static_cast<int>(20 * s),
                                             static_cast<int>(44 * s), static_cast<int>(62 * s));
                if (is_encyclopedia_top_tab_selected(fv, *ctx.mapper, tab_x)) {
                    selected_has_badge = true;
                    continue;
                }
                bool seen_tab = false;
                for (int tx : tried_tabs) {
                    if (std::abs(tab_x - tx) <= static_cast<int>(std::lround(22.0 * s))) {
                        seen_tab = true;
                        break;
                    }
                }
                if (!seen_tab && !next_tab.has_value()) {
                    next_tab = Point{tab_x, tab_y};
                }
            }
        }

        if (selected_has_badge && !bar_expanded && !expanded_bar_this_tab &&
            detail::find_ocr_roi(ctx, fv, capsule_roi, {"收集度"}).has_value()) {
            expanded_bar_this_tab = true;
            (void)ctx.touch->click(capsule_pt.x, capsule_pt.y);
            ctx.clock->sleep_s(0.50);
            continue;
        }

        // 修复停滞 Bug：用滚动内容视口 scroll_diff_roi 的签名判停，绝不比对左上角静态标题 header_roi！
        const Image cur_scroll_sig = ClaimVision::header_signature(fv, scroll_diff_roi);
        bool scroll_stalled = false;
        if (!stalled_scroll_sig.empty() &&
            ClaimVision::is_same_header(cur_scroll_sig.view(), stalled_scroll_sig.view())) {
            ++stall_count;
            if (stall_count >= 2) {
                const int net_rc = check_routine_network_boundary(ctx, net_guard, fv, res, false);
                if (net_rc < 0) return false;
                if (net_rc > 0) {
                    stall_count = 0;
                    stalled_scroll_sig = {};
                    continue;
                }
                scroll_stalled = true;
            }
        } else {
            stall_count = 0;
        }

        if (!scroll_stalled && scroll_steps < 16) {
            stalled_scroll_sig = cur_scroll_sig.clone();
            (void)ctx.touch->swipe(swipe_p1.x, swipe_p1.y, swipe_p2.x, swipe_p2.y, 180);
            ++scroll_steps;
            tried_content_badges.clear();
            tried_group_gifts.clear();
            ctx.clock->sleep_s(0.35);
            continue;
        }

        if (next_tab.has_value()) {
            tried_tabs.push_back(next_tab->x);
            tried_content_badges.clear();
            tried_group_gifts.clear();
            group_jump_count = 0;
            expanded_bar_this_tab = false;
            scroll_steps = 0;
            stall_count = 0;
            stalled_scroll_sig = {};
            (void)ctx.touch->click(next_tab->x, next_tab->y);
            ++res.tabs_visited;
            ctx.clock->sleep_s(0.55);
            continue;
        }
        break;
    }

    if (!ctx.should_stop()) {
        if (auto ec = ctx.frames->capture();
            ec.ok() && !ec.value.empty() && !is_encyclopedia_main_desk_frame(ctx, ec.value.view())) {
            detail::click_close_x_or_fallback(ctx, ec.value.view());
            (void)wait_encyclopedia_main_desk_after_close(ctx, res, 2.5);
        }
    }
    return true;
}

// 自动传送至星空街市（地图追踪 → 艾莎莎尼 → 对话选择去星空街市 → 等待传送落地，对齐上游 claim_tasks.py / beacon_nav.py）。
bool travel_to_bazaar(TaskContext& ctx, double nav_timeout_s = 70.0, ClaimTaskResult* out_fatal = nullptr) {
    const Rect hud_roi = detail::map_720(*ctx.mapper, 1060, 0, 180, 100);
    const Rect header_roi = detail::map_720(*ctx.mapper, 20, 15, 420, 260);
    const Rect choice_roi = ctx.mapper->roi("dialogue_choice");
    const Rect interact_roi = ctx.mapper->roi("pickup_prompt");
    const Point cont_pt = ctx.mapper->bottom_anchored_point("dialogue_continue");
    const Point interact_fb = ctx.mapper->bottom_anchored_point("interact_button");
    const Point top_choice_fb = detail::map_pt_720(*ctx.mapper, 980, 326);

    auto in_bazaar_now = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, hud_roi, {"街市导览"}).has_value() ||
               detail::find_ocr_roi(ctx, fv, header_roi, {"街市导览", "每日交游"}).has_value();
    };

    auto cap = ctx.frames->capture();
    if (!cap.ok()) return false;
    if (in_bazaar_now(cap.value.view())) return true;

    detail::emit_info(ctx, "当前未处于星空街市，尝试自动寻路寻找「艾莎莎尼」并传送星空街市……");

    // 若已在艾莎莎尼身旁或已打开对话则跳过地图追踪，直接交互。
    auto find_aisashani_interact = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, interact_roi, {"艾莎莎尼", "莎莎尼"});
    };
    const bool already_near = find_aisashani_interact(cap.value.view()).has_value() ||
                              DialogueDetector::has_cream_bubble_body(cap.value.view(), *ctx.mapper) ||
                              detail::find_ocr_roi(ctx, cap.value.view(), choice_roi,
                                                   {"去星空街市", "星空街市", "逛街"}).has_value();
    if (!already_near) {
        const bool already_tracking = detail::is_already_tracking_on_hud(ctx, cap.value.view(), "艾莎莎尼");
        const bool beacon_visible =
            (ctx.vision && ctx.vision->beacon.has_template() &&
             ctx.vision->beacon.detect(cap.value.view(), *ctx.mapper).has_value());
        if (!already_tracking && !beacon_visible) {
            if (!start_mobile_map_tracking(ctx, "艾莎莎尼")) {
                detail::emit_warn(ctx, "未能通过地图追踪「艾莎莎尼」，取消自动传送星空街市");
                return false;
            }
        }
        AutoNavigateConfig nav_cfg{};
        nav_cfg.target_name = "艾莎莎尼";
        nav_cfg.target_type = "npc";
        nav_cfg.timeout_s = std::clamp(nav_timeout_s, 15.0, 180.0);
        nav_cfg.auto_open_map_track = false;
        nav_cfg.use_cached_map = true;
        const auto nav_res = run_auto_navigate(ctx, nav_cfg);
        if (nav_res.interrupt_reason == "network_fatal") {
            if (out_fatal != nullptr) {
                out_fatal->ok = false;
                out_fatal->error_code = nav_res.error_code;
                out_fatal->interrupt_reason = nav_res.interrupt_reason;
                out_fatal->message = nav_res.message;
            }
            return false;
        }
        if (!nav_res.arrived || ctx.should_stop()) {
            detail::emit_warn(ctx, "自动寻路未能靠近「艾莎莎尼」，请检查地形或位置");
            return false;
        }
    }

    // 与艾莎莎尼交互并选择「去星空街市」，等待传送落地出现「街市导览」。
    if (auto ic = ctx.frames->capture(); ic.ok()) {
        if (auto hit = find_aisashani_interact(ic.value.view()); hit.has_value()) {
            detail::click_hit_or(ctx, hit, interact_fb);
            ctx.clock->sleep_s(0.85);
        }
    }

    NetworkReconnectGuard travel_net_guard{};
    bool selected_bazaar = false;
    for (int step = 0; step < 16 && !ctx.should_stop(); ++step) {
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        const ImageView fv = fc.value.view();
        if (const auto nr = travel_net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            if (out_fatal != nullptr) {
                out_fatal->ok = false;
                out_fatal->error_code = nr.error_code;
                if (nr.is_fatal()) {
                    out_fatal->interrupt_reason = "network_fatal";
                }
                out_fatal->message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            }
            return false;
        } else if (nr.recovered()) {
            continue;
        }
        if (in_bazaar_now(fv)) {
            detail::emit_ok(ctx, "已成功传送到达星空街市");
            return true;
        }

        if (auto opt = detail::find_ocr_roi(ctx, fv, choice_roi, {"去星空街市", "星空街市", "逛街"});
            opt.has_value()) {
            detail::click_hit_or(ctx, opt, top_choice_fb);
            selected_bazaar = true;
            ctx.clock->sleep_s(0.90);
            continue;
        }
        if (!selected_bazaar &&
            detail::find_ocr_roi(ctx, fv, choice_roi, {"有其他的事", "没什么事", "再见"}).has_value()) {
            (void)ctx.touch->click(top_choice_fb.x, top_choice_fb.y);
            selected_bazaar = true;
            ctx.clock->sleep_s(0.90);
            continue;
        }

        const bool dlg_open = DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper) ||
                              (ctx.dialogue && ctx.dialogue->detect(fv, *ctx.mapper).has_value());
        if (dlg_open) {
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            ctx.clock->sleep_s(0.65);
            continue;
        }

        if (selected_bazaar) {
            // 等待传送过场加载完成（最长 22s）。
            const double wait_deadline = ctx.clock->now_s() + 22.0;
            while (!ctx.should_stop() && ctx.clock->now_s() <= wait_deadline) {
                ctx.clock->sleep_s(0.50);
                auto wc = ctx.frames->capture();
                if (wc.ok() && in_bazaar_now(wc.value.view())) {
                    detail::emit_ok(ctx, "已成功传送到达星空街市");
                    return true;
                }
            }
            break;
        }

        if (auto hit = find_aisashani_interact(fv); hit.has_value()) {
            detail::click_hit_or(ctx, hit, interact_fb);
            ctx.clock->sleep_s(0.85);
        } else {
            ctx.clock->sleep_s(0.45);
        }
    }

    if (auto ec = ctx.frames->capture(); ec.ok() && in_bazaar_now(ec.value.view())) {
        detail::emit_ok(ctx, "已成功传送到达星空街市");
        return true;
    }
    return false;
}

} // namespace

ClaimTaskResult run_claim_encyclopedia(TaskContext& ctx, const ClaimEncyclopediaConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect sub_header_roi = detail::map_720(*ctx.mapper, 70, 15, 220, 75);
    const Rect main_badge_roi = detail::map_720(*ctx.mapper, 10, 80, 1250, 620);
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 100);

    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        mark_routine_capture_failed(res, "万象收藏入口", cap.error);
        return res;
    }
    const ImageView init_fv = cap.value.view();
    const bool in_main = is_encyclopedia_main_desk_frame(ctx, init_fv);
    const bool in_value = !in_main && is_encyclopedia_value_header_frame(ctx, init_fv);
    const bool in_category =
        !in_main && !in_value &&
        detail::find_ocr_roi(ctx, init_fv, sub_header_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value();

    NetworkReconnectGuard net_guard{};
    if (in_value) {
        if (!claim_encyclopedia_value_page(ctx, res, net_guard, s, max_rounds)) return res;
    } else if (in_category) {
        if (!claim_encyclopedia_category_page(ctx, res, net_guard, s, max_rounds)) return res;
    } else if (!in_main) {
        if (detail::open_phone_menu(ctx)) {
            auto pc = ctx.frames->capture();
            if (pc.ok()) {
                if (auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"万象收藏"}); app) {
                    detail::click_hit_or(ctx, app, app->box.center());
                    ctx.clock->sleep_s(0.75);
                }
            }
        }
    }

    // 主桌路由：扫 gift_badge 映射到 7 个入口并分别完成领取（每个入口至多进入一次，防死循环）。
    std::set<std::string> tried_main_targets;
    const int main_loops = std::min(max_rounds, 8);
    int transition_retries = 0;
    int total_transition_waits = 0;
    for (int round = 0; round < main_loops && !ctx.should_stop() && res.ok; ++round) {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "万象收藏主桌", fc.error);
            break;
        }
        const ImageView fv = fc.value.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return res;
        } else if (nr.recovered()) {
            transition_retries = 0;
            continue;
        }
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            transition_retries = 0;
            if (dismiss_routine_reward_popup(ctx, res, "万象收藏主桌", 4, /*assume_clicked=*/false) < 0) {
                return res;
            }
            continue;
        }
        if (!is_encyclopedia_main_desk_frame(ctx, fv)) {
            if (is_encyclopedia_value_header_frame(ctx, fv)) {
                transition_retries = 0;
                if (!claim_encyclopedia_value_page(ctx, res, net_guard, s, max_rounds)) return res;
                continue;
            }
            if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value()) {
                transition_retries = 0;
                if (!claim_encyclopedia_category_page(ctx, res, net_guard, s, max_rounds)) return res;
                continue;
            }
            // 子页退回主桌或刚从手机切入的淡入过渡帧允许最多连续 3 次 0.35s 等待，防止提前 break 漏扫后续分类与漏关主桌。
            if (transition_retries < 3 && total_transition_waits < 12) {
                ++transition_retries;
                ++total_transition_waits;
                ctx.clock->sleep_s(0.35);
                --round;
                continue;
            }
            break;
        }
        transition_retries = 0;
        if (!ctx.vision) break;
        const auto badges = ctx.vision->claim.find_gift_badges(fv, main_badge_roi, s, 0.76);
        std::optional<EncyclopediaMainTarget> tgt;
        for (const auto& b : badges) {
            if (auto mapped = map_encyclopedia_main_target_named(b.center, *ctx.mapper); mapped) {
                const std::string key = mapped->name + ":" +
                                        std::to_string(mapped->click_pt.x / 20) + ":" +
                                        std::to_string(mapped->click_pt.y / 20);
                if (tried_main_targets.insert(key).second) {
                    tgt = std::move(mapped);
                    break;
                }
            }
        }
        if (!tgt.has_value()) break;
        if (!ctx.touch->click(tgt->click_pt.x, tgt->click_pt.y)) break;
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.65);
        if (tgt->name == "当前收藏值") {
            if (!claim_encyclopedia_value_page(ctx, res, net_guard, s, max_rounds)) return res;
        } else {
            if (!claim_encyclopedia_category_page(ctx, res, net_guard, s, max_rounds)) return res;
        }
    }

    if (res.ok && !ctx.should_stop()) {
        auto in_main_desk = [&](const ImageView& fv) {
            return is_encyclopedia_main_desk_frame(ctx, fv);
        };
        const bool had_ency_claim = (res.claimed_count > 0 || res.popups_dismissed > 0);
        (void)detail::close_subapp_and_phone_to_world(
            ctx, in_main_desk, /*close_phone_if_open=*/true, 0.78, 2.0, had_ency_claim);
    }
    if (!res.ok) {
        if (res.message.empty()) res.message = "万象收藏领取失败";
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "万象收藏领取完成";
    }
    return res;
}

// ---- PetitClaimBazaarDaily（星空街市每日交游） ----
ClaimTaskResult run_claim_bazaar_daily(TaskContext& ctx, const ClaimBazaarDailyConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }
    const Rect header_roi = detail::map_720(*ctx.mapper, 20, 15, 420, 260);
    const Rect hud_roi = detail::map_720(*ctx.mapper, 1060, 0, 180, 100);
    const Rect cards_roi = detail::map_720(*ctx.mapper, 160, 320, 960, 330);
    const Rect cap_roi = detail::map_720(*ctx.mapper, 750, 15, 340, 65);

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        mark_routine_capture_failed(res, "星空街市入口", cap.error);
        return res;
    }
    bool in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
    for (int enter_try = 0; enter_try < 2 && !in_guide; ++enter_try) {
        // 若上一任务残留手机菜单，先关闭回到 3D 主世界再检测「街市导览」。
        if (detail::is_phone_menu_open(ctx, cap.value.view())) {
            (void)detail::close_phone_menu(ctx);
            cap = ctx.frames->capture();
            if (!cap.ok()) { res.ok = false; return res; }
        }
        auto btn = detail::find_ocr_roi(ctx, cap.value.view(), hud_roi, {"街市导览"});
        if (!btn.has_value()) {
            const int net_rc = check_routine_network_boundary(ctx, net_guard, cap.value.view(), res, false);
            if (net_rc < 0) return res;
            if (net_rc > 0 && enter_try == 0) {
                cap = ctx.frames->capture();
                if (!cap.ok()) { res.ok = false; return res; }
                in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
                continue;
            }
            if (travel_to_bazaar(ctx, 70.0, &res)) {
                cap = ctx.frames->capture();
                if (cap.ok()) {
                    in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
                    if (!in_guide) {
                        btn = detail::find_ocr_roi(ctx, cap.value.view(), hud_roi, {"街市导览"});
                    }
                }
            } else if (res.interrupt_reason == "network_fatal") {
                return res;
            }
        }
        if (!in_guide) {
            if (!btn.has_value()) {
                if (cap.ok() && !cap.value.empty()) {
                    const int net_rc = check_routine_network_boundary(ctx, net_guard, cap.value.view(), res, false);
                    if (net_rc < 0) return res;
                    if (net_rc > 0 && enter_try == 0) {
                        cap = ctx.frames->capture();
                        if (!cap.ok()) { res.ok = false; return res; }
                        in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
                        continue;
                    }
                }
                res.ok = false;
                res.message = ctx.should_stop()
                                  ? "已手动停止"
                                  : "当前未处于星空街市且未能自动传送至星空街市，未找到「街市导览」入口";
                return res;
            }
            detail::click_hit_or(ctx, btn, btn->box.center());
            Image last_poll_frame;
            for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                ctx.clock->sleep_s(0.40);
                auto gc = ctx.frames->capture();
                if (gc.ok() && !gc.value.empty()) {
                    if (detail::find_ocr_roi(ctx, gc.value.view(), header_roi, {"街市导览", "每日交游"}).has_value()) {
                        in_guide = true;
                        break;
                    }
                    last_poll_frame = std::move(gc.value);
                }
            }
            if (!in_guide) {
                if (!last_poll_frame.empty()) {
                    const int net_rc =
                        check_routine_network_boundary(ctx, net_guard, last_poll_frame.view(), res, false);
                    if (net_rc < 0) return res;
                    if (net_rc > 0 && enter_try == 0) {
                        cap = ctx.frames->capture();
                        if (!cap.ok()) { res.ok = false; return res; }
                        in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
                        continue;
                    }
                }
                res.ok = false;
                res.message = ctx.should_stop() ? "已手动停止" : "点击「街市导览」后未能打开街市导览界面";
                return res;
            }
        }
    }

    const Point tab_daily = detail::map_pt_720(*ctx.mapper, 145, 215);
    (void)ctx.touch->click(tab_daily.x, tab_daily.y);
    ++res.tabs_visited;
    ctx.clock->sleep_s(0.45);

    const double s = std::max(0.25, ctx.mapper->scale());
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 40);
    for (int i = 0; i < max_rounds && !ctx.should_stop() && res.ok; ++i) {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) {
            mark_routine_capture_failed(res, "星空街市每日交游", fc.error);
            break;
        }
        const ImageView fv = fc.value.view();
        if (!detail::find_ocr_roi(ctx, fv, header_roi, {"街市导览", "每日交游"}).has_value()) {
            break;
        }
        auto hit = detail::find_ocr_roi(ctx, fv, cards_roi, {"领取"}, /*exact=*/true);
        if (!hit.has_value()) break;
        // 关键点击前核验是否弹出残留奖励弹窗，先清弹窗再重扫防穿透误点。
        if (has_reward_popup_overlay(ctx, fv)) {
            if (dismiss_routine_reward_popup(ctx, res, "星空街市领取前", 4, /*assume_clicked=*/false) < 0) {
                break;
            }
            continue;
        }
        const Image before_cards = ClaimVision::header_signature(fv, cards_roi);
        const Point hit_pt = hit->box.center();
        if (!click_target_checked(ctx, hit, hit_pt)) break;
        ctx.clock->sleep_s(0.45);
        const int popped = dismiss_routine_reward_popup(ctx, res, "星空街市领取后", 4, /*assume_clicked=*/true);
        if (popped < 0) {
            break;
        }
        bool confirmed = (popped > 0);
        if (!confirmed && !ctx.should_stop()) {
            auto post_c = ctx.frames->capture();
            if (!post_c.ok() || post_c.value.empty()) {
                mark_routine_capture_failed(res, "星空街市领后确认", post_c.error);
                break;
            }
            const auto after_hit = detail::find_ocr_roi(ctx, post_c.value.view(), cards_roi, {"领取"}, /*exact=*/true);
            const bool btn_gone = !after_hit.has_value() ||
                                  std::hypot(static_cast<double>(after_hit->box.center().x - hit_pt.x),
                                             static_cast<double>(after_hit->box.center().y - hit_pt.y)) > 28.0 * s;
            const bool cards_changed = !ClaimVision::is_same_header(
                before_cards.view(),
                ClaimVision::header_signature(post_c.value.view(), cards_roi).view());
            confirmed = (btn_gone || cards_changed);
        }
        if (confirmed) {
            ++res.claimed_count;
        } else {
            res.claim_unverified = true;
            detail::emit_warn(ctx, "星空街市点击领取后无弹窗且卡片未变化，停止重复点击并按未确认处理");
            break;
        }
    }

    if (res.ok && !ctx.should_stop()) {
        if (auto ec = ctx.frames->capture(); ec.ok()) {
            if (auto ch = detail::find_ocr_roi(ctx, ec.value.view(), cap_roi, {"上限"}); ch.has_value()) {
                detail::emit_info(ctx, "星空街市交游进度：" + ch->text);
            }
            detail::click_close_x_or_fallback(ctx, ec.value.view(), 0.75);
        }
    }
    if (!res.ok) {
        if (res.message.empty()) res.message = "星空街市每日交游领取失败";
    } else if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "星空街市每日交游领取完成";
    }
    return res;
}

} // namespace petit
