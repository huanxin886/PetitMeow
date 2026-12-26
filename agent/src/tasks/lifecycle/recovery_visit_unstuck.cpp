#include "petit/task_recovery.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "petit/recovery_friend_paging.hpp"
#include "petit/route_metrics.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"
#include "recovery_hud_cues.hpp"
#include "recovery_modal_safety.hpp"
#include "visit_failure_reasons.hpp"

namespace petit {

UnstuckResult try_unstuck_recovery(TaskContext& ctx,
                                   VirtualJoystick* stick,
                                   nav::NavSession* nav,
                                   const nav::UnstuckConfig& cfg,
                                   nav::UnstuckState& state) {
    using namespace detail::recovery;

    UnstuckResult res{};
    if (!cfg.enable_visit_unstuck ||
        !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return res;
    }

    const int max_attempts = std::clamp(cfg.max_attempts, 0, 5);
    const double now_s = ctx.clock->now_s();
    if (max_attempts <= 0 || state.attempts >= max_attempts) {
        res.message = "深度脱卡次数已达本次任务上限";
        return res;
    }
    if (cfg.cooldown_s > 0.0 && (now_s - state.last_attempt_s) < cfg.cooldown_s) {
        res.message = "深度脱卡处于冷却期";
        return res;
    }

    if (stick != nullptr) {
        stick->release_all();
    }
    state.attempts += 1;
    state.last_attempt_s = now_s;
    res.attempted = true;
    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Action, "unstuck_recovery");
    // 脱卡过程计入活跃时钟暂停，自动从 RouteMetrics 与海岸无鱼获计时器中剔除。
    auto route_pause = RouteMetrics::pause_active(ctx);

    const bool has_nav = (nav != nullptr && nav->active());
    Image before_world_frame;
    if (auto bc = ctx.frames->capture(); bc.ok() && !bc.value.empty()) {
        before_world_frame = std::move(bc.value);
    }

    auto is_youhu_page = [&](const ImageView& fv) -> bool {
        if (has_youhu_tab_visual_cue(fv, *ctx.mapper)) return true;
        const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
        return detail::find_ocr_roi(ctx, fv, tab_roi, {"星空过客", "星空好友"}).has_value();
    };

    auto is_menu_or_settings_frame = [&](const ImageView& fv) -> bool {
        if (detail::is_phone_menu_open(ctx, fv) || is_youhu_page(fv)) return true;
        const Rect hdr = detail::map_720(*ctx.mapper, 40, 15, 240, 85);
        return detail::find_ocr_roi(ctx, fv, hdr,
                                    {"设置", "账号", "控制", "画面", "声音", "语言", "好友", "友呼", "星海"})
            .has_value();
    };

