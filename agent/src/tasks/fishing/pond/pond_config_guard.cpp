#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/paving.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/task_recovery.hpp"

namespace petit {

std::vector<Point> detail::find_inland_red_white_bobber(const ImageView& frame,
                                                        const ImageView& water_mask,
                                                        const CoordMapper& mapper,
                                                        Point feet,
                                                        std::optional<Point> landing_hint,
                                                        double search_radius_720,
                                                        const PondNavProfile* nav_profile) {
    const PondNavProfile np = (nav_profile != nullptr) ? *nav_profile : PondNavProfile{};
    std::vector<Point> hits;
    if (frame.empty() || frame.channels() < 3 || water_mask.empty() || water_mask.channels() != 1) {
        return hits;
    }
    const Size frame_sz{frame.width(), frame.height()};
    const double scale = std::max(0.25, mapper.scale());
    const double scale2 = scale * scale;

    Rect window{0, 0, frame.width(), frame.height()};
    if (landing_hint.has_value() && search_radius_720 > 0.0) {
        const int r = std::max(8, static_cast<int>(std::lround(search_radius_720 * scale)));
        window = Rect{landing_hint->x - r, landing_hint->y - r, 2 * r + 1, 2 * r + 1}
                     .clamped(frame.width(), frame.height());
    } else {
        window = mapper.safe_rect().clamped(frame.width(), frame.height());
    }
    if (window.empty()) return hits;

    Image red_mask(window.w, window.h, 1, 0);
    for (int y = 0; y < window.h; ++y) {
        std::uint8_t* dst = red_mask.row(y);
        for (int x = 0; x < window.w; ++x) {
            const auto* bgr = frame.ptr(window.x + x, window.y + y);
            const int b = bgr[0], g = bgr[1], r = bgr[2];
            bool is_red = (r >= 150 && r - b >= 45 && r - g >= 15);
            if (!is_red && r >= 120 && r > b + 35 && r > g + 20) {
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g),
                                 static_cast<std::uint8_t>(r), hh, ss, vv);
                is_red = ((hh <= 14 || hh >= 165) && ss >= 85 && vv >= 120);
            }
            if (is_red) {
                dst[x] = 255;
            }
        }
    }

    const double ring_r = np.ring_r_720 * scale;
    const double ring_r2 = ring_r * ring_r;
    const int ring_i = std::max(4, static_cast<int>(std::lround(ring_r)));
    const int ring_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
    const int cap_half = std::max(6, static_cast<int>(std::lround(24.0 * scale)));
    const double player_excl_r = np.player_excl_r_720 * scale;

    // #613 懒采样当前帧水域中位 BGR，仅在存在通过步骤 1~3 的浮漂候选时计算一次。
    bool water_bgr_ready = false;
    bool water_bgr_valid = false;
    int water_med_b = 0;
    int water_med_g = 0;
    int water_med_r = 0;
    auto ensure_water_median_bgr = [&]() -> bool {
        if (water_bgr_ready) return water_bgr_valid;
        water_bgr_ready = true;
        std::vector<int> bs;
        std::vector<int> gs;
        std::vector<int> rs;
        const int stride = std::max(2, static_cast<int>(std::lround(4.0 * scale)));
        const Rect safe = mapper.safe_rect().clamped(frame.width(), frame.height());
        for (int y = safe.y; y < safe.bottom(); y += stride) {
            for (int x = safe.x; x < safe.right(); x += stride) {
                if (!pond_internal::mask_at(water_mask, frame_sz, {x, y})) continue;
                const auto* bgr = frame.ptr(x, y);
                bs.push_back(bgr[0]);
                gs.push_back(bgr[1]);
                rs.push_back(bgr[2]);
            }
        }
        if (bs.size() < 24) {
            water_bgr_valid = false;
            return false;
        }
        const std::size_t mid = bs.size() / 2;
        std::nth_element(bs.begin(), bs.begin() + static_cast<std::ptrdiff_t>(mid), bs.end());
        std::nth_element(gs.begin(), gs.begin() + static_cast<std::ptrdiff_t>(mid), gs.end());
        std::nth_element(rs.begin(), rs.begin() + static_cast<std::ptrdiff_t>(mid), rs.end());
        water_med_b = bs[mid];
        water_med_g = gs[mid];
        water_med_r = rs[mid];
        water_bgr_valid = true;
        return true;
    };

    for (const auto& part : connected_components(red_mask.view())) {
        const double area_720 = static_cast<double>(part.area) / scale2;
        if (area_720 < np.area_720_min || area_720 > np.area_720_max) {
            continue;
        }
        const Point p{window.x + part.x + part.w / 2, window.y + part.y + part.h / 2};

        // 1. 剔除角色 78px 半径内误检（防止粉红袖口/衣领混入浮漂）。
        if (pond_internal::distance(p, feet) <= player_excl_r) {
            continue;
        }

        // 2. 56px 环水覆盖 >= 0.52 且上下左右 4 个正交扇区水域均值均 >= 0.22。
        int ring_total = 0;
        int ring_water = 0;
        int sec_total[4] = {0, 0, 0, 0}; // 0:上, 1:下, 2:左, 3:右
        int sec_water[4] = {0, 0, 0, 0};
        for (int dy = -ring_i; dy <= ring_i; dy += ring_step) {
            const int sy = p.y + dy;
            for (int dx = -ring_i; dx <= ring_i; dx += ring_step) {
                const int d2 = dx * dx + dy * dy;
                if (d2 == 0 || static_cast<double>(d2) > ring_r2) continue;
                const int sx = p.x + dx;
                const bool in_water = (sx >= 0 && sx < frame.width() && sy >= 0 && sy < frame.height()) &&
                                      pond_internal::mask_at(water_mask, frame_sz, {sx, sy});
                ++ring_total;
                if (in_water) ++ring_water;

                const int sec = (std::abs(dy) >= std::abs(dx)) ? ((dy < 0) ? 0 : 1) : ((dx < 0) ? 2 : 3);
                ++sec_total[sec];
                if (in_water) ++sec_water[sec];
            }
        }
        if (ring_total == 0 || static_cast<double>(ring_water) / static_cast<double>(ring_total) < np.ring_water_min) {
            continue;
        }
        bool all_four_wet = true;
        for (int s = 0; s < 4; ++s) {
            if (sec_total[s] == 0 || static_cast<double>(sec_water[s]) / static_cast<double>(sec_total[s]) < np.sector_water_min) {
                all_four_wet = false;
                break;
            }
        }
        if (!all_four_wet) {
            continue;
        }

        // 3. 周围 48x48 窗口白色浮帽像素（S <= 70 && V >= 155）>= 40 px (720p 归一化)。
        const int wx0 = std::max(0, p.x - cap_half);
        const int wx1 = std::min(frame.width() - 1, p.x + cap_half - 1);
        const int wy0 = std::max(0, p.y - cap_half);
        const int wy1 = std::min(frame.height() - 1, p.y + cap_half - 1);
        int white_px = 0;
        for (int y = wy0; y <= wy1; ++y) {
            for (int x = wx0; x <= wx1; ++x) {
                const auto* bgr = frame.ptr(x, y);
                std::uint8_t hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_pixel(bgr[0], bgr[1], bgr[2], hh, ss, vv);
                if (ss <= 70 && vv >= 155) {
                    ++white_px;
                }
            }
        }
        const double white_px_720 = static_cast<double>(white_px) / scale2;
        if (white_px_720 < np.white_cap_px_720_min) {
            continue;
        }

        // 4. (#613) 113x113 邻域水域颜色一致性校验（剔除中心 12px 浮漂本体），拒绝镜头偏转时岸边衣物误判。
        if (ensure_water_median_bgr()) {
            const int nb_half = std::max(8, static_cast<int>(std::lround(56.0 * scale)));
            const double core_r2 = (12.0 * scale) * (12.0 * scale);
            const int nb_step = std::max(1, static_cast<int>(std::lround(2.0 * scale)));
            int nb_total = 0;
            int nb_match = 0;
            int q_total[4] = {0, 0, 0, 0};
            int q_match[4] = {0, 0, 0, 0};
            for (int dy = -nb_half; dy <= nb_half; dy += nb_step) {
                const int sy = p.y + dy;
                if (sy < 0 || sy >= frame.height()) continue;
                for (int dx = -nb_half; dx <= nb_half; dx += nb_step) {
                    const int sx = p.x + dx;
                    if (sx < 0 || sx >= frame.width()) continue;
                    if (static_cast<double>(dx * dx + dy * dy) <= core_r2) continue;
                    const auto* bgr = frame.ptr(sx, sy);
                    const int l1 = std::abs(static_cast<int>(bgr[0]) - water_med_b) +
                                   std::abs(static_cast<int>(bgr[1]) - water_med_g) +
                                   std::abs(static_cast<int>(bgr[2]) - water_med_r);
                    bool water_like = (l1 <= np.water_l1_tol);
                    if (!water_like) {
                        std::uint8_t hh = 0, ss = 0, vv = 0;
                        bgr_to_hsv_pixel(bgr[0], bgr[1], bgr[2], hh, ss, vv);
                        water_like = (vv <= 90 && ss <= 120);
                    }
                    const int qi = (dy >= 0 ? 2 : 0) + (dx >= 0 ? 1 : 0);
                    ++nb_total;
                    ++q_total[qi];
                    if (water_like) {
                        ++nb_match;
                        ++q_match[qi];
                    }
                }
            }
            if (nb_total > 0) {
                const double overall = static_cast<double>(nb_match) / static_cast<double>(nb_total);
                int q_ge_50 = 0;
                bool all_q_ge_22 = true;
                for (int qi = 0; qi < 4; ++qi) {
                    if (q_total[qi] == 0) {
                        all_q_ge_22 = false;
                        break;
                    }
                    const double qr = static_cast<double>(q_match[qi]) / static_cast<double>(q_total[qi]);
                    if (qr < 0.22) all_q_ge_22 = false;
                    if (qr >= 0.50) ++q_ge_50;
                }
                if (overall < np.water_overall_min || !all_q_ge_22 || q_ge_50 < 3) {
                    continue;
                }
            }
        }

        hits.push_back(p);
    }

    if (landing_hint.has_value() && hits.size() > 1) {
        std::sort(hits.begin(), hits.end(), [&](Point a, Point b) {
            return pond_internal::distance(a, *landing_hint) < pond_internal::distance(b, *landing_hint);
        });
    }
    return hits;
}

