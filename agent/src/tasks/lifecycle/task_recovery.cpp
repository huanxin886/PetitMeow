#include "petit/task_recovery.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/dialogue_detector.hpp"
#include "petit/food_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "petit/zh_text.hpp"
#include "../task_internal.hpp"
#include "../task_service_bundle.hpp"
#include "recovery_hud_cues.hpp"
#include "recovery_modal_safety.hpp"

namespace petit {

namespace {

using namespace detail::recovery;

struct FrameBlockState {
    std::optional<IncomingCallHit> incoming_call;
    std::optional<FriendSummaryHit> friend_summary;
    std::optional<services::OverlayVerdict> blocking_overlay;
    std::optional<Point> skip_button;
    bool has_photo_mode = false;
    bool has_phone_menu = false;
    bool has_bag_or_panel = false;
    std::optional<Point> panel_close_pt;
    bool has_cream = false;
    bool has_waiting_dots = false;
    std::optional<DialogueHit> dialogue_hit;
    std::vector<Rect> pills;
    bool has_modal = false;
    bool has_broadcast = false;
    bool broadcast_ocr_confirmed = false;
    bool pills_confirmed_blocking = false;
    std::vector<OcrHit> pre_choice_ocr;

    bool is_blocked() const noexcept {
        return incoming_call.has_value() || friend_summary.has_value() || blocking_overlay.has_value() ||
               skip_button.has_value() || has_photo_mode || has_phone_menu || has_bag_or_panel ||
               has_cream || dialogue_hit.has_value() || pills_confirmed_blocking || has_modal || has_broadcast;
    }
};

FrameBlockState inspect_blocking_state(detail::TaskServiceBundle& bundle, const ImageView& fv) {
    TaskContext& ctx = bundle.ctx();
    FrameBlockState st{};
    if (!ctx.mapper || fv.empty()) {
        return st;
    }
    if (is_map_overlay_frame(fv)) {
        st.has_bag_or_panel = true;
        st.panel_close_pt = detail::map_pt_720(*ctx.mapper, 1212.0, 46.0);
        return st;
    }
    if (is_photo_mode_open(fv, *ctx.mapper)) {
        st.has_photo_mode = true;
        return st;
    }

    auto& fp = bundle.reset_frame(fv);
    const auto& sctx = bundle.sctx();
    auto& dlg_svc = bundle.dialogue();
    auto& ov_guard = bundle.overlay();
    const auto& lexicon = perception::default_ui_lexicon();

    // 严格前置不变量：仅在确认主世界空闲工具栏已消失（!pre_idle_hud）时，才执行暗幕白字/暖白模态预检并开启 check_blocking_overlays；
    // 工具栏清晰在屏的常规挂机帧零预检、零阻断 OCR、零干扰。
    const bool pre_idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
    const bool dimmed_reward_cue =
        !pre_idle_hud && services::detect_dimmed_reward_overlay_cue_fast(fv, *ctx.mapper);
    const bool center_modal_cue =
        !pre_idle_hud && services::detect_center_modal_cue_fast(fv, *ctx.mapper);
    services::OverlayEvalOptions social_opts{};
    social_opts.check_network_modal = false;
    social_opts.check_blocking_overlays = (ctx.ocr != nullptr) && !pre_idle_hud && (dimmed_reward_cue || center_modal_cue);
    social_opts.check_incoming_call = true;
    social_opts.check_friend_summary = (ctx.ocr != nullptr);
    const services::GuardPolicy social_policy = services::GuardPolicy::standard();
    const double now_s = ctx.clock != nullptr ? ctx.clock->now_s() : 0.0;
    const services::OverlayVerdict social_v = ov_guard.evaluate_overlay(fp, sctx, social_policy, now_s, social_opts);
    if (const auto& ov = fp.cached_overlay(); ov.has_value()) {
        if (ov->incoming_call_detected) {
            IncomingCallHit call_hit{};
            call_hit.hangup = ov->incoming_call_hangup;
            call_hit.answer = ov->incoming_call_answer;
            st.incoming_call = call_hit;
        }
        if (social_v.kind == services::OverlayKind::FriendSummary) {
            FriendSummaryHit fhit{};
            fhit.close_pt = social_v.action_pt;
            fhit.score = ov->friend_summary_score;
            st.friend_summary = fhit;
        }
    }
    if (social_v.detected() &&
        social_v.kind != services::OverlayKind::FriendSummary &&
        social_v.kind != services::OverlayKind::IncomingCall &&
        social_v.kind != services::OverlayKind::NetworkDisconnect) {
        st.blocking_overlay = social_v;
    }
    if (has_phone_menu_visual_cue(fv, *ctx.mapper)) {
        st.has_phone_menu = detail::is_phone_menu_open(ctx, fv);
    }

    // 复用会话级 DialogueService 与共享 FramePerception 单帧只算 1 次对话视觉特征，保留跨帧防回弹/暗色播报熔断状态。
    const auto& dp = dlg_svc.perceive(fp, sctx);
    const bool raw_cream = dp.has_cream_bubble;
    st.dialogue_hit = dlg_svc.last_dialogue_hit();
    st.pills = dp.choice_pills;
    st.has_waiting_dots = (ctx.dialogue != nullptr) && dlg_svc.last_waiting_dots();
    const bool idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
    const bool raw_modal =
        !idle_hud && (is_text_input_modal_open(fv, *ctx.mapper) || detect_center_prompt_modal(fv, *ctx.mapper));
    // 冬季雪地/浅色广场在未手持钓竿（idle_hud=false）时，纯视觉奶油底色、暖白弹窗、右侧大块浅色面板
    // 均可误触发；惰性校验主世界右上角 HUD（复用 ui_lexicon TopRightHud，经 TopRightHudBlocking 过滤且排除易与背包标题混淆的“背包”）。
    bool main_world_checked = idle_hud;
    bool main_world_hud = idle_hud;
    auto ensure_main_world_hud = [&]() -> bool {
        if (!main_world_checked) {
            main_world_checked = true;
            if (sctx.ocr.valid()) {
                const auto tr_res = fp.get_ocr_roi(sctx.ocr, ctx.mapper->roi("top_right_hud"));
                if (tr_res.ok()) {
                    const auto tr_texts = perception::extract_ocr_texts(tr_res.value);
                    if (!lexicon.has_top_right_hud_blocking_in_any_box(tr_texts)) {
                        auto matches_any = [&](perception::LexiconCategory cat, bool skip_bag) -> bool {
                            for (const auto& kw : lexicon.keywords(cat)) {
                                if (kw.empty() || (skip_bag && kw == "背包")) continue;
                                for (const auto& h : tr_res.value) {
                                    if (normalize_zh_ocr(h.text).find(kw) != std::string::npos) {
                                        return true;
                                    }
                                }
                            }
                            return false;
                        };
                        if (matches_any(perception::LexiconCategory::TopRightHud, /*skip_bag=*/true) ||
                            matches_any(perception::LexiconCategory::TopRightHudSeasonal, /*skip_bag=*/false)) {
                            main_world_hud = true;
                        }
                    }
                }
            }
        }
        return main_world_hud;
    };
    if ((raw_cream && !st.dialogue_hit.has_value()) || raw_modal) {
        (void)ensure_main_world_hud();
    }
    st.has_cream = raw_cream && (!main_world_hud || st.dialogue_hit.has_value());
    st.has_modal = raw_modal && !main_world_hud;
    const bool has_dark_bcast =
        !raw_cream ? dp.has_dark_broadcast
                   : (!st.has_cream && DialogueDetector::has_dark_broadcast_box(fv, *ctx.mapper));
    if (has_dark_bcast) {
        const bool ocr_broadcast = has_broadcast_ocr_keyword(ctx, fv);
        // 若主世界空闲 HUD 仍清晰可见，仅在 OCR 佐证播报关键词时才认定为暗色播报框，避免夜间深色场景误报。
        if (ocr_broadcast || !ensure_main_world_hud()) {
            st.has_broadcast = true;
            st.broadcast_ocr_confirmed = ocr_broadcast;
        }
    }

    // 误开背包/右侧面板及角落引导「跳过」按钮检测（仅非空闲 HUD 且像素预门控命中时才进模板/OCR 精检，零正常热路径开销）。
    // 注意：全屏羊皮纸风格大地图/背包/活动面板本身会命中 raw_cream，因此这里用 !st.dialogue_hit.has_value() 而非 !st.has_cream。
    if (!idle_hud && !st.has_phone_menu && !st.dialogue_hit.has_value() && !st.incoming_call.has_value()) {
        const RightPanelCue panel_cue = scan_right_panel_cue(fv, *ctx.mapper);
        if (panel_cue.big_panel || panel_cue.modal_x || raw_cream || raw_modal) {
            if (!panel_cue.big_panel || !panel_cue.close_pt.has_value()) {
                st.skip_button = find_corner_skip_button(ctx, fv);
            }
        }
        if (panel_cue.big_panel || panel_cue.modal_x) {
            // 最先做便宜的像素直判：面板帧上模板恒不命中、OCR 又贵，这条能直接省掉整段 OCR。
            // 大块米白面板 + 已定位到 × 本身就是充分证据：面板帧上 close_x.png 模板恒不命中
            // （真机 × 是裸深棕笔画，模板是深色底板 + 白 ×），OCR 也可能未就绪，
            // 少了这条兜底就只剩「看着角色卡死到任务超时」。
            if (!st.has_bag_or_panel && panel_cue.big_panel && panel_cue.close_pt.has_value()) {
                st.has_bag_or_panel = true;
                st.panel_close_pt = *panel_cue.close_pt;
            }
            if (!st.has_bag_or_panel && ctx.vision != nullptr) {
                if (const auto cx = ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.80); cx.has_value()) {
                    st.has_bag_or_panel = true;
                    st.panel_close_pt = *cx;
                }
            }
            if (!st.has_bag_or_panel && ctx.ocr != nullptr && !ensure_main_world_hud()) {
                auto check_panel_ocr = [&](const Rect& roi) -> bool {
                    const auto hits = detail::ocr_roi(ctx, fv, roi);
                    if (hits.empty()) return false;
                    std::vector<std::string> texts;
                    texts.reserve(hits.size());
                    for (const auto& h : hits) {
                        if (!h.text.empty()) texts.push_back(h.text);
                    }
                    // 复用 ui_lexicon 面板关闭禁词表（已排除「消耗」避免误杀「消耗品」，并涵盖退游与账号登出/注销词）。
                    if (lexicon.has_panel_close_forbid(texts)) {
                        return false;
                    }
                    return detail::find_ocr_any(hits, {"背包", "消耗品", "装备", "图鉴", "仓库",
                                                       "区域负荷", "区域负荷显示", "点击地图", "星海坐标", "星球地图",
                                                       "友邻", "设施", "飞件箱", "日常飞件", "系统飞件"})
                        .has_value();
                };
                const Rect right_top_roi = detail::map_720(*ctx.mapper, 680.0, 15.0, 540.0, 240.0);
                const Rect left_top_roi = detail::map_720(*ctx.mapper, 60.0, 15.0, 320.0, 110.0);
                const Rect left_bot_roi = detail::map_720(*ctx.mapper, 20.0, 580.0, 420.0, 130.0);
                if (check_panel_ocr(right_top_roi) ||
                    (!ctx.should_stop() && check_panel_ocr(left_top_roi)) ||
                    (!ctx.should_stop() && panel_cue.modal_x && check_panel_ocr(left_bot_roi))) {
                    st.has_bag_or_panel = true;
                    st.panel_close_pt =
                        panel_cue.close_pt.value_or(detail::map_pt_720(*ctx.mapper, 1212.0, 54.0));
                }
            }
        }
    }

