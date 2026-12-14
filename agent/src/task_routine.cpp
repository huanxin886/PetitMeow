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
        if (!pc.ok()) { res.ok = false; return res; }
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
        if (ctx.should_stop()) break;
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        const auto th = detail::find_ocr_roi(ctx, fc.value.view(), tabs_roi, {tab.label});
        detail::click_hit_or(ctx, th, detail::map_pt_720(*ctx.mapper, tab.fx, tab.fy));
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.5);

        auto mc = ctx.frames->capture();
        if (!mc.ok()) break;
        const auto ch = detail::find_ocr_roi(ctx, mc.value.view(), claim_roi, {"领取全部", "一键领取"});
        if (ch.has_value()) {
            detail::click_hit_or(ctx, ch, detail::map_pt_720(*ctx.mapper, 326, 661));
            ++res.claimed_count;
            ctx.clock->sleep_s(0.55);
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
        }

        if (cfg.delete_read_mail && !ctx.should_stop()) {
            auto dc = ctx.frames->capture();
            if (dc.ok() && !ctx.should_stop()) {
                const auto dh = detail::find_ocr_roi(ctx, dc.value.view(), del_roi, {"删除已读"});
                if (dh.has_value() && !ctx.should_stop()) {
                    detail::click_hit_or(ctx, dh, detail::map_pt_720(*ctx.mapper, 125, 661));
                    ctx.clock->sleep_s(0.45);
                    if (!ctx.should_stop()) {
                        auto cc = ctx.frames->capture();
                        if (cc.ok() && !ctx.should_stop()) {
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

    if (!ctx.should_stop()) {
        if (auto endc = ctx.frames->capture(); endc.ok() && !ctx.should_stop() && in_mail(endc.value.view())) {
            detail::click_close_x_or_fallback(ctx, endc.value.view());
            ctx.clock->sleep_s(0.4);
        }
    }
    if (ctx.should_stop()) {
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
        if (ctx.should_stop()) break;
        (void)ctx.touch->click(cat_pt.x, cat_pt.y);
        ctx.clock->sleep_s(0.45);
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;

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
            if (ctx.should_stop()) break;
            const bool special = detail::find_ocr_any({pill}, {"七日", "七盏茶", "成长礼", "签到"}).has_value();
            const bool red_dot = ClaimVision::has_red_dot(fc.value.view(), pill.box, s);
            if (!special && !red_dot) continue;

            detail::click_hit_or(ctx, pill, pill.box.center());
            ++res.tabs_visited;
            detail::emit_info(ctx, "巡检活动页签：「" + pill.text + "」");
            ctx.clock->sleep_s(0.5);

            // 七日七盏茶：跳过已领卡片，点击首个未领卡并清弹窗即止。
            if (pill.text.find("七日") != std::string::npos || pill.text.find("七盏茶") != std::string::npos) {
                auto sc = ctx.frames->capture();
                if (sc.ok()) {
                    for (const Point& p720 : ClaimVision::seven_day_card_points_720()) {
                        const Point cpt = detail::map_pt_720(*ctx.mapper, p720.x, p720.y);
                        if (!ClaimVision::is_seven_day_card_claimed(sc.value.view(), cpt, s)) {
                            (void)ctx.touch->click(cpt.x, cpt.y);
                            ++res.claimed_count;
                            ctx.clock->sleep_s(0.5);
                            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
                            break;
                        }
                    }
                }
            }

            // 通用安全领奖循环（严排 购买/充值/前往/去完成/解锁/兑换/抽取/祈愿）。
            for (int round = 0; round < max_rounds; ++round) {
                if (ctx.should_stop()) break;
                auto cc = ctx.frames->capture();
                if (!cc.ok()) break;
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
                detail::click_hit_or(ctx, chosen, chosen->box.center());
                ++res.claimed_count;
                detail::emit_ok(ctx, "活动「" + pill.text + "」点击「" + chosen->text + "」（累计 " +
                                         std::to_string(res.claimed_count) + "）");
                ctx.clock->sleep_s(0.5);
                res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
            }
        }
    }

    if (auto ec = ctx.frames->capture(); ec.ok() && in_events(ec.value.view())) {
        detail::click_close_x_or_fallback(ctx, ec.value.view());
    }
    if (ctx.should_stop()) {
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
    const Rect header_roi = detail::map_720(*ctx.mapper, 30, 15, 260, 75);
    const Rect top_tabs_roi = detail::map_720(*ctx.mapper, 25, 10, 495, 76);
    const Rect perm_tab_badge_roi = detail::map_720(*ctx.mapper, 215, 4, 95, 52);
    const Rect daily_tab_badge_roi = detail::map_720(*ctx.mapper, 420, 4, 118, 62);
    // 实机 720p 下「每日足迹行为」与「今日已走过星球 X圈」位于 y≈108..162（旧 y=175 彻底漏扫导致切页超时退出！）。
    const Rect daily_banner_roi = detail::map_720(*ctx.mapper, 20, 92, 960, 198);
    const Rect cards_roi = detail::map_720(*ctx.mapper, 140, 100, 1030, 610);
    const Rect jump_up_roi = detail::map_720(*ctx.mapper, 1130, 140, 125, 110);
    const Rect jump_down_roi = detail::map_720(*ctx.mapper, 1130, 585, 125, 120);
    const Rect sidebar_roi = detail::map_720(*ctx.mapper, 20, 68, 135, 640);

    auto has_orange_gift_cue = [&](const ImageView& fv, const Rect& roi) -> bool {
        if (ctx.vision && !ctx.vision->claim.find_gift_badges(fv, roi, s, 0.56).empty()) {
            return true;
        }
        const Rect cr = roi.clamped(fv.width(), fv.height());
        if (cr.empty() || fv.channels() < 3) return false;
        const int ch = fv.channels();
        int orange_px = 0;
        int white_px = 0;
        for (int y = cr.y; y < cr.bottom(); ++y) {
            const std::uint8_t* row = fv.ptr(0, y);
            for (int x = cr.x; x < cr.right(); ++x) {
                const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                const int b = px[0];
                const int g = px[1];
                const int r = px[2];
                const int mx = std::max({r, g, b});
                const int mn = std::min({r, g, b});
                if (r >= 175 && g >= 42 && g <= 190 && b <= 110 && (r - b) >= 82) {
                    ++orange_px;
                } else if (mx > 210 && (mx - mn) < 50) {
                    ++white_px;
                }
            }
        }
        return orange_px >= std::max(22, static_cast<int>(std::lround(42.0 * s * s))) &&
               white_px >= std::max(8, static_cast<int>(std::lround(14.0 * s * s)));
    };

    auto in_fp = [&](const ImageView& fv) {
        return detail::find_ocr_roi(ctx, fv, header_roi, {"足迹手册", "络米足迹", "常驻"}).has_value();
    };

    NetworkReconnectGuard net_guard{};
    auto cap = ctx.frames->capture();
    if (!cap.ok()) { res.ok = false; return res; }
    for (int enter_try = 0; enter_try < 2 && !in_fp(cap.value.view()); ++enter_try) {
        auto hud_hit = detail::find_ocr_roi(ctx, cap.value.view(), ctx.mapper->roi("top_right_hud"), {"络米足迹"});
        // 手册加载时间不固定：首次打开、网络抖动、设备繁忙时都能超过 1 秒，
        // 原来固定 sleep 0.75s 再单次判帧，慢一拍就直接失败（实测两次一败一成）。
        // 改成 0.35s 一轮轮询，最多等 6 秒，并把真实耗时打出来便于后续校准。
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
        const double enter_deadline = ctx.clock->now_s() + 6.0;
        Image last_enter_frame;
        while (!entered && ctx.clock->now_s() < enter_deadline && !ctx.should_stop()) {
            ctx.clock->sleep_s(0.35);
            auto c = ctx.frames->capture();
            if (c.ok() && !c.value.empty()) {
                if (in_fp(c.value.view())) {
                    entered = true;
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
            res.message = "未能进入络米足迹手册（等待 " +
                          std::to_string(static_cast<int>(std::lround(
                              (ctx.clock->now_s() - enter_t0) * 1000.0))) +
                          "ms 仍未出现手册页）";
            return res;
        }
        cap = ctx.frames->capture();
        if (!cap.ok() || !in_fp(cap.value.view())) {
            res.ok = false;
            res.message = "未能进入络米足迹手册";
            return res;
        }
    }

    // 标题出现不等于页面渲染完：卡片区还在渐入时就判定角标会全落空。
    // 用识别确认卡片区/页签已出现再动手，而不是靠一个固定 sleep 去赌加载时长。
    // 手机端手册页有本地缓存，首次进入或缓存回写时首帧可能是空壳，
    // 因此给到 6s，并且每轮都重新抓帧，不能拿进页那一帧当结果。
    {
        const double ready_deadline = ctx.clock->now_s() + 6.0;
        bool cards_ready = false;
        const double ready_t0 = ctx.clock->now_s();
        while (!cards_ready && ctx.clock->now_s() < ready_deadline && !ctx.should_stop()) {
            auto rc = ctx.frames->capture();
            if (rc.ok() && !rc.value.empty()) {
                const ImageView rv = rc.value.view();
                cards_ready =
                    !ClaimVision::find_footprints_yellow_cards(rv, cards_roi, s).empty() ||
                    detail::find_ocr_roi(ctx, rv, cards_roi, {"领取"}, /*exact=*/true).has_value() ||
                    detail::find_ocr_roi(ctx, rv, top_tabs_roi, {"常驻", "每日"}).has_value() ||
                    has_orange_gift_cue(rv, jump_down_roi) || has_orange_gift_cue(rv, jump_up_roi);
            }
            if (!cards_ready) ctx.clock->sleep_s(0.25);
        }
        if (cards_ready) {
            // 就绪后必须刷新 cap：否则后面判角标用的还是进页那一帧，
            // 会出现「页面确实有奖励却报无可领」的假阴性。
            if (auto fresh = ctx.frames->capture(); fresh.ok() && !fresh.value.empty()) {
                cap = std::move(fresh);
            }
            detail::emit_info(ctx, "络米足迹手册页已就绪（等待 " +
                                       std::to_string(static_cast<int>(std::lround(
                                           (ctx.clock->now_s() - ready_t0) * 1000.0))) +
                                       "ms）");
        } else {
            res.ok = false;
            res.message = "络米足迹手册页面未就绪（6s 内未见卡片区或页签）";
            return res;
        }
    }

    // 快捷常驻领奖闭环：优先点击右下角/右上角橙色礼包跳转按钮直达已达成的亮黄色成就卡，
    // 0-OCR 定位点击黄色整卡（并辅以「领取」OCR 兜底）-> 清弹窗 -> 检查顶栏/右下角礼包角标是否消失，循环直至清空。
    // 绝不盲滑列表、绝不重复回点顶部已激活大类角标，避免在 UI 上浪费时间或卡死。
    if (!cfg.daily_only && !ctx.should_stop()) {
        const bool on_daily_now =
            detail::find_ocr_roi(ctx, cap.value.view(), daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
        // 不再用角标预判常驻页是否要扫：手机端页签角标非常小、又有渐入，
        // 预判一漏就整段跳过，表现就是「页面明明有奖励却报无可领」。
        // 已进入手册页就直接逐页签硬扫，让黄色卡片/「领取」自己说话。
        const bool perm_has_badge = true;
        (void)perm_has_badge;
        if (perm_has_badge) {
            if (on_daily_now) {
                if (auto perm = detail::find_ocr_roi(ctx, cap.value.view(), top_tabs_roi, {"常驻"}); perm) {
                    detail::click_hit_or(ctx, perm, perm->box.center());
                    ctx.clock->sleep_s(0.5);
                } else {
                    const Point pp = detail::map_pt_720(*ctx.mapper, 155, 50);
                    (void)ctx.touch->click(pp.x, pp.y);
                    ctx.clock->sleep_s(0.5);
                }
            }
            int jump_clicks = 0;
            int stall_count = 0;
            Image last_jump_sig;
            std::vector<Point> visited_sidebar;
            const int max_rounds = std::clamp(cfg.max_rounds, 1, 40);
            for (int round = 0; round < max_rounds; ++round) {
                if (ctx.should_stop()) break;
                auto fc = ctx.frames->capture();
                if (!fc.ok()) break;
                const ImageView fv = fc.value.view();

                // ① 0-OCR 秒检亮金黄色可领成就卡（并辅以精确 OCR「领取」兜底），点完即刻核验弹窗/卡片变化与角标是否消失。
                std::optional<Point> claim_pt;
                bool matched_yellow_card = false;
                const auto yellow_cards = ClaimVision::find_footprints_yellow_cards(fv, cards_roi, s);
                if (!yellow_cards.empty()) {
                    claim_pt = yellow_cards.front().center();
                    matched_yellow_card = true;
                } else if (auto claim_hit = detail::find_ocr_roi(ctx, fv, cards_roi, {"领取"}, /*exact=*/true);
                           claim_hit.has_value()) {
                    claim_pt = claim_hit->box.center();
                }

                if (claim_pt.has_value()) {
                    const Point pt = *claim_pt;
                    (void)ctx.touch->click(pt.x, pt.y);
                    // 领取后不靠固定 sleep：奖励弹窗有展现动画，固定 0.45s 常在动画中
                    // 就被 dismiss 跳过，随后又被下一帧的弹窗挡住，表现就是「点了没领到」。
                    // 改成轮询——看到弹窗就关，看到卡片/「领取」变化就算成功。
                    const int tol = std::max(18, static_cast<int>(std::lround(45.0 * s)));
                    auto claim_looks_done = [&](const ImageView& vfv) -> bool {
                        if (!in_fp(vfv)) return false;
                        if (matched_yellow_card) {
                            for (const auto& yc : ClaimVision::find_footprints_yellow_cards(vfv, cards_roi, s)) {
                                if (std::hypot(static_cast<double>(yc.center().x - pt.x),
                                               static_cast<double>(yc.center().y - pt.y)) <= tol) {
                                    return false;
                                }
                            }
                            return true;
                        }
                        const int ttol = std::max(6, static_cast<int>(std::lround(12.0 * s)));
                        for (const auto& h : detail::ocr_roi(ctx, vfv, cards_roi)) {
                            if (h.text == "领取" && std::abs(h.box.center().x - pt.x) <= ttol &&
                                std::abs(h.box.center().y - pt.y) <= ttol) {
                                return false;
                            }
                        }
                        return true;
                    };
                    int dismissed = 0;
                    bool verified = false;
                    bool left_fp = false;
                    const double claim_deadline = ctx.clock->now_s() + 2.2;
                    while (!ctx.should_stop() && ctx.clock->now_s() < claim_deadline) {
                        ctx.clock->sleep_s(0.22);
                        dismissed += detail::dismiss_reward_popup(ctx, 2);
                        if (dismissed > 0) {
                            verified = true;
                            break;
                        }
                        auto vc = ctx.frames->capture();
                        if (!vc.ok() || vc.value.empty()) continue;
                        const ImageView vfv = vc.value.view();
                        if (!in_fp(vfv)) {
                            left_fp = true;
                            break;
                        }
                        if (claim_looks_done(vfv)) {
                            verified = true;
                            break;
                        }
                    }
                    res.popups_dismissed += dismissed;
                    if (left_fp && !verified) {
                        // 意外退出足迹页时严禁误计为领奖成功。
                        break;
                    }
                    auto vcap = ctx.frames->capture();
                    if (verified) {
                        ++res.claimed_count;
                        jump_clicks = 0;
                        stall_count = 0;
                        last_jump_sig = Image{};
                        visited_sidebar.clear();
                        // 领完立刻检查顶栏「常驻」角标、右下/右上礼包跳转钮与黄色卡片是否全部消失，消失即秒退！
                        if (vcap.ok()) {
                            const ImageView vfv = vcap.value.view();
                            const bool still_perm =
                                has_orange_gift_cue(vfv, perm_tab_badge_roi) ||
                                ClaimVision::has_orange_jump_arrow(vfv, jump_down_roi, s) ||
                                ClaimVision::has_orange_jump_arrow(vfv, jump_up_roi, s) ||
                                has_orange_gift_cue(vfv, jump_down_roi) ||
                                has_orange_gift_cue(vfv, jump_up_roi) ||
                                !ClaimVision::find_footprints_yellow_cards(vfv, cards_roi, s).empty();
                            if (!still_perm) break;
                        }
                        continue;
                    }
                    if (++stall_count >= 2) break;
                    continue;
                }

                // ② 核心快捷导航：点击右下角/右上角橙色礼包跳转钮 (1176,638)/(1176,185)，一键直达已达成的黄色成就卡。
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
                    ctx.clock->sleep_s(0.55);
                    continue;
                }

                // ③ 若常驻页签角标已消失，立刻结束常驻循环。
                if (!has_orange_gift_cue(fv, perm_tab_badge_roi)) {
                    break;
                }

                // ④ 仅当右下/右上跳转钮不可见但顶栏「常驻」角标仍在（说明待领项在其它折叠大类）时，
                // 切往未访问过的侧栏角标（子类优先、严禁重复点击已激活顶部大类，且须画面实际变化）。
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
                        ctx.clock->sleep_s(0.45);
                        auto ac = ctx.frames->capture();
                        if (ac.ok() && !ClaimVision::is_same_header(cur_cards_sig.view(),
                                                                    ClaimVision::header_signature(ac.value.view(), cards_roi).view())) {
                            jump_clicks = 0;
                            last_jump_sig = Image{};
                            clicked_tab = true;
                            break;
                        }
                    }
                }
                if (clicked_tab) continue;
                break;
            }
        }
    }

    // 每日绕圈页签奖励：
    // 先校验「每日」页签角标（未亮起直接跳过省去多余切页），领奖后强制核验弹窗/角标消失/画面变化，连续 2 拍无变化立刻收手！
    if (auto fc = ctx.frames->capture(); fc.ok() && !ctx.should_stop()) {
        const bool already_on_daily =
            detail::find_ocr_roi(ctx, fc.value.view(), daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
        const bool daily_has_badge = already_on_daily || has_orange_gift_cue(fc.value.view(), daily_tab_badge_roi);
        if (daily_has_badge) {
            bool switched_daily = already_on_daily;
            if (!already_on_daily) {
                if (auto daily_tab = detail::find_ocr_roi(ctx, fc.value.view(), top_tabs_roi, {"每日"}); daily_tab) {
                    detail::click_hit_or(ctx, daily_tab, daily_tab->box.center());
                } else {
                    const Point dp = detail::map_pt_720(*ctx.mapper, 384, 50);
                    (void)ctx.touch->click(dp.x, dp.y);
                }
                // 每日页有渐入动画，固定 0.75s 往往还没刷出来。旧代码在这一拍判 false
                // 就直接跳出，随后流程继续点其它东西/退出页面，
                // 用户看到的就是「点了每日又立刻退出」。
                // 改为轮询等待就绪，期间绝不点任何按钮。
                for (int w = 0; w < 10 && !ctx.should_stop(); ++w) {
                    ctx.clock->sleep_s(0.40);
                    auto dchk = ctx.frames->capture();
                    if (!dchk.ok() || dchk.value.empty()) continue;
                    if (detail::find_ocr_roi(ctx, dchk.value.view(), daily_banner_roi,
                                             {"每日足迹行为", "今日已走过星球"})
                            .has_value()) {
                        switched_daily = true;
                        break;
                    }
                }
                if (!switched_daily) {
                    detail::emit_info(ctx, "「每日」页签 4s 内未就绪，本轮不领奖以免误点退出");
                }
            }
            if (switched_daily && ctx.vision != nullptr) {
                const Rect reward_roi = detail::map_720(*ctx.mapper, 830, 385, 425, 265);
                const int rx_min = std::max(0, reward_roi.x);
                const int ry_max = std::max(0, reward_roi.bottom() - static_cast<int>(std::lround(12.0 * s)));

                // 三级每日奖励球定位：
                // 1) 去角圆形掩膜红礼物标模板匹配 (#169)；
                // 2) 金色奖励圆泡 + 右上红橙礼盒标连通域定位；
                // 3) 奖励数字 OCR（400/200/100/50/25/20/10）+ 局部金色底兜底。
                auto locate_daily_reward_target = [&](const ImageView& fv) -> std::optional<Point> {
                    const auto badges = ctx.vision->claim.find_gift_badges(fv, reward_roi, s, 0.55);
                    if (!badges.empty()) {
                        const Point b = badges.front().center;
                        return Point{
                            std::max(rx_min, b.x - static_cast<int>(std::lround(44.0 * s))),
                            std::min(ry_max, b.y + static_cast<int>(std::lround(36.0 * s))),
                        };
                    }
                    if (const auto bubble_pt = ClaimVision::find_daily_reward_bubble(fv, reward_roi, s);
                        bubble_pt.has_value()) {
                        return bubble_pt;
                    }
                    if (ctx.ocr != nullptr) {
                        if (const auto nh = detail::find_ocr_roi(
                                ctx, fv, reward_roi,
                                {"400", "300", "200", "150", "100", "50", "30", "25", "20", "15", "10"},
                                /*exact=*/true);
                            nh.has_value() && has_orange_gift_cue(fv, reward_roi)) {
                            return Point{
                                nh->box.center().x,
                                std::max(reward_roi.y + 12, nh->box.y - static_cast<int>(std::lround(24.0 * s))),
                            };
                        }
                    }
                    return std::nullopt;
                };

                // 仅在右下 reward_roi 内检测动效落稳（避开画面中央小屋上方持续扇翅飞舞的蝴蝶导致永远 animating=true！）。
                auto wait_daily_badge_settled = [&](double max_wait_s, Image& out_frame) -> std::optional<Point> {
                    const double wait_deadline = ctx.clock->now_s() + max_wait_s;
                    Image prev_rew_gray;
                    int quiet_polls = 0;
                    while (!ctx.should_stop()) {
                        auto cf = ctx.frames->capture();
                        if (!cf.ok() || cf.value.empty()) return std::nullopt;
                        const Image cur_rew_gray = to_gray8(cf.value.subview(reward_roi));
                        const bool animating =
                            prev_rew_gray.empty() ||
                            (cur_rew_gray.width() == prev_rew_gray.width() &&
                             cur_rew_gray.height() == prev_rew_gray.height() &&
                             mean_absdiff_gray(prev_rew_gray.view(), cur_rew_gray.view()) > 2.5);
                        prev_rew_gray = cur_rew_gray.clone();

                        if (!animating) {
                            if (auto target_pt = locate_daily_reward_target(cf.value.view()); target_pt.has_value()) {
                                ctx.clock->sleep_s(0.35);
                                if (ctx.should_stop()) return std::nullopt;
                                auto cf2 = ctx.frames->capture();
                                if (cf2.ok() && !cf2.value.empty()) {
                                    if (auto target_pt2 = locate_daily_reward_target(cf2.value.view());
                                        target_pt2.has_value()) {
                                        out_frame = std::move(cf2.value);
                                        return target_pt2;
                                    }
                                }
                                out_frame = std::move(cf.value);
                                return target_pt;
                            }
                        }

                        const bool tab_still_badged = has_orange_gift_cue(cf.value.view(), daily_tab_badge_roi);
                        if (animating || tab_still_badged) {
                            quiet_polls = 0;
                        } else if (++quiet_polls >= 2) {
                            out_frame = std::move(cf.value);
                            return std::nullopt;
                        }
                        if (ctx.clock->now_s() >= wait_deadline) {
                            out_frame = std::move(cf.value);
                            return locate_daily_reward_target(out_frame.view());
                        }
                        ctx.clock->sleep_s(0.32);
                    }
                    return std::nullopt;
                };

                int stall_count = 0;
                for (int r = 0; r < 8 && !ctx.should_stop(); ++r) {
                    Image settled_frame;
                    const auto tp_opt = wait_daily_badge_settled((r == 0) ? 4.5 : 2.4, settled_frame);
                    if (!tp_opt.has_value() || settled_frame.empty()) break;
                    const Point tp = *tp_opt;
                    (void)ctx.touch->click(tp.x, tp.y);

                    // 点击领取后轮询等待至多 2.4s 让奖励弹窗完整展开并消掉，绝不抢跑直接关页。
                    ctx.clock->sleep_s(0.65);
                    int dismissed = 0;
                    bool verified = false;
                    bool left_fp = false;
                    const double claim_deadline = ctx.clock->now_s() + 2.4;
                    while (!ctx.should_stop() && ctx.clock->now_s() < claim_deadline) {
                        dismissed += detail::dismiss_reward_popup(ctx, 2);
                        if (dismissed > 0) {
                            verified = true;
                            ctx.clock->sleep_s(0.35);
                            dismissed += detail::dismiss_reward_popup(ctx, 2);
                            break;
                        }
                        auto after_c = ctx.frames->capture();
                        if (!after_c.ok() || after_c.value.empty()) break;
                        const ImageView afv = after_c.value.view();
                        if (!in_fp(afv) &&
                            !detail::find_ocr_roi(ctx, afv, daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value()) {
                            left_fp = true;
                            break;
                        }
                        const auto after_tp = locate_daily_reward_target(afv);
                        const double roi_diff = mean_absdiff_gray(
                            to_gray8(settled_frame.subview(reward_roi)).view(),
                            to_gray8(after_c.value.subview(reward_roi)).view());
                        if (!after_tp.has_value() || roi_diff >= 5.0) {
                            verified = true;
                            break;
                        }
                        ctx.clock->sleep_s(0.25);
                    }
                    res.popups_dismissed += dismissed;
                    if (left_fp && !verified) {
                        break;
                    }
                    if (verified) {
                        ++res.claimed_count;
                        stall_count = 0;
                    } else {
                        if (++stall_count >= 2) break;
                    }
                }
            }
        }
    }

    if (!ctx.should_stop()) {
        (void)detail::dismiss_reward_popup(ctx, 2);
        if (auto ec = ctx.frames->capture(); ec.ok() && !ec.value.empty()) {
            const ImageView efv = ec.value.view();
            const bool still_in_fp =
                in_fp(efv) ||
                detail::find_ocr_roi(ctx, efv, daily_banner_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
            if (still_in_fp) {
                detail::click_close_x_or_fallback(ctx, efv);
                ctx.clock->sleep_s(0.75);
            } else if (ctx.vision != nullptr) {
                if (const auto close_pt = ctx.vision->claim.find_close_x(efv, *ctx.mapper, 0.78); close_pt.has_value()) {
                    (void)ctx.touch->click(close_pt->x, close_pt->y);
                    ctx.clock->sleep_s(0.75);
                }
            }
        }
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "络米足迹手册领取完成";
    }
    return res;
}

namespace detail {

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

    const int fw = frame.width();
    const int fh = frame.height();
    const double s = std::max(0.25, ctx.mapper->scale());
    if (fh < 90 || fw < 420) {
        out.reason = "frame_too_small";
        return out;
    }

    // 阶段 1：零 OCR 极速预检右上角角标条（适配手机端实测 0.648 分值 -> 阈值 0.56 + 橙底白礼盒颜色兜底）。
    const Rect badge_roi = ctx.mapper->map_roi({Anchor::TopRight, -420.0, 0.0, 420.0, 62.0});
    auto badges = ctx.vision->claim.find_gift_badges(frame, badge_roi, s, 0.62);
    if (badges.empty()) {
        // 手机端右上角「络米足迹」橙色圆形礼物角标 (1162,22) 实测 orange_px≈356 + white_inner≈183，未亮起时≈0。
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
        out.reason = "no_badge";
        return out;
    }

    // 阶段 2：仅对命中角标正下方窄标签区做轻 OCR 核验，严格排除「活动中心 / 街市导览 / 星湾 / 背包」。
    static const std::initializer_list<std::string_view> kEntryKws = {
        "络米足迹", "足迹", "足跡", "Footprints", "Loomi",
    };
    static const std::vector<std::string_view> kForbidKws = {
        "街市导览", "导览", "活动中心", "活动", "星海唤舟", "星湾", "星球建设", "背包",
    };
    static const std::initializer_list<std::string_view> kHeaderKws = {
        "足迹手册", "络米足迹", "常驻",
    };
    static const std::initializer_list<std::string_view> kMainHudKws = {
        "星湾", "络米足迹", "背包", "街市导览", "Footprints", "Backpack",
    };

    std::optional<Point> entry_pt;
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
        entry_pt = Point{cx, cy};
        break;
    }
    if (!entry_pt.has_value()) {
        out.reason = "not_footprints_badge";
        return out;
    }

    ctx.touch->release_all();
    ++state.attempts;
    out.triggered = true;

    // 停步等待 2 秒让右上角完成提示动效完全落稳后再点击进入，防止点击被弹窗吞掉。
    if (settle_wait_s > 0.05 && !ctx.should_stop()) {
        emit_info(ctx, "检测到右上角「络米足迹」礼包角标亮起，停步等待 2 秒后打开领取奖励……");
        ctx.clock->sleep_s(std::clamp(settle_wait_s, 0.2, 4.0));
        if (ctx.should_stop()) {
            out.reason = "stopped";
            return out;
        }
    }

    const Rect header_roi = map_720(*ctx.mapper, 30, 15, 260, 75);
    const Rect hud_roi = ctx.mapper->map_roi({Anchor::TopRight, -380.0, 0.0, 380.0, 100.0});
    auto is_in_fp = [&](const ImageView& fv) {
        return find_ocr_roi(ctx, fv, header_roi, kHeaderKws).has_value();
    };
    const Rect daily_hint_roi = map_720(*ctx.mapper, 28, 92, 520, 96);
    auto is_still_in_fp = [&](const ImageView& fv) {
        return is_in_fp(fv) ||
               find_ocr_roi(ctx, fv, daily_hint_roi, {"每日足迹行为", "今日已走过星球"}).has_value();
    };
    auto is_main_hud = [&](const ImageView& fv) {
        if (is_still_in_fp(fv)) return false;
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) return true;
        return find_ocr_roi(ctx, fv, hud_roi, kMainHudKws).has_value();
    };
    auto close_to_main_hud = [&]() -> bool {
        for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
            auto fc = ctx.frames->capture();
            if (!fc.ok() || fc.value.empty()) return false;
            const ImageView fv = fc.value.view();
            if (dismiss_reward_popup(ctx, 2) > 0) {
                ctx.clock->sleep_s(0.35);
                continue;
            }
            if (is_main_hud(fv)) {
                return true;
            }
            // 防误点「背包」护栏：close_button 兜底点 (-68,46) 在主世界 HUD 正好落在最右侧「背包」图标上！
            // 仅当确认仍停留在足迹界面，或视觉模板明确匹配到右上角关闭 X 时才点击，过渡黑屏/渐隐帧只静候不盲点。
            if (ctx.vision != nullptr) {
                if (const auto x_pt = ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.78); x_pt.has_value()) {
                    (void)ctx.touch->click(x_pt->x, x_pt->y);
                    ctx.clock->sleep_s(0.75);
                    continue;
                }
            }
            if (is_still_in_fp(fv)) {
                const Point fb = ctx.mapper->point("close_button");
                (void)ctx.touch->click(fb.x, fb.y);
                ctx.clock->sleep_s(0.75);
            } else {
                ctx.clock->sleep_s(0.45);
            }
        }
        auto fc = ctx.frames->capture();
        return fc.ok() && !fc.value.empty() && is_main_hud(fc.value.view());
    };

    // 移动端纯触控直接点击右上角「络米足迹」入口，等待至多 2.5s 确认打开手册页。
    (void)ctx.touch->click(entry_pt->x, entry_pt->y);
    ctx.clock->sleep_s(0.85);
    bool opened = false;
    const double open_deadline = ctx.clock->now_s() + 2.5;
    while (ctx.clock->now_s() <= open_deadline && !ctx.should_stop()) {
        auto fc = ctx.frames->capture();
        if (fc.ok() && !fc.value.empty() && is_in_fp(fc.value.view())) {
            opened = true;
            break;
        }
        ctx.clock->sleep_s(0.25);
    }

    if (!opened) {
        out.returned_to_hud = !ctx.should_stop() && close_to_main_hud();
        state.cooldown_until = ctx.clock->now_s() + open_fail_cooldown_s;
        out.reason = "open_failed";
        emit_warn(ctx, "检测到右上角「络米足迹」角标但未能打开界面，已跳过并暂缓 3 分钟检测");
        return out;
    }

    // 钓鱼中顺手领奖：通过右下角橙色礼包跳转钮 + 0-OCR 亮黄成就卡快捷清完「常驻」与「每日」全部待领项，
    // 彻底熄灭主世界右上角「络米足迹」角标，避免常驻未领导致顶栏角标常亮干扰后续判断。
    ClaimFootprintsConfig fp_cfg{};
    fp_cfg.max_rounds = 18;
    fp_cfg.daily_only = false;
    const ClaimTaskResult fp_res = run_claim_footprints(ctx, fp_cfg);
    out.claimed = fp_res.claimed_count;
    out.returned_to_hud = !ctx.should_stop() && close_to_main_hud();
    state.total_claimed += out.claimed;

    if (out.claimed > 0) {
        state.cooldown_until = ctx.clock->now_s() + after_claim_cooldown_s;
        out.reason = "claimed";
        emit_ok(ctx, "检测到右上角「络米足迹」可领奖，已快捷领取奖励 " +
                         std::to_string(out.claimed) + " 项并熄灭角标，继续钓鱼");
    } else {
        state.cooldown_until = ctx.clock->now_s() + zero_claim_cooldown_s;
        out.reason = "nothing_claimed";
        emit_info(ctx, "「络米足迹」当前无可领奖励，已立刻返回继续钓鱼（5 分钟内不重复打扰）");
    }
    return out;
}

bool maybe_untrack_left_memo(TaskContext& ctx, const ImageView& frame) {
    if (ctx.should_stop() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper ||
        !ctx.ocr || frame.empty()) {
        return false;
    }
    const Rect left_memo_roi = map_720(*ctx.mapper, 16, 150, 385, 160);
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
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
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
    const int step_limit = std::clamp(max_steps, 4, 28);
    for (int step = 0; step < step_limit && !ctx.should_stop(); ++step) {
        if (step > 0) {
            auto nc = ctx.frames->capture();
            if (!nc.ok()) break;
            frame = std::move(nc.value);
        }
        if (frame.empty()) break;
        const ImageView fv = frame.view();
        if (const auto nr = net_guard.check_throttled(ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true);
            !nr.ok_to_continue()) {
            res.ok = false;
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
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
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
            detail::click_hit_or(ctx, claim, claim->box.center());
            ++res.claimed_count;
            ++claimed_here;
            ctx.clock->sleep_s(0.55);
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
            post_claim_settle_left = 2;
            quiet_empty_polls = 0;
            prev_frame = frame.clone();
            continue;
        }
        if (ctx.vision) {
            const auto bs = ctx.vision->claim.find_gift_badges(fv, badge_area, s);
            if (!bs.empty()) {
                const Point b = bs.front().center;
                (void)ctx.touch->click(std::max(static_cast<int>(60 * s), b.x - static_cast<int>(24 * s)),
                                       std::min(static_cast<int>(685 * s), b.y + static_cast<int>(20 * s)));
                ++res.claimed_count;
                ++claimed_here;
                ctx.clock->sleep_s(0.55);
                res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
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
        if (auto ec = ctx.frames->capture(); ec.ok() && !is_encyclopedia_main_desk_frame(ctx, ec.value.view())) {
            detail::click_close_x_or_fallback(ctx, ec.value.view());
            ctx.clock->sleep_s(0.5);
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
        if (!fc.ok()) break;
        const ImageView fv = fc.value.view();
        if (const auto nr = net_guard.check_throttled(ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return false;
        } else if (nr.recovered()) {
            stall_count = 0;
            stalled_scroll_sig = {};
            continue;
        }
        if (is_encyclopedia_main_desk_frame(ctx, fv)) break;
        if (is_encyclopedia_reward_popup_frame(ctx, fv)) {
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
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
                    (void)ctx.touch->click(std::max(static_cast<int>(80 * s), b.x - static_cast<int>(24 * s)),
                                           std::min(static_cast<int>(690 * s), b.y + static_cast<int>(20 * s)));
                    ++res.claimed_count;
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
                    (void)ctx.touch->click(std::max(static_cast<int>(70 * s), b.center.x - static_cast<int>(16 * s)),
                                           std::min(static_cast<int>(605 * s), b.center.y + static_cast<int>(16 * s)));
                    ctx.clock->sleep_s(0.45);
                    if (detail::dismiss_reward_popup(ctx, 4) == 0) {
                        if (auto pc = ctx.frames->capture(); pc.ok()) {
                            auto cb = detail::find_ocr_roi(ctx, pc.value.view(), claim_popup_roi,
                                                           {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                            if (cb.has_value() && !ClaimVision::is_forbidden_claim_text(cb->text)) {
                                detail::click_hit_or(ctx, cb, cb->box.center());
                                ctx.clock->sleep_s(0.45);
                                res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
                            }
                        }
                    } else {
                        ++res.popups_dismissed;
                    }
                    ++res.claimed_count;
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
                    (void)ctx.touch->click(g.center.x, g.center.y);
                    ctx.clock->sleep_s(0.55);
                    const int dismissed = detail::dismiss_reward_popup(ctx, 4);
                    if (dismissed > 0) {
                        res.popups_dismissed += dismissed;
                        tried_group_gifts.push_back(g.center);
                        ++res.claimed_count;
                        group_jump_count = 0;
                        acted = true;
                        break;
                    }
                    auto pc = ctx.frames->capture();
                    if (!pc.ok()) {
                        tried_group_gifts.push_back(g.center);
                        acted = true;
                        break;
                    }
                    const ImageView pfv = pc.value.view();
                    auto cb = detail::find_ocr_roi(ctx, pfv, claim_popup_roi,
                                                   {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
                    if (cb.has_value() && !ClaimVision::is_forbidden_claim_text(cb->text)) {
                        detail::click_hit_or(ctx, cb, cb->box.center());
                        ctx.clock->sleep_s(0.45);
                        res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
                        tried_group_gifts.push_back(g.center);
                        ++res.claimed_count;
                        group_jump_count = 0;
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
            res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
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
        if (auto ec = ctx.frames->capture(); ec.ok() && !is_encyclopedia_main_desk_frame(ctx, ec.value.view())) {
            detail::click_close_x_or_fallback(ctx, ec.value.view());
            ctx.clock->sleep_s(0.50);
        }
    }
    return true;
}

// 自动传送至星空街市（地图追踪 → 艾莎莎尼 → 对话选择去星空街市 → 等待传送落地，对齐上游 claim_tasks.py / beacon_nav.py）。
bool travel_to_bazaar(TaskContext& ctx, double nav_timeout_s = 70.0) {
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

    bool selected_bazaar = false;
    for (int step = 0; step < 16 && !ctx.should_stop(); ++step) {
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        const ImageView fv = fc.value.view();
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
    if (!cap.ok()) { res.ok = false; return res; }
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
    for (int round = 0; round < main_loops && !ctx.should_stop(); ++round) {
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        const ImageView fv = fc.value.view();
        if (const auto nr = net_guard.check_throttled(ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            return res;
        } else if (nr.recovered()) {
            continue;
        }
        if (!is_encyclopedia_main_desk_frame(ctx, fv)) {
            if (is_encyclopedia_value_header_frame(ctx, fv)) {
                if (!claim_encyclopedia_value_page(ctx, res, net_guard, s, max_rounds)) return res;
                continue;
            }
            if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value()) {
                if (!claim_encyclopedia_category_page(ctx, res, net_guard, s, max_rounds)) return res;
                continue;
            }
            break;
        }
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
        (void)ctx.touch->click(tgt->click_pt.x, tgt->click_pt.y);
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.65);
        if (tgt->name == "当前收藏值") {
            if (!claim_encyclopedia_value_page(ctx, res, net_guard, s, max_rounds)) return res;
        } else {
            if (!claim_encyclopedia_category_page(ctx, res, net_guard, s, max_rounds)) return res;
        }
    }

    if (!ctx.should_stop()) {
        if (auto ec = ctx.frames->capture(); ec.ok() && is_encyclopedia_main_desk_frame(ctx, ec.value.view())) {
            detail::click_close_x_or_fallback(ctx, ec.value.view());
        }
    }
    if (ctx.should_stop()) {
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
    if (!cap.ok()) { res.ok = false; return res; }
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
            if (travel_to_bazaar(ctx)) {
                cap = ctx.frames->capture();
                if (cap.ok()) {
                    in_guide = detail::find_ocr_roi(ctx, cap.value.view(), header_roi, {"街市导览", "每日交游"}).has_value();
                    if (!in_guide) {
                        btn = detail::find_ocr_roi(ctx, cap.value.view(), hud_roi, {"街市导览"});
                    }
                }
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

    const int max_rounds = std::clamp(cfg.max_rounds, 1, 40);
    for (int i = 0; i < max_rounds && !ctx.should_stop(); ++i) {
        auto fc = ctx.frames->capture();
        if (!fc.ok()) break;
        auto hit = detail::find_ocr_roi(ctx, fc.value.view(), cards_roi, {"领取"}, /*exact=*/true);
        if (!hit.has_value()) break;
        detail::click_hit_or(ctx, hit, hit->box.center());
        ++res.claimed_count;
        ctx.clock->sleep_s(0.45);
        res.popups_dismissed += detail::dismiss_reward_popup(ctx, 4);
    }

    if (!ctx.should_stop()) {
        if (auto ec = ctx.frames->capture(); ec.ok()) {
            if (auto ch = detail::find_ocr_roi(ctx, ec.value.view(), cap_roi, {"上限"}); ch.has_value()) {
                detail::emit_info(ctx, "星空街市交游进度：" + ch->text);
            }
            detail::click_close_x_or_fallback(ctx, ec.value.view(), 0.75);
        }
    }
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
    } else {
        res.message = "星空街市每日交游领取完成";
    }
    return res;
}

} // namespace petit