    auto close_residual_ui = [&]() {
        if (ctx.should_stop()) return;
        const Point settings_close = detail::map_pt_720(*ctx.mapper, 1212, 54);
        const Point phone_close = detail::map_pt_720(*ctx.mapper, 83, 71);
        for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
            auto c = ctx.frames->capture();
            if (!c.ok() || c.value.empty()) break;
            const ImageView fv = c.value.view();
            const Rect hdr = detail::map_720(*ctx.mapper, 40, 15, 240, 85);
            if (is_youhu_page(fv) ||
                detail::find_ocr_roi(ctx, fv, hdr, {"设置", "账号", "控制", "画面", "声音", "语言", "好友", "友呼", "星海"}).has_value()) {
                (void)ctx.touch->click(settings_close.x, settings_close.y);
                ctx.clock->sleep_s(0.45);
                continue;
            }
            if (detail::is_phone_menu_open(ctx, fv)) {
                (void)ctx.touch->click(phone_close.x, phone_close.y);
                ctx.clock->sleep_s(0.45);
                continue;
            }
            break;
        }
        (void)recover_from_accidental_dialogue(ctx, stick, 6.0, /*relock_pitch_after=*/false);
    };

    auto verify_visual_displacement = [&]() -> bool {
        if (ctx.should_stop() || before_world_frame.empty()) return false;
        auto ac = ctx.frames->capture();
        if (!ac.ok() || ac.value.empty()) return false;
        const ImageView av = ac.value.view();
        if (is_menu_or_settings_frame(av) || is_youhu_page(av) || is_text_input_modal_open(av, *ctx.mapper)) {
            return false;
        }
        const double mad = compute_center_world_mad_gray(before_world_frame.view(), av);
        return mad >= 12.0;
    };

    if (cfg.enable_visit_unstuck && !ctx.should_stop()) {
        detail::emit_info(ctx, "尝试深度脱卡（拜访好友星球返航本岛码头并自动走向海岸线）……");
        Image return_home_tpl;
        double return_home_tpl_scale = 1.0;
        if (ctx.resolver != nullptr) {
            if (auto p = ctx.resolver->resolve_image("ui/return_home.png"); p.has_value()) {
                if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                    return_home_tpl = std::move(img.value);
                    return_home_tpl_scale = ctx.resolver->resolve_image_scale_factor("ui/return_home.png");
                }
            }
        }
        auto find_top_home_button = [&](const ImageView& fv) -> std::optional<Point> {
            if (!return_home_tpl.empty()) {
                if (auto tpl_pt = find_top_home_return_template(
                        fv, *ctx.mapper, return_home_tpl.view(), return_home_tpl_scale);
                    tpl_pt.has_value()) {
                    return tpl_pt;
                }
            }
            const Rect top_home_roi = detail::map_720(*ctx.mapper, 650.0, 0.0, 180.0, 115.0);
            if (auto hit = detail::find_ocr_roi(ctx, fv, top_home_roi, {"回家", "返回星球", "离开星球"});
                hit.has_value()) {
                return hit->box.center();
            }
            return std::nullopt;
        };

        bool departed = false;
        bool already_on_friend_planet = false;
        if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
            if (find_top_home_button(pre_cap.value.view()).has_value()) {
                already_on_friend_planet = true;
                departed = true;
                detail::emit_info(ctx, "检测到当前已身处好友星球（顶栏可见「回家」），直接跳过拜访入口返航本岛码头……");
            }
        }
        const Rect full_roi = detail::map_720(*ctx.mapper, 40.0, 20.0, 1200.0, 680.0);
        const Rect interact_roi = detail::map_720(*ctx.mapper, 940.0, 600.0, 320.0, 115.0);
        std::vector<Point> friend_candidates;
        std::size_t next_friend_idx = 0;
        std::vector<std::pair<Point, std::string>> online_friend_candidates;
        std::size_t next_online_idx = 0;
        std::vector<FriendListRow> current_friend_rows;
        std::vector<std::string> seen_friend_labels;
        int total_friend_attempts = 0;
        int friend_scroll_count = 0;
        bool switched_friends_tab = false;
        bool saw_host_offline = false;
        VisitFailureMatch last_visit_failure{};

        auto has_seen_friend = [&](const std::string& label) -> bool {
            return std::find(seen_friend_labels.begin(), seen_friend_labels.end(), label) !=
                   seen_friend_labels.end();
        };
        auto is_friend_offline_status = [](std::string_view text) -> bool {
            return common::contains_any(text, {"离线", "天前", "小时前", "分钟前", "分前", "周前", "月前"});
        };
        auto is_friend_online_status = [&](std::string_view text) -> bool {
            return !is_friend_offline_status(text) &&
                   common::contains_any(text, {"在线", "正在家", "在好友家", "在星海", "在大街", "在自己星球", "在星球"});
        };
        auto append_friend_candidates_from_frame = [&](const ImageView& fv, bool allow_fallback) {
            const Rect list_roi = detail::map_720(*ctx.mapper, 30.0, 96.0, 540.0, 548.0);
            const auto hits = detail::ocr_roi(ctx, fv, list_roi);
            bool found_online_only = false;
            bool saw_pinned_banner = false;
            const double scale = std::max(0.25, ctx.mapper->scale());
            auto to_cy_720 = [&](const OcrHit& hit) -> int {
                return static_cast<int>(
                    std::lround(static_cast<double>(hit.box.center().y - ctx.mapper->safe_rect().y) / scale));
            };
            auto build_card_dedup_key = [&](const std::string& status_text, int status_cy) {
                std::string nearest_name;
                int best_dy = 999;
                for (const auto& other : hits) {
                    const std::string oc = compact_ws(other.text);
                    if (oc.empty() || oc == status_text || oc.find("好友申请") != std::string::npos) {
                        continue;
                    }
                    const int other_cy = to_cy_720(other);
                    if (is_friend_pinned_banner(oc, other_cy) ||
                        is_friend_offline_status(oc) ||
                        is_friend_online_status(oc)) {
                        continue;
                    }
                    const int dy = status_cy - other_cy;
                    // 同一好友卡片上昵称通常位于状态文字正上方 0~58px（720P），同时兼容同行微偏。
                    if (dy >= -20 && dy <= 58 && std::abs(dy) < best_dy) {
                        best_dy = std::abs(dy);
                        nearest_name = oc;
                    }
                }
                return nearest_name.empty() ? status_text : (nearest_name + "|" + status_text);
            };
            std::vector<int> frame_card_cys_720;
            auto is_same_frame_card_taken = [&](int cy_720) -> bool {
                return std::any_of(frame_card_cys_720.begin(), frame_card_cys_720.end(),
                                   [&](int existing_cy) { return std::abs(existing_cy - cy_720) < 48; });
            };
            std::vector<std::pair<int, Point>> new_offline_candidates;
            std::vector<std::tuple<int, Point, std::string>> new_online_candidates;
            for (const auto& h : hits) {
                const std::string c = compact_ws(h.text);
                if (c.empty() || c.find("好友申请") != std::string::npos) {
                    continue;
                }
                const int cy_720 = to_cy_720(h);
                if (is_friend_pinned_banner(c, cy_720)) {
                    saw_pinned_banner = true;
                    continue;
                }
                const bool looks_offline = is_friend_offline_status(c);
                const bool looks_online = is_friend_online_status(c);
                if (looks_offline && !looks_online) {
                    if (is_same_frame_card_taken(cy_720)) {
                        continue;
                    }
                    const std::string dedup_key = build_card_dedup_key(c, cy_720);
                    if (!has_seen_friend(dedup_key) &&
                        static_cast<int>(friend_candidates.size() + new_offline_candidates.size()) <
                            kMaxFriendVisitAttempts) {
                        frame_card_cys_720.push_back(cy_720);
                        seen_friend_labels.push_back(dedup_key);
                        new_offline_candidates.emplace_back(cy_720, h.box.center());
                    }
                    continue;
                }
                if (looks_online) {
                    found_online_only = true;
                    if (is_same_frame_card_taken(cy_720)) {
                        continue;
                    }
                    const std::string dedup_key = build_card_dedup_key(c, cy_720);
                    const bool already_queued =
                        std::any_of(online_friend_candidates.begin(), online_friend_candidates.end(),
                                    [&](const auto& item) { return item.second == dedup_key; }) ||
                        std::any_of(new_online_candidates.begin(), new_online_candidates.end(),
                                    [&](const auto& item) { return std::get<2>(item) == dedup_key; });
                    if (!has_seen_friend(dedup_key) && !already_queued &&
                        static_cast<int>(online_friend_candidates.size() + new_online_candidates.size()) <
                            kMaxFriendVisitAttempts) {
                        frame_card_cys_720.push_back(cy_720);
                        new_online_candidates.emplace_back(cy_720, h.box.center(), dedup_key);
                    }
                }
            }
            // 按 720P 纵坐标自上而下稳定排序，消除 OCR 框输出顺序抖动导致的跳点列表底部好友。
            std::sort(new_offline_candidates.begin(), new_offline_candidates.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
            for (const auto& item : new_offline_candidates) {
                friend_candidates.push_back(item.second);
            }
            std::sort(new_online_candidates.begin(), new_online_candidates.end(),
                      [](const auto& a, const auto& b) { return std::get<0>(a) < std::get<0>(b); });
            for (const auto& item : new_online_candidates) {
                online_friend_candidates.emplace_back(std::get<1>(item), std::get<2>(item));
            }
            if (allow_fallback && friend_candidates.empty() && !found_online_only) {
                const bool has_interact_now =
                    detail::find_ocr_roi(ctx, fv, interact_roi, {"互动"}).has_value();
                if (switched_friends_tab || has_interact_now) {
                    const double fallback_y = saw_pinned_banner
                                                  ? static_cast<double>(kFriendCardCentersY720[0] + kFriendBannerHeight720)
                                                  : 210.0;
                    if (saw_pinned_banner) {
                        detail::emit_info(ctx, "自动复位：检测到挚友置顶提示，从提示下方的第一张好友卡片开始。");
                    }
                    friend_candidates.push_back(detail::map_pt_720(*ctx.mapper, 220.0, fallback_y));
                }
            }
        };

        auto emit_visit_failure_metric = [&](const char* mode, const VisitFailureMatch& fm) {
            JsonValue m = JsonValue::object();
            m.set("event", "visit_failure");
            m.set("mode", mode);
            m.set("reason_code", fm.code);
            m.set("reason_label", fm.label);
            common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(m);
        };
        auto probe_immediate_visit_failure = [&]() -> VisitFailureMatch {
            for (int p = 0; p < 3 && !ctx.should_stop(); ++p) {
                ctx.clock->sleep_s(0.45);
                if (ctx.should_stop()) break;
                if (auto chk = ctx.frames->capture(); chk.ok() && !chk.value.empty()) {
                    if (auto fm = detect_visit_failure_toast(ctx, chk.value.view()); fm.matched()) {
                        return fm;
                    }
                }
            }
            return {};
        };
        auto try_next_friend_candidate = [&]() -> bool {
            while (total_friend_attempts < kMaxFriendVisitAttempts && !ctx.should_stop()) {
                Point selected_friend{};
                if (next_friend_idx < friend_candidates.size()) {
                    selected_friend = friend_candidates[next_friend_idx++];
                } else if (saw_host_offline && next_online_idx < online_friend_candidates.size()) {
                    const auto online_item = online_friend_candidates[next_online_idx++];
                    if (has_seen_friend(online_item.second)) {
                        continue;
                    }
                    seen_friend_labels.push_back(online_item.second);
                    selected_friend = online_item.first;
                    detail::emit_info(ctx, "离线好友触发「主人不在线」限制，尝试当前页在线好友……");
                } else {
                    if (friend_scroll_count >= kMaxFriendScrolls || current_friend_rows.empty()) {
                        break;
                    }
                    std::vector<FriendListRow> next_rows;
                    Image scrolled_frame;
                    const auto shift = scroll_friends_list_down(
                        ctx, current_friend_rows, next_rows, &scrolled_frame);
                    ++friend_scroll_count;
                    if (!shift.has_value() || *shift <= 0) {
                        break;
                    }
                    current_friend_rows = std::move(next_rows);
                    friend_candidates.clear();
                    next_friend_idx = 0;
                    online_friend_candidates.clear();
                    next_online_idx = 0;
                    if (!scrolled_frame.empty()) {
                        append_friend_candidates_from_frame(scrolled_frame.view(), /*allow_fallback=*/false);
                    }
                    continue;
                }
                ++total_friend_attempts;
                if (!ctx.touch->click(selected_friend.x, selected_friend.y)) {
                    continue;
                }
                ctx.clock->sleep_s(0.60);
                bool visit_sent = false;
                if (auto vc = ctx.frames->capture(); vc.ok() && !vc.value.empty() && !ctx.should_stop()) {
                    // 实机 2 步：右下「互动」(1126,658) -> 弹出浮层「拜访星球」(1118,442)。
                    // 切换好友加载 3D 星球预览时浮层展开可能慢于 0.8s，轮询最多 3 拍确认「拜访星球」现身后再点击，
                    // 避免单拍落空后盲点空气导致菜单打开却原地卡 55s。
                    if (auto interact_btn = detail::find_ocr_roi(ctx, vc.value.view(), interact_roi, {"互动"});
                        interact_btn.has_value()) {
                        const Point ipt = interact_btn->box.center();
                        if (ctx.touch->click(ipt.x, ipt.y)) {
                            const Rect popup_roi = detail::map_720(*ctx.mapper, 940.0, 220.0, 330.0, 400.0);
                            Point visit_pt = detail::map_pt_720(*ctx.mapper, 1118.0, 442.0);
                            bool visit_ready = false;
                            bool matched_ocr = false;
                            for (int pp = 0; pp < 3 && !ctx.should_stop(); ++pp) {
                                ctx.clock->sleep_s(pp == 0 ? 0.65 : 0.55);
                                if (ctx.should_stop()) break;
                                auto pc2 = ctx.frames->capture();
                                if (!pc2.ok() || pc2.value.empty()) continue;
                                if (auto go = detail::find_ocr_roi(ctx, pc2.value.view(), popup_roi,
                                                                   {"拜访星球", "前往星球", "拜访", "去Ta的星球", "前往"});
                                    go.has_value()) {
                                    visit_pt = go->box.center();
                                    visit_ready = true;
                                    matched_ocr = true;
                                    break;
                                }
                                if (ctx.ocr == nullptr) {
                                    visit_ready = true;
                                    break;
                                }
                                if (pp == 2) {
                                    visit_ready = switched_friends_tab || is_youhu_page(pc2.value.view());
                                }
                            }
                            if (!matched_ocr && visit_ready && !ctx.should_stop()) {
                                detail::emit_info(ctx, "互动浮层未检出「拜访星球」文字，使用标定坐标兜底点击……");
                            }
                            if (visit_ready && !ctx.should_stop() && ctx.touch->click(visit_pt.x, visit_pt.y)) {
                                visit_sent = true;
                            }
                        }
                    } else if (auto go = detail::find_ocr_roi(ctx, vc.value.view(), full_roi,
                                                              {"拜访星球", "前往星球", "拜访", "去Ta的星球"});
                               go.has_value()) {
                        // 兼容直接展示「前往星球 / 拜访」按钮的旧界面与单测 mock。
                        const Point gpt = go->box.center();
                        if (!ctx.should_stop() && ctx.touch->click(gpt.x, gpt.y)) {
                            visit_sent = true;
                        }
                    } else if (switched_friends_tab && is_youhu_page(vc.value.view())) {
                        // 纯视觉兜底：点击实机标定的右下「互动」(1126,658) -> 「拜访星球」(1122,434)。
                        const Point ipt = detail::map_pt_720(*ctx.mapper, 1126.0, 658.0);
                        if (ctx.touch->click(ipt.x, ipt.y)) {
                            ctx.clock->sleep_s(0.80);
                            const Point vpt = detail::map_pt_720(*ctx.mapper, 1122.0, 434.0);
                            if (!ctx.should_stop() && ctx.touch->click(vpt.x, vpt.y)) {
                                visit_sent = true;
                            }
                        }
                    }
                }
                if (!visit_sent) {
                    continue;
                }
                // 仅在识别到明确失败提示（如客户端版本不一致）时等待提示消失并换下一位可见好友；
                // 无明确失败提示时绝不重复发拜访请求，交由后续超时保护处理。
                if (auto fm = probe_immediate_visit_failure(); fm.matched()) {
                    last_visit_failure = fm;
                    if (fm.reason == VisitFailureReason::HostOffline) {
                        saw_host_offline = true;
                    }
                    detail::emit_warn(
                        ctx, "好友拜访失败（" + fm.label + "），等待提示消失后尝试下一位可见好友");
                    emit_visit_failure_metric("friend_list", fm);
                    (void)wait_visit_failure_toast_dismissed(ctx);
                    continue;
                }
                return true;
            }
            return false;
        };

        if (!already_on_friend_planet && detail::open_phone_menu(ctx) && !ctx.should_stop()) {
            const Rect menu_roi = detail::map_720(*ctx.mapper, 60.0, 80.0, 560.0, 580.0);
            if (auto mc = ctx.frames->capture(); mc.ok() && !mc.value.empty()) {
                Point ept = detail::map_pt_720(*ctx.mapper, 412.0, 316.0);
                bool has_entry = has_phone_menu_visual_cue(mc.value.view(), *ctx.mapper);
                if (auto entry = detail::find_ocr_roi(ctx, mc.value.view(), menu_roi,
                                                      {"友呼", "好友", "星海", "拜访"});
                    entry.has_value()) {
                    ept = entry->box.center();
                    has_entry = true;
                }
                if (has_entry && ctx.touch->click(ept.x, ept.y)) {
                    // 等待「友呼」过渡动画渲染就绪（实机约 2.0~3.5s；单测瞬切则首帧即过）。
                    nav::sleep_interruptible(ctx, 1.0);
                    Image youhu_frame;
                    for (int poll = 0; poll < 6 && !ctx.should_stop(); ++poll) {
                        if (auto yc = ctx.frames->capture(); yc.ok() && !yc.value.empty()) {
                            youhu_frame = std::move(yc.value);
                            if (is_youhu_page(youhu_frame.view()) ||
                                detail::find_ocr_roi(ctx, youhu_frame.view(), full_roi,
                                                     {"星空码", "输入星空码", "离线", "小时前", "分钟前", "分前", "天前", "前在线", "正在家"})
                                    .has_value()) {
                                break;
                            }
                        }
                        nav::sleep_interruptible(ctx, 0.65);
                    }

                    if (!cfg.visit_star_code.empty()) {
                        // 显式配置了拜访星空码时，文本输入不可用或失败必须直接中止，绝不转点陌生好友。
                        if (ctx.text_input == nullptr) {
                            detail::emit_warn(ctx, "深度脱卡已配置星空码但文本输入接口不可用，已中止");
                        } else if (!ctx.should_stop()) {
                            auto sc = youhu_frame.empty() ? ctx.frames->capture()
                                                          : Result<Image>::success(std::move(youhu_frame));
                            if (sc.ok() && !sc.value.empty()) {
                                if (auto code_btn = detail::find_ocr_roi(ctx, sc.value.view(), full_roi,
                                                                         {"星空码", "输入星空码", "搜索", "拜访"});
                                    code_btn.has_value()) {
                                    const Point cpt = code_btn->box.center();
                                    if (ctx.touch->click(cpt.x, cpt.y)) {
                                        ctx.clock->sleep_s(0.45);
                                        if (!ctx.should_stop() && ctx.text_input->input_text(cfg.visit_star_code)) {
                                            ctx.clock->sleep_s(0.45);
                                            if (auto vc = ctx.frames->capture(); vc.ok() && !vc.value.empty()) {
                                                if (auto go = detail::find_ocr_roi(ctx, vc.value.view(), full_roi,
                                                                                   {"前往", "拜访星球", "拜访", "确认", "确定"});
                                                    go.has_value()) {
                                                    const Point gpt = go->box.center();
                                                    if (!ctx.should_stop() && ctx.touch->click(gpt.x, gpt.y)) {
                                                        if (auto fm = probe_immediate_visit_failure(); fm.matched()) {
                                                            last_visit_failure = fm;
                                                            detail::emit_warn(ctx, "星空码拜访失败：" + fm.label);
                                                            emit_visit_failure_metric("star_code", fm);
                                                            (void)wait_visit_failure_toast_dismissed(ctx);
                                                        } else {
                                                            departed = true;
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } else if (!ctx.should_stop()) {
                        // 实机标定路径：「友呼」默认在「星空过客」，需先切换至右侧「星空好友」页签 (384,46)。
                        const Rect tab_roi = detail::map_720(*ctx.mapper, 40.0, 10.0, 500.0, 90.0);
                        if (!youhu_frame.empty()) {
                            if (auto tab = detail::find_ocr_roi(ctx, youhu_frame.view(), tab_roi, {"星空好友"});
                                tab.has_value()) {
                                const Point tpt = tab->box.center();
                                if (ctx.touch->click(tpt.x, tpt.y)) {
                                    switched_friends_tab = true;
                                    nav::sleep_interruptible(ctx, 1.0);
                                }
                            } else if (has_youhu_tab_visual_cue(youhu_frame.view(), *ctx.mapper)) {
                                const Point tpt = detail::map_pt_720(*ctx.mapper, 384.0, 46.0);
                                if (ctx.touch->click(tpt.x, tpt.y)) {
                                    switched_friends_tab = true;
                                    nav::sleep_interruptible(ctx, 1.0);
                                }
                            }
                        }

                        auto fc = (switched_friends_tab || youhu_frame.empty())
                                      ? ctx.frames->capture()
                                      : Result<Image>::success(std::move(youhu_frame));
                        if (fc.ok() && !fc.value.empty() && !ctx.should_stop()) {
                            if (ensure_friends_tab_active(ctx, fc.value)) {
                                current_friend_rows = read_friend_list_rows(ctx, fc.value.view());
                                append_friend_candidates_from_frame(fc.value.view(), /*allow_fallback=*/true);
                                departed = try_next_friend_candidate();
                            }
                        }
                    }
                    if (!departed && last_visit_failure.matched()) {
                        close_residual_ui();
                        res.failure_reason_code = last_visit_failure.code;
                        res.failure_reason_label = last_visit_failure.label;
                        res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                        return res;
                    }
                }
            }
        }

        if (departed && !ctx.should_stop()) {
            // 等待进入好友星球：支持自动点击过场右上角「跳过」，并优先检测顶栏「回家」图标。
            bool saw_top_home = false;
            std::optional<Point> top_home_pt;
            while (departed && !ctx.should_stop()) {
                saw_top_home = false;
                top_home_pt.reset();
                int skip_clicks = 0;
                int main_world_no_top_home_streak = 0;
                int stuck_in_youhu_streak = 0;
                bool retried_open_popup_click = false;
                bool retry_next_friend = false;
                double wait_friend_start = ctx.clock->now_s();
                const Rect wait_popup_roi = detail::map_720(*ctx.mapper, 940.0, 220.0, 330.0, 400.0);
                if (!already_on_friend_planet) {
                    nav::sleep_interruptible(ctx, 4.0);
                }
                while (!ctx.should_stop() && (ctx.clock->now_s() - wait_friend_start) < 55.0) {
                    if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                        const ImageView fv = fc.value.view();
                        if (auto hpt = find_top_home_button(fv); hpt.has_value()) {
                            saw_top_home = true;
                            top_home_pt = hpt;
                            break;
                        }
                        const bool in_youhu = is_youhu_page(fv);
                        const bool hud_ready = !in_youhu &&
                                               (detail::is_main_world_hud(ctx, fv) ||
                                                has_main_world_corner_icons_visual(fv, *ctx.mapper));
                        if (in_youhu || !hud_ready) {
                            if (auto fm = detect_visit_failure_toast(ctx, fv); fm.matched()) {
                                last_visit_failure = fm;
                                if (fm.reason == VisitFailureReason::HostOffline) {
                                    saw_host_offline = true;
                                }
                                emit_visit_failure_metric(
                                    cfg.visit_star_code.empty() ? "friend_list" : "star_code", fm);
                                if (cfg.visit_star_code.empty() &&
                                    total_friend_attempts < kMaxFriendVisitAttempts &&
                                    !ctx.should_stop()) {
                                    detail::emit_warn(
                                        ctx,
                                        "拜访等待期间识别到失败提示（" + fm.label +
                                            "），等待提示消失后尝试下一位可见好友");
                                    (void)wait_visit_failure_toast_dismissed(ctx);
                                    departed = try_next_friend_candidate();
                                    if (departed) {
                                        retry_next_friend = true;
                                        break;
                                    }
                                    close_residual_ui();
                                    res.failure_reason_code = last_visit_failure.code;
                                    res.failure_reason_label = last_visit_failure.label;
                                    res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                                    return res;
                                }
                                detail::emit_warn(ctx, "拜访等待期间识别到失败提示：" + fm.label);
                                (void)wait_visit_failure_toast_dismissed(ctx);
                                close_residual_ui();
                                res.failure_reason_code = fm.code;
                                res.failure_reason_label = fm.label;
                                res.message = "深度脱卡拜访失败：" + fm.label;
                                return res;
                            }
                        }
                        // 滞留友呼页自愈：若点击拜访后已超过 9s 且连续 3 拍仍在「友呼」页未进入加载过场，
                        // 先检查是否「拜访星球」浮层仍展开（动画竞态漏点）补点一次；否则直接顺延下一位好友，杜绝 55s 空等。
                        if (!already_on_friend_planet && cfg.visit_star_code.empty() && in_youhu) {
                            ++stuck_in_youhu_streak;
                            if (stuck_in_youhu_streak >= 3 && (ctx.clock->now_s() - wait_friend_start) >= 9.0) {
                                if (!retried_open_popup_click) {
                                    if (auto go = detail::find_ocr_roi(ctx, fv, wait_popup_roi,
                                                                       {"拜访星球", "前往星球", "拜访", "去Ta的星球", "前往"});
                                        go.has_value()) {
                                        retried_open_popup_click = true;
                                        stuck_in_youhu_streak = 0;
                                        wait_friend_start = ctx.clock->now_s();
                                        detail::emit_warn(ctx, "拜访等待期间检测到「拜访星球」浮层仍滞留展开，补点一次……");
                                        (void)ctx.touch->click(go->box.center().x, go->box.center().y);
                                        if (auto fm = probe_immediate_visit_failure(); fm.matched()) {
                                            last_visit_failure = fm;
                                            if (fm.reason == VisitFailureReason::HostOffline) {
                                                saw_host_offline = true;
                                            }
                                            emit_visit_failure_metric("friend_list", fm);
                                            (void)wait_visit_failure_toast_dismissed(ctx);
                                            departed = try_next_friend_candidate();
                                            if (departed) {
                                                retry_next_friend = true;
                                                break;
                                            }
                                            close_residual_ui();
                                            res.failure_reason_code = last_visit_failure.code;
                                            res.failure_reason_label = last_visit_failure.label;
                                            res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                                            return res;
                                        }
                                        nav::sleep_interruptible(ctx, 2.0);
                                        continue;
                                    }
                                }
                                if (total_friend_attempts < kMaxFriendVisitAttempts && !ctx.should_stop()) {
                                    detail::emit_warn(ctx, "点击拜访后持续滞留友呼页未进入过场，提前切换下一位可见好友……");
                                    departed = try_next_friend_candidate();
                                    if (departed) {
                                        retry_next_friend = true;
                                        break;
                                    }
                                    close_residual_ui();
                                    if (last_visit_failure.matched()) {
                                        res.failure_reason_code = last_visit_failure.code;
                                        res.failure_reason_label = last_visit_failure.label;
                                        res.message = "深度脱卡拜访失败：" + last_visit_failure.label;
                                    } else {
                                        res.failure_reason_code = "youhu_stuck_no_candidate";
                                        res.failure_reason_label = "友呼列表无可切换候选好友";
                                        res.message = "深度脱卡拜访失败：滞留友呼页且无更多可拜访好友";
                                    }
                                    return res;
                                }
                            }
                        } else {
                            stuck_in_youhu_streak = 0;
                        }
                        // 仅在已离开「友呼」页签且非主世界 HUD 时点击过场「跳过」，防止误点友呼右上关闭 X。
                        if (!in_youhu && !hud_ready && skip_clicks < 3) {
                            if (auto skip_pt = find_corner_skip_button(ctx, fv); skip_pt.has_value()) {
                                (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                                ++skip_clicks;
                                main_world_no_top_home_streak = 0;
                                nav::sleep_interruptible(ctx, 1.5);
                                continue;
                            }
                        }
                        // 仅在已确认进入主世界 HUD 且连续 3 帧无顶栏「回家」时，才切换旧 UI 手机菜单兜底；
                        // 黑屏/加载画面期间绝不早退，避免长加载提前跳出导致滞留好友星球。
                        if (hud_ready) {
                            ++main_world_no_top_home_streak;
                            if (main_world_no_top_home_streak >= 3) {
                                break;
                            }
                        } else {
                            main_world_no_top_home_streak = 0;
                        }
                    }
                    nav::sleep_interruptible(ctx, 1.2);
                }
                if (retry_next_friend) {
                    continue;
                }
                break;
            }

            bool return_home_clicked = false;
            auto confirm_home_modal = [&](bool allow_legacy_no_modal) -> bool {
                const Rect modal_ok_roi = detail::map_720(*ctx.mapper, 580.0, 380.0, 360.0, 140.0);
                const Rect modal_full_roi = detail::map_720(*ctx.mapper, 60.0, 60.0, 1160.0, 620.0);
                for (int poll = 0; poll < 5 && !ctx.should_stop(); ++poll) {
                    ctx.clock->sleep_s(0.45);
                    if (auto cc = ctx.frames->capture(); cc.ok() && !cc.value.empty()) {
                        const ImageView cfv = cc.value.view();
                        const auto ok_hits = detail::ocr_roi(ctx, cfv, modal_ok_roi);
                        auto ok_hit = detail::find_ocr_any(ok_hits, {"确认", "确定"});
                        std::vector<OcrHit> full_hits;
                        if (!ok_hit.has_value()) {
                            full_hits = detail::ocr_roi(ctx, cfv, modal_full_roi);
                            ok_hit = detail::find_ocr_any(full_hits, {"确认", "确定"});
                        }
                        const bool has_visual_modal =
                            !ok_hit.has_value() && is_text_input_modal_open(cfv, *ctx.mapper);
                        if (ok_hit.has_value() || has_visual_modal) {
                            // 点击回家确认按钮前必须经统一模态安全门核验，防止误点风控/支付/退游/登出确认框。
                            std::vector<OcrHit> safety_extra = ok_hits;
                            safety_extra.insert(safety_extra.end(), full_hits.begin(), full_hits.end());
                            if (evaluate_modal_safety_before_click(ctx, cfv, stick, safety_extra) !=
                                ModalSafetyVerdict::Safe) {
                                detail::emit_warn(
                                    ctx, "回家确认弹窗安全复核未通过（疑似风控/支付/退出或缺少 OCR），已零点击中止");
                                return false;
                            }
                            const Point cpt = ok_hit.has_value()
                                                  ? ok_hit->box.center()
                                                  : detail::map_pt_720(*ctx.mapper, 768.0, 456.0);
                            return !ctx.should_stop() && ctx.touch->click(cpt.x, cpt.y);
                        }
                    }
                }
                return allow_legacy_no_modal && !ctx.should_stop();
            };

            bool top_home_click_sent = false;
            if (top_home_pt.has_value() && !ctx.should_stop()) {
                // 实机主路径：直接点击好友星球顶栏「回家」(728,48) -> 确认框「确认」(768,456)；
                // 若首击落在入场渐变动画未弹出确认框，自动重试最多 3 次，确保稳定触发返航。
                for (int attempt = 0; attempt < 3 && !return_home_clicked && !ctx.should_stop(); ++attempt) {
                    Point click_pt = *top_home_pt;
                    if (attempt > 0) {
                        auto rc = ctx.frames->capture();
                        if (!rc.ok() || rc.value.empty()) break;
                        const auto fresh_pt = find_top_home_button(rc.value.view());
                        if (!fresh_pt.has_value()) break;
                        click_pt = *fresh_pt;
                    }
                    if (!ctx.should_stop() && ctx.touch->click(click_pt.x, click_pt.y)) {
                        top_home_click_sent = true;
                        return_home_clicked = confirm_home_modal(/*allow_legacy_no_modal=*/false);
                    }
                    if (!return_home_clicked && attempt < 2) {
                        ctx.clock->sleep_s(0.60);
                    }
                }
            }
            // 已见过顶栏回家时，仅在新帧仍确认身处好友星球时改走手机菜单。
            // 顶栏消失或抓帧失败也可能是正在加载，不能盲点。
            bool can_try_legacy_home = !saw_top_home;
            if (!return_home_clicked && saw_top_home && !ctx.should_stop()) {
                if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                    can_try_legacy_home = find_top_home_button(rc.value.view()).has_value();
                }
            }
            if (!return_home_clicked && can_try_legacy_home &&
                !ctx.should_stop() && detail::open_phone_menu(ctx) && !ctx.should_stop()) {
                // 兜底路径：通过手机菜单查找「回家 / 返回星球 / 我的星球 / 离开星球」。
                const Rect home_full_roi = detail::map_720(*ctx.mapper, 60.0, 60.0, 1160.0, 620.0);
                if (auto hc = ctx.frames->capture(); hc.ok() && !hc.value.empty()) {
                    if (auto home = detail::find_ocr_roi(ctx, hc.value.view(), home_full_roi,
                                                         {"回家", "返回星球", "我的星球", "离开星球"});
                        home.has_value()) {
                        const Point hpt = home->box.center();
                        if (!ctx.should_stop() && ctx.touch->click(hpt.x, hpt.y)) {
                            return_home_clicked = confirm_home_modal(/*allow_legacy_no_modal=*/true);
                        }
                    }
                }
            }

            // 等待返航加载并实证回到本岛码头（支持返航过场「跳过」，且顶栏「回家」彻底消失、非弹窗/菜单）。
            bool verified_top_home_gone = false;
            // 无弹窗直返也受同一套返航画面验证约束；点击回执只允许开始观察。
            const bool verify_direct_top_home = top_home_click_sent && !can_try_legacy_home;
            if ((return_home_clicked || verify_direct_top_home) && !ctx.should_stop()) {
                const double return_start = ctx.clock->now_s();
                int ret_skip_clicks = 0;
                nav::sleep_interruptible(ctx, 7.0);
                if (saw_top_home) {
                    int home_gone_streak = 0;
                    while (!ctx.should_stop() && (ctx.clock->now_s() - return_start) < 55.0) {
                        if (auto rc = ctx.frames->capture(); rc.ok() && !rc.value.empty()) {
                            const ImageView rfv = rc.value.view();
                            const bool still_has_home = find_top_home_button(rfv).has_value();
                            const bool hud_ready = detail::is_main_world_hud(ctx, rfv) ||
                                                   has_main_world_corner_icons_visual(rfv, *ctx.mapper);
                            if (!hud_ready && !still_has_home && ret_skip_clicks < 2) {
                                if (auto skip_pt = find_corner_skip_button(ctx, rfv); skip_pt.has_value()) {
                                    (void)ctx.touch->click(skip_pt->x, skip_pt->y);
                                    ++ret_skip_clicks;
                                    home_gone_streak = 0;
                                    nav::sleep_interruptible(ctx, 1.5);
                                    continue;
                                }
                            }
                            if (!still_has_home && hud_ready && !is_text_input_modal_open(rfv, *ctx.mapper)) {
                                ++home_gone_streak;
                                if (home_gone_streak >= 2) {
                                    verified_top_home_gone = true;
                                    break;
                                }
                            } else {
                                home_gone_streak = 0;
                            }
                        } else {
                            home_gone_streak = 0;
                        }
                        nav::sleep_interruptible(ctx, 1.0);
                    }
                }
            }

            close_residual_ui();
            bool verified_back_home = false;
            if ((return_home_clicked || verified_top_home_gone) && !ctx.should_stop()) {
                // 硬防线：只要仍检测到好友星球顶栏「回家」图标，严禁假报已返回本岛！
                bool still_on_friend_planet = false;
                if (auto chk = ctx.frames->capture(); chk.ok() && !chk.value.empty()) {
                    still_on_friend_planet = find_top_home_button(chk.value.view()).has_value();
                }
                if (!still_on_friend_planet) {
                    if (saw_top_home) {
                        // 顶栏「回家」路径必须硬性实证顶栏「回家」消失且恢复本岛主世界 HUD，
                        // 严禁在超时（卡黑屏加载或确认弹窗）时回落 verify_visual_displacement() 假报成功。
                        if (verified_top_home_gone) {
                            if (has_nav) {
                                (void)nav->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false, /*force=*/true);
                            }
                            verified_back_home = true;
                        }
                    } else if (has_nav) {
                        verified_back_home =
                            nav->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false, /*force=*/true);
                    } else {
                        verified_back_home = verify_visual_displacement();
                    }
                }
            }

            if (verified_back_home && !ctx.should_stop()) {
                if (stick != nullptr && cfg.exit_dock_to_coast) {
                    DockExitToCoastConfig dock_cfg{};
                    dock_cfg.align_camera_behind_spawn = true;
                    dock_cfg.force_turn_180_to_bridge = true;
                    const auto dock_res = navigate_out_of_dock_to_coast(ctx, *stick, dock_cfg);
                    res.exited_dock_to_coast = dock_res.reached_coast;
                    res.dock_exit_side = dock_res.final_side;
                }
                res.recovered = true;
                res.tier_used = 2;
                res.message = res.exited_dock_to_coast
                                  ? "深度脱卡完成（已实证拜访返航本岛、走出码头留足缓冲并抵达海岸线）"
                                  : "深度脱卡完成（已实证拜访并返航至原岛）";
                detail::emit_info(ctx, res.message);
                return res;
            }
            detail::emit_warn(ctx, "深度脱卡未能实证成功返航原岛，拒绝假报恢复以免滞留他人星球");
            res.message = "深度脱卡未能实证返航原岛";
            return res;
        }
        close_residual_ui();
        detail::emit_warn(ctx, "深度脱卡未找到可用星空码/好友拜访入口");
    }

    res.message = "深度脱卡未能生效";
    return res;
}

} // namespace petit