namespace {

bool dismiss_stuck_mobile_map_in_pond(TaskContext& ctx,
                                      const ImageView& frame,
                                      VirtualJoystick* stick = nullptr) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty() || !is_map_overlay_frame(frame)) {
        return false;
    }
    if (stick != nullptr && stick->is_camera_held()) {
        stick->release_camera(TouchReleaseReason::Interact);
    }
    // 移动端严禁发送键盘 M / Esc / keyevent 4；仅点击右上角地图关闭按钮 (1212, 54)。
    const Point close_pt = detail::map_pt_720(*ctx.mapper, nav::kMobileMapCloseX, nav::kMobileMapCloseY);
    detail::emit_info(ctx, "检测到世界地图意外滞留，点击移动端右上角关闭钮恢复鱼塘巡逻");
    (void)ctx.touch->click(close_pt.x, close_pt.y);
    ctx.clock->sleep_s(0.35);
    return true;
}

bool has_pond_main_world_toolbar_ocr(TaskContext& ctx,
                                     const ImageView& frame,
                                     perception::FramePerception& fp) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty() || ctx.should_stop()) {
        return false;
    }
    if (is_map_overlay_frame(frame) || DialogueDetector::has_cream_bubble_body(frame, *ctx.mapper)) {
        return false;
    }
    // 活跃垂钓态（鱼线仍在水中）左上手机与右上工具栏仍常驻可见、仅右侧工具轮隐藏；
    // 必须禁止借右上角 OCR 放行，防止残留鱼线被误判为空闲主世界继续巡逻。
    if (TemplateHudProbe::is_active_fishing_hud_signature(frame, *ctx.mapper)) {
        return false;
    }
    if (ctx.bite != nullptr && ctx.bite->ready() &&
        ctx.bite->detect(frame, *ctx.mapper).has_value()) {
        return false;
    }
    const Rect roi = detail::map_720(*ctx.mapper, 1040.0, 10.0, 235.0, 95.0).clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return false;
    }
    const auto ocr_res = fp.get_ocr_roi(*ctx.ocr, roi);
    if (ctx.should_stop() || !ocr_res.ok() || ocr_res.value.empty()) {
        return false;
    }
    // 统一走 L1 UiLexicon 右上 HUD 词表（内置含关闭/退出/返回/跳过拦截与全部主世界工具栏词）。
    return perception::default_ui_lexicon().is_top_right_hud(
        perception::extract_ocr_texts(ocr_res.value), /*reject_blocking=*/true);
}

constexpr int kPondGameRestartConfirmFrames = 2;

struct SplashBackdropStats {
    double bright_white_ratio = 0.0;
    double dark_solid_ratio = 0.0;