    if (st.has_cream || st.dialogue_hit.has_value()) {
        st.pills_confirmed_blocking = !st.pills.empty();
    } else if (!st.pills.empty()) {
        // 无奶油气泡（纯 [pills ]）时绝不允许任何关键词短路绕过 ensure_main_world_hud()：
        // 1) 主世界右上角 HUD 可见 -> 直接否决；
        // 2) 剔除落在右上 HUD / 右下动作钮 / 中心吐司带的框后，仅 OCR 胶囊自身包围盒；
        // 3) 命中大世界交互词（「对话」「交谈」「拾取」等）直接放行；仅在明确识出显式安全退出词时确认阻塞。
        if (!ensure_main_world_hud()) {
            std::vector<Rect> safe_pills;
            safe_pills.reserve(st.pills.size());
            for (const Rect& pill : st.pills) {
                if (!is_rect_in_excluded_hud_action_or_toast(pill, *ctx.mapper)) {
                    safe_pills.push_back(pill);
                }
            }
            st.pills = std::move(safe_pills);
            if (!st.pills.empty() && ctx.ocr != nullptr) {
                st.pre_choice_ocr = collect_pill_only_ocr_hits(ctx, fv, st.pills);
                bool saw_world_interact = false;
                bool saw_explicit_exit = false;
                for (const auto& h : st.pre_choice_ocr) {
                    if (is_world_interact_text(h.text)) {
                        saw_world_interact = true;
                        break;
                    }
                    if (!is_system_toast_text(h.text) && !is_choice_noise_text(h.text) &&
                        !is_danger_choice_text(h.text) && !is_game_exit_button_text(h.text) &&
                        is_explicit_exit_text(h.text)) {
                        saw_explicit_exit = true;
                    }
                }
                if (!saw_world_interact && saw_explicit_exit) {
                    st.pills_confirmed_blocking = true;
                }
            }
        }
    }

