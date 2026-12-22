#include "routine_common.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace petit {

ClaimEncyclopediaConfig ClaimEncyclopediaConfig::from_json(std::string_view json_text) {
    return {routine::parse_max_rounds(json_text, 30, 100)};
}

namespace {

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

struct EncProfile {
    Rect header_roi, value_hdr_roi, main_badge_roi, confirm_roi, skip_roi, content_gift_roi, group_gift_roi;
    Point skip_fb_pt, splash_click_pt, capsule_pt;
    double main_badge_thr = 0.76;
    int max_scroll_steps = 16;
    int max_group_jumps = 8;
};

EncProfile load_enc_profile(const CoordMapper& m, common::TaskProfileView sec) {
    EncProfile ep{};
    ep.header_roi = sec.read_mapped_rect720(m, "header_roi", 20, 15, 220, 75);
    ep.value_hdr_roi = sec.read_mapped_rect720(m, "value_hdr_roi", 20, 15, 280, 75);
    ep.main_badge_roi = sec.read_mapped_rect720(m, "main_badge_roi", 10, 80, 1250, 620);
    ep.confirm_roi = sec.read_mapped_rect720(m, "confirm_roi", 860, 610, 360, 100);
    ep.skip_roi = sec.read_mapped_rect720(m, "skip_roi", 1080, 0, 200, 90);
    ep.content_gift_roi = sec.read_mapped_rect720(m, "content_gift_roi", 60, 82, 1165, 526);
    ep.group_gift_roi = sec.read_mapped_rect720(m, "group_gift_roi", 1100, 82, 130, 540);
    ep.skip_fb_pt = sec.read_mapped_point720(m, "skip_fb_pt", 1195.0, 34.0);
    ep.splash_click_pt = sec.read_mapped_point720(m, "splash_click_pt", 640.0, 660.0);
    ep.capsule_pt = sec.read_mapped_point720(m, "capsule_pt", 180.0, 656.0);
    ep.main_badge_thr = sec.read_double("main_badge_thr", 0.76, 0.30, 0.99);
    ep.max_scroll_steps = sec.read_int("max_scroll_steps", 16, 1, 60);
    ep.max_group_jumps = sec.read_int("max_group_jumps", 8, 1, 30);
    return ep;
}

bool is_encyclopedia_main_desk_frame(TaskContext& ctx, const ImageView& fv, const EncProfile& ep) {
    for (const auto& h : detail::ocr_roi(ctx, fv, ep.header_roi)) {
        if (h.text.find("万象收藏") != std::string::npos && h.text.find("收藏值") == std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_encyclopedia_value_header_frame(TaskContext& ctx, const ImageView& fv, const EncProfile& ep) {
    return detail::find_ocr_roi(ctx, fv, ep.value_hdr_roi, {"收藏值"}).has_value();
}

// 跳过万象收藏值入口的新增记录提示页、单条结算页（「跳过」/「下一个」）与「确认」页。
Image settle_encyclopedia_value_intro(TaskContext& ctx, ClaimTaskResult& res,
                                      const EncProfile& ep, double max_wait_s = 15.0) {
    const Rect splash_roi = detail::map_720(*ctx.mapper, 260, 180, 760, 260);
    const Rect card_roi = detail::map_720(*ctx.mapper, 500, 350, 380, 260);

    const double deadline = ctx.clock->now_s() + max_wait_s;
    Image prev_frame;
    int quiet_polls = 0, splash_polls = 0, splash_clicks = 0, skip_attempts = 0, confirm_clicks = 0;

    auto cap = ctx.frames->capture();
    if (!cap.ok()) return {};
    Image frame = std::move(cap.value);

    auto recapture_reset = [&](bool reset_splash) -> bool {
        prev_frame = {};
        quiet_polls = 0;
        if (reset_splash) splash_polls = 0;
        auto nc = ctx.frames->capture();
        if (!nc.ok()) return false;
        frame = std::move(nc.value);
        return true;
    };

    while (!ctx.should_stop() && !frame.empty()) {
        const ImageView fv = frame.view();
        if (is_encyclopedia_main_desk_frame(ctx, fv, ep) || is_encyclopedia_value_header_frame(ctx, fv, ep)) return frame;

        if (routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏结算", 4, false) < 0) return {};
            if (!recapture_reset(true)) return {};
            continue;
        }
        if (auto confirm_hit = detail::find_ocr_roi(ctx, fv, ep.confirm_roi, {"确认"}, /*exact=*/true);
            confirm_hit.has_value() && confirm_clicks < 4) {
            detail::click_hit_or(ctx, confirm_hit, confirm_hit->box.center());
            ++confirm_clicks;
            ctx.clock->sleep_s(0.75);
            if (!recapture_reset(true)) return {};
            continue;
        }
        const auto skip_hit = detail::find_ocr_roi(ctx, fv, ep.skip_roi, {"跳过", "Skip"});
        const auto card_hit = skip_hit.has_value()
                                  ? std::optional<OcrHit>{}
                                  : detail::find_ocr_roi(ctx, fv, card_roi, {"总计收藏值", "下一个"});
        if ((skip_hit.has_value() || card_hit.has_value()) && skip_attempts < 6) {
            if (skip_hit.has_value()) {
                detail::click_hit_or(ctx, skip_hit, ep.skip_fb_pt);
            } else if (skip_attempts >= 2 && card_hit.has_value() &&
                       card_hit->text.find("下一个") != std::string::npos) {
                detail::click_hit_or(ctx, card_hit, ep.skip_fb_pt);
            } else {
                (void)ctx.touch->click(ep.skip_fb_pt.x, ep.skip_fb_pt.y);
            }
            ++skip_attempts;
            ctx.clock->sleep_s(0.75);
            if (!recapture_reset(true)) return {};
            continue;
        }
        if (detail::find_ocr_roi(ctx, fv, splash_roi, {"新的万象记录", "万象记录", "稀有记录"}).has_value()) {
            quiet_polls = 0;
            if (++splash_polls >= 3 && splash_clicks < 6) {
                (void)ctx.touch->click(ep.splash_click_pt.x, ep.splash_click_pt.y);
                ++splash_clicks;
                splash_polls = 0;
                ctx.clock->sleep_s(0.65);
                if (!recapture_reset(false)) return {};
                continue;
            }
        } else {
            splash_polls = 0;
            const bool animating = prev_frame.empty() || ClaimVision::is_frame_animating(prev_frame.view(), fv);
            if (animating) quiet_polls = 0;
            else if (++quiet_polls >= 4) return frame;
        }
        if (ctx.clock->now_s() >= deadline) return frame;
        prev_frame = frame.clone();
        ctx.clock->sleep_s(0.35);
        auto nc = ctx.frames->capture();
        if (!nc.ok()) return {};
        frame = std::move(nc.value);
    }
    return frame;
}

bool wait_encyclopedia_main_desk_after_close(TaskContext& ctx, ClaimTaskResult& res,
                                             const EncProfile& ep, double timeout_s = 2.5) {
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
        if (is_encyclopedia_main_desk_frame(ctx, fv, ep)) return true;
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏回主桌", 4, false) < 0) return false;
            continue;
        }
        if (!retried_close_x && (ctx.clock->now_s() - start_t) >= 1.25 &&
            (is_encyclopedia_value_header_frame(ctx, fv, ep) ||
             detail::find_ocr_roi(ctx, fv, sub_hdr_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value())) {
            retried_close_x = true;
            routine::click_close_x_or_fallback(ctx, fv);
        }
    }
    return false;
}

void close_encyclopedia_subpage_to_desk(TaskContext& ctx, ClaimTaskResult& res, const EncProfile& ep) {
    if (ctx.should_stop()) return;
    if (auto ec = ctx.frames->capture();
        ec.ok() && !ec.value.empty() && !is_encyclopedia_main_desk_frame(ctx, ec.value.view(), ep)) {
        routine::click_close_x_or_fallback(ctx, ec.value.view());
        (void)wait_encyclopedia_main_desk_after_close(ctx, res, ep, 2.5);
    }
}

// 统一校验内容角标/分组礼盒点击后可能弹出的二级「领取」弹窗按钮并复核状态变更。
// 返回：1=发现弹窗按钮并完成核验（out_verified 记录是否成功），0=未发现弹窗按钮，-1=致命异常/截屏失败。
int try_claim_encyclopedia_popup_btn(TaskContext& ctx,
                                     ClaimTaskResult& res,
                                     const ImageView& pfv,
                                     const Rect& claim_popup_roi,
                                     double s,
                                     std::string_view stage_prefix,
                                     bool& out_verified) {
    out_verified = false;
    auto cb = detail::find_ocr_roi(ctx, pfv, claim_popup_roi, {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
    if (!cb.has_value() || ClaimVision::is_forbidden_claim_text(cb->text)) {
        return 0;
    }
    const Point cb_pt = cb->box.center();
    const auto st = routine::click_and_verify_claim(
        ctx, res, stage_prefix, cb_pt, 0.45, claim_popup_roi, pfv,
        [&](const ImageView& pfv2) {
            const auto after_cb = detail::find_ocr_roi(
                ctx, pfv2, claim_popup_roi, {"一键领取", "领取奖励", "领取"}, /*exact=*/true);
            return !after_cb.has_value() ||
                   std::hypot(static_cast<double>(after_cb->box.center().x - cb_pt.x),
                              static_cast<double>(after_cb->box.center().y - cb_pt.y)) > 28.0 * s;
        });
    if (st == routine::ClaimVerifyStatus::Aborted) return -1;
    out_verified = (st == routine::ClaimVerifyStatus::Verified);
    return 1;
}

// 领取「当前收藏值 / 万象收藏值」子页全部档位；返回 false 表示异常/致命止损。
bool claim_encyclopedia_value_page(TaskContext& ctx,
                                   ClaimTaskResult& res,
                                   NetworkReconnectGuard& net_guard,
                                   const EncProfile& ep,
                                   double s,
                                   int max_steps) {
    const Rect card_roi = detail::map_720(*ctx.mapper, 500, 350, 380, 260);
    const Rect splash_roi = detail::map_720(*ctx.mapper, 260, 180, 760, 260);
    const Rect claim_area = detail::map_720(*ctx.mapper, 100, 90, 1080, 600);
    const Rect badge_area = detail::map_720(*ctx.mapper, 80, 90, 1120, 600);

    int claimed_here = 0, resettle_count = 0, post_claim_settle_left = 0;
    int entry_anim_waits_left = 8, quiet_empty_polls = 0;
    bool left_page = false;
    Image prev_frame;

    Image frame = settle_encyclopedia_value_intro(ctx, res, ep);
    if (ctx.should_stop()) {
        res.ok = false;
        res.message = "已手动停止";
        return false;
    }
    const int step_limit = std::clamp(max_steps, 4, 28);
    for (int step = 0; step < step_limit && !ctx.should_stop(); ++step) {
        if (step > 0) {
            auto nc = routine::capture_frame_checked(ctx, res, "万象收藏值子页");
            if (!nc.has_value()) return false;
            frame = std::move(*nc);
        }
        if (frame.empty()) {
            if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止"; }
            else { routine::mark_capture_failed(res, "万象收藏值子页入场", ""); }
            return false;
        }
        const ImageView fv = frame.view();
        const int net_rc = routine::check_network_result(ctx, net_guard, fv, res, nullptr, true, true);
        if (net_rc < 0) return false;
        if (net_rc > 0) { prev_frame = {}; quiet_empty_polls = 0; continue; }

        if (is_encyclopedia_main_desk_frame(ctx, fv, ep)) { left_page = true; break; }
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏值页", 4, false) < 0) return false;
            prev_frame = {};
            continue;
        }
        if (!is_encyclopedia_value_header_frame(ctx, fv, ep)) {
            if (auto confirm_hit = detail::find_ocr_roi(ctx, fv, ep.confirm_roi, {"确认"}, /*exact=*/true);
                confirm_hit.has_value()) {
                detail::click_hit_or(ctx, confirm_hit, confirm_hit->box.center());
                ctx.clock->sleep_s(0.75);
                frame = settle_encyclopedia_value_intro(ctx, res, ep);
                prev_frame = {};
                quiet_empty_polls = 0;
                continue;
            }
            const bool is_settle =
                detail::find_ocr_roi(ctx, fv, ep.skip_roi, {"跳过", "Skip"}).has_value() ||
                detail::find_ocr_roi(ctx, fv, card_roi, {"总计收藏值", "下一个"}).has_value() ||
                detail::find_ocr_roi(ctx, fv, splash_roi, {"新的万象记录", "万象记录", "稀有记录"}).has_value();
            if (is_settle) {
                if (resettle_count < 2) {
                    ++resettle_count;
                    frame = settle_encyclopedia_value_intro(ctx, res, ep);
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
            left_page = true;
            break;
        }

        if (auto claim = detail::find_ocr_roi(
                ctx, fv, claim_area, {"一键领取", "全部领取", "领取全部", "领取奖励", "领取"}, /*exact=*/true);
            claim.has_value() && !ClaimVision::is_forbidden_claim_text(claim->text)) {
            const Point claim_pt = claim->box.center();
            const auto st = routine::click_and_verify_claim(
                ctx, res, "万象收藏值", claim_pt, 0.55, claim_area, fv,
                [&](const ImageView& pfv) {
                    const auto ab = detail::find_ocr_roi(
                        ctx, pfv, claim_area, {"一键领取", "全部领取", "领取全部", "领取奖励", "领取"}, /*exact=*/true);
                    return !ab.has_value() ||
                           std::hypot(static_cast<double>(ab->box.center().x - claim_pt.x),
                                      static_cast<double>(ab->box.center().y - claim_pt.y)) > 28.0 * s;
                });
            if (st == routine::ClaimVerifyStatus::Aborted) return false;
            if (st == routine::ClaimVerifyStatus::TouchFailed) break;
            if (st == routine::ClaimVerifyStatus::Verified) {
                ++res.claimed_count;
                ++claimed_here;
                post_claim_settle_left = 2;
                quiet_empty_polls = 0;
                prev_frame = frame.clone();
                continue;
            }
            res.claim_unverified = true;
            break;
        }
        if (ctx.vision) {
            if (const auto bs = ctx.vision->claim.find_gift_badges(fv, badge_area, s); !bs.empty()) {
                const Point b = bs.front().center;
                const Point click_pt{
                    std::max(static_cast<int>(60 * s), b.x - static_cast<int>(24 * s)),
                    std::min(static_cast<int>(685 * s), b.y + static_cast<int>(20 * s)),
                };
                const auto st = routine::click_and_verify_claim(
                    ctx, res, "万象收藏值角标", click_pt, 0.55, badge_area, fv,
                    [&](const ImageView& pfv) {
                        return !routine::badge_near_point(
                            ctx.vision->claim.find_gift_badges(pfv, badge_area, s), b, 24.0 * s);
                    });
                if (st == routine::ClaimVerifyStatus::Aborted) return false;
                if (st == routine::ClaimVerifyStatus::TouchFailed) break;
                if (st == routine::ClaimVerifyStatus::Verified) {
                    ++res.claimed_count;
                    ++claimed_here;
                    post_claim_settle_left = 2;
                    quiet_empty_polls = 0;
                    prev_frame = frame.clone();
                    continue;
                }
                res.claim_unverified = true;
                break;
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

    if (!left_page) close_encyclopedia_subpage_to_desk(ctx, res, ep);
    return true;
}

// 领取 6 分类子页（底部里程碑 + 全内容角标 + 右侧分组礼盒/悬浮跳转 + 滚动与子页签切换）。
bool claim_encyclopedia_category_page(TaskContext& ctx,
                                      ClaimTaskResult& res,
                                      NetworkReconnectGuard& net_guard,
                                      const EncProfile& ep,
                                      double s,
                                      int max_steps) {
    const Rect milestone_roi = detail::map_720(*ctx.mapper, 280, 608, 940, 98);
    const Rect capsule_roi = detail::map_720(*ctx.mapper, 50, 605, 315, 95);
    const Rect top_pill_roi = detail::map_720(*ctx.mapper, 340, 6, 600, 76);
    const Rect scroll_diff_roi = detail::map_720(*ctx.mapper, 60, 85, 1160, 520);
    const Rect claim_popup_roi = detail::map_720(*ctx.mapper, 100, 90, 1080, 600);
    const Point swipe_p1 = detail::map_pt_720(*ctx.mapper, 640, 540);
    const Point swipe_p2 = detail::map_pt_720(*ctx.mapper, 640, 180);

    std::vector<int> tried_tabs;
    std::vector<Point> tried_content_badges;
    std::vector<Point> tried_group_gifts;
    int group_jump_count = 0, scroll_steps = 0, stall_count = 0;
    bool expanded_bar_this_tab = false;
    Image stalled_scroll_sig;

    const int step_limit = std::clamp(max_steps, 4, 60);
    for (int step = 0; step < step_limit && !ctx.should_stop(); ++step) {
        auto fc = routine::capture_frame_checked(ctx, res, "万象收藏分类页");
        if (!fc.has_value()) return false;
        const ImageView fv = fc->view();
        const int net_rc = routine::check_network_result(ctx, net_guard, fv, res, nullptr, true, true);
        if (net_rc < 0) return false;
        if (net_rc > 0) { stall_count = 0; stalled_scroll_sig = {}; continue; }

        if (is_encyclopedia_main_desk_frame(ctx, fv, ep)) break;
        if (routine::has_reward_popup_overlay(ctx, fv)) {
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏分类页", 4, false) < 0) return false;
            continue;
        }

        const bool bar_expanded = is_encyclopedia_bar_expanded(fv, *ctx.mapper);
        bool acted = false;
        if (ctx.vision) {
            // 1. 底部里程碑进度条 / 折叠「收集度」胶囊角标。
            if (bar_expanded) {
                if (const auto ms = ctx.vision->claim.find_gift_badges(fv, milestone_roi, s); !ms.empty()) {
                    const Point b = ms.front().center;
                    const Point click_pt{
                        std::max(static_cast<int>(80 * s), b.x - static_cast<int>(24 * s)),
                        std::min(static_cast<int>(690 * s), b.y + static_cast<int>(20 * s)),
                    };
                    const auto st = routine::click_and_verify_claim(
                        ctx, res, "万象收藏里程碑", click_pt, 0.45, milestone_roi, fv,
                        [&](const ImageView& pfv) {
                            return !routine::badge_near_point(
                                ctx.vision->claim.find_gift_badges(pfv, milestone_roi, s), b, 22.0 * s);
                        });
                    if (st == routine::ClaimVerifyStatus::Aborted) return false;
                    if (st == routine::ClaimVerifyStatus::Verified) ++res.claimed_count;
                    else if (st == routine::ClaimVerifyStatus::Unverified) res.claim_unverified = true;
                    acted = true;
                }
            } else if (!ctx.vision->claim.find_gift_badges(fv, capsule_roi, s).empty()) {
                expanded_bar_this_tab = true;
                (void)ctx.touch->click(ep.capsule_pt.x, ep.capsule_pt.y);
                acted = true;
            }

            // 2. 全内容区小角标。
            if (!acted) {
                for (const auto& b : ctx.vision->claim.find_gift_badges(fv, ep.content_gift_roi, s)) {
                    if (routine::point_in_tried(b.center, tried_content_badges, 18.0 * s)) continue;
                    tried_content_badges.push_back(b.center);
                    const Image before_sig = ClaimVision::header_signature(fv, ep.content_gift_roi);
                    const bool clicked = ctx.touch->click(
                        std::max(static_cast<int>(70 * s), b.center.x - static_cast<int>(16 * s)),
                        std::min(static_cast<int>(605 * s), b.center.y + static_cast<int>(16 * s)));
                    if (!clicked) { acted = true; break; }
                    ctx.clock->sleep_s(0.45);
                    const int first_pop = routine::dismiss_reward_popup(ctx, res, "万象收藏内容角标领取后", 4, true);
                    if (first_pop < 0) return false;
                    bool verified = (first_pop > 0);
                    if (!verified && !ctx.should_stop()) {
                        auto pc = routine::capture_frame_checked(ctx, res, "万象收藏角标领后确认");
                        if (!pc.has_value()) return false;
                        const int prc = try_claim_encyclopedia_popup_btn(
                            ctx, res, pc->view(), claim_popup_roi, s, "万象收藏内容弹窗", verified);
                        if (prc < 0) return false;
                        if (prc == 0) {
                            const bool still = routine::badge_near_point(
                                ctx.vision->claim.find_gift_badges(pc->view(), ep.content_gift_roi, s), b.center, 18.0 * s);
                            verified = !still || !ClaimVision::is_same_header(
                                                     before_sig.view(),
                                                     ClaimVision::header_signature(pc->view(), ep.content_gift_roi).view());
                        }
                    }
                    if (verified) ++res.claimed_count;
                    else res.claim_unverified = true;
                    acted = true;
                    break;
                }
            }

            // 3. 右侧分组大礼盒与右下角悬浮橙色跳转按钮。
            if (!acted) {
                for (const auto& g : ctx.vision->claim.find_encyclopedia_group_gifts(fv, ep.group_gift_roi, s)) {
                    if (routine::point_in_tried(g.center, tried_group_gifts, 22.0 * s)) continue;
                    const Image before_scroll = ClaimVision::header_signature(fv, scroll_diff_roi);
                    if (!ctx.touch->click(g.center.x, g.center.y)) {
                        tried_group_gifts.push_back(g.center);
                        acted = true;
                        break;
                    }
                    ctx.clock->sleep_s(0.55);
                    const int dismissed = routine::dismiss_reward_popup(ctx, res, "万象收藏分组礼盒领取后", 4, true);
                    if (dismissed < 0) return false;
                    if (dismissed > 0) {
                        tried_group_gifts.push_back(g.center);
                        ++res.claimed_count;
                        group_jump_count = 0;
                        acted = true;
                        break;
                    }
                    auto pc = routine::capture_frame_checked(ctx, res, "万象收藏礼盒领后确认");
                    if (!pc.has_value()) return false;
                    const ImageView pfv = pc->view();
                    bool verified = false;
                    const int prc = try_claim_encyclopedia_popup_btn(
                        ctx, res, pfv, claim_popup_roi, s, "万象收藏分组弹窗", verified);
                    if (prc < 0) return false;
                    if (prc > 0) {
                        tried_group_gifts.push_back(g.center);
                        if (verified) { ++res.claimed_count; group_jump_count = 0; }
                        else { res.claim_unverified = true; }
                        acted = true;
                        break;
                    }
                    if (!ClaimVision::is_same_header(
                            before_scroll.view(), ClaimVision::header_signature(pfv, scroll_diff_roi).view())) {
                        // 悬浮跳转按钮触发列表滚屏：清空已试点继续扫新露出礼盒，不误计领取数。
                        if (group_jump_count < ep.max_group_jumps) {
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
                    const bool still = routine::badge_near_point(
                        ctx.vision->claim.find_encyclopedia_group_gifts(pfv, ep.group_gift_roi, s), g.center, 22.0 * s);
                    tried_group_gifts.push_back(g.center);
                    if (!still) { ++res.claimed_count; group_jump_count = 0; }
                    acted = true;
                    break;
                }
            }
        }

        if (acted) {
            ctx.clock->sleep_s(0.40);
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏操作后", 4, false) < 0) return false;
            stall_count = 0;
            continue;
        }

        // 4. 顶部子页签状态 + 滚动内容区签名判停。
        bool selected_has_badge = false;
        std::optional<Point> next_tab;
        if (ctx.vision) {
            for (const auto& p : ctx.vision->claim.find_gift_badges(fv, top_pill_roi, s)) {
                const int tab_x = std::max(static_cast<int>(360 * s), p.center.x - static_cast<int>(18 * s));
                const int tab_y = std::clamp(
                    p.center.y + static_cast<int>(20 * s), static_cast<int>(44 * s), static_cast<int>(62 * s));
                if (is_encyclopedia_top_tab_selected(fv, *ctx.mapper, tab_x)) {
                    selected_has_badge = true;
                    continue;
                }
                const bool seen_tab = std::any_of(tried_tabs.begin(), tried_tabs.end(), [&](int tx) {
                    return std::abs(tab_x - tx) <= static_cast<int>(std::lround(22.0 * s));
                });
                if (!seen_tab && !next_tab.has_value()) next_tab = Point{tab_x, tab_y};
            }
        }
        if (selected_has_badge && !bar_expanded && !expanded_bar_this_tab &&
            detail::find_ocr_roi(ctx, fv, capsule_roi, {"收集度"}).has_value()) {
            expanded_bar_this_tab = true;
            (void)ctx.touch->click(ep.capsule_pt.x, ep.capsule_pt.y);
            ctx.clock->sleep_s(0.50);
            continue;
        }

        const Image cur_scroll_sig = ClaimVision::header_signature(fv, scroll_diff_roi);
        bool scroll_stalled = false;
        if (!stalled_scroll_sig.empty() &&
            ClaimVision::is_same_header(cur_scroll_sig.view(), stalled_scroll_sig.view())) {
            if (++stall_count >= 2) {
                const int b_rc = routine::check_network_result(ctx, net_guard, fv, res);
                if (b_rc < 0) return false;
                if (b_rc > 0) { stall_count = 0; stalled_scroll_sig = {}; continue; }
                scroll_stalled = true;
            }
        } else {
            stall_count = 0;
        }

        if (!scroll_stalled && scroll_steps < ep.max_scroll_steps) {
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

    close_encyclopedia_subpage_to_desk(ctx, res, ep);
    return true;
}

} // namespace

// ---- PetitClaimEncyclopedia（万象收藏） ----
ClaimTaskResult run_claim_encyclopedia(TaskContext& ctx, const ClaimEncyclopediaConfig& cfg) {
    ClaimTaskResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        return res;
    }
    routine::sync_claim_vision_from_resolver(ctx.resolver);
    const auto prof = routine::load_routine_profile(ctx);
    const EncProfile ep = load_enc_profile(*ctx.mapper, prof.root().section("claim_encyclopedia"));
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect sub_header_roi = detail::map_720(*ctx.mapper, 70, 15, 220, 75);
    const int max_rounds = std::clamp(cfg.max_rounds, 1, 100);

    auto init_frame = routine::capture_frame_checked(ctx, res, "万象收藏入口");
    if (!init_frame.has_value()) return res;
    const ImageView init_fv = init_frame->view();
    const bool in_main = is_encyclopedia_main_desk_frame(ctx, init_fv, ep);
    const bool in_value = !in_main && is_encyclopedia_value_header_frame(ctx, init_fv, ep);
    const bool in_category =
        !in_main && !in_value &&
        detail::find_ocr_roi(ctx, init_fv, sub_header_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value();

    NetworkReconnectGuard net_guard{};
    if (in_value) {
        if (!claim_encyclopedia_value_page(ctx, res, net_guard, ep, s, max_rounds)) return res;
    } else if (in_category) {
        if (!claim_encyclopedia_category_page(ctx, res, net_guard, ep, s, max_rounds)) return res;
    } else if (!in_main && detail::open_phone_menu(ctx)) {
        if (auto pc = ctx.frames->capture(); pc.ok()) {
            if (auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"万象收藏"}); app) {
                detail::click_hit_or(ctx, app, app->box.center());
                ctx.clock->sleep_s(0.75);
            }
        }
    }

    std::set<std::string> tried_main_targets;
    const int main_loops = std::min(max_rounds, 8);
    int transition_retries = 0, total_transition_waits = 0;
    for (int round = 0; round < main_loops && !ctx.should_stop() && res.ok; ++round) {
        auto fc = routine::capture_frame_checked(ctx, res, "万象收藏主桌");
        if (!fc.has_value()) break;
        const ImageView fv = fc->view();
        const int net_rc = routine::check_network_result(ctx, net_guard, fv, res, nullptr, true, true);
        if (net_rc < 0) return res;
        if (net_rc > 0) { transition_retries = 0; continue; }

        if (routine::has_reward_popup_overlay(ctx, fv)) {
            transition_retries = 0;
            if (routine::dismiss_reward_popup(ctx, res, "万象收藏主桌", 4, false) < 0) return res;
            continue;
        }
        if (!is_encyclopedia_main_desk_frame(ctx, fv, ep)) {
            if (is_encyclopedia_value_header_frame(ctx, fv, ep)) {
                transition_retries = 0;
                if (!claim_encyclopedia_value_page(ctx, res, net_guard, ep, s, max_rounds)) return res;
                continue;
            }
            if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value()) {
                transition_retries = 0;
                if (!claim_encyclopedia_category_page(ctx, res, net_guard, ep, s, max_rounds)) return res;
                continue;
            }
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
        std::optional<EncyclopediaMainTarget> tgt;
        for (const auto& b : ctx.vision->claim.find_gift_badges(fv, ep.main_badge_roi, s, ep.main_badge_thr)) {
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
        if (!tgt.has_value() || !ctx.touch->click(tgt->click_pt.x, tgt->click_pt.y)) break;
        ++res.tabs_visited;
        ctx.clock->sleep_s(0.65);
        const bool ok_sub = (tgt->name == "当前收藏值")
                                ? claim_encyclopedia_value_page(ctx, res, net_guard, ep, s, max_rounds)
                                : claim_encyclopedia_category_page(ctx, res, net_guard, ep, s, max_rounds);
        if (!ok_sub) return res;
    }

    auto in_main_desk = [&](const ImageView& fv) { return is_encyclopedia_main_desk_frame(ctx, fv, ep); };
    routine::exit_subapp_to_world(ctx, res, {}, in_main_desk, /*pre_dismiss_before_exit=*/false);
    routine::finalize_claim_result(ctx, res, "万象收藏领取失败", "万象收藏领取完成");
    return res;
}

} // namespace petit