    [[nodiscard]] bool is_bright_white() const noexcept { return bright_white_ratio >= 0.55; }
    [[nodiscard]] bool is_dark_solid() const noexcept { return dark_solid_ratio >= 0.55; }
    [[nodiscard]] bool is_splash_backdrop() const noexcept { return is_bright_white() || is_dark_solid(); }
};

// 低开销采样判断当前帧是否呈游戏启动/警示页典型的纯亮白或纯深黑底色，避免常规 HUD 淡入误走全量 OCR。
SplashBackdropStats compute_splash_backdrop_stats(const ImageView& frame) noexcept {
    SplashBackdropStats stats{};
    if (frame.empty() || frame.channels() < 3 || frame.width() < 16 || frame.height() < 16) {
        return stats;
    }
    constexpr int kCols = 20;
    constexpr int kRows = 12;
    const int x0 = std::max(0, frame.width() / 50);
    const int y0 = std::max(0, frame.height() / 50);
    const int span_w = std::max(1, frame.width() - 2 * x0);
    const int span_h = std::max(1, frame.height() - 2 * y0);

    int total = 0;
    int bright_white = 0;
    int dark_solid = 0;
    for (int r = 0; r < kRows; ++r) {
        const int py = std::min(frame.height() - 1, y0 + (r * span_h) / kRows);
        for (int c = 0; c < kCols; ++c) {
            const int px = std::min(frame.width() - 1, x0 + (c * span_w) / kCols);
            const std::uint8_t* p = frame.ptr(px, py);
            const int b = p[0];
            const int g = p[1];
            const int red = p[2];
            const int mn = std::min({b, g, red});
            const int mx = std::max({b, g, red});
            const int chroma = mx - mn;
            ++total;
            if (mn >= 215 && chroma <= 28) {
                ++bright_white;
            } else if (mx <= 42 && chroma <= 24) {
                ++dark_solid;
            }
        }
    }
    if (total > 0) {
        stats.bright_white_ratio = static_cast<double>(bright_white) / static_cast<double>(total);
        stats.dark_solid_ratio = static_cast<double>(dark_solid) / static_cast<double>(total);
    }
    return stats;
}