    return st;
}

} // namespace

DialogueRecoveryResult recover_from_accidental_dialogue(TaskContext& ctx,
                                                        VirtualJoystick* stick,
                                                        double max_wait_s,
                                                        bool relock_pitch_after,
                                                        const ImageView* initial_frame) {
    PETIT_OP_SPAN(common::OpCategory::Dialogue, "dialogue_recovery");
    DialogueRecoveryResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        res.recovered = !ctx.should_stop();
        return res;
    }

    Image owned_first;
    ImageView first_view{};
    if (initial_frame != nullptr && !initial_frame->empty()) {
        first_view = *initial_frame;
    } else {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return res;
        }
        owned_first = std::move(cap.value);
        first_view = owned_first.view();
    }

    detail::TaskServiceBundle bundle(ctx);
    services::GuardPolicy rec_policy = services::GuardPolicy::standard();
    rec_policy.release_joystick_before_act = false;
    rec_policy.pause_on_dialogue_choice = false;
    rec_policy.tap_while_typing = true;

    FrameBlockState st = inspect_blocking_state(bundle, first_view);
    if (!st.is_blocked()) {
        res.was_blocked = false;
        res.recovered = true;
        return res;
    }

    res.was_blocked = true;
    res.recovered = false;
    if (stick != nullptr) {
        stick->release_all();
    } else {
        ctx.touch->release_all();
    }
    detail::emit_warn(ctx,
                      "检测到误触发对话/弹窗/来电/残留手机菜单，启动全局自愈退出……[" +
                          std::string(st.has_cream ? "cream " : "") +
                          (st.dialogue_hit.has_value() ? "dlg " : "") +
                          (st.has_modal ? "modal " : "") +
                          (st.pills_confirmed_blocking ? "pills " : "") +
                          (st.has_broadcast ? "bcast " : "") +
                          (st.has_photo_mode ? "photo " : "") +
                          (st.has_phone_menu ? "phone " : "") +
                          (st.has_bag_or_panel ? "panel " : "") +
                          (st.skip_button.has_value() ? "skip " : "") +
                          (st.incoming_call.has_value() ? "call " : "") +
                          (st.friend_summary.has_value() ? "friend " : "") + "]");

    const double deadline = ctx.clock->now_s() + std::clamp(max_wait_s, 0.5, 30.0);
    // 安全底部居中推进点（避开右侧 cast_button (1044..1228,454..638) 与左侧摇杆）。
    const Point advance_pt = ctx.mapper->has_point("dialogue_continue")
                                 ? ctx.mapper->point("dialogue_continue")
                                 : detail::map_pt_720(*ctx.mapper, 640.0, 620.0);
    // 手机应用菜单左上外侧黑色圆底关闭钮（1280x720 实测 (83, 71)）与右上背包/面板关闭钮 (1212, 54)。
    const Point phone_close_pt = detail::map_pt_720(*ctx.mapper, 83.0, 71.0);
    const Point photo_exit_pt = photo_mode_exit_point(*ctx.mapper);
    const Point right_panel_close_pt = detail::map_pt_720(*ctx.mapper, 1212.0, 54.0);
    const Rect modal_btns_roi = detail::map_720(*ctx.mapper, 360.0, 400.0, 560.0, 150.0);

    int absent_streak = 0;
    int photo_exit_clicks = 0;
    int phone_menu_clicks = 0;
    int panel_close_clicks = 0;
    int modal_unrecognized_retries = 0;
    int pure_visual_cream_clicks = 0;
    bool used_initial = false;

    for (int iter = 0; iter < 40 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++iter) {
        Image cur_buf;
        ImageView fv{};
        if (!used_initial) {
            used_initial = true;
            fv = first_view;
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                break;
            }
            cur_buf = std::move(cap.value);
            fv = cur_buf.view();
            st = inspect_blocking_state(bundle, fv);
        }

        // 0) 最高优安全前置隔离：只要存在暖白居中模态框或中心弹窗视觉线索，先排除顶号/风控/支付/纯退出/断线弹窗，
        //    命中任意阻断项立即零点击交由风险熔断停机或断线守卫，杜绝后续任意分支误点「退出游戏」或兜底点。
        if (st.has_modal || detect_center_modal_visual_cue(fv, *ctx.mapper)) {
            const auto safety = evaluate_modal_safety_before_click(ctx, fv, stick, {});
            if (safety != ModalSafetyVerdict::Safe) {
                PETIT_DBG_LOG(ctx, "[RECOVERY] modal_safety_abort verdict=" +
                                       std::to_string(static_cast<int>(safety)) +
                                       " iter=" + std::to_string(iter));
                res.was_blocked = false;
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
        }

        // a) 友邻来电 -> 立即挂断。
        if (st.incoming_call.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.incoming_call->hangup.x, st.incoming_call->hangup.y);
            ++res.actions_taken;
            PETIT_DBG_LOG(ctx, "[RECOVERY] hangup_call pt=(" + std::to_string(st.incoming_call->hangup.x) +
                                   "," + std::to_string(st.incoming_call->hangup.y) + ") iter=" +
                                   std::to_string(iter));
            ctx.clock->sleep_s(0.28);
            continue;
        }

        // a2) 「好友互动总结」模态弹窗 -> 直接点动态定位的右上角关闭 X 退出（绝不发 Back 键）。
        if (st.friend_summary.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.friend_summary->close_pt.x, st.friend_summary->close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到「好友互动总结」弹窗遮挡画面，已点击关闭 X (" +
                                       std::to_string(st.friend_summary->close_pt.x) + "," +
                                       std::to_string(st.friend_summary->close_pt.y) + ")");
            ctx.clock->sleep_s(0.55);
            continue;
        }

        // a2b) 月卡/季卡每日福利、免费通行证、领奖/获得物品、教学等安全阻断弹窗 -> 委托 L2 OverlayGuard 领取清场。
        if (st.blocking_overlay.has_value()) {
            absent_streak = 0;
            if (!st.blocking_overlay->safe_to_act) {
                detail::emit_warn(ctx, "检测到含风险/付费/退出词的阻断弹窗，严禁点击并安全中止恢复");
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
            const auto ov_h = bundle.overlay().handle_overlay(
                bundle.sctx(), bundle.fp(), *st.blocking_overlay, rec_policy);
            if (ov_h.blocked_unsafe) {
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
            if (ov_h.handled) {
                ++res.actions_taken;
                detail::emit_info(ctx, std::string("检测到遮挡奖励/月卡弹窗（") +
                                           std::string(services::overlay_kind_to_string(st.blocking_overlay->kind)) +
                                           "），已自动领取/关闭并恢复任务");
                continue;
            }
            ctx.clock->sleep_s(0.35);
            continue;
        }

        // a3) 引导/赛季遮罩角落「跳过」按钮（如沐雪季引导页右下角「跳过」）-> 直接点击跳过。
        if (st.skip_button.has_value()) {
            absent_streak = 0;
            (void)ctx.touch->click(st.skip_button->x, st.skip_button->y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到引导/赛季遮罩「跳过」按钮，已点击跳过 (" +
                                       std::to_string(st.skip_button->x) + "," +
                                       std::to_string(st.skip_button->y) + ")");
            ctx.clock->sleep_s(0.55);
            continue;
        }

        // a4) 误入「拍照模式」-> 点击右上角退出门钮 (1228, 38)（最多 3 次）退回主世界。
        if (st.has_photo_mode) {
            absent_streak = 0;
            if (photo_exit_clicks >= 3) {
                detail::emit_warn(ctx, "拍照模式点击退出门钮已达上限（3 次），停止重试");
                break;
            }
            ++photo_exit_clicks;
            (void)ctx.touch->click(photo_exit_pt.x, photo_exit_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到误入拍照模式，已点击右上退出门钮 (" +
                                       std::to_string(photo_exit_pt.x) + "," +
                                       std::to_string(photo_exit_pt.y) + ") 退回主世界（第 " +
                                       std::to_string(photo_exit_clicks) + " 次）");
            ctx.clock->sleep_s(0.48);
            continue;
        }

        // b) 误停留/残留手机应用菜单页面 -> 点击左上外侧关闭钮 (83, 71)（最多 2 次）退回主世界，
        //    并轮询等待 0.8~1.1s 滑出动画结束，杜绝在滑出过渡帧二次点击 (83,71) 把刚关掉的手机重新点开。
        if (st.has_phone_menu) {
            absent_streak = 0;
            if (phone_menu_clicks >= 2) {
                detail::emit_warn(ctx, "残留手机应用菜单点击关闭已达上限（2 次），停止重试");
                break;
            }
            ++phone_menu_clicks;
            (void)ctx.touch->click(phone_close_pt.x, phone_close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到残留手机应用菜单页面，已点击关闭钮 (83,71) 退回主世界（第 " +
                                       std::to_string(phone_menu_clicks) + " 次）");
            for (int poll = 0; poll < 4 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++poll) {
                ctx.clock->sleep_s(0.28);
                auto pc = ctx.frames->capture();
                if (!pc.ok() || pc.value.empty()) {
                    break;
                }
                if (!has_phone_menu_visual_cue(pc.value.view(), *ctx.mapper) ||
                    !detail::is_phone_menu_open(ctx, pc.value.view())) {
                    break;
                }
            }
            continue;
        }

        // c) 误开背包/右侧面板 -> 点击右上角关闭 × (1212, 54)（最多 2 次上限防误点）退回主世界。
        if (st.has_bag_or_panel) {
            absent_streak = 0;
            if (panel_close_clicks >= 2) {
                detail::emit_warn(ctx, "误开背包/右侧面板点击关闭 × 已达上限（2 次），停止重试");
                break;
            }
            ++panel_close_clicks;
            const Point close_pt = st.panel_close_pt.value_or(right_panel_close_pt);
            (void)ctx.touch->click(close_pt.x, close_pt.y);
            ++res.actions_taken;
            detail::emit_info(ctx, "检测到误开背包/右侧面板，已点击右上关闭 × (" +
                                       std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) +
                                       ") 退回主世界（第 " + std::to_string(panel_close_clicks) + " 次）");
            ctx.clock->sleep_s(0.42);
            continue;
        }

        // d) 暖白模态弹窗（文本输入/救援确认弹窗）-> 先核验排除顶号/风控/支付/退游弹窗，再优先 OCR 点「取消」。
        if (st.has_modal) {
            absent_streak = 0;
            auto modal_hits = detail::ocr_roi(ctx, fv, modal_btns_roi);
            if (ctx.should_stop()) break;
            if (modal_hits.empty()) {
                modal_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_dialog"));
                if (ctx.should_stop()) break;
            }
            if (evaluate_modal_safety_before_click(ctx, fv, stick, modal_hits) != ModalSafetyVerdict::Safe) {
                res.was_blocked = false;
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
            std::optional<OcrHit> cancel_hit;
            bool saw_game_exit = false;
            for (const auto& h : modal_hits) {
                if (is_game_exit_button_text(h.text)) {
                    saw_game_exit = true;
                    cancel_hit.reset();
                    break;
                }
                if (is_explicit_exit_text(h.text)) {
                    cancel_hit = h;
                    if (compact_ws(h.text).find("取消") != std::string::npos) {
                        break;
                    }
                }
            }
            if (saw_game_exit) {
                res.was_blocked = false;
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
            if (cancel_hit.has_value() && !cancel_hit->box.empty()) {
                modal_unrecognized_retries = 0;
                if (ctx.should_stop()) break;
                const Point pt = cancel_hit->box.center();
                if (ctx.touch->click(pt.x, pt.y)) {
                    ++res.actions_taken;
                }
            } else if (modal_unrecognized_retries < 1) {
                // 仅允许零点击等待 1 帧重检以容忍模态弹出过渡态，严禁对未知暖白模态盲点固定兜底坐标。
                ++modal_unrecognized_retries;
                ctx.clock->sleep_s(0.35);
                continue;
            } else {
                detail::emit_warn(ctx, "暖白弹窗无 OCR 结果或缺少明确取消按钮，严禁盲点兜底坐标，安全退出自愈");
                res.recovered = false;
                break;
            }
            ctx.clock->sleep_s(0.38);
            continue;
        }

        // c2) 选项胶囊 / 对话分支（包含「呼叫救援/取消」与无退出词纯剧情分支）。
        const bool has_choice_stage =
            st.pills_confirmed_blocking ||
            (st.dialogue_hit.has_value() && st.dialogue_hit->kind == DialogueKind::Choice);
        if (has_choice_stage) {
            absent_streak = 0;
            const std::vector<Rect>& cand_pills =
                (st.dialogue_hit.has_value() && !st.dialogue_hit->choice_boxes.empty())
                    ? st.dialogue_hit->choice_boxes
                    : st.pills;
            const bool allow_non_exit = st.has_cream || st.dialogue_hit.has_value();
            std::vector<OcrHit> choice_hits =
                !st.pre_choice_ocr.empty()
                    ? st.pre_choice_ocr
                    : (allow_non_exit ? collect_choice_ocr_hits(ctx, fv, cand_pills)
                                      : collect_pill_only_ocr_hits(ctx, fv, cand_pills));
            if (ctx.should_stop()) break;

            bool used_exit = false;
            if (const auto pt = pick_safe_choice_click_point(choice_hits, cand_pills, allow_non_exit, &used_exit);
                pt.has_value()) {
                (void)ctx.touch->click(pt->x, pt->y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.38);
            } else if (allow_non_exit) {
                (void)ctx.touch->click(advance_pt.x, advance_pt.y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.32);
            } else {
                // 纯 [pills ] 无显式退出词时零点击立即中止，杜绝盲点或空等。
                break;
            }
            continue;
        }

        // d2) 奶油对话气泡（可能附带无视觉框的文字选项，先 OCR 选项区，否则检测等待三点或点击推进）。
        if (st.has_cream || st.dialogue_hit.has_value()) {
            absent_streak = 0;
            if (ctx.ocr != nullptr) {
                Rect choice_roi = ctx.mapper->roi("dialogue_choice");
                // 奶油气泡可见时将无框选项扫描区下界裁剪至 720p y<=460（位于实机气泡顶部 y=468 上方），
                // 彻底避免鹊可播报等奶油气泡正文（如 y=524/546）落入 dialogue_choice 被误当分支选项点击。
                const int cream_choice_bottom =
                    st.has_cream ? detail::map_pt_720(*ctx.mapper, 0.0, 460.0).y : choice_roi.bottom();
                if (st.has_cream && choice_roi.bottom() > cream_choice_bottom) {
                    choice_roi.h = std::max(0, cream_choice_bottom - choice_roi.y);
                }
                if (!choice_roi.empty()) {
                    const auto raw_choice_hits = detail::ocr_roi(ctx, fv, choice_roi);
                    if (ctx.should_stop()) break;
                    std::vector<OcrHit> choice_hits;
                    choice_hits.reserve(raw_choice_hits.size());
                    for (const auto& h : raw_choice_hits) {
                        if (st.has_cream && !h.box.empty() && h.box.center().y > cream_choice_bottom) {
                            continue;
                        }
                        choice_hits.push_back(h);
                    }
                    if (!choice_hits.empty()) {
                        if (const auto pt =
                                pick_safe_choice_click_point(choice_hits, {}, /*allow_non_exit_fallback=*/true, nullptr);
                            pt.has_value()) {
                            (void)ctx.touch->click(pt->x, pt->y);
                            ++res.actions_taken;
                            ctx.clock->sleep_s(0.38);
                            continue;
                        }
                    }
                }
            }
            if (st.has_waiting_dots) {
                ctx.clock->sleep_s(0.30);
            } else {
                if (!st.dialogue_hit.has_value()) {
                    if (pure_visual_cream_clicks >= 3 && !has_broadcast_ocr_keyword(ctx, fv)) {
                        detail::emit_warn(ctx, "纯视觉奶油底色无对话模板命中且点击已达上限（3 次），触发防误报熔断退出");
                        break;
                    }
                    if (pure_visual_cream_clicks < 3) {
                        ++pure_visual_cream_clicks;
                    }
                } else {
                    pure_visual_cream_clicks = 0;
                }
                (void)ctx.touch->click(advance_pt.x, advance_pt.y);
                ++res.actions_taken;
                ctx.clock->sleep_s(0.32);
            }
            continue;
        }

        // e) 底部暗色「每日星光播报」框 -> 委托会话级 DialogueService 统一推进与 <=3 次/帧差 >=2.0 熔断保护。
        if (st.has_broadcast) {
            absent_streak = 0;
            if (!st.broadcast_ocr_confirmed) {
                const auto adv = bundle.dialogue().advance(bundle.sctx(), bundle.fp(), rec_policy);
                if (adv.verdict.status == services::DialogueStatus::DarkBroadcastTripped) {
                    detail::emit_warn(ctx, "纯视觉暗色播报框点击无变化或达上限（" +
                                               std::to_string(adv.verdict.dark_broadcast_clicks) +
                                               " 次），触发防误报熔断退出");
                    break;
                }
                if (adv.acted) {
                    ++res.actions_taken;
                    ctx.clock->sleep_s(0.35);
                    continue;
                }
                break;
            }
            bundle.dialogue().reset();
            (void)ctx.touch->click(advance_pt.x, advance_pt.y);
            ++res.actions_taken;
            ctx.clock->sleep_s(0.35);
            continue;
        }

        // f) 确认已恢复正常态：空闲 HUD 恢复立即退出，否则复用会话级 OverlayGuard 清理遮挡，连续 2 帧清场即退出。
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
            res.recovered = true;
            break;
        }
        if (ctx.ocr != nullptr) {
            services::OverlayEvalOptions ov_opts{};
            ov_opts.check_network_modal = false;
            ov_opts.check_incoming_call = false;
            ov_opts.check_blocking_overlays = true;
            ov_opts.check_friend_summary = true;
            const auto ov_v = bundle.overlay().evaluate_overlay(
                bundle.fp(), bundle.sctx(), rec_policy, ctx.clock->now_s(), ov_opts);
            if (ov_v.detected() && !ov_v.safe_to_act) {
                res.recovered = false;
                res.unsafe_blocked = true;
                break;
            }
            if (ov_v.detected() && ov_v.safe_to_act) {
                const auto ov_h = bundle.overlay().handle_overlay(
                    bundle.sctx(), bundle.fp(), ov_v, rec_policy);
                if (ov_h.blocked_unsafe) {
                    res.recovered = false;
                    res.unsafe_blocked = true;
                    break;
                }
                if (ov_h.handled && (ov_h.cleared || ctx.should_stop())) {
                    absent_streak = 0;
                    ++res.actions_taken;
                    continue;
                }
            }
        }
        if (++absent_streak >= 2) {
            res.recovered = true;
            break;
        }
        ctx.clock->sleep_s(0.20);
    }

    if (res.recovered && stick != nullptr && relock_pitch_after && !ctx.should_stop()) {
        res.relocked_pitch = lock_top_down_pitch(ctx, *stick);
    }
    if (res.recovered) {
        detail::emit_info(ctx, "误触发对话/弹窗自愈成功（操作 " + std::to_string(res.actions_taken) +
                                   " 次" + (res.relocked_pitch ? "，已重锁俯视角" : "") + "）");
    } else {
        detail::emit_warn(ctx, "误触发对话/弹窗自愈超时或中断");
    }
    return res;
}

} // namespace petit