std::string to_lower_ascii_copy(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            out.push_back(static_cast<char>(ch - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

bool contains_any_sv(std::string_view haystack, std::initializer_list<std::string_view> needles) noexcept {
    for (std::string_view needle : needles) {
        if (!needle.empty() && haystack.find(needle) != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

// 仅在隐藏 HUD 前提下识别游戏冷启动/重启画面（复盘 2026-12-28 虚拟屏内重启漏判为未知遮挡事件）：
// 复用 FramePerception 缓存的 blocking_modal + blocking_prompt 两个 ROI，与后续 OverlayGuard 共享缓存零重复 OCR；
// 仅命中强冷启动品牌/版号/健康忠告/光敏性癫痫特征，或亮白底色/标题入口上下文下的游戏 Logo 时返回命中标签，
// 严格避免正常游戏内对话或系统通知误触发。
std::optional<std::string> detect_pond_game_restart_splash(TaskContext& ctx,
                                                           const ImageView& frame,
                                                           perception::FramePerception& fp,
                                                           const SplashBackdropStats& backdrop) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || frame.empty() || ctx.should_stop()) {
        return std::nullopt;
    }
    std::string joined;
    auto collect_roi = [&](const Rect& roi) {
        if (roi.empty() || ctx.should_stop()) {
            return;
        }
        const auto res = fp.get_ocr_roi(*ctx.ocr, roi);
        if (!res.ok() || res.value.empty()) {
            return;
        }
        for (const auto& hit : res.value) {
            if (!hit.text.empty()) {
                if (!joined.empty()) joined.push_back(' ');
                joined += hit.text;
            }
        }
    };
    collect_roi(ctx.mapper->roi("blocking_modal"));
    collect_roi(ctx.mapper->roi("blocking_prompt"));
    if (ctx.should_stop() || joined.empty()) {
        return std::nullopt;
    }

    const std::string lower = to_lower_ascii_copy(joined);
    if (contains_any_sv(lower, {"mihoyo", "tech otakus", "save the world", "hoyoverse", "cognosphere"})) {
        return std::string("miHoYo/品牌启动页");
    }
    if (contains_any_sv(joined, {
            "健康游戏忠告", "健康遊戲忠告", "抵制不良游戏", "拒绝盗版游戏",
            "谨防受骗上当", "适度游戏益脑", "国新出审", "國新出審", "新广出审",
        }) ||
        (contains_any_sv(joined, {"著作权人", "出版单位"}) && contains_any_sv(joined, {"米哈游", "上海"}))) {
        return std::string("健康游戏忠告/版号启动页");
    }
    const bool has_epilepsy =
        contains_any_sv(joined, {"光敏性癫痫", "光敏性癲癇", "癫痫发作", "癲癇發作"}) ||
        (contains_any_sv(joined, {"癫痫", "癲癇"}) &&
         contains_any_sv(joined, {"视觉影像", "視覺影像", "闪烁", "閃爍", "光敏", "警告", "警示", "游戏画面"}));
    if (has_epilepsy) {
        return std::string("光敏性癫痫警示页");
    }
    const bool has_title_logo = contains_any_sv(joined, {"星布谷地", "大谷地", "皇布谷地", "星布谷"});
    if (has_title_logo &&
        (backdrop.is_bright_white() ||
         contains_any_sv(joined, {"点击进入", "开始游戏", "进入游戏", "适龄提示", "適齡提示", "版号", "出版"}))) {
        return std::string("游戏Logo/标题启动页");
    }
    return std::nullopt;
}

} // namespace

namespace pond_internal {

bool try_mobile_safe_overlay_dismiss_with_fp(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             const ImageView& frame,
                                             bool allow_corner_skip,
                                             services::ServiceContext& sctx,
                                             perception::FramePerception& fp,
                                             services::OverlayGuard& ov_guard,
                                             const services::GuardPolicy& policy) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    if (dismiss_stuck_mobile_map_in_pond(ctx, frame, &stick)) {
        return true;
    }
    if (dismiss_photo_mode_if_open(ctx, frame, &stick)) {
        return true;
    }
    if (ctx.ocr != nullptr) {
        services::OverlayEvalOptions opts{};
        opts.check_network_modal = false;
        opts.check_incoming_call = false;
        opts.check_blocking_overlays = true;
        opts.check_friend_summary = true;
        const services::OverlayVerdict v = ov_guard.evaluate_overlay(fp, sctx, policy, ctx.clock->now_s(), opts);
        if (v.detected() && v.safe_to_act) {
            const services::OverlayHandleResult h = ov_guard.handle_overlay(sctx, fp, v, policy);
            if (h.handled && !h.blocked_unsafe && (h.cleared || ctx.should_stop())) {
                if (v.kind == services::OverlayKind::FriendSummary) {
                    detail::emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击关闭按钮 (" +
                                               std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
                } else if (v.kind == services::OverlayKind::GuideModal) {
                    detail::emit_info(ctx, "检测到只读教学说明弹窗，已自动点击确认按钮 (" +
                                               std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
                } else if (v.kind == services::OverlayKind::BlankCloseOverlay) {
                    detail::emit_info(ctx, "检测到「点击空白处关闭」安全遮挡提示，已点击关闭 (" +
                                               std::to_string(v.action_pt.x) + "," + std::to_string(v.action_pt.y) + ")");
                } else if (v.kind == services::OverlayKind::MonthlyCardReward) {
                    detail::emit_info(ctx, "检测到「种星月卡 / 季卡」每日安全领奖弹窗，已点击左侧空白领取");
                } else if (v.kind == services::OverlayKind::BattlePassFreeClaim) {
                    detail::emit_info(ctx, "检测到通行证免费安全领奖弹窗，已点击安全领取");
                } else {
                    detail::emit_info(ctx, "检测到安全奖励遮挡弹窗，已点击左侧空白关闭");
                }
                return true;
            }
        }
    }
    if (allow_corner_skip) {
        if (const auto skip_pt = find_corner_skip_button(ctx, frame); skip_pt.has_value()) {
            detail::emit_info(ctx, "检测到模糊遮罩角标「跳过」按钮，安全点击关闭恢复巡逻");
            (void)ctx.touch->click(skip_pt->x, skip_pt->y);
            ctx.clock->sleep_s(0.45);
            return true;
        }
    }
    return false;
}

bool try_mobile_safe_overlay_dismiss(TaskContext& ctx,
                                     VirtualJoystick& stick,
                                     const ImageView& frame,
                                     bool allow_corner_skip,
                                     services::OverlayGuard& ov_guard,
                                     std::uint64_t frame_seq) {
    if (!ctx.mapper || !ctx.touch || !ctx.clock || frame.empty()) {
        return false;
    }
    services::ServiceContext sctx = detail::make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick = [&stick]() { stick.release_all(TouchReleaseReason::Interact); };
    perception::FramePerception fp;
    fp.reset_for_frame(frame, frame_seq == 0u ? 1u : frame_seq);
    return try_mobile_safe_overlay_dismiss_with_fp(
        ctx, stick, frame, allow_corner_skip, sctx, fp, ov_guard, policy);
}

} // namespace pond_internal

std::string detail::read_pond_visit_request_nickname(TaskContext& ctx,
                                                     const ImageView& frame,
                                                     const VisitRequestHit& hit) {
    if (ctx.ocr == nullptr || frame.empty() || ctx.should_stop()) {
        return {};
    }
    const Rect box = hit.nickname_box.clamped(frame.width(), frame.height());
    if (box.w < 2 || box.h < 2) {
        return {};
    }
    auto hits = ctx.ocr->recognize(frame, box);
    if (ctx.should_stop() || hits.empty()) {
        return {};
    }
    std::stable_sort(hits.begin(), hits.end(), [](const OcrHit& a, const OcrHit& b) {
        return a.box.x < b.box.x;
    });
    std::string combined;
    for (const auto& h : hits) {
        // 置信度护栏（对齐上游 local_ocr >= 0.85）：任一非零置信度过低均视为不可读，严禁模糊放行。
        if (h.score > 0.0 && h.score < kPondVisitRequestOcrMinScore) {
            return {};
        }
        combined += h.text;
    }
    return normalize_visit_nickname(combined);
}

detail::PondVisitRequestStatus detail::handle_pond_visit_request(
    TaskContext& ctx,
    const ImageView& frame,
    PondVisitRequestState& state,
    bool auto_accept_visit,
    std::string_view visit_whitelist,
    const std::function<void()>& before_click,
    std::optional<double> now_override_s) {
    if (!auto_accept_visit || !has_visit_whitelist(visit_whitelist)) {
        return PondVisitRequestStatus::None;
    }
    if (ctx.should_stop()) {
        return PondVisitRequestStatus::Stopped;
    }
    if (!ctx.clock || !ctx.touch || frame.empty()) {
        return PondVisitRequestStatus::None;
    }
    const double now = now_override_s.value_or(ctx.clock->now_s());
    if ((now - state.last_check_at_s) < kPondVisitRequestCheckIntervalS) {
        return PondVisitRequestStatus::None;
    }
    state.last_check_at_s = now;

    const auto req = detect_visit_request(frame);
    if (!req.has_value()) {
        state.pending_nickname.clear();
        state.seen_at_s = -1e9;
        state.clicked_nickname.clear();
        return PondVisitRequestStatus::None;
    }

    const std::string nickname = read_pond_visit_request_nickname(ctx, frame, *req);
    const bool whitelisted = !nickname.empty() && match_visit_whitelist(nickname, visit_whitelist);
    if (!whitelisted) {
        state.pending_nickname.clear();
        state.seen_at_s = -1e9;
        if (!nickname.empty()) {
            // 可读的非白名单新申请顶替了旧申请，解除旧弹窗锁存。
            state.clicked_nickname.clear();
        }
        return PondVisitRequestStatus::Ignored;
    }

    // 同一申请弹窗仅放行一次，在弹窗消失或被其他可读申请替换前不重复点击。
    if (nickname == state.clicked_nickname) {
        return PondVisitRequestStatus::Latched;
    }

    const bool same_request =
        (nickname == state.pending_nickname) &&
        ((now - state.seen_at_s) <= kPondVisitRequestConfirmWindowS);
    if (!same_request) {
        state.pending_nickname = nickname;
        state.seen_at_s = now;
        return PondVisitRequestStatus::Pending;
    }

    // 弹窗仍在屏幕上，刷新确认时间戳。
    state.seen_at_s = now;
    if ((now - state.last_click_at_s) < kPondVisitRequestClickCooldownS) {
        return PondVisitRequestStatus::Pending;
    }
    if (before_click) {
        before_click();
    }
    if (ctx.should_stop()) {
        return PondVisitRequestStatus::Stopped;
    }

    state.last_click_at_s = now;
    state.clicked_nickname = nickname;
    state.pending_nickname.clear();
    state.seen_at_s = -1e9;
    // 隐私红线：日志绝不回显明文好友昵称；纯触控直接点击金色同意圆钮（无桌面端 Alt 键依赖）。
    emit_info(ctx, "检测到白名单好友的拜访星球申请，点击同意。");
    (void)ctx.touch->click(req->accept_point.x, req->accept_point.y);
    ctx.clock->sleep_s(kPondVisitRequestPostClickDelayS);
    return ctx.should_stop() ? PondVisitRequestStatus::Stopped : PondVisitRequestStatus::Clicked;
}

detail::PondPopupGuardOutcome detail::guard_pond_patrol_overlay(TaskContext& ctx,
                                                                VirtualJoystick& stick,
                                                                const ImageView& frame,
                                                                PondPopupGuardState& state,
                                                                bool allow_blurred_rod_hint,
                                                                std::optional<bool>* out_rod_equipped,
                                                                services::OverlayGuard* overlay_guard,
                                                                services::DialogueService* dialogue_service,
                                                                bool auto_accept_visit,
                                                                std::string_view visit_whitelist,
                                                                bool jump_recovering_grace) {
    if (out_rod_equipped != nullptr) {
        out_rod_equipped->reset();
    }
    if (ctx.should_stop()) {
        return PondPopupGuardOutcome::Stopped;
    }
    if (!ctx.mapper || !ctx.touch || !ctx.clock || !ctx.hud_probe || frame.empty()) {
        return PondPopupGuardOutcome::Ok;
    }

    const double now = ctx.clock->now_s();
    perception::FramePerception fp;
    if (++state.frame_seq == 0u) state.frame_seq = 1u;
    fp.reset_for_frame(frame, state.frame_seq);
    services::ServiceContext sctx = detail::make_service_context(ctx);
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.release_joystick = [&stick]() { stick.release_all(TouchReleaseReason::Interact); };
    services::OverlayGuard& ov_guard =
        (overlay_guard != nullptr) ? *overlay_guard : state.fallback_overlay_guard;
    services::DialogueService& dlg_svc =
        (dialogue_service != nullptr) ? *dialogue_service : state.fallback_dialogue_service;

    // 0. #1518 先于友邻来电检查右上角「拜访星球申请」胶囊，避免拜访胶囊被误判或抢先处理。
    if (auto_accept_visit && has_visit_whitelist(visit_whitelist)) {
        const auto visit_status = handle_pond_visit_request(
            ctx, frame, state.visit_request, auto_accept_visit, visit_whitelist,
            [&stick]() {
                stick.release_all(TouchReleaseReason::Interact);
                stick.set_sprinting_state(false);
            },
            now);
        if (visit_status == PondVisitRequestStatus::Stopped) {
            return PondPopupGuardOutcome::Stopped;
        }
        if (visit_status == PondVisitRequestStatus::Clicked) {
            state.reset_after_overlay();
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
    }

    // 1. 节流检测右上角「友邻来电」胶囊并纯触控挂断（经 FramePerception + OverlayGuard 单帧仅检测 1 次）。
    if ((now - state.last_call_check_s) >= 1.5) {
        state.last_call_check_s = now;
        services::OverlayEvalOptions call_opts{};
        call_opts.check_network_modal = false;
        call_opts.check_blocking_overlays = false;
        call_opts.check_friend_summary = false;
        call_opts.check_incoming_call = true;

        const auto call_verdict = ov_guard.evaluate_overlay(fp, sctx, policy, now, call_opts);
        if (call_verdict.kind == services::OverlayKind::IncomingCall && call_verdict.safe_to_act) {
            const auto hr = ov_guard.handle_overlay(sctx, fp, call_verdict, policy);
            if (hr.handled) {
                stick.release_all(TouchReleaseReason::Interact);
                state.reset_after_overlay();
                return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
            }
        }
    }

    // 2. 滞留世界地图或误入拍照模式（零 OCR 极速检测，附带 2 帧防抖与跨 tick 限流熔断）。
    if (dismiss_stuck_mobile_map_in_pond(ctx, frame, &stick) ||
        dismiss_photo_mode_if_open(ctx, frame, &stick, &state.photo_mode_budget)) {
        stick.release_all(TouchReleaseReason::Interact);
        state.reset_after_overlay();
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }

    // 3. 对话气泡误判逃生（对齐 #547：暖色月卡/季卡弹窗若连续 3 帧被误判为对话，每 3 帧节流走安全弹窗关闭，
    //    连续 12 帧且 HUD 持续受阻时收敛为 OverlayBlocked，绝不死循环点推进；对话推进统一收口至会话级 DialogueService）。
    const bool has_dialogue_template =
        (ctx.dialogue != nullptr) && dlg_svc.perceive(fp, sctx).has_dialogue_hit;
    if (has_dialogue_template) {
        state.game_restart_splash_streak = 0;
        stick.release_all(TouchReleaseReason::Interact);
        services::GuardPolicy dlg_policy = policy;
        dlg_policy.exclude_beach_cream = true;
        dlg_policy.pause_on_dialogue_choice = false;
        dlg_policy.tap_while_typing = true;

        const bool check_overlay_escape =
            (state.consecutive_skip_ticks >= 2) && (((state.consecutive_skip_ticks + 1) % 3) == 0);
        if (check_overlay_escape &&
            pond_internal::try_mobile_safe_overlay_dismiss_with_fp(
                ctx, stick, frame, /*allow_corner_skip=*/true, sctx, fp, ov_guard, policy)) {
            state.reset_after_overlay();
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
        const bool hud_blocked =
            check_overlay_escape &&
            (!ctx.hud_probe->is_idle_hud(frame, *ctx.mapper) ||
             (allow_blurred_rod_hint && is_blurred_rod_occluded(*ctx.hud_probe, frame, *ctx.mapper)));
        if (check_overlay_escape && ((state.consecutive_skip_ticks + 1) >= 6) &&
            (((state.consecutive_skip_ticks + 1) % 6) == 0) && hud_blocked &&
            (state.dialogue_recovery_failures + 1) >= 2) {
            const auto verdict = dlg_svc.evaluate(fp, sctx, dlg_policy, now);
            if (verdict.is_blocked_forbid()) {
                emit_warn(ctx, "鱼塘巡逻对话命中付费/退出禁词，停止触控");
                return PondPopupGuardOutcome::OverlayBlocked;
            }
            if (verdict.status != services::DialogueStatus::ChoiceSettling &&
                verdict.status != services::DialogueStatus::WaitingDots) {
                ++state.consecutive_skip_ticks;
                ++state.dialogue_recovery_failures;
                emit_warn(ctx, "鱼塘巡逻对话/遮挡弹窗连续恢复失败，收敛停止触控");
                return PondPopupGuardOutcome::OverlayBlocked;
            }
            ctx.clock->sleep_s(0.35);
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }

        const auto adv_res = dlg_svc.advance(sctx, fp, dlg_policy);
        if (adv_res.verdict.is_blocked_forbid()) {
            emit_warn(ctx, "鱼塘巡逻对话命中付费/退出禁词，停止触控");
            return PondPopupGuardOutcome::OverlayBlocked;
        }
        const bool settling_or_waiting =
            adv_res.verdict.status == services::DialogueStatus::ChoiceSettling ||
            adv_res.verdict.status == services::DialogueStatus::WaitingDots;
        if (!settling_or_waiting) {
            ++state.consecutive_skip_ticks;
            if (check_overlay_escape && state.consecutive_skip_ticks >= 6 &&
                (state.consecutive_skip_ticks % 6) == 0 && hud_blocked) {
                ++state.dialogue_recovery_failures;
                if (state.dialogue_recovery_failures >= 2) {
                    emit_warn(ctx, "鱼塘巡逻对话/遮挡弹窗连续恢复失败，收敛停止触控");
                    return PondPopupGuardOutcome::OverlayBlocked;
                }
            }
        }
        ctx.clock->sleep_s(0.35);
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }
    state.consecutive_skip_ticks = 0;
    state.dialogue_recovery_failures = 0;

    // 4. 半透明/模糊月卡/季卡遮挡检测（#547）：工具栏仍可见但钓竿连续 >=3 帧消失且未在冷却期内时，
    //    抢在主循环第 3 帧 pond_route_lost 熔断前尝试移动端安全关闭与角标「跳过」钮恢复；
    //    透出本帧已探测的持竿状态供主循环复用，零冗余调用。
    const bool idle_now = ctx.hud_probe->is_idle_hud(frame, *ctx.mapper);
    bool rod_now = true;
    bool rod_checked = false;
    bool blurred_now = false;
    if (allow_blurred_rod_hint && idle_now) {
        rod_now = ctx.hud_probe->is_rod_equipped(frame, *ctx.mapper);
        rod_checked = true;
        blurred_now = !rod_now;
    }
    if (out_rod_equipped != nullptr) {
        *out_rod_equipped = rod_checked ? std::optional<bool>(rod_now) : std::nullopt;
    }
    if (blurred_now) {
        ++state.blurred_rod_occluded_streak;
    } else {
        state.blurred_rod_occluded_streak = 0;
    }
    // 冷却节流前置：冷却期内不重复触发模糊遮挡恢复与无谓 OCR。
    const bool blurred_modal_hint =
        (state.blurred_rod_occluded_streak >= kPondBlurredRodOccludedTicks) &&
        (now >= state.next_blurred_recovery_at);
    bool popup_cue = false;
    if (now >= state.next_popup_check_at) {
        services::OverlayEvalOptions friend_opts{};
        friend_opts.check_network_modal = false;
        friend_opts.check_blocking_overlays = false;
        friend_opts.check_friend_summary = true;
        friend_opts.check_incoming_call = false;
        const bool has_friend_popup = ov_guard.evaluate_overlay(fp, sctx, policy, now, friend_opts).detected();
        popup_cue = has_friend_popup ||
                    has_center_guide_modal_cue(frame, *ctx.mapper) ||
                    (!idle_now && services::detect_dimmed_reward_overlay_cue_fast(frame, *ctx.mapper));
    }

    // #1630：翻越台地起跳/滞空期间工具栏可能短暂隐藏，若无明确弹窗线索且仍在 2.5s 落地窗内，
    // 等待主世界空闲 HUD 恢复而不误计遮挡、不误触发收竿。
    if (!idle_now && !popup_cue && !blurred_modal_hint && jump_recovering_grace) {
        state.game_restart_splash_streak = 0;
        ctx.clock->sleep_s(0.12);
        return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
    }

    if (!idle_now || popup_cue || blurred_modal_hint) {
        // 非默认钓竿皮肤或未切竿导致 is_idle_hud=false 但主世界右上工具栏（络米足迹/背包）清晰可见时，
        // 优先核查右上小 ROI 工具栏 OCR 直接放行，避免误松摇杆与 2/3 帧卡顿，且绝不触发全屏弹窗 OCR。
        if (!idle_now && !popup_cue && !blurred_modal_hint &&
            has_pond_main_world_toolbar_ocr(ctx, frame, fp)) {
            state.hidden_hud_miss_streak = 0;
            state.game_restart_splash_streak = 0;
            state.hidden_hud_diag_logged = false;
            return PondPopupGuardOutcome::Ok;
        }
        stick.release_all(TouchReleaseReason::Interact);
        const SplashBackdropStats splash_bg =
            !idle_now ? compute_splash_backdrop_stats(frame) : SplashBackdropStats{};
        const bool skip_fade_grace_for_splash =
            !idle_now && ctx.ocr != nullptr && splash_bg.is_splash_backdrop();
        // 刚钓上鱼或收杆瞬间主世界 HUD 淡入约需 0.2~0.4s，前 2 帧纯非空闲态（无弹窗线索/模糊遮挡/纯色启动底色）
        // 直接短等 0.12s 画面淡入复检，避免立刻触发 ~1.9s 全屏 OCR 导致原地发呆 2~4 秒。
        if (!idle_now && !popup_cue && !blurred_modal_hint &&
            !skip_fade_grace_for_splash && state.hidden_hud_miss_streak < 2) {
            state.game_restart_splash_streak = 0;
            ++state.hidden_hud_miss_streak;
            ctx.clock->sleep_s(0.12);
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
        // 优先识别游戏冷启动/重启画面：连续 2 帧确认即中止一切盲点空白与 BACK，远早于第 4 帧盲点 (80,360)。
        if (!idle_now && ctx.ocr != nullptr) {
            if (const auto restart_tag = detect_pond_game_restart_splash(ctx, frame, fp, splash_bg);
                restart_tag.has_value()) {
                ++state.game_restart_splash_streak;
                if (state.game_restart_splash_streak >= kPondGameRestartConfirmFrames) {
                    state.hidden_hud_diag_logged = true;
                    emit_warn(ctx, "检测到游戏疑似重启并回到启动画面（" + *restart_tag + "），已停止触控");
                    return PondPopupGuardOutcome::GameRestarted;
                }
                PETIT_DBG_LOG(ctx, "[POND] 疑似游戏启动/重启画面第 " +
                                       std::to_string(state.game_restart_splash_streak) + "/" +
                                       std::to_string(kPondGameRestartConfirmFrames) + " 帧命中（" +
                                       *restart_tag + "），暂停触控等待复核");
                ctx.clock->sleep_s(0.20);
                return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
            }
            state.game_restart_splash_streak = 0;
        } else {
            state.game_restart_splash_streak = 0;
        }
        if (pond_internal::try_mobile_safe_overlay_dismiss_with_fp(
                ctx, stick, frame, /*allow_corner_skip=*/blurred_modal_hint || !idle_now, sctx, fp, ov_guard, policy)) {
            state.reset_after_overlay();
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
        if (popup_cue) {
            state.next_popup_check_at = ctx.clock->now_s() + 5.0;
        }
        if (blurred_modal_hint) {
            state.next_blurred_recovery_at = ctx.clock->now_s() + 8.0;
            state.blurred_rod_occluded_streak = 0;
            // 若模糊遮挡未识别出已知安全弹窗按钮，交由主循环继续做常规切竿检查，不误判普通空手为阻挡。
            return PondPopupGuardOutcome::Ok;
        }
        if (!idle_now) {
            ++state.hidden_hud_miss_streak;
            // 安全遮罩/手机界面自恢复：连续 4 帧未知遮挡时先轻点左侧空白暗幕退出，
            // 连续 8 帧仍受阻时补 1 次安全返回键，避免偶发手机界面弹起直接中断长跑任务。
            if (state.hidden_hud_miss_streak == 4 && ctx.touch && ctx.mapper) {
                const Rect safe_backdrop_r = detail::map_720(*ctx.mapper, 80.0, 360.0, 4.0, 4.0);
                emit_info(ctx, "鱼塘主界面连续 4 帧被未知界面遮挡，尝试点击左侧安全空白区关闭");
                (void)ctx.touch->click(safe_backdrop_r.x, safe_backdrop_r.y);
                ctx.clock->sleep_s(0.40);
                return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
            }
            if (state.hidden_hud_miss_streak == 8 && ctx.touch) {
                emit_info(ctx, "鱼塘主界面连续 8 帧被未知界面遮挡，尝试单次安全返回键恢复");
                (void)ctx.touch->click_key(4);
                ctx.clock->sleep_s(0.45);
                return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
            }
            if (state.hidden_hud_miss_streak >= 12) {
                state.hidden_hud_diag_logged = true;
                emit_warn(ctx, "鱼塘巡逻主界面工具栏连续 12 帧被未知界面遮挡，安全停止触控");
                return PondPopupGuardOutcome::OverlayBlocked;
            }
            ctx.clock->sleep_s(0.20);
            return ctx.should_stop() ? PondPopupGuardOutcome::Stopped : PondPopupGuardOutcome::Continue;
        }
    }

    state.hidden_hud_miss_streak = 0;
    state.game_restart_splash_streak = 0;
    state.hidden_hud_diag_logged = false;
    return PondPopupGuardOutcome::Ok;
}

PondFishingConfig PondFishingConfig::from_json(std::string_view json) {
    PondFishingConfig cfg;
    cfg.fishing = PatrolFishingConfig::from_json(json);
    // 独立视觉鱼塘路线：强制关闭地图、缓存、海边寻路与海岸遗留三态疾跑，防止旧覆写带入 sprint_mode=always ([M-02])。
    cfg.fishing.use_map = false;
    cfg.fishing.use_cached_map = false;
    cfg.fishing.auto_nav_to_coast = false;
    cfg.fishing.continuous_sprint = false;
    cfg.fishing.sprint_mode = PatrolSprintMode::Off;
    cfg.fishing.sprint_mode_explicit = false;
    cfg.fishing.enable_sprint = cfg.enable_sprint;
    cfg.fishing.auto_claim_footprints = false;
    cfg.fishing.patrol_only = false;

    const auto root = parse_json(json);
    if (!root.ok() || !root.value.is_object()) {
        cfg.error = "invalid_config";
        return cfg;
    }
    if (const auto* acf = root.value.find("auto_claim_footprints"); acf != nullptr && acf->is_bool()) {
        cfg.fishing.auto_claim_footprints = acf->as_bool();
    }
    parse_footprints_schedule_json(root.value, cfg.fishing.footprints_schedule);
    const auto timeout = [&](std::string_view key, int lo, int hi, double& dest) {
        const auto* v = root.value.find(key);
        if (!v) return true;
        const double n = v->as_double();
        if (!v->is_number() || !std::isfinite(n) || n < lo || n > hi || std::trunc(n) != n) return false;
        dest = n;
        return true;
    };
    if (!timeout("bite_timeout_s", 8, 40, cfg.fishing.bite_timeout_s) ||
        !timeout("reel_timeout_s", 15, 120, cfg.fishing.reel_timeout_s)) {
        cfg.error = "invalid_pond_timeout";
        return cfg;
    }
    if (const auto* sun = root.value.find("sun_hours")) {
        if (!sun->is_string() || !common::parse_sun_hours_hhmm(sun->as_string(), cfg.sunrise, cfg.sunset)) {
            cfg.error = "invalid_sun_hours";
            return cfg;
        }
    }
    auto rd_strict_bool = [&](std::string_view key, const char* err, bool& dst) -> bool {
        if (const auto* v = root.value.find(key)) {
            if (!v->is_bool()) { cfg.error = err; return false; }
            dst = v->as_bool();
        }
        return true;
    };
    if (!rd_strict_bool("enable_sprint", "invalid_enable_sprint", cfg.enable_sprint)) return cfg;
    cfg.fishing.enable_sprint = cfg.enable_sprint;
    if (!rd_strict_bool("map_nav_to_start", "invalid_map_nav_to_start", cfg.map_nav_to_start)) return cfg;
    if (!rd_strict_bool("init_start_point", "invalid_init_start_point", cfg.init_start_point)) return cfg;
    if (const auto* cd = root.value.find("map_checkpoint_density")) {
        if (!cd->is_string() ||
            (cd->as_string() != "low" && cd->as_string() != "medium" && cd->as_string() != "high")) {
            cfg.error = "invalid_map_checkpoint_density";
            return cfg;
        }
        cfg.map_checkpoint_density = cd->as_string();
    }
    if (const auto* mt = root.value.find("map_nav_timeout_s")) {
        if (!mt->is_number()) {
            cfg.error = "invalid_map_nav_timeout_s";
            return cfg;
        }
        const double t = mt->as_double(90.0);
        if (!std::isfinite(t) || t < 15.0 || t > 600.0) {
            cfg.error = "invalid_map_nav_timeout_s";
            return cfg;
        }
        cfg.map_nav_timeout_s = t;
    }
    if (const auto* nm = root.value.find("nav_mode")) {
        if (!nm->is_string() || (nm->as_string() != "white_line" && nm->as_string() != "map_patrol")) {
            cfg.error = "invalid_nav_mode";
            return cfg;
        }
        cfg.nav_mode = nm->as_string();
    }
    if (const auto* iid = root.value.find("island_id"); iid != nullptr && iid->is_string()) {
        cfg.island_id = iid->as_string();
    }
    if (!rd_strict_bool("auto_lock_pitch", "invalid_auto_lock_pitch", cfg.auto_lock_pitch)) return cfg;
    if (!rd_strict_bool("no_catch_notify", "invalid_no_catch_notify", cfg.no_catch_notify)) return cfg;
    if (!rd_strict_bool("auto_accept_visit", "invalid_auto_accept_visit", cfg.auto_accept_visit)) return cfg;
    if (const auto* vw = root.value.find("visit_whitelist")) {
        if (!vw->is_string()) {
            cfg.error = "invalid_visit_whitelist";
            return cfg;
        }
        cfg.visit_whitelist = vw->as_string();
    }
    if (!rd_strict_bool("nn_white_line_fast_path", "invalid_nn_white_line_fast_path", cfg.nn_white_line_fast_path)) {
        return cfg;
    }
    if (const auto* material = root.value.find("route_material")) {
        cfg.route_material = material->as_string_or("");
        if (cfg.route_material.empty()) cfg.error = "invalid_route_material";
    }
    auto rd_norm_str = [&](std::string_view key, const char* err, auto&& norm_fn, std::string& dst) {
        if (const auto* v = root.value.find(key)) {
            const std::string normalized = v->is_string() ? norm_fn(v->as_string()) : std::string();
            if (normalized.empty()) cfg.error = err; else dst = normalized;
        }
    };
    rd_norm_str("patrol_source", "invalid_patrol_source", normalize_pond_patrol_source, cfg.patrol_source);
    (void)rd_strict_bool("water_edge_fallback", "invalid_water_edge_fallback", cfg.water_edge_fallback);
    (void)rd_strict_bool("trial_cast_mode", "invalid_trial_cast_mode", cfg.trial_cast_mode);
    rd_norm_str("line_model", "invalid_line_model", normalize_inland_line_model, cfg.line_model);
    if (const auto* custom = root.value.find("custom_hsv")) {
        if (!custom->is_string()) cfg.error = "invalid_custom_hsv"; else cfg.custom_hsv = custom->as_string();
    }
    if (cfg.error.empty() && cfg.route_material != "white_line" &&
        !valid_paving_config(cfg.route_material, cfg.custom_hsv)) {
        cfg.error = "invalid_route_material";
    }
    // 同时支持扁平键与嵌套 "pond_tuning" / "pond_hot_tuning" / "aim_tuning" / "gate_tuning" / "reel_tuning" / "hot_tuning" 对象，
    // 复用 fishing_tuning_profile 单真源解析器并产出越界钳制警告，杜绝两套解析器漂移。
    PondHotTuningProfile hot_preview{};
    PondTuningParseReport parse_report{};
    apply_pond_tuning_root_json(root.value, cfg.tuning, &hot_preview, &parse_report,
                                /*read_tuning_file=*/true, /*prefer_legacy_alias_override=*/false);
    if (root.value.find("nn_white_line_fast_path") == nullptr) {
        cfg.nn_white_line_fast_path = hot_preview.nn_white_line_fast_path;
    }
    if (parse_report.has_clamps()) {
        log_pond_tuning_clamp_warnings(parse_report, "PondFishingConfig::from_json");
    }
    cfg.tuning.has_inline_override = true;
    cfg.tuning.inline_override_json = std::string(json);
    return cfg;
}

namespace pond_internal {

bool apply_pond_tuning_json_text(std::string_view json_text,
                                 PondTuningConfig& dst,
                                 PondHotTuningProfile* hot_dst,
                                 PondTuningParseReport* report) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    apply_pond_tuning_root_json(parsed.value, dst, hot_dst, report,
                                /*read_tuning_file=*/false, /*prefer_legacy_alias_override=*/false);
    return true;
}

bool apply_pond_tuning_inline_json_text(std::string_view json_text,
                                        PondTuningConfig& dst,
                                        PondHotTuningProfile* hot_dst,
                                        PondTuningParseReport* report) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    apply_pond_tuning_root_json(parsed.value, dst, hot_dst, report,
                                /*read_tuning_file=*/false, /*prefer_legacy_alias_override=*/false);
    return true;
}

bool wl_fish_reachable_720(const FishShadow& fish,
                           Point feet,
                           double scale,
                           const PondFishingConfig& cfg,
                           const PondTuningConfig& tuning) {
    if (cfg.route_material != "white_line" ||
        !is_v037_or_newer(cfg.fishing.cast_strategy)) {
        return true;
    }
    const double s = std::max(0.25, scale);
    const Point fpt = center(fish);
    const double cy_720 = static_cast<double>(fpt.y) / s;
    if (cy_720 < tuning.wl_min_fish_cy_720 || cy_720 > tuning.wl_max_fish_cy_720) return false;
    const double dist_720 = std::hypot(static_cast<double>(fpt.x - feet.x),
                                       static_cast<double>(fpt.y - feet.y)) / s;
    if (dist_720 > tuning.wl_max_fish_dist_720) return false;
    return true;
}

// 白线砖台防误判湿脚：分割边缘单帧抖动可能把脚底 1~2px 判成水，若脚底 ±18px 邻域存在白线/路基像素则仍视为站在干燥砖台上。
bool feet_truly_wet_wl(const detail::PondSceneSegment& scene,
                       const ImageView& route_mask,
                       Point feet,
                       double scale,
                       const PondFishingConfig& cfg) {
    if (!mask_at(scene.water.mask_small.view(), scene.size, feet)) return false;
    if (cfg.route_material != "white_line" || route_mask.empty()) return true;
    const int r = std::max(6, static_cast<int>(std::lround(18.0 * std::max(0.25, scale))));
    static constexpr std::array<std::pair<int, int>, 9> kOffsets = {{
        {0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, 1}, {1, -1}, {-1, -1},
    }};
    for (const auto& [ox, oy] : kOffsets) {
        if (mask_at(route_mask, scene.size, Point{feet.x + ox * r, feet.y + oy * r})) {
            return false;
        }
    }
    return true;
}

} // namespace pond_internal

} // namespace petit
