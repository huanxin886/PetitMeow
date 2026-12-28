#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/io/atomic_file.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/json_lite.hpp"
#include "petit/task_recovery.hpp"
#include "petit/touch_guard.hpp"
#include "petit/zh_text.hpp"
#include "recovery_hud_cues.hpp"
#include "recovery_modal_safety.hpp"

namespace petit {
namespace {

std::vector<OcrHit> cached_ocr_roi(TaskContext& ctx,
                                   const services::ServiceContext& sctx,
                                   perception::FramePerception& fp,
                                   const ImageView& fv,
                                   const Rect& roi) {
    if (ctx.should_stop() || !sctx.ocr.valid() || fv.empty() || roi.empty()) {
        return {};
    }
    auto res = fp.get_ocr_roi(sctx.ocr, roi);
    if (res.ok()) {
        return std::move(res.value);
    }
    const Rect clamped = roi.clamped(fv.width(), fv.height());
    return (!clamped.empty() && ctx.ocr != nullptr) ? ctx.ocr->recognize(fv, clamped) : std::vector<OcrHit>{};
}

// 零 OCR 极速统一 25 类 HUD 模型门控（< 1.2ms）：
// - 正向：同时命中左上手机 + 右上背包 + 右下大世界动作键且无关闭 X，可靠确认「真正进入大世界可操作状态」；
// - 负向：右上角命中高置信 UiCloseBtn 且无背包，直接否决「假空闲 HUD」（弹窗/子页透出背景文字）。
struct StartWorldMlGate {
    bool has_phone = false;
    bool has_backpack = false;
    bool has_world_action = false;
    std::optional<Point> close_x{};

    [[nodiscard]] bool has_blocking_close_x() const noexcept {
        return close_x.has_value() && !has_backpack;
    }

    [[nodiscard]] bool is_strong_world_hud() const noexcept {
        return has_phone && has_backpack && has_world_action && !has_blocking_close_x();
    }
};

StartWorldMlGate evaluate_start_world_ml_gate(const ImageView& fv, const CoordMapper& mapper) noexcept {
    StartWorldMlGate out{};
    if (fv.empty() || fv.channels() < 3 || fv.width() < 320 || fv.height() < 240) {
        return out;
    }
    const auto phone = HudIconTinyClassifier::classify_slot(fv, mapper, HudIconSlot::TopPhone);
    const auto bag = HudIconTinyClassifier::classify_slot(fv, mapper, HudIconSlot::TopBackpack);
    out.has_phone = phone.has_value() && phone->is(HudIconClass::TopPhone, 0.78f);
    out.has_backpack = bag.has_value() && bag->is(HudIconClass::TopBackpack, 0.78f);

    if (!out.has_backpack) {
        if (bag.has_value() && bag->is(HudIconClass::UiCloseBtn, 0.78f)) {
            const Rect r = HudIconTinyClassifier::slot_roi(fv, mapper, HudIconSlot::TopBackpack);
            out.close_x = r.center();
        } else {
            out.close_x = HudIconTinyClassifier::scan_top_bar_icon(fv, mapper, HudIconClass::UiCloseBtn, 0.80f);
        }
    }

    const HudFishingSnapshot snap = HudIconTinyClassifier::probe_fishing_hud(fv, mapper);
    const bool has_tool_or_hand =
        snap.valid && snap.cast.confidence >= 0.75f &&
        (snap.cast.label == HudIconClass::RodCastNormal || snap.cast.label == HudIconClass::TongsBtn ||
         snap.cast.label == HudIconClass::AxeBtn || snap.cast.label == HudIconClass::NetBtn ||
         snap.cast.label == HudIconClass::ShovelBtn || snap.cast.label == HudIconClass::WateringBtn ||
         snap.cast.label == HudIconClass::TerrainBtn || snap.cast.label == HudIconClass::HandInteract);
    out.has_world_action = snap.is_idle_world_hud(0.75f) || snap.is_idle_rod_equipped(0.75f) || has_tool_or_hand;
    return out;
}

// 复用单帧 FramePerception 检测左侧常驻备忘/追踪栏正例（优先消费 phone_apps 缓存实现零额外 OCR）。
std::optional<std::string> find_left_tracker_hud_label(TaskContext& ctx,
                                                       const services::ServiceContext& sctx,
                                                       perception::FramePerception& fp,
                                                       const ImageView& fv,
                                                       bool allow_edge_fallback) {
    if (!ctx.mapper || !sctx.ocr.valid() || fv.empty() || ctx.should_stop()) {
        return std::nullopt;
    }
    const auto& lexicon = perception::default_ui_lexicon();
    const double sc = std::max(0.25, ctx.mapper->scale());

    auto match_hits = [&](const std::vector<OcrHit>& hits, int left_clip_max_x) -> std::optional<std::string> {
        if (hits.empty()) {
            return std::nullopt;
        }
        const auto texts = perception::extract_ocr_texts(hits);
        if (lexicon.has_top_right_hud_blocking_in_any_box(texts)) {
            return std::nullopt;
        }
        if (const auto m = lexicon.find_first_match(texts, perception::LexiconCategory::PhoneMenuTrackerExclude);
            m.has_value()) {
            return std::string(*m);
        }
        for (const auto& h : hits) {
            if (h.text.empty()) continue;
            if ((h.box.empty() || h.box.x <= left_clip_max_x) &&
                normalize_zh_ocr(h.text).find("备忘录") != std::string::npos) {
                return std::string("备忘录");
            }
        }
        return std::nullopt;
    };

    const Rect apps_roi = ctx.mapper->roi("phone_apps");
    const int left_clip_max_x = apps_roi.x + std::max(8, static_cast<int>(std::lround(18.0 * sc)));
    const auto apps_hits = cached_ocr_roi(ctx, sctx, fp, fv, apps_roi);
    if (ctx.should_stop()) {
        return std::nullopt;
    }
    if (auto hit = match_hits(apps_hits, left_clip_max_x); hit.has_value()) {
        return hit;
    }
    if (!allow_edge_fallback) {
        return std::nullopt;
    }
    const Rect left_tracker_roi = ctx.mapper->map_roi({Anchor::TopLeft, 8.0, 130.0, 220.0, 180.0});
    const auto edge_hits = cached_ocr_roi(ctx, sctx, fp, fv, left_tracker_roi);
    if (ctx.should_stop()) {
        return std::nullopt;
    }
    return match_hits(edge_hits, left_tracker_roi.right());
}

// 检测好友星球顶中「回家」OCR 正例（TopCenter 锚定适配超宽与窄屏，排除覆盖阻挡词）。
bool has_top_center_home_ocr(TaskContext& ctx,
                             const services::ServiceContext& sctx,
                             perception::FramePerception& fp,
                             const ImageView& fv) {
    if (!ctx.mapper || !sctx.ocr.valid() || fv.empty() || ctx.should_stop()) {
        return false;
    }
    const Rect home_roi = ctx.mapper->map_roi({Anchor::TopCenter, -90.0, 10.0, 240.0, 95.0});
    const auto home_hits = cached_ocr_roi(ctx, sctx, fp, fv, home_roi);
    if (home_hits.empty() || ctx.should_stop()) {
        return false;
    }
    const auto& lexicon = perception::default_ui_lexicon();
    const auto texts = perception::extract_ocr_texts(home_hits);
    if (lexicon.has_top_right_hud_blocking_in_any_box(texts)) {
        return false;
    }
    for (const auto& t : texts) {
        if (normalize_zh_ocr(t).find("回家") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::optional<std::string> detect_ocr_main_hud(TaskContext& ctx,
                                               const services::ServiceContext& sctx,
                                               perception::FramePerception& fp,
                                               const ImageView& fv,
                                               const common::SplashFrameStats& stats,
                                               bool phone_already_verified_closed = false) {
    if (ctx.should_stop() || !ctx.mapper || fv.empty()) {
        return std::nullopt;
    }
    // 手机菜单展开态不是干净的主世界 HUD，先排除防探针误放行。
    if (!phone_already_verified_closed &&
        (services::PhoneMenuService::is_phone_menu_open(sctx, fp) || ctx.should_stop())) {
        return std::nullopt;
    }
    const auto& lexicon = perception::default_ui_lexicon();
    const auto tr = cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("top_right_hud"));
    if (ctx.should_stop()) {
        return std::nullopt;
    }
    const auto tr_texts = perception::extract_ocr_texts(tr);
    if (lexicon.has_top_right_hud_blocking_in_any_box(tr_texts)) {
        return std::nullopt;
    }
    if (const auto label = lexicon.find_first_top_right_hud_match(tr_texts); label.has_value()) {
        return "右上角主界面(" + std::string(*label) + ")";
    }

    // 主世界展开右侧工具栏抽屉时会遮挡 top_right_hud 与右下角鱼竿图标，
    // 复用 ui_lexicon 工具抽屉词表至少命中 2 个不同工具词防背包/商店/图鉴单字误判。
    const Rect tool_drawer_roi = ctx.mapper->map_roi({Anchor::TopRight, -380.0, 20.0, 380.0, 680.0});
    const auto tool_hits = cached_ocr_roi(ctx, sctx, fp, fv, tool_drawer_roi);
    if (ctx.should_stop()) {
        return std::nullopt;
    }
    const auto tool_texts = perception::extract_ocr_texts(tool_hits);
    if (!lexicon.has_top_right_hud_blocking_in_any_box(tool_texts)) {
        std::string first_label;
        const std::size_t matched_tools = lexicon.count_distinct_matches(
            tool_texts, perception::LexiconCategory::ToolDrawerItems, &first_label);
        if (matched_tools >= 2u) {
            return "右侧工具栏(" + first_label + "等" + std::to_string(matched_tools) + "项)";
        }
    }

    const bool has_corner_visual = detail::recovery::has_main_world_corner_icons_visual(fv, *ctx.mapper);
    const bool has_home_visual = has_top_home_return_visual_cue(fv, *ctx.mapper);
    const bool has_action_wheel = TemplateHudProbe::has_tool_wheel_cream_badge(fv, *ctx.mapper);
    const bool has_textured_scene = stats.center_std >= 14.0;
    // 无景物纹理且无任何主世界视觉锚点的纯色/空白底帧直接短路，避免在标题/加载前空耗额外兜底 OCR。
    if (!has_textured_scene && !has_corner_visual && !has_home_visual && !has_action_wheel) {
        return std::nullopt;
    }

    // 好友星球场景顶中「回家」正例：不依赖季节词，配合非空白纹理/顶角图标/左侧追踪栏稳定确认主世界。
    if (has_top_center_home_ocr(ctx, sctx, fp, fv)) {
        return std::string("顶中回家(回家)");
    }
    if (ctx.should_stop()) {
        return std::nullopt;
    }

    // 左侧常驻备忘/追踪栏正例（适配屋内、好友星球及无季节词首轮兜底），配合多锚点或非空白纹理确认。
    if (const auto tracker_label =
            find_left_tracker_hud_label(ctx, sctx, fp, fv, /*allow_edge_fallback=*/true);
        tracker_label.has_value()) {
        return "左侧追踪栏(" + *tracker_label + ")";
    }
    return std::nullopt;
}

struct StartBroadcastGuard {
    static constexpr int kMaxDialogueRecoveryRounds = 4;
    static constexpr int kFpW = 16;
    static constexpr int kFpH = 9;
    static constexpr double kRewardResetMadThreshold = 14.0;

    services::DialogueService dlg_svc{};
    std::uint64_t frame_seq = 0;
    bool tripped = false;
    bool reward_guard_tripped = false;
    bool has_reward_trip_fp = false;
    std::array<std::uint8_t, kFpW * kFpH> reward_trip_fp{};
    int dialogue_recovery_rounds = 0;
    bool dialogue_guard_tripped = false;

    static std::array<std::uint8_t, kFpW * kFpH> compute_frame_fingerprint(const ImageView& fv) noexcept {
        std::array<std::uint8_t, kFpW * kFpH> out{};
        if (fv.empty() || fv.width() <= 0 || fv.height() <= 0) {
            return out;
        }
        const int w = fv.width();
        const int h = fv.height();
        const int ch = fv.channels();
        for (int gy = 0; gy < kFpH; ++gy) {
            const int y = std::clamp((gy * 2 + 1) * h / (kFpH * 2), 0, h - 1);
            const std::uint8_t* row = fv.row(y);
            for (int gx = 0; gx < kFpW; ++gx) {
                const int x = std::clamp((gx * 2 + 1) * w / (kFpW * 2), 0, w - 1);
                const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
                const std::uint8_t luma =
                    (ch >= 3) ? common::luma_rec601_u8(p[0], p[1], p[2]) : p[0];
                out[static_cast<std::size_t>(gy * kFpW + gx)] = luma;
            }
        }
        return out;
    }

    void trip_reward_guard(const ImageView& fv) noexcept {
        reward_guard_tripped = true;
        if (!fv.empty()) {
            reward_trip_fp = compute_frame_fingerprint(fv);
            has_reward_trip_fp = true;
        }
    }

    // 当画面指纹相对触发时发生显著变化（如弹窗已关闭或场景已切换）时自动复位，避免偶发误扫永久锁死。
    bool maybe_reset_reward_guard_on_scene_change(const ImageView& fv) noexcept {
        if (!reward_guard_tripped || !has_reward_trip_fp || fv.empty()) {
            return false;
        }
        const auto cur = compute_frame_fingerprint(fv);
        int abs_sum = 0;
        for (std::size_t i = 0; i < cur.size(); ++i) {
            abs_sum += std::abs(static_cast<int>(cur[i]) - static_cast<int>(reward_trip_fp[i]));
        }
        const double mad = static_cast<double>(abs_sum) / static_cast<double>(cur.size());
        if (mad >= kRewardResetMadThreshold) {
            reward_guard_tripped = false;
            has_reward_trip_fp = false;
            return true;
        }
        return false;
    }
};

// 进服完成前的遮挡/播报/对话守卫：
// 若当前帧仍存在「每日星光播报」播报文本/暗色框、奶油对话气泡、选项胶囊或安全奖励弹窗，
// 立刻点击推进/关闭并返回 true，阻止 Step 1/3 带着弹窗提前误判 ReadyHud；
// 若命中风控/付费/退出禁词或安全熔断，显式通过 out_unsafe_blocked 透传，严禁调用方累加 hud_streak。
bool try_dismiss_start_world_blocker(TaskContext& ctx,
                                     services::ServiceContext& sctx,
                                     perception::FramePerception& fp,
                                     const ImageView& fv,
                                     StartGameResult& res,
                                     double& last_action_at,
                                     StartBroadcastGuard& bcast_guard,
                                     std::optional<bool> known_idle_hud = std::nullopt,
                                     bool* out_unsafe_blocked = nullptr) {
    if (out_unsafe_blocked != nullptr) {
        *out_unsafe_blocked = false;
    }
    if (!ctx.mapper || !ctx.touch || !ctx.clock || fv.empty() || ctx.should_stop()) {
        return false;
    }

    // 安全底部居中推进点（避开右侧 cast_button (1044..1228,454..638) 与左侧摇杆）。
    const Point advance_pt = ctx.mapper->has_point("dialogue_continue")
                                 ? ctx.mapper->point("dialogue_continue")
                                 : detail::map_pt_720(*ctx.mapper, 640.0, 620.0);

    // 0. 引导/赛季遮罩角落「跳过」按钮（如沐雪季引导遮罩右下角 (1155,650)）：即使右上角 HUD 透出也必须先点跳过。
    if (const auto skip_pt = find_corner_skip_button(ctx, fv); skip_pt.has_value()) {
        if (ctx.should_stop()) return false;
        res.last_stage = StartGameStage::PostEntryPopup;
        if (!ctx.touch->click(skip_pt->x, skip_pt->y)) {
            return false;
        }
        ++res.popups_dismissed;
        detail::emit_info(ctx, "检测到引导/赛季遮罩「跳过」按钮，已点击跳过 (" +
                                   std::to_string(skip_pt->x) + "," + std::to_string(skip_pt->y) +
                                   "，累计 " + std::to_string(res.popups_dismissed) + " 个)");
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.60);
        }
        last_action_at = ctx.clock->now_s();
        return true;
    }
    if (ctx.should_stop()) return false;

    // 1. 优先用底部播报 OCR 关键词确认（「每日星光播报 / 星光播报 / 每日播报 / 嗒啦」，已排除付费禁词）。
    if (has_broadcast_ocr_keyword(ctx, fv)) {
        if (ctx.should_stop()) return false;
        bcast_guard.dlg_svc.reset();
        bcast_guard.tripped = false;
        res.last_stage = StartGameStage::PostEntryPopup;
        if (!ctx.touch->click(advance_pt.x, advance_pt.y)) {
            return false;
        }
        ++res.popups_dismissed;
        detail::emit_info(ctx, "检测到「每日星光播报」播报文本，已点击跳过（累计 " +
                                   std::to_string(res.popups_dismissed) + " 个）");
        if (!ctx.should_stop()) {
            ctx.clock->sleep_s(0.55);
        }
        last_action_at = ctx.clock->now_s();
        return true;
    }
    if (ctx.should_stop()) return false;

    // 2. 纯视觉底部暗色半透明「每日星光播报」框 & 3. 常规对话气泡：
    //    复用会话级 DialogueService 与本帧共享 FramePerception，跨帧保持防回弹与 3 次/无变化熔断状态。
    const auto& dp = bcast_guard.dlg_svc.perceive(fp, sctx);
    const bool has_dialogue =
        dp.has_cream_bubble || dp.has_dialogue_hit || (dp.choice_pills.size() >= 2u);

    //    - 若主世界空闲 HUD (is_idle_hud) 已可见但无上方 OCR 播报关键词佐证，不凭纯视觉阻断进服；
    //    - 气泡/模板/多选项分支交由下方第 3 步统一恢复，避免误走暗色播报框推进与误打日志；
    //    - 将本帧 idle_hud 写入 FramePerception 槽位，避免 DialogueService::evaluate 同帧重复探测。
    if (!bcast_guard.tripped && !has_dialogue && dp.has_dark_broadcast) {
        const bool idle_hud =
            known_idle_hud.has_value()
                ? *known_idle_hud
                : (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
        fp.store_hud(perception::HudPerception{false, idle_hud, false, {}});
        if (!idle_hud) {
            if (ctx.should_stop()) return false;
            services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
            dlg_policy.release_joystick_before_act = false;
            dlg_policy.pause_on_dialogue_choice = false;
            dlg_policy.tap_while_typing = true;
            const auto adv = bcast_guard.dlg_svc.advance(sctx, fp, dlg_policy);
            if (adv.verdict.status == services::DialogueStatus::DarkBroadcastTripped) {
                bcast_guard.tripped = true;
                detail::emit_warn(ctx, "纯视觉暗色播报框点击无变化或达上限（" +
                                           std::to_string(adv.verdict.dark_broadcast_clicks) +
                                           " 次），停止阻断进服判定");
            } else if (adv.acted &&
                       (adv.verdict.source == services::DialogueAdvanceSource::DarkBroadcastVisual ||
                        adv.verdict.source == services::DialogueAdvanceSource::BroadcastOcr)) {
                res.last_stage = StartGameStage::PostEntryPopup;
                ++res.popups_dismissed;
                detail::emit_info(ctx, "检测到主世界底部「每日星光播报」暗色框，已点击跳过（累计 " +
                                           std::to_string(res.popups_dismissed) + " 个）");
                if (!ctx.should_stop()) {
                    ctx.clock->sleep_s(0.55);
                }
                last_action_at = ctx.clock->now_s();
                return true;
            }
        }
    }

    // 3. 常规对话气泡 / 多选项胶囊 / 文本输入弹窗（含每日播报「鹊可」奶油气泡，跨轮总次数硬封顶防死循环）。
    if (ctx.should_stop()) return false;
    if (has_dialogue) {
        if (!bcast_guard.dialogue_guard_tripped) {
            if (bcast_guard.dialogue_recovery_rounds >= StartBroadcastGuard::kMaxDialogueRecoveryRounds) {
                bcast_guard.dialogue_guard_tripped = true;
                detail::emit_warn(ctx, "进服对话自愈跨轮累计已达上限（" +
                                           std::to_string(StartBroadcastGuard::kMaxDialogueRecoveryRounds) +
                                           " 轮），停止重复尝试");
            } else {
                ++bcast_guard.dialogue_recovery_rounds;
                const auto rec =
                    recover_from_accidental_dialogue(ctx, nullptr, 15.0, /*relock_pitch_after=*/false, &fv);
                if (rec.unsafe_blocked) {
                    bcast_guard.trip_reward_guard(fv);
                    if (out_unsafe_blocked != nullptr) {
                        *out_unsafe_blocked = true;
                    }
                    detail::emit_warn(ctx, "进服对话自愈命中风控/支付/退出安全护栏，已阻断主世界就绪判定");
                    return false;
                }
                if (rec.was_blocked) {
                    if (bcast_guard.dialogue_recovery_rounds >= StartBroadcastGuard::kMaxDialogueRecoveryRounds) {
                        bcast_guard.dialogue_guard_tripped = true;
                        detail::emit_warn(ctx, "进服对话自愈已达跨轮总上限（" +
                                                   std::to_string(StartBroadcastGuard::kMaxDialogueRecoveryRounds) +
                                                   " 轮），后续不再重复触发");
                    }
                    res.last_stage = StartGameStage::PostEntryPopup;
                    res.popups_dismissed += std::max(1, rec.actions_taken);
                    last_action_at = ctx.clock->now_s();
                    return true;
                }
            }
        }
    }

    // 4. 安全奖励/月卡遮挡弹窗（自动拦截付费/退出禁词；命中风险或超限时锁存并透传 unsafe_blocked 阻断 hud_streak）。
    if (ctx.should_stop()) return false;
    if (!bcast_guard.reward_guard_tripped) {
        std::string overlay_kind;
        if (detail::dismiss_blocking_overlay_if_safe(ctx, fv, &overlay_kind, &bcast_guard.reward_guard_tripped)) {
            res.last_stage = StartGameStage::PostEntryPopup;
            ++res.popups_dismissed;
            detail::emit_info(ctx, overlay_kind == "monthly_card"
                                       ? ("检测到「种星月卡每日福利」弹窗，已点击领取（累计 " +
                                          std::to_string(res.popups_dismissed) + " 个）")
                                       : ("关闭进游奖励/播报弹窗（累计 " +
                                          std::to_string(res.popups_dismissed) + " 个）"));
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(0.35);
            }
            last_action_at = ctx.clock->now_s();
            return true;
        }
        if (bcast_guard.reward_guard_tripped) {
            bcast_guard.trip_reward_guard(fv);
            if (out_unsafe_blocked != nullptr) {
                *out_unsafe_blocked = true;
            }
            return false;
        }
    }
    bool blocker_still_visible = false;
    if (ctx.ocr != nullptr) {
        services::OverlayEvalOptions unsafe_opts{};
        unsafe_opts.check_network_modal = true;
        unsafe_opts.check_incoming_call = false;
        services::GuardPolicy unsafe_policy = services::GuardPolicy::standard();
        unsafe_policy.release_joystick_before_act = false;
        services::OverlayGuard unsafe_ovl{};
        const services::OverlayVerdict uv =
            unsafe_ovl.evaluate_overlay(fp, sctx, unsafe_policy, ctx.clock->now_s(), unsafe_opts);
        if (uv.detected() && (!uv.safe_to_act || bcast_guard.reward_guard_tripped)) {
            blocker_still_visible = true;
            bcast_guard.trip_reward_guard(fv);
            if (out_unsafe_blocked != nullptr) {
                *out_unsafe_blocked = true;
            }
            return false;
        }
        const auto& lexicon = perception::default_ui_lexicon();
        const auto center_hits = cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("center_dialog"));
        const auto center_texts = perception::extract_ocr_texts(center_hits);
        if (!center_texts.empty() &&
            (lexicon.has_exit_forbid(center_texts) || lexicon.has_payment_or_forbid_risk(center_texts))) {
            blocker_still_visible = true;
            bcast_guard.trip_reward_guard(fv);
            if (out_unsafe_blocked != nullptr) {
                *out_unsafe_blocked = true;
            }
            return false;
        }
        if (bcast_guard.reward_guard_tripped) {
            const Rect owned_roi = services::reward_owned_detail_roi(*ctx.mapper);
            const auto owned_hits = cached_ocr_roi(ctx, sctx, fp, fv, owned_roi);
            if (services::has_reward_owned_detail_hits(owned_hits, owned_roi)) {
                blocker_still_visible = true;
                if (out_unsafe_blocked != nullptr) {
                    *out_unsafe_blocked = true;
                }
                return false;
            }
        }
    }
    if (services::detect_dimmed_reward_overlay_cue_fast(fv, *ctx.mapper)) {
        blocker_still_visible = true;
        if (out_unsafe_blocked != nullptr) {
            *out_unsafe_blocked = true;
        }
        return false;
    }
    // 风险/超限锁存期间如用户已手动关掉弹窗且当前帧不再检出任何阻断/风险文字、持有详情或暗幕，则自动复位放行主世界。
    if (bcast_guard.reward_guard_tripped && !blocker_still_visible) {
        if (ctx.ocr != nullptr) {
            bcast_guard.reward_guard_tripped = false;
            bcast_guard.has_reward_trip_fp = false;
        } else {
            if (out_unsafe_blocked != nullptr) {
                *out_unsafe_blocked = true;
            }
            return false;
        }
    }

    return false;
}

std::optional<OcrHit> find_title_start_button(const std::vector<OcrHit>& hits) {
    return detail::find_ocr_button_label(
        hits, {"开始游戏", "開始遊戲", "点击开始", "點擊開始", "点击开始游戏", "點擊開始遊戲", "Start Game"});
}

std::optional<OcrHit> find_title_enter_button(const std::vector<OcrHit>& hits) {
    return detail::find_ocr_button_label(
        hits, {"进入游戏", "進入遊戲", "点击进入", "點擊進入", "点击屏幕进入", "点击任意位置进入", "Tap to Enter"});
}

// 区分标题页角落常驻小徽标「适龄提示」（实测 720p 下约 33x10px）与整页健康游戏忠告/适龄详情弹窗：
// 角落小徽标且无正文说明词、或同帧已出现精确标题按钮时，不应作为加载页提前拦截标题点击。
bool is_age_rating_splash_blocking(const ImageView& fv, const std::vector<OcrHit>& hits) {
    bool has_age_rating = false;
    bool has_large_non_badge = false;
    const int short_side = std::max(1, std::min(fv.width(), fv.height()));
    const int max_badge_w = std::max(96, static_cast<int>(std::lround(static_cast<double>(short_side) * 0.16)));
    const int max_badge_h = std::max(24, static_cast<int>(std::lround(static_cast<double>(short_side) * 0.036)));

    for (const auto& h : hits) {
        if (h.text.find("适龄提示") == std::string::npos && h.text.find("適齡提示") == std::string::npos) {
            continue;
        }
        has_age_rating = true;
        const bool small_badge = !h.box.empty() && h.box.w <= max_badge_w && h.box.h <= max_badge_h;
        if (!small_badge) {
            has_large_non_badge = true;
        }
    }
    if (!has_age_rating) {
        return false;
    }
    static constexpr std::initializer_list<std::string_view> kAgeDetailKeywords = {
        "年满", "周岁", "本游戏", "家长监护", "适合", "忠告", "抵制",
    };
    if (detail::find_ocr_any(hits, kAgeDetailKeywords).has_value()) {
        return true;
    }
    if (find_title_start_button(hits).has_value() || find_title_enter_button(hits).has_value()) {
        return false;
    }
    return has_large_non_badge;
}

bool is_start_loading_screen(TaskContext& ctx,
                             const services::ServiceContext& sctx,
                             perception::FramePerception& fp,
                             const ImageView& fv,
                             const std::vector<OcrHit>& dlg_hits,
                             bool* out_active_download_or_shader = nullptr) {
    // 活跃下载/版本校验/着色器编译与普通静态加载页拆分：前者允许突破单阶段 120s 限时（仍受总 timeout_s 约束）。
    static constexpr std::initializer_list<std::string_view> kActiveDownloadOrShaderKeywords = {
        "资源校验", "校验版本信息", "校验版本", "版本校验",
        "文件下载中", "资源下载中", "正在下载", "下载中",
        "编译着色器", "着色器编译",
    };
    static constexpr std::initializer_list<std::string_view> kBasicLoadingKeywords = {
        "健康游戏忠告", "抵制不良游戏", "健康遊戲忠告",
        "正在进入", "正在進入", "加载中", "加載中", "正在加载",
        "数据加载",
    };
    if (out_active_download_or_shader != nullptr) {
        *out_active_download_or_shader = false;
    }
    if (detail::find_ocr_any(dlg_hits, kActiveDownloadOrShaderKeywords).has_value()) {
        if (out_active_download_or_shader != nullptr) {
            *out_active_download_or_shader = true;
        }
        return true;
    }
    const bool center_basic_loading =
        detail::find_ocr_any(dlg_hits, kBasicLoadingKeywords).has_value() ||
        is_age_rating_splash_blocking(fv, dlg_hits);
    if (center_basic_loading && out_active_download_or_shader == nullptr) {
        return true;
    }
    if (ctx.should_stop()) {
        return center_basic_loading;
    }
    const Rect loading_roi = ctx.mapper->map_roi({Anchor::BottomCenter, -340.0, -160.0, 680.0, 140.0});
    const auto loading_hits = cached_ocr_roi(ctx, sctx, fp, fv, loading_roi);
    if (ctx.should_stop()) {
        return center_basic_loading;
    }
    if (detail::find_ocr_any(loading_hits, kActiveDownloadOrShaderKeywords).has_value()) {
        if (out_active_download_or_shader != nullptr) {
            *out_active_download_or_shader = true;
        }
        return true;
    }
    if (center_basic_loading) {
        return true;
    }
    return detail::find_ocr_any(loading_hits, kBasicLoadingKeywords).has_value() ||
           is_age_rating_splash_blocking(fv, loading_hits);
}

// 严格只读的主世界遮挡识别（绝不调用 ctx.touch）：供 probe_world_ready 过滤手机菜单、登录/协议、更新弹窗、
// 引导跳过遮罩、播报/对话气泡及奖励/月卡/好友总结/教学弹窗；复用单帧共享 FramePerception + DialogueService + ui_lexicon。
std::optional<std::string> detect_readonly_world_blocker(TaskContext& ctx,
                                                         const services::ServiceContext& sctx,
                                                         perception::FramePerception& fp,
                                                         const ImageView& fv,
                                                         const std::vector<OcrHit>& dlg_hits,
                                                         StartGameStage& out_stage,
                                                         bool& out_login_guard) {
    if (!ctx.mapper || fv.empty()) {
        return std::nullopt;
    }
    if (services::PhoneMenuService::is_phone_menu_open(sctx, fp)) {
        return std::string("phone_menu");
    }

    const auto& lexicon = perception::default_ui_lexicon();

    auto cached_ocr = [&](const Rect& roi) -> std::vector<OcrHit> {
        return cached_ocr_roi(ctx, sctx, fp, fv, roi);
    };

    const Rect login_toast_roi = ctx.mapper->map_roi({Anchor::TopCenter, -260.0, 70.0, 520.0, 140.0});
    const bool is_login_modal =
        detail::find_ocr_any(dlg_hits, {"验证码", "密码登录", "扫码登录"}).has_value() &&
        !detail::find_ocr_any(cached_ocr(login_toast_roi), {"欢迎进入游戏"}).has_value();
    if (is_login_modal) {
        out_stage = StartGameStage::ManualLoginGuard;
        out_login_guard = true;
        return std::string("manual_login");
    }
    if (detail::find_ocr_any(dlg_hits, {"隐私政策", "用户协议", "隐私保护", "服务协议", "儿童隐私"}).has_value()) {
        out_stage = StartGameStage::ManualPolicyGuard;
        return std::string("manual_policy");
    }
    if (detail::find_ocr_any(dlg_hits, {"重新启动", "重启游戏", "需要重启", "请重启"}).has_value()) {
        out_stage = StartGameStage::RestartDialog;
        return std::string("restart_dialog");
    }
    if (detail::find_ocr_any(dlg_hits, {"发现新版本", "资源更新", "需要更新", "下载更新", "更新资源"}).has_value()) {
        out_stage = StartGameStage::HotUpdate;
        return std::string("hot_update_dialog");
    }
    if (find_corner_skip_button(ctx, fv).has_value()) {
        out_stage = StartGameStage::PostEntryPopup;
        return std::string("corner_skip");
    }
    if (has_broadcast_ocr_keyword(ctx, fv)) {
        out_stage = StartGameStage::PostEntryPopup;
        return std::string("broadcast_ocr");
    }

    // 对齐 task_recovery.cpp 的对话遮挡判定：
    // - 高置信对话模板（has_dialogue_hit）直接拦截；
    // - 纯色彩暖奶油气泡（has_cream_bubble）与裸 choice_pills 须先核对主世界强正例，
    //   避免雪地/浅色广场/地砖在主世界强正例成立时被误判为 dialogue_overlay；
    // - 裸 choice_pills 剔除 HUD/动作/吐司区并排除大世界交互词后才视为阻塞对话。
    const bool idle_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper));
    bool strong_world_checked = idle_hud;
    bool strong_world_hud = idle_hud;
    auto ensure_strong_main_world_hud = [&]() -> bool {
        if (!strong_world_checked) {
            strong_world_checked = true;
            if (sctx.ocr.valid()) {
                const auto tr_hits = cached_ocr(ctx.mapper->roi("top_right_hud"));
                const auto tr_texts = perception::extract_ocr_texts(tr_hits);
                if (!lexicon.has_top_right_hud_blocking_in_any_box(tr_texts)) {
                    // 排除单独「背包」避免与背包面板标题混淆，其余主世界常驻/季节词均为强正例。
                    for (const auto& kw : lexicon.keywords(perception::LexiconCategory::TopRightHud)) {
                        if (kw.empty() || kw == "背包") continue;
                        for (const auto& h : tr_hits) {
                            if (normalize_zh_ocr(h.text).find(kw) != std::string::npos) {
                                strong_world_hud = true;
                                break;
                            }
                        }
                        if (strong_world_hud) break;
                    }
                    if (!strong_world_hud &&
                        lexicon.find_first_top_right_hud_match(tr_texts).has_value()) {
                        for (const auto& kw : lexicon.keywords(perception::LexiconCategory::TopRightHudSeasonal)) {
                            if (kw.empty()) continue;
                            for (const auto& h : tr_hits) {
                                if (normalize_zh_ocr(h.text).find(kw) != std::string::npos) {
                                    strong_world_hud = true;
                                    break;
                                }
                            }
                            if (strong_world_hud) break;
                        }
                    }
                }
            }
            if (!strong_world_hud &&
                detail::recovery::has_main_world_corner_icons_visual(fv, *ctx.mapper)) {
                if (has_top_home_return_visual_cue(fv, *ctx.mapper) ||
                    find_left_tracker_hud_label(ctx, sctx, fp, fv, /*allow_edge_fallback=*/false).has_value()) {
                    strong_world_hud = true;
                }
            }
        }
        return strong_world_hud;
    };

    services::DialogueService dlg_svc{};
    const auto& dp = dlg_svc.perceive(fp, sctx);
    if (dp.has_dialogue_hit) {
        out_stage = StartGameStage::PostEntryPopup;
        return std::string("dialogue_overlay");
    }
    const bool effective_cream = dp.has_cream_bubble && !ensure_strong_main_world_hud();
    if (effective_cream) {
        out_stage = StartGameStage::PostEntryPopup;
        return std::string("dialogue_overlay");
    }
    if (!dp.choice_pills.empty() && !ensure_strong_main_world_hud()) {
        std::vector<Rect> safe_pills;
        safe_pills.reserve(dp.choice_pills.size());
        for (const Rect& pill : dp.choice_pills) {
            if (!detail::recovery::is_rect_in_excluded_hud_action_or_toast(pill, *ctx.mapper)) {
                safe_pills.push_back(pill);
            }
        }
        if (!safe_pills.empty()) {
            if (ctx.ocr != nullptr) {
                const auto pill_hits = detail::recovery::collect_pill_only_ocr_hits(ctx, fv, safe_pills);
                bool saw_world_interact = false;
                bool saw_explicit_exit = false;
                int valid_dialogue_options = 0;
                for (const auto& h : pill_hits) {
                    if (detail::recovery::is_world_interact_text(h.text)) {
                        saw_world_interact = true;
                        break;
                    }
                    if (detail::recovery::is_system_toast_text(h.text) ||
                        detail::recovery::is_choice_noise_text(h.text) ||
                        detail::recovery::is_game_exit_button_text(h.text)) {
                        continue;
                    }
                    if (!detail::recovery::is_danger_choice_text(h.text) &&
                        detail::recovery::is_explicit_exit_text(h.text)) {
                        saw_explicit_exit = true;
                    }
                    ++valid_dialogue_options;
                }
                if (!saw_world_interact && (saw_explicit_exit || (safe_pills.size() >= 2u && valid_dialogue_options >= 2))) {
                    out_stage = StartGameStage::PostEntryPopup;
                    return std::string("dialogue_overlay");
                }
            } else if (safe_pills.size() >= 2u) {
                out_stage = StartGameStage::PostEntryPopup;
                return std::string("dialogue_overlay");
            }
        }
    }

    if (dp.has_dark_broadcast && !ensure_strong_main_world_hud()) {
        out_stage = StartGameStage::PostEntryPopup;
        return std::string("dark_broadcast_box");
    }

    if (detect_friend_summary_popup(fv, *ctx.mapper).has_value()) {
        if (ctx.ocr == nullptr ||
            lexicon.is_friend_summary(
                perception::extract_ocr_texts(cached_ocr(ctx.mapper->map_roi(kFriendSummaryTitleRoiSpec))))) {
            out_stage = StartGameStage::PostEntryPopup;
            return std::string("friend_summary");
        }
    }

    if (ctx.ocr != nullptr) {
        const auto reward_prompt_hits = cached_ocr(ctx.mapper->roi("reward_prompt"));
        const auto reward_title_hits = cached_ocr(ctx.mapper->roi("reward_title"));
        if (ClaimVision::is_reward_popup_prompt(reward_prompt_hits) ||
            ClaimVision::is_reward_popup_title(reward_title_hits)) {
            out_stage = StartGameStage::PostEntryPopup;
            return std::string("reward_popup");
        }

        const auto blocking_prompt_hits = cached_ocr(ctx.mapper->roi("blocking_prompt"));
        const auto blocking_modal_hits = cached_ocr(ctx.mapper->roi("blocking_modal"));
        for (const auto& h : blocking_prompt_hits) {
            if (lexicon.is_guide_modal_button(h.text, /*has_guide_context=*/false)) {
                out_stage = StartGameStage::PostEntryPopup;
                return std::string("guide_modal");
            }
        }
        for (const auto& h : blocking_modal_hits) {
            if (lexicon.is_guide_modal_button(h.text, /*has_guide_context=*/false)) {
                out_stage = StartGameStage::PostEntryPopup;
                return std::string("guide_modal");
            }
        }

        const auto prompt_texts = perception::extract_ocr_texts(blocking_prompt_hits);
        const auto modal_texts = perception::extract_ocr_texts(blocking_modal_hits);
        std::vector<std::string> combined = prompt_texts;
        combined.insert(combined.end(), modal_texts.begin(), modal_texts.end());
        auto reward_texts = perception::extract_ocr_texts(reward_prompt_hits);
        combined.insert(combined.end(), reward_texts.begin(), reward_texts.end());
        auto dlg_texts = perception::extract_ocr_texts(dlg_hits);
        combined.insert(combined.end(), dlg_texts.begin(), dlg_texts.end());

        if (lexicon.is_monthly_card_overlay(combined) ||
            lexicon.is_friend_summary(combined) ||
            lexicon.contains_any(prompt_texts, perception::LexiconCategory::BlockingOverlayPrompt) ||
            lexicon.contains_any(modal_texts, perception::LexiconCategory::BlockingOverlayTitle) ||
            lexicon.contains_any(combined, perception::LexiconCategory::BlankClosePrompt)) {
            out_stage = StartGameStage::PostEntryPopup;
            return std::string("blocking_overlay");
        }
    }

    return std::nullopt;
}

} // namespace

namespace detail {

enum class WorldProbeVerdict {
    NotReady,
    BlankSplash,
    LoadingScreen,
    BlockingOverlay,
    ReadyOcrHud,
    ReadyIconHud,
};

struct WorldProbeClassification {
    WorldProbeVerdict verdict = WorldProbeVerdict::NotReady;
    StartGameStage observed_stage = StartGameStage::WaitingLaunch;
    bool login_guard = false;
    std::string detail;
};

// 严格只读的实景就绪帧分类：按 黑/白屏 -> 加载页关键词 -> 弹窗/对话/菜单遮挡 -> OCR/多锚点 HUD -> 图标 HUD 排序，
// 全程共享单个 FramePerception（并挂载 ScopedFramePerception）彻底消除单帧重复 OCR。
WorldProbeClassification classify_world_ready_probe_frame(TaskContext& ctx, const ImageView& fv) {
    WorldProbeClassification out{};
    if (!ctx.mapper || fv.empty()) {
        out.detail = "empty_frame";
        return out;
    }
    const common::SplashFrameStats stats = common::sample_splash_frame_stats(fv);
    const bool is_blank_splash = stats.is_black_or_white(0.84, 10.0);
    if (is_blank_splash) {
        out.verdict = WorldProbeVerdict::BlankSplash;
        out.detail = (stats.black_ratio >= stats.white_ratio) ? "black_splash" : "white_splash";
        return out;
    }

    perception::FramePerception fp;
    fp.reset_for_frame(fv, 1u);
    perception::onnx::ScopedFramePerception scoped_fp(fp);
    const services::ServiceContext sctx = detail::make_service_context(ctx);

    const Rect dlg_roi = ctx.mapper->roi("center_dialog");
    const auto dlg_hits = cached_ocr_roi(ctx, sctx, fp, fv, dlg_roi);
    if (ctx.should_stop()) {
        return out;
    }
    if (is_start_loading_screen(ctx, sctx, fp, fv, dlg_hits)) {
        out.verdict = WorldProbeVerdict::LoadingScreen;
        out.detail = "loading_keywords";
        return out;
    }
    if (ctx.should_stop()) {
        return out;
    }

    StartGameStage blocker_stage = StartGameStage::WaitingLaunch;
    bool login_guard = false;
    if (const auto blocker =
            detect_readonly_world_blocker(ctx, sctx, fp, fv, dlg_hits, blocker_stage, login_guard);
        blocker.has_value()) {
        out.verdict = WorldProbeVerdict::BlockingOverlay;
        out.observed_stage = blocker_stage;
        out.login_guard = login_guard;
        out.detail = *blocker;
        return out;
    }

    const StartWorldMlGate ml_gate = evaluate_start_world_ml_gate(fv, *ctx.mapper);
    if (ml_gate.has_blocking_close_x()) {
        out.verdict = WorldProbeVerdict::BlockingOverlay;
        out.observed_stage = StartGameStage::PostEntryPopup;
        out.detail = "ml_ui_close_x_blocking";
        return out;
    }
    if (ml_gate.is_strong_world_hud()) {
        out.verdict = WorldProbeVerdict::ReadyIconHud;
        out.observed_stage = StartGameStage::ReadyHud;
        out.detail = "ml_hud_icon_tiny_world";
        return out;
    }

    if (const auto hud_reason =
            detect_ocr_main_hud(ctx, sctx, fp, fv, stats, /*phone_already_verified_closed=*/true);
        hud_reason.has_value()) {
        out.verdict = WorldProbeVerdict::ReadyOcrHud;
        out.observed_stage = StartGameStage::ReadyHud;
        out.detail = *hud_reason;
        return out;
    }

    // 右上角存在明确覆盖阻挡词时，严禁纯视觉图标兜底放行。
    bool tr_blocked = false;
    if (sctx.ocr.valid()) {
        const auto tr_hits = cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("top_right_hud"));
        tr_blocked = perception::default_ui_lexicon().has_top_right_hud_blocking_in_any_box(
            perception::extract_ocr_texts(tr_hits));
    }

    if (!tr_blocked && ml_gate.is_strong_world_hud()) {
        out.verdict = WorldProbeVerdict::ReadyIconHud;
        out.observed_stage = StartGameStage::ReadyHud;
        out.detail = "ml_hud_icon_tiny_world";
        return out;
    }

    if (!tr_blocked && stats.center_std >= 14.0) {
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) {
            out.verdict = WorldProbeVerdict::ReadyIconHud;
            out.observed_stage = StartGameStage::ReadyHud;
            out.detail = "mobile_icon_hud";
            return out;
        }
        if (has_top_home_return_visual_cue(fv, *ctx.mapper)) {
            out.verdict = WorldProbeVerdict::ReadyIconHud;
            out.observed_stage = StartGameStage::ReadyHud;
            out.detail = "friend_home_visual_hud";
            return out;
        }
        if (detail::recovery::has_main_world_corner_icons_visual(fv, *ctx.mapper) &&
            TemplateHudProbe::has_tool_wheel_cream_badge(fv, *ctx.mapper)) {
            out.verdict = WorldProbeVerdict::ReadyIconHud;
            out.observed_stage = StartGameStage::ReadyHud;
            out.detail = "corner_and_tool_wheel_hud";
            return out;
        }
    }

    out.detail = tr_blocked
                     ? std::string("top_right_hud_blocked")
                     : ("no_hud_signal(std=" + std::to_string(static_cast<int>(std::lround(stats.center_std))) +
                        ",w=" + std::to_string(static_cast<int>(std::lround(stats.white_ratio * 100.0))) +
                        "%,b=" + std::to_string(static_cast<int>(std::lround(stats.black_ratio * 100.0))) + "%)");
    return out;
}

} // namespace detail

const char* start_game_stage_to_string(StartGameStage stage) {
    switch (stage) {
    case StartGameStage::WaitingLaunch: return "waiting_launch";
    case StartGameStage::TitleStart: return "title_start";
    case StartGameStage::TitleEnter: return "title_enter";
    case StartGameStage::HotUpdate: return "hot_update";
    case StartGameStage::RestartDialog: return "restart_dialog";
    case StartGameStage::ManualLoginGuard: return "manual_login_guard";
    case StartGameStage::ManualPolicyGuard: return "manual_policy_guard";
    case StartGameStage::PostEntryPopup: return "post_entry_popup";
    case StartGameStage::ReadyHud: return "ready_hud";
    case StartGameStage::TimedOut: return "timed_out";
    case StartGameStage::Stopped: return "stopped";
    case StartGameStage::CaptureFailed: return "capture_failed";
    }
    return "unknown";
}

StartGameConfig StartGameConfig::from_json(std::string_view json_text) {
    StartGameConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("probe_only"); v && v->is_bool()) {
        cfg.probe_only = v->as_bool();
    }
    if (const auto* v = obj.find("package"); v && v->is_string() && !v->as_string().empty()) {
        cfg.package = v->as_string();
    }
    const double min_timeout = cfg.probe_only ? 0.5 : 60.0;
    const double max_timeout = cfg.probe_only ? 30.0 : 900.0;
    const double default_timeout = cfg.probe_only ? 3.0 : 300.0;
    if (const auto* v = obj.find("timeout_s"); v && v->is_number()) {
        cfg.timeout_s = std::clamp(v->as_double(default_timeout), min_timeout, max_timeout);
    } else if (cfg.probe_only) {
        cfg.timeout_s = default_timeout;
    }
    if (const auto* v = obj.find("hud_confirm_frames"); v && v->is_number()) {
        cfg.hud_confirm_frames = std::clamp(v->as_int(cfg.probe_only ? 1 : 2), 1, 5);
    } else if (cfg.probe_only) {
        cfg.hud_confirm_frames = 1;
    }
    if (const auto* v = obj.find("auto_relaunch"); v && v->is_bool()) {
        cfg.auto_relaunch = v->as_bool();
    }
    auto parse_stage_timeout = [&](std::string_view key, double& dst) {
        if (const auto* v = obj.find(key); v && v->is_number()) {
            const double raw = v->as_double(dst);
            dst = (raw <= 0.0) ? 0.0 : std::clamp(raw, 1.0, 900.0);
        }
    };
    parse_stage_timeout("launch_stage_timeout_s", cfg.launch_stage_timeout_s);
    parse_stage_timeout("title_stage_timeout_s", cfg.title_stage_timeout_s);
    parse_stage_timeout("world_stage_timeout_s", cfg.world_stage_timeout_s);
    return cfg;
}

StartGameResult probe_world_ready(TaskContext& ctx, const StartGameConfig& cfg) {
    StartGameResult res{};
    if (!ctx.frames || !ctx.clock || !ctx.mapper) {
        res.success = false;
        res.world_ready = false;
        res.hud_confirmed = false;
        res.last_stage = StartGameStage::CaptureFailed;
        res.last_observed_stage = StartGameStage::CaptureFailed;
        res.error_code = "CAPTURE_FAILED";
        res.message = "主世界实景就绪检查缺少必要依赖";
        return res;
    }

    const double started = ctx.clock->now_s();
    const double timeout_s = std::clamp(cfg.timeout_s, 0.5, 30.0);
    const double deadline = started + timeout_s;
    const int needed_hud = std::max(1, cfg.hud_confirm_frames);
    const double poll_s = std::clamp(cfg.poll_interval_s, 0.05, 1.0);

    int hud_streak = 0;
    int consecutive_cap_err = 0;
    int attempts = 0;
    std::string last_probe_detail;

    // 实景就绪检查严禁点击、拖拽或重拉起应用，仅基于当前帧判断主世界 HUD。
    while (attempts == 0 || ctx.clock->now_s() < deadline) {
        ++attempts;
        if (ctx.should_stop()) {
            res.success = false;
            res.world_ready = false;
            res.hud_confirmed = false;
            res.last_stage = StartGameStage::Stopped;
            res.last_observed_stage = StartGameStage::Stopped;
            res.elapsed_s = ctx.clock->now_s() - started;
            res.error_code = "TASK_CANCELLED";
            res.message = "主世界就绪检查被停止";
            return res;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            ++consecutive_cap_err;
            hud_streak = 0;
            if (consecutive_cap_err >= 3) {
                res.success = false;
                res.world_ready = false;
                res.hud_confirmed = false;
                res.last_stage = StartGameStage::CaptureFailed;
                res.last_observed_stage = StartGameStage::CaptureFailed;
                res.elapsed_s = ctx.clock->now_s() - started;
                res.error_code = "CAPTURE_FAILED";
                res.message = "主世界就绪检查截屏失败: " + cap.error;
                return res;
            }
            ctx.clock->sleep_s(poll_s);
            continue;
        }
        consecutive_cap_err = 0;
        const ImageView fv = cap.value.view();
        const auto probe = detail::classify_world_ready_probe_frame(ctx, fv);
        if (ctx.should_stop()) {
            res.success = false;
            res.world_ready = false;
            res.hud_confirmed = false;
            res.last_stage = StartGameStage::Stopped;
            res.last_observed_stage = StartGameStage::Stopped;
            res.elapsed_s = ctx.clock->now_s() - started;
            res.error_code = "TASK_CANCELLED";
            res.message = "主世界就绪检查被停止";
            return res;
        }
        if (probe.verdict == detail::WorldProbeVerdict::ReadyOcrHud ||
            probe.verdict == detail::WorldProbeVerdict::ReadyIconHud) {
            ++hud_streak;
            if (hud_streak >= needed_hud) {
                res.success = true;
                res.world_ready = true;
                res.hud_confirmed = true;
                res.last_stage = StartGameStage::ReadyHud;
                res.last_observed_stage = StartGameStage::ReadyHud;
                res.elapsed_s = ctx.clock->now_s() - started;
                res.message = (probe.verdict == detail::WorldProbeVerdict::ReadyOcrHud)
                                  ? ("实景检查已确认主世界 HUD（" + probe.detail + "）")
                                  : "实景检查已确认移动端主世界 HUD 图标";
                return res;
            }
            ctx.clock->sleep_s(std::min(0.4, poll_s));
            continue;
        }

        if (probe.observed_stage != StartGameStage::WaitingLaunch) {
            res.last_stage = probe.observed_stage;
        }
        if (probe.login_guard) {
            res.login_guard_triggered = true;
        }
        if (!probe.detail.empty()) {
            switch (probe.verdict) {
            case detail::WorldProbeVerdict::BlankSplash:
                last_probe_detail = "blank:" + probe.detail;
                break;
            case detail::WorldProbeVerdict::LoadingScreen:
                last_probe_detail = "loading:" + probe.detail;
                break;
            case detail::WorldProbeVerdict::BlockingOverlay:
                last_probe_detail = "blocker:" + probe.detail;
                break;
            default:
                last_probe_detail = probe.detail;
                break;
            }
        }

        hud_streak = 0;
        if (ctx.clock->now_s() >= deadline) break;
        ctx.clock->sleep_s(poll_s);
    }

    res.success = false;
    res.world_ready = false;
    res.hud_confirmed = false;
    res.last_observed_stage = res.last_stage;
    res.last_stage = StartGameStage::TimedOut;
    res.elapsed_s = ctx.clock->now_s() - started;
    res.error_code = "WORLD_NOT_READY";
    res.last_probe_detail = last_probe_detail;
    res.message = last_probe_detail.empty()
                      ? std::string("当前画面未确认处于游戏主世界 HUD，禁止执行依赖主世界的任务")
                      : ("当前画面未确认处于游戏主世界 HUD（" + last_probe_detail + "），禁止执行依赖主世界的任务");
    return res;
}

StartGameResult run_start_game(TaskContext& ctx, const StartGameConfig& cfg) {
    if (cfg.probe_only) {
        return probe_world_ready(ctx, cfg);
    }
    StartGameResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.success = false;
        res.world_ready = false;
        res.hud_confirmed = false;
        res.last_stage = StartGameStage::CaptureFailed;
        res.last_observed_stage = StartGameStage::CaptureFailed;
        res.error_code = "CAPTURE_FAILED";
        res.message = "PetitStartGame 缺少必要依赖";
        ctx.post_stop();
        res.stop_requested = true;
        return res;
    }

    // 装配局部触控发前准入守卫：外部停控到达后，包括子恢复链路在内严禁发出任何新触控。
    const TouchCommandScope touch_gate(*ctx.touch, [&] { return !ctx.should_stop(); });

    const double started = ctx.clock->now_s();
    const double deadline = started + std::max(1.0, cfg.timeout_s);
    const int needed_hud = std::max(1, cfg.hud_confirm_frames);
    const double poll_s = std::clamp(cfg.poll_interval_s, 0.05, 3.0);

    enum class StartGamePhase { Launch, Title, World };
    auto phase_to_string = [](StartGamePhase p) -> const char* {
        switch (p) {
        case StartGamePhase::Launch: return "launch";
        case StartGamePhase::Title: return "title";
        case StartGamePhase::World: return "world";
        }
        return "unknown";
    };
    auto phase_timeout_limit = [&](StartGamePhase p) -> double {
        switch (p) {
        case StartGamePhase::Launch: return cfg.launch_stage_timeout_s;
        case StartGamePhase::Title: return cfg.title_stage_timeout_s;
        case StartGamePhase::World: return cfg.world_stage_timeout_s;
        }
        return 0.0;
    };
    StartGamePhase current_phase = StartGamePhase::Launch;
    double phase_started_at = started;
    auto transition_phase = [&](StartGamePhase next_phase, double now_s, std::string_view trigger,
                                bool force_reset_same = false) {
        if (next_phase == current_phase && !force_reset_same) {
            return;
        }
        const double prev_elapsed = std::max(0.0, now_s - phase_started_at);
        const double total_elapsed = std::max(0.0, now_s - started);
        detail::emit_info(ctx, std::string("[START_GAME] stage_transition: ") +
                                   phase_to_string(current_phase) + " -> " + phase_to_string(next_phase) +
                                   " trigger=" + std::string(trigger) +
                                   " phase_elapsed=" + std::to_string(static_cast<int>(std::lround(prev_elapsed))) + "s" +
                                   " total_elapsed=" + std::to_string(static_cast<int>(std::lround(total_elapsed))) + "s");
        current_phase = next_phase;
        phase_started_at = now_s;
    };

    bool clicked_start = false;
    bool clicked_enter = false;
    bool login_hint_logged = false;
    bool policy_hint_logged = false;
    bool splash_hint_logged = false;
    bool loading_hint_logged = false;
    double last_action_at = -1e9;
    double first_start_click_at = -1e9;
    double enter_clicked_at = -1e9;
    int hud_streak = 0;
    int consecutive_cap_err = 0;
    int global_escape_attempts = 0;
    double last_escape_at = -1e9;
    StartBroadcastGuard bcast_guard{};

    const auto apply_stop_attribution = [&](StartGameResult& out, const char* user_stop_msg) {
        out.success = false;
        out.world_ready = false;
        out.hud_confirmed = false;
        out.last_observed_stage = out.last_stage;
        out.last_stage = StartGameStage::Stopped;
        out.elapsed_s = ctx.clock->now_s() - started;
        const auto attr = ctx.stop_attribution ? ctx.stop_attribution() : std::nullopt;
        if (attr.has_value() && !attr->is_user_cancel) {
            out.error_code = attr->error_code.empty() ? "GUARD_ABORTED" : attr->error_code;
            if (out.error_code == "FRAME_WHITE_PERSISTENT" || out.error_code == "CAPTURE_STALE" ||
                out.error_code == "DISPLAY_TARGET_MISMATCH" || out.error_code == "DISPLAY_GENERATION_STALE") {
                out.message = "启动等待被画面守护熔断（" + out.error_code + "）";
            } else {
                out.message = "启动等待因运行异常停止（" + out.error_code + "）";
            }
        } else {
            out.error_code = "TASK_CANCELLED";
            out.message = user_stop_msg;
        }
    };

    const auto abort_if_stopped = [&]() -> bool {
        if (!ctx.should_stop()) return false;
        apply_stop_attribution(res, "启动等待被用户停止");
        ctx.post_stop();
        res.stop_requested = true;
        return true;
    };

    ctx.emit_log("正在等待《星布谷地》启动、点击开始游戏并加载进入主世界（超时 " +
                 std::to_string(static_cast<int>(cfg.timeout_s)) + "s）……");

    double last_pre_enter_popup_check_at = started;
    while (ctx.clock->now_s() < deadline) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "start_game_poll");
        if (abort_if_stopped()) {
            return res;
        }
        // 多阶段分段超时检查（敏感人工等待与热更期间会刷新 phase_started_at，绝不误杀登录/协议页或下载）
        const double loop_now = ctx.clock->now_s();
        const double stage_limit_s = phase_timeout_limit(current_phase);
        const bool in_sensitive_guard =
            res.last_stage == StartGameStage::ManualLoginGuard ||
            res.last_stage == StartGameStage::ManualPolicyGuard;
        if (!in_sensitive_guard && stage_limit_s > 0.0 && (loop_now - phase_started_at) >= stage_limit_s) {
            const StartGameStage final_stage = res.last_stage;
            const std::string phase_name(phase_to_string(current_phase));
            res.success = false;
            res.world_ready = false;
            res.hud_confirmed = false;
            res.last_observed_stage = final_stage;
            res.elapsed_s = loop_now - started;
            res.error_code = "WORLD_HUD_TIMEOUT";
            res.last_probe_detail = "stage_timeout:" + phase_name;
            res.message = "等待进入主世界 HUD 分段超时（阶段=" + phase_name + ", 上限=" +
                          std::to_string(static_cast<int>(std::lround(stage_limit_s))) +
                          "s, 最后状态=" + std::string(start_game_stage_to_string(final_stage)) + "）";
            ctx.emit_log(res.message);
            res.last_stage = StartGameStage::TimedOut;
            ctx.post_stop();
            res.stop_requested = true;
            return res;
        }

        auto cap = ctx.frames->capture();
        if (abort_if_stopped()) {
            return res;
        }
        if (!cap.ok() || cap.value.empty()) {
            ++consecutive_cap_err;
            hud_streak = 0;
            if (consecutive_cap_err == 1 || (consecutive_cap_err % 5) == 0) {
                PETIT_DBG_LOG(ctx, "[START_GAME] capture_err streak=" +
                                       std::to_string(consecutive_cap_err));
            }
            if (consecutive_cap_err >= 20) {
                res.success = false;
                res.world_ready = false;
                res.hud_confirmed = false;
                res.last_observed_stage = res.last_stage;
                res.last_stage = StartGameStage::CaptureFailed;
                res.elapsed_s = ctx.clock->now_s() - started;
                res.error_code = "CAPTURE_FAILED";
                res.message = "连续截屏失败: " + cap.error;
                ctx.post_stop();
                res.stop_requested = true;
                return res;
            }
            ctx.clock->sleep_s(poll_s);
            continue;
        }
        consecutive_cap_err = 0;
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();

        // 若奖励/风险护栏此前已锁存，当画面指纹发生显著切换时自动复位，避免偶发误扫永久锁死本次启动。
        if (bcast_guard.maybe_reset_reward_guard_on_scene_change(fv)) {
            detail::emit_info(ctx, "检测到画面场景显著切换，自动复位奖励/风控守卫锁存状态");
        }

        perception::FramePerception fp;
        if (++bcast_guard.frame_seq == 0u) bcast_guard.frame_seq = 1u;
        fp.reset_for_frame(fv, bcast_guard.frame_seq);
        perception::onnx::ScopedFramePerception scoped_fp(fp);
        services::ServiceContext sctx = detail::make_service_context(ctx);

        const common::SplashFrameStats stats = common::sample_splash_frame_stats(fv);
        const bool is_blank_splash = stats.is_black_or_white(0.84, 10.0);
        const Rect dlg_roi = ctx.mapper->roi("center_dialog");
        const auto dlg_hits = cached_ocr_roi(ctx, sctx, fp, fv, dlg_roi);
        if (abort_if_stopped()) {
            return res;
        }

        // 0. 开屏健康忠告 / 加载过场明确拦截：绝不在加载过程中误判已进服。
        bool is_active_download_or_shader_compile = false;
        const bool is_loading_text =
            is_start_loading_screen(ctx, sctx, fp, fv, dlg_hits, &is_active_download_or_shader_compile);
        if (abort_if_stopped()) {
            return res;
        }
        if (is_loading_text) {
            hud_streak = 0;
            if (is_active_download_or_shader_compile) {
                // 活跃热更下载、版本校验或着色器编译期间刷新阶段起点，防超 120s 误触发分段超时（仍受总 timeout_s 约束）。
                phase_started_at = now;
            }
            if (!loading_hint_logged) {
                loading_hint_logged = true;
                ctx.emit_log("检测到开屏忠告/资源加载画面，继续等待进入标题与主世界……");
            }
            ctx.clock->sleep_s(poll_s);
            continue;
        }

        // 0b. 人工合规与登录守卫（须先于主世界 HUD 放行与任何标题/弹窗点击，防止登录页透出顶角误放行）：
        //     - 手动登录弹窗（验证码/密码登录/扫码登录，含自带隐私勾选小字的登录页）：零点击等待人工登录；
        //     - 隐私政策/用户协议弹窗：严禁代用户勾选或自动点「同意」。
        const Rect login_toast_roi = ctx.mapper->map_roi({Anchor::TopCenter, -260.0, 70.0, 520.0, 140.0});
        bool is_login_modal = false;
        if (detail::find_ocr_any(dlg_hits, {"验证码", "密码登录", "扫码登录"}).has_value()) {
            const bool has_welcome_toast =
                detail::find_ocr_roi(ctx, fv, login_toast_roi, {"欢迎进入游戏"}).has_value();
            if (abort_if_stopped()) {
                return res;
            }
            is_login_modal = !has_welcome_toast;
        }
        if (is_login_modal) {
            hud_streak = 0;
            res.last_stage = StartGameStage::ManualLoginGuard;
            res.login_guard_triggered = true;
            // 人工扫码/验证码登录期间暂停分段超时，仅受总 timeout_s 约束
            phase_started_at = now;
            if (!login_hint_logged) {
                login_hint_logged = true;
                ctx.emit_log("检测到账号登录弹窗，已暂停点击，请手动完成登录后程序将继续自动进服。");
            }
            ctx.clock->sleep_s(poll_s);
            continue;
        }
        const bool is_policy_modal =
            detail::find_ocr_any(dlg_hits, {"隐私政策", "用户协议", "隐私保护", "服务协议", "儿童隐私"}).has_value();
        if (is_policy_modal) {
            hud_streak = 0;
            res.last_stage = StartGameStage::ManualPolicyGuard;
            // 人工隐私/用户协议确认期间暂停分段超时，仅受总 timeout_s 约束
            phase_started_at = now;
            if (!policy_hint_logged) {
                policy_hint_logged = true;
                ctx.emit_log("检测到隐私政策/用户协议弹窗，已暂停自动点击，请手动阅读并确认后程序将继续进服。");
            }
            ctx.clock->sleep_s(poll_s);
            continue;
        }

        // 0c. 零 OCR 极速 25 类 HUD 门控（<1.2ms）：
        //     右上角明确存在关闭 X 且无背包图标时，直接否决「假空闲 HUD」放行，交由后续弹窗清理安全关闭。
        const StartWorldMlGate ml_gate = evaluate_start_world_ml_gate(fv, *ctx.mapper);

        // 1. 优先用 25 类常驻 HUD 模型（<1.2ms 零 OCR）或 OCR/多锚点确认真实主世界 HUD（连续 2 帧才算进服成功；
        //    返回 ReadyHud 前必先拦截关闭 X、底部「每日星光播报」暗色框、对话气泡、选项胶囊与安全奖励弹窗）。
        const bool ml_ready_fast = !is_blank_splash && ml_gate.is_strong_world_hud();
        const auto hud_reason = ml_gate.has_blocking_close_x()
                                    ? std::optional<std::string>{}
                                    : (ml_ready_fast
                                           ? std::optional<std::string>("主世界多槽位 HUD(hud_icon_tiny)")
                                           : detect_ocr_main_hud(ctx, sctx, fp, fv, stats));
        if (abort_if_stopped()) {
            return res;
        }
        if (hud_reason.has_value()) {
            bool unsafe_blocked = false;
            const bool dismissed = try_dismiss_start_world_blocker(
                ctx, sctx, fp, fv, res, last_action_at, bcast_guard, std::nullopt, &unsafe_blocked);
            if (abort_if_stopped()) {
                return res;
            }
            if (dismissed) {
                hud_streak = 0;
                transition_phase(StartGamePhase::World, now, "hud_world_blocker_dismissed");
                PETIT_DBG_LOG(ctx, "[START_GAME] dismissed_world_blocker reset_hud_streak");
                continue;
            }
            if (unsafe_blocked) {
                hud_streak = 0;
                PETIT_DBG_LOG(ctx, "[START_GAME] unsafe_world_blocker reset_hud_streak");
                ctx.clock->sleep_s(poll_s);
                continue;
            }
            ++hud_streak;
            PETIT_DBG_LOG(ctx, "[START_GAME] hud_streak=" + std::to_string(hud_streak) + "/" +
                                   std::to_string(needed_hud));
            if (hud_streak == 1 && needed_hud > 1) {
                ctx.emit_log("首次检测到主世界特征: " + *hud_reason + "，等待二次确认……");
            }
            if (hud_streak >= needed_hud) {
                res.success = true;
                res.world_ready = true;
                res.hud_confirmed = true;
                res.last_stage = StartGameStage::ReadyHud;
                res.last_observed_stage = StartGameStage::ReadyHud;
                res.elapsed_s = now - started;
                res.error_code.clear();
                res.message = "已连续确认主世界 HUD（" + *hud_reason + "），进服完成";
                ctx.emit_log(res.message);
                return res;
            }
            ctx.clock->sleep_s(std::min(0.28, poll_s));
            continue;
        }

        // 2. 标题界面第 1/2 步：已点击「进入游戏」且处于前 15s 正常冷加载窗内跳过冗余标题双 ROI OCR，
        //    超时未进服再恢复扫描以防点击漏触；全部走 FramePerception 缓存防同帧重跑 OCR。
        const bool scan_title_buttons = !clicked_enter || (now - enter_clicked_at >= 15.0);
        std::optional<OcrHit> sh;
        std::optional<OcrHit> eh;
        if (scan_title_buttons) {
            const Rect title_roi = ctx.mapper->roi("title_btn");
            auto title_hits = cached_ocr_roi(ctx, sctx, fp, fv, title_roi);
            if (abort_if_stopped()) {
                return res;
            }
            sh = find_title_start_button(title_hits);
            eh = find_title_enter_button(title_hits);
            if (!sh.has_value() && !eh.has_value() && !is_blank_splash) {
                const Rect wide_title_roi = ctx.mapper->map_roi({Anchor::BottomCenter, -490.0, -340.0, 980.0, 320.0});
                const auto wide_hits = cached_ocr_roi(ctx, sctx, fp, fv, wide_title_roi);
                if (abort_if_stopped()) {
                    return res;
                }
                sh = find_title_start_button(wide_hits);
                eh = find_title_enter_button(wide_hits);
            }
        }

        if (sh.has_value()) {
            hud_streak = 0;
            res.last_stage = StartGameStage::TitleStart;
            if (current_phase == StartGamePhase::Launch) {
                transition_phase(StartGamePhase::Title, now, "title_start_visible");
            }
            if (now - last_action_at >= 2.2) {
                if (abort_if_stopped()) {
                    return res;
                }
                if (!clicked_start) {
                    ctx.emit_log("检测到标题界面「" + sh->text + "」，正在点击……");
                }
                if (detail::click_hit_or(ctx, sh, ctx.mapper->point("title_start_button"))) {
                    if (!clicked_start) {
                        first_start_click_at = now;
                    }
                    clicked_start = true;
                    ++res.start_clicks;
                    if (abort_if_stopped()) {
                        return res;
                    }
                    ctx.clock->sleep_s(1.6);
                    last_action_at = ctx.clock->now_s();
                } else if (abort_if_stopped()) {
                    return res;
                } else {
                    ctx.clock->sleep_s(0.5);
                }
            } else {
                ctx.clock->sleep_s(0.5);
            }
            continue;
        }

        if (eh.has_value()) {
            hud_streak = 0;
            res.last_stage = StartGameStage::TitleEnter;
            if (current_phase == StartGamePhase::Launch) {
                transition_phase(StartGamePhase::Title, now, "title_enter_visible");
            }
            if (now - last_action_at >= 2.2) {
                if (abort_if_stopped()) {
                    return res;
                }
                if (!clicked_enter) {
                    ctx.emit_log("检测到「" + eh->text + "」，正在点击进入主世界……");
                }
                if (detail::click_hit_or(ctx, eh, ctx.mapper->point("title_start_button"))) {
                    clicked_enter = true;
                    enter_clicked_at = now;
                    ++res.enter_clicks;
                    transition_phase(StartGamePhase::World, now, "title_enter_clicked");
                    if (abort_if_stopped()) {
                        return res;
                    }
                    ctx.clock->sleep_s(2.0);
                    last_action_at = ctx.clock->now_s();
                } else if (abort_if_stopped()) {
                    return res;
                } else {
                    ctx.clock->sleep_s(0.5);
                }
            } else {
                ctx.clock->sleep_s(0.5);
            }
            continue;
        }

        // 3. 移动端纯图标 HUD 兜底：
        //    - 当 25 类 HUD 模型同时确认左上手机 + 右上背包 + 右下大世界动作键且无关闭 X 时，直接放行免 8s 盲等；
        //    - 旧视觉兜底仍维持非空白、纹理丰富且已点进入（或 >=8s）门控，确认前同样拦截全部播报/弹窗。
        const bool ml_strong_world = !is_blank_splash && ml_gate.is_strong_world_hud();
        const bool allow_icon_hud = !ml_gate.has_blocking_close_x() && !is_blank_splash &&
                                    (ml_strong_world ||
                                     (stats.center_std >= 14.0 && (clicked_enter || (now - started) >= 8.0)));
        const bool visual_icon_hud =
            allow_icon_hud && !services::PhoneMenuService::is_phone_menu_open(sctx, fp) &&
            (ml_strong_world ||
             (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper)) ||
             has_top_home_return_visual_cue(fv, *ctx.mapper) ||
             (detail::recovery::has_main_world_corner_icons_visual(fv, *ctx.mapper) &&
              TemplateHudProbe::has_tool_wheel_cream_badge(fv, *ctx.mapper)));
        if (visual_icon_hud) {
            if (abort_if_stopped()) {
                return res;
            }
            bool unsafe_blocked = false;
            const bool dismissed = try_dismiss_start_world_blocker(
                ctx, sctx, fp, fv, res, last_action_at, bcast_guard, /*known_idle_hud=*/true, &unsafe_blocked);
            if (abort_if_stopped()) {
                return res;
            }
            if (dismissed) {
                hud_streak = 0;
                transition_phase(StartGamePhase::World, now, "hud_world_blocker_dismissed");
                PETIT_DBG_LOG(ctx, "[START_GAME] dismissed_world_blocker reset_hud_streak");
                continue;
            }
            if (unsafe_blocked) {
                hud_streak = 0;
                PETIT_DBG_LOG(ctx, "[START_GAME] unsafe_world_blocker reset_hud_streak");
                ctx.clock->sleep_s(poll_s);
                continue;
            }
            ++hud_streak;
            PETIT_DBG_LOG(ctx, "[START_GAME] hud_streak=" + std::to_string(hud_streak) + "/" +
                                   std::to_string(needed_hud));
            if (hud_streak >= needed_hud) {
                res.success = true;
                res.world_ready = true;
                res.hud_confirmed = true;
                res.last_stage = StartGameStage::ReadyHud;
                res.last_observed_stage = StartGameStage::ReadyHud;
                res.elapsed_s = now - started;
                res.error_code.clear();
                res.message = ml_strong_world
                                  ? std::string("已连续确认主世界多槽位 HUD 图标（hud_icon_tiny），进服完成")
                                  : std::string("已连续确认移动端主世界 HUD 图标，进服完成");
                ctx.emit_log(res.message);
                return res;
            }
            ctx.clock->sleep_s(std::min(0.28, poll_s));
            continue;
        }
        if (abort_if_stopped()) {
            return res;
        }
        hud_streak = 0;

        if (is_blank_splash) {
            // 纯白/纯黑开屏加载阶段持续刷新停滞计时器，避免刚切出标题界面就误触发 8e 关闭按钮点击。
            last_action_at = now;
            if (!splash_hint_logged) {
                splash_hint_logged = true;
                ctx.emit_log("检测到纯白/纯黑开屏画面，等待游戏加载出标题按钮……");
            }
        }

        // 4. 更新完成重启弹窗（须先于普通更新检测，避免误判；按钮强制严格短标签匹配，杜绝配置说明自点）。
        if (detail::find_ocr_any(dlg_hits, {"重新启动", "重启游戏", "需要重启", "请重启"}).has_value()) {
            res.last_stage = StartGameStage::RestartDialog;
            if (current_phase == StartGamePhase::Launch) {
                transition_phase(StartGamePhase::Title, now, "restart_dialog");
            }
            const auto btn = detail::find_ocr_button_label(dlg_hits, {"确认", "确定", "重启"});
            if (btn.has_value() && now - last_action_at >= 2.0) {
                if (abort_if_stopped()) {
                    return res;
                }
                if (detail::click_hit_or(ctx, btn, dlg_roi.center())) {
                    ctx.emit_log("检测到资源更新完成重启提示，已点击确认。");
                    ++res.restart_confirms;
                    clicked_start = false;
                    clicked_enter = false;
                    last_action_at = ctx.clock->now_s();
                    transition_phase(StartGamePhase::Launch, last_action_at, "restart_dialog_relaunch",
                                     /*force_reset_same=*/true);
                    if (cfg.auto_relaunch && ctx.app_launcher != nullptr && !cfg.package.empty()) {
                        ctx.clock->sleep_s(3.0);
                        if (abort_if_stopped()) {
                            return res;
                        }
                        if (ctx.app_launcher->start_app(cfg.package)) {
                            ++res.relaunches;
                            ctx.emit_log("已重新拉起游戏包体: " + cfg.package + "，继续等待进服……");
                        }
                        last_action_at = ctx.clock->now_s();
                    } else {
                        ctx.clock->sleep_s(1.0);
                    }
                } else if (abort_if_stopped()) {
                    return res;
                } else {
                    ctx.clock->sleep_s(poll_s);
                }
            } else {
                ctx.clock->sleep_s(poll_s);
            }
            continue;
        }

        // 5. 热更新下载确认弹窗（按钮强制严格短标签匹配）。
        if (detail::find_ocr_any(dlg_hits, {"发现新版本", "资源更新", "需要更新", "下载更新", "更新资源"}).has_value()) {
            res.last_stage = StartGameStage::HotUpdate;
            if (current_phase == StartGamePhase::Launch) {
                transition_phase(StartGamePhase::Title, now, "hot_update_dialog");
            } else {
                // 热更新下载确认/进度期间刷新阶段起点，防大包更新误触发分段超时
                phase_started_at = now;
            }
            const auto btn = detail::find_ocr_button_label(dlg_hits, {"确认", "确定", "立即更新", "开始下载"});
            if (btn.has_value() && now - last_action_at >= 3.0) {
                if (abort_if_stopped()) {
                    return res;
                }
                if (detail::click_hit_or(ctx, btn, dlg_roi.center())) {
                    ctx.emit_log("检测到游戏内资源更新提示，已点击确认下载。");
                    ++res.update_confirms;
                    if (abort_if_stopped()) {
                        return res;
                    }
                    ctx.clock->sleep_s(1.5);
                    last_action_at = ctx.clock->now_s();
                } else if (abort_if_stopped()) {
                    return res;
                } else {
                    ctx.clock->sleep_s(1.5);
                }
            } else {
                ctx.clock->sleep_s(1.5);
            }
            continue;
        }

        // 7. 进服后弹窗/游戏内公告/种星月卡每日福利/每日星光播报清理：
        //    即使启动任务时游戏已停留在「每日主播/鹊可」播报页（未经历点击开始/进入），也立即清理对话与播报遮挡。
        if (!is_blank_splash && now - last_action_at >= 0.35) {
            bool unsafe_blocked = false;
            const bool dismissed = try_dismiss_start_world_blocker(
                ctx, sctx, fp, fv, res, last_action_at, bcast_guard, std::nullopt, &unsafe_blocked);
            if (abort_if_stopped()) {
                return res;
            }
            if (dismissed) {
                hud_streak = 0;
                transition_phase(StartGamePhase::World, now, "post_entry_blocker_dismissed");
                continue;
            }
            if (unsafe_blocked) {
                hud_streak = 0;
                ctx.clock->sleep_s(poll_s);
                continue;
            }
        }
        const bool check_popups = clicked_enter || (clicked_start && (now - first_start_click_at) >= 5.0);
        const bool check_pre_enter_named = !check_popups && (now - last_pre_enter_popup_check_at >= 2.0);
        if ((check_popups && now - last_action_at >= 1.2) || check_pre_enter_named) {
            if (check_pre_enter_named) {
                last_pre_enter_popup_check_at = now;
            }
            const auto prompt_hits = cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("reward_prompt"));
            const auto title_hits = cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("reward_title"));
            if (abort_if_stopped()) {
                return res;
            }
            std::vector<std::string> combined_texts;
            combined_texts.reserve(prompt_hits.size() + title_hits.size() + dlg_hits.size());
            for (const auto& h : prompt_hits) {
                if (!h.text.empty()) combined_texts.push_back(h.text);
            }
            for (const auto& h : title_hits) {
                if (!h.text.empty()) combined_texts.push_back(h.text);
            }
            for (const auto& h : dlg_hits) {
                if (!h.text.empty()) combined_texts.push_back(h.text);
            }
            // PR #1062：扩展并排月卡/季卡扫描并复用统一领奖恢复，同时严防登录/协议/更新/付费与通行证误点。
            const auto modal_hits = ctx.mapper->has_roi("blocking_modal")
                                        ? cached_ocr_roi(ctx, sctx, fp, fv, ctx.mapper->roi("blocking_modal"))
                                        : std::vector<OcrHit>{};
            if (abort_if_stopped()) {
                return res;
            }
            for (const auto& h : modal_hits) {
                if (!h.text.empty()) combined_texts.push_back(h.text);
            }
            const auto& lexicon = perception::default_ui_lexicon();
            const bool is_daily_card = is_daily_card_overlay_texts(combined_texts);
            const bool is_battle_pass_title =
                lexicon.contains_any(combined_texts, perception::LexiconCategory::BattlePassTitle);
            const std::vector<std::string> pay_check_texts =
                is_battle_pass_title ? combined_texts : filter_daily_card_low_days_renewal_lines(combined_texts);
            if (!bcast_guard.reward_guard_tripped &&
                !has_startup_unsafe_overlay_texts(combined_texts) &&
                !has_blocking_overlay_forbid_texts(combined_texts) &&
                !lexicon.has_exit_forbid(combined_texts) &&
                !lexicon.has_payment_or_forbid_risk(pay_check_texts) &&
                !lexicon.contains_any(pay_check_texts, perception::LexiconCategory::BattlePassPayForbid)) {
                const bool is_monthly_card = is_daily_card || lexicon.is_monthly_card_overlay(combined_texts);
                auto find_lex_hit = [&](perception::LexiconCategory cat) -> std::optional<OcrHit> {
                    for (const auto& kw : lexicon.keywords(cat)) {
                        for (const auto& h : prompt_hits) {
                            if (!kw.empty() && h.text.find(kw) != std::string::npos) {
                                return h;
                            }
                        }
                    }
                    return std::nullopt;
                };
                std::optional<OcrHit> cont;
                bool cont_is_reward_prompt = false;
                if (check_popups) {
                    cont = find_lex_hit(perception::LexiconCategory::BlockingOverlayPrompt);
                    if (cont.has_value()) {
                        cont_is_reward_prompt = true;
                    } else {
                        cont = find_lex_hit(perception::LexiconCategory::PostEntryDismissPrompt);
                    }
                }
                if (cont.has_value() || is_monthly_card) {
                    if (abort_if_stopped()) {
                        return res;
                    }
                    res.last_stage = StartGameStage::PostEntryPopup;
                    const bool use_reward_blank =
                        is_monthly_card || cont_is_reward_prompt || !cont.has_value() || cont->box.empty();
                    const Point target_pt = use_reward_blank
                                                ? reward_blank_point(*ctx.mapper)
                                                : cont->box.center();
                    if (ctx.touch->click(target_pt.x, target_pt.y)) {
                        ++res.popups_dismissed;
                        if (is_monthly_card) {
                            detail::emit_info(ctx, "检测到「种星月卡每日福利」/季卡每日福利弹窗，已点击左侧空白领取（累计 " +
                                                       std::to_string(res.popups_dismissed) + " 个）");
                        } else {
                            detail::emit_info(ctx, "关闭进游弹窗（" +
                                                       (cont.has_value() ? cont->text : std::string("领奖弹窗")) +
                                                       "，累计 " + std::to_string(res.popups_dismissed) + " 个）");
                        }
                        if (abort_if_stopped()) {
                            return res;
                        }
                        ctx.clock->sleep_s(0.5);
                        if (is_monthly_card || cont_is_reward_prompt) {
                            const auto follow = guard_post_reward_click(ctx, /*max_taps=*/3, /*allow_back_fallback=*/true);
                            res.popups_dismissed += follow.dismissed_clicks + follow.back_fallbacks;
                            if (follow.blocked_unsafe || follow.limit_exceeded) {
                                bcast_guard.trip_reward_guard(fv);
                                detail::emit_warn(ctx, "进游领奖弹窗守卫触发止损（" + follow.stop_reason +
                                                           "），已停止对该弹窗继续自动点击");
                            } else if (!follow.cleared && !follow.stop_reason.empty() && !abort_if_stopped()) {
                                detail::emit_warn(ctx, "进游领奖弹窗关闭后校验未确认清除（" + follow.stop_reason + "）");
                            }
                        }
                        if (abort_if_stopped()) {
                            return res;
                        }
                        last_action_at = ctx.clock->now_s();
                    } else if (abort_if_stopped()) {
                        return res;
                    }
                    continue;
                }
                if (check_popups) {
                    std::string overlay_kind;
                    if (detail::dismiss_blocking_overlay_if_safe(
                            ctx, fv, &overlay_kind, &bcast_guard.reward_guard_tripped)) {
                        res.last_stage = StartGameStage::PostEntryPopup;
                        ++res.popups_dismissed;
                        detail::emit_info(ctx, overlay_kind == "monthly_card"
                                                   ? ("检测到「种星月卡每日福利」弹窗，已点击领取（累计 " +
                                                      std::to_string(res.popups_dismissed) + " 个）")
                                                   : ("关闭进游奖励弹窗（累计 " +
                                                      std::to_string(res.popups_dismissed) + " 个）"));
                        if (abort_if_stopped()) {
                            return res;
                        }
                        ctx.clock->sleep_s(0.35);
                        last_action_at = ctx.clock->now_s();
                        continue;
                    }
                    if (bcast_guard.reward_guard_tripped) {
                        bcast_guard.trip_reward_guard(fv);
                    }
                    if (abort_if_stopped()) {
                        return res;
                    }
                }
                if (check_popups && !is_blank_splash && ctx.vision) {
                    if (const auto cx = ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.80); cx.has_value()) {
                        if (abort_if_stopped()) {
                            return res;
                        }
                        res.last_stage = StartGameStage::PostEntryPopup;
                        if (ctx.touch->click(cx->x, cx->y)) {
                            ++res.popups_dismissed;
                            detail::emit_info(ctx, "点击关闭 X 清理进游弹窗（累计 " +
                                                       std::to_string(res.popups_dismissed) + " 个）");
                            if (abort_if_stopped()) {
                                return res;
                            }
                            ctx.clock->sleep_s(0.8);
                            last_action_at = ctx.clock->now_s();
                        } else if (abort_if_stopped()) {
                            return res;
                        }
                        continue;
                    }
                }
            }
        }

        // 8. 全局子页面脱困尝试（Issue #20）：游戏已停留在全屏子页（如络米足迹/足迹手册/图鉴/手机菜单等）时，
        //    在安全护栏内有界尝试关闭返回主世界，避免 300s 干等直至 WORLD_HUD_TIMEOUT。
        if (!is_blank_splash && !bcast_guard.reward_guard_tripped) {
            constexpr int kMaxGlobalEscapeAttempts = 6;
            constexpr double kSubpageStallS = 3.0;
            constexpr double kGenericFallbackStallS = 8.0;
            constexpr double kEscapeCooldownS = 3.0;

            // 8a. 若触发退出游戏或退出/切换账号确认弹窗，只点「取消」绝不误退游戏或登出账号。
            if (detail::find_ocr_any(dlg_hits,
                                     {"退出游戏", "离开游戏", "确定退出", "确认退出",
                                      "退出账号", "退出登录", "登出", "切换账号", "退出当前账号", "是否退出"})
                    .has_value()) {
                if (const auto cancel_btn = detail::find_ocr_button_label(dlg_hits, {"取消", "继续游戏", "暂不退出"});
                    cancel_btn.has_value() && now - last_action_at >= 1.0) {
                    if (abort_if_stopped()) {
                        return res;
                    }
                    if (detail::click_hit_or(ctx, cancel_btn, cancel_btn->box.center())) {
                        detail::emit_info(ctx, "检测到退出游戏/退出账号确认弹窗，已点击取消防止误退。");
                        if (abort_if_stopped()) {
                            return res;
                        }
                        ctx.clock->sleep_s(0.6);
                        last_action_at = ctx.clock->now_s();
                        continue;
                    }
                }
            } else if (global_escape_attempts < kMaxGlobalEscapeAttempts) {
                const Rect subpage_header_roi =
                    ctx.mapper->map_roi({Anchor::TopLeft, 20.0, 12.0, 520.0, 110.0});
                const auto header_hits = cached_ocr_roi(ctx, sctx, fp, fv, subpage_header_roi);
                if (abort_if_stopped()) {
                    return res;
                }
                std::vector<std::string> guard_texts;
                guard_texts.reserve(dlg_hits.size() + header_hits.size());
                for (const auto& h : dlg_hits) {
                    if (!h.text.empty()) guard_texts.push_back(h.text);
                }
                for (const auto& h : header_hits) {
                    if (!h.text.empty()) guard_texts.push_back(h.text);
                }
                const bool has_forbid_text =
                    contains_any_keyword(guard_texts, blocking_overlay_forbid_keywords()) ||
                    contains_any_keyword(guard_texts,
                                         {"支付", "退出游戏", "离开游戏", "注销", "删除账号",
                                          "退出账号", "退出登录", "登出", "切换账号", "退出当前账号"});

                if (!has_forbid_text) {
                    const double last_progress_at = std::max(started, last_action_at);
                    const double stalled_s = now - last_progress_at;

                    // 8b. 残留手机菜单优先安全关闭。
                    if (now - last_action_at >= 1.5 && detail::is_phone_menu_open(ctx, fv)) {
                        if (abort_if_stopped()) {
                            return res;
                        }
                        detail::close_phone_menu(ctx);
                        if (abort_if_stopped()) {
                            return res;
                        }
                        ++global_escape_attempts;
                        ++res.popups_dismissed;
                        res.last_stage = StartGameStage::PostEntryPopup;
                        detail::emit_info(ctx, "启动等待检测到残留手机菜单，已尝试关闭返回主世界（第 " +
                                                   std::to_string(global_escape_attempts) + "/" +
                                                   std::to_string(kMaxGlobalEscapeAttempts) + " 次）");
                        last_action_at = ctx.clock->now_s();
                        last_escape_at = last_action_at;
                        continue;
                    }

                    // 8c. 不依赖 clicked_start/clicked_enter，优先使用 25 类 HUD 模型的精准关闭 X，其次回退模板匹配。
                    if (now - last_action_at >= 0.7 && (ml_gate.has_blocking_close_x() || ctx.vision != nullptr)) {
                        std::optional<Point> cx = ml_gate.has_blocking_close_x()
                                                      ? ml_gate.close_x
                                                      : (ctx.vision != nullptr
                                                             ? ctx.vision->claim.find_close_x(fv, *ctx.mapper, 0.78)
                                                             : std::nullopt);
                        if (cx.has_value()) {
                            if (abort_if_stopped()) {
                                return res;
                            }
                            if (ctx.touch->click(cx->x, cx->y)) {
                                ++global_escape_attempts;
                                ++res.popups_dismissed;
                                res.last_stage = StartGameStage::PostEntryPopup;
                                detail::emit_info(ctx, "启动等待识别到子页面关闭 X，已尝试退出（第 " +
                                                           std::to_string(global_escape_attempts) + "/" +
                                                           std::to_string(kMaxGlobalEscapeAttempts) + " 次）");
                                if (abort_if_stopped()) {
                                    return res;
                                }
                                ctx.clock->sleep_s(0.45);
                                last_action_at = ctx.clock->now_s();
                                last_escape_at = last_action_at;
                                continue;
                            } else if (abort_if_stopped()) {
                                return res;
                            }
                        }
                    }

                    // 8d. 已知非付费全屏子页（如络米足迹/足迹手册/图鉴/背包/邮箱等）点击通用 close_button。
                    static constexpr std::initializer_list<std::string_view> kKnownSubpageKeywords = {
                        "络米足迹", "足迹手册", "每日足迹", "每日足迹行为", "常驻足迹",
                        "图鉴", "背包", "邮箱", "邮件", "活动中心", "任务列表", "手册",
                        "好友", "衣橱", "穿搭", "家具", "设置",
                    };
                    if (stalled_s >= kSubpageStallS && now - last_escape_at >= kEscapeCooldownS) {
                        auto sub_hit = detail::find_ocr_any(header_hits, kKnownSubpageKeywords);
                        if (!sub_hit.has_value()) {
                            sub_hit = detail::find_ocr_any(dlg_hits, kKnownSubpageKeywords);
                        }
                        if (sub_hit.has_value()) {
                            if (abort_if_stopped()) {
                                return res;
                            }
                            const Point close_pt = ctx.mapper->point("close_button");
                            if (ctx.touch->click(close_pt.x, close_pt.y)) {
                                ++global_escape_attempts;
                                ++res.popups_dismissed;
                                res.last_stage = StartGameStage::PostEntryPopup;
                                detail::emit_info(ctx, "检测到停留在子页面（" + sub_hit->text +
                                                           "），已尝试全局退出返回主世界（第 " +
                                                           std::to_string(global_escape_attempts) + "/" +
                                                           std::to_string(kMaxGlobalEscapeAttempts) + " 次）");
                                if (abort_if_stopped()) {
                                    return res;
                                }
                                ctx.clock->sleep_s(0.8);
                                last_action_at = ctx.clock->now_s();
                                last_escape_at = last_action_at;
                                continue;
                            } else if (abort_if_stopped()) {
                                return res;
                            }
                        }
                    }

                    // 8e. 未知非空画面持续停滞兜底：交替尝试 close_button 与系统返回键（严格有界）。
                    //     冷启见过纯白/纯黑开屏后的前 50s 处于 Logo/动画到标题页过渡窗，以及点击「进入游戏」后
                    //     26s 内处于大世界 3D 场景冷加载窗，均严禁 8s 盲点右上角 (1212,46)（真实关闭 X 与已知子页
                    //     已由 8c/8d 处理）；同时背包图标已可见时同样禁止盲点 close_button。
                    const bool in_pre_title_boot_grace =
                        splash_hint_logged && !clicked_start && !clicked_enter && (now - started < 50.0);
                    const bool in_post_enter_load_grace =
                        clicked_enter && (now - enter_clicked_at < 26.0);
                    if (!in_pre_title_boot_grace && !in_post_enter_load_grace && !ml_gate.has_backpack &&
                        stalled_s >= kGenericFallbackStallS && now - last_escape_at >= 4.0 &&
                        stats.center_std >= 12.0) {
                        if (abort_if_stopped()) {
                            return res;
                        }
                        bool acted = false;
                        const bool try_back = (global_escape_attempts % 2 == 1);
                        if (try_back) {
                            acted = ctx.touch->click_key(common::kAndroidKeyBack);
                        }
                        if (!acted) {
                            const Point close_pt = ctx.mapper->point("close_button");
                            acted = ctx.touch->click(close_pt.x, close_pt.y);
                        }
                        if (acted) {
                            ++global_escape_attempts;
                            ++res.popups_dismissed;
                            res.last_stage = StartGameStage::PostEntryPopup;
                            detail::emit_info(ctx, std::string("等待主世界 HUD 停滞，已尝试全局退出子页面（") +
                                                       (try_back ? "返回键" : "关闭按钮") + "，第 " +
                                                       std::to_string(global_escape_attempts) + "/" +
                                                       std::to_string(kMaxGlobalEscapeAttempts) + " 次）");
                            if (abort_if_stopped()) {
                                return res;
                            }
                            ctx.clock->sleep_s(1.0);
                            last_action_at = ctx.clock->now_s();
                            last_escape_at = last_action_at;
                            continue;
                        } else if (abort_if_stopped()) {
                            return res;
                        }
                    }
                }
            }
        }

        ctx.clock->sleep_s(poll_s);
    }

    if (ctx.should_stop()) {
        apply_stop_attribution(res, "已手动停止等待进游");
        return res;
    }

    // 超时未见到主世界 HUD：必须返回失败并 post_stop，阻止后续日常任务在标题/登录页误跑。
    const StartGameStage final_stage = res.last_stage;
    res.success = false;
    res.world_ready = false;
    res.hud_confirmed = false;
    res.last_observed_stage = final_stage;
    res.elapsed_s = ctx.clock->now_s() - started;
    res.error_code = "WORLD_HUD_TIMEOUT";
    res.message = std::string("等待进入主世界 HUD 超时，最后阶段=") + start_game_stage_to_string(final_stage);
    ctx.emit_log(res.message);
    res.last_stage = StartGameStage::TimedOut;
    ctx.post_stop();
    res.stop_requested = true;
    return res;
}

namespace {

bool is_safe_result_filename(std::string_view name) {
    if (name.empty() || name.size() > 160) return false;
    if (name.find("..") != std::string_view::npos) return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == '\0') return false;
    }
    return true;
}

} // namespace

std::optional<ActiveTaskContext> read_active_task_context(const std::filesystem::path& result_dir) {
    if (result_dir.empty()) return std::nullopt;
    std::error_code ec;
    const auto active_path = result_dir / "active_task.json";
    if (!std::filesystem::is_regular_file(active_path, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream ifs(active_path, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
    const auto& obj = parsed.value;
    ActiveTaskContext ctx{};
    if (const auto* v = obj.find("executionId"); v && v->is_string()) ctx.execution_id = v->as_string();
    if (const auto* v = obj.find("taskInstanceId"); v && v->is_string()) ctx.task_instance_id = v->as_string();
    if (const auto* v = obj.find("taskAttempt"); v && v->is_number()) ctx.task_attempt = v->as_int(1);
    if (const auto* v = obj.find("displayGeneration"); v && v->is_number()) {
        ctx.display_generation = v->as_int64(0);
    }
    if (const auto* v = obj.find("taskName"); v && v->is_string()) ctx.task_name = v->as_string();
    if (const auto* v = obj.find("entry"); v && v->is_string()) ctx.entry = v->as_string();
    if (const auto* v = obj.find("resultFile"); v && v->is_string()) ctx.result_file = v->as_string();
    if (ctx.execution_id.empty() || ctx.task_instance_id.empty()) return std::nullopt;
    return ctx;
}

std::optional<TaskStopAttribution> read_stop_signal(const std::filesystem::path& result_dir,
                                                    std::string_view expected_execution_id) {
    if (result_dir.empty()) return std::nullopt;
    std::error_code ec;
    const auto signal_path = result_dir / "stop_signal.json";
    if (!std::filesystem::is_regular_file(signal_path, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream ifs(signal_path, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) return std::nullopt;
    const auto& obj = parsed.value;
    std::string exec_id;
    if (const auto* v = obj.find("executionId"); v && v->is_string()) {
        exec_id = v->as_string();
    }
    if (!expected_execution_id.empty() && exec_id != expected_execution_id) {
        return std::nullopt;
    }
    TaskStopAttribution attr{};
    if (const auto* v = obj.find("stopOrigin"); v && v->is_string()) {
        attr.stop_origin = v->as_string();
    }
    if (const auto* v = obj.find("errorCode"); v && v->is_string()) {
        attr.error_code = v->as_string();
    }
    if (const auto* v = obj.find("reason"); v && v->is_string()) {
        attr.reason = v->as_string();
    }
    attr.is_user_cancel = (attr.stop_origin == "USER_CANCEL");
    return attr;
}

std::string format_start_game_result_json(const StartGameResult& r,
                                          const ActiveTaskContext& task_ctx,
                                          std::string_view action_name) {
    JsonValue obj = JsonValue::object();
    obj.set("schemaVersion", 1);
    obj.set("executionId", task_ctx.execution_id);
    obj.set("taskInstanceId", task_ctx.task_instance_id);
    obj.set("taskAttempt", task_ctx.task_attempt);
    obj.set("displayGeneration", task_ctx.display_generation);
    obj.set("action", std::string(action_name));
    obj.set("ok", r.success);
    obj.set("success", r.success);
    obj.set("worldReady", r.world_ready);
    const std::string outcome = r.success
                                    ? std::string("SUCCEEDED")
                                    : (r.last_stage == StartGameStage::Stopped ? std::string("CANCELLED")
                                                                               : std::string("FAILED"));
    obj.set("outcome", outcome);
    std::string eff_error_code;
    if (!r.error_code.empty()) {
        eff_error_code = r.error_code;
    } else if (!r.success) {
        eff_error_code = (r.last_stage == StartGameStage::Stopped) ? "TASK_CANCELLED" : "WORLD_HUD_TIMEOUT";
    }
    obj.set("error_code", eff_error_code);
    if (!eff_error_code.empty()) {
        obj.set("errorCode", eff_error_code);
    } else {
        obj.set("errorCode", nullptr);
    }
    const StartGameStage reported_stage =
        (r.last_stage == StartGameStage::TimedOut) ? r.last_observed_stage : r.last_stage;
    const std::string stage_str(start_game_stage_to_string(reported_stage));
    const bool sensitive_guard =
        r.login_guard_triggered ||
        r.last_stage == StartGameStage::ManualLoginGuard ||
        r.last_stage == StartGameStage::ManualPolicyGuard ||
        r.last_observed_stage == StartGameStage::ManualLoginGuard ||
        r.last_observed_stage == StartGameStage::ManualPolicyGuard;
    obj.set("stage", stage_str);
    obj.set("lastStage", stage_str);
    obj.set("sensitiveGuard", sensitive_guard);
    obj.set("maturity", std::string(common::task_maturity_to_string(common::action_maturity(action_name))));
    obj.set("stopRequested", r.stop_requested);
    obj.set("elapsedMs", static_cast<std::int64_t>(std::llround(std::max(0.0, r.elapsed_s) * 1000.0)));
    obj.set("hudConfirmed", r.hud_confirmed);
    obj.set("startClicks", r.start_clicks);
    obj.set("enterClicks", r.enter_clicks);
    obj.set("popupsDismissed", r.popups_dismissed);
    if (!r.last_probe_detail.empty()) {
        obj.set("lastProbeDetail", r.last_probe_detail);
    }
    obj.set("detail", r.message);
    obj.set("message", r.message);
    return obj.dump();
}

bool write_task_result_atomic(const std::filesystem::path& result_dir,
                              const ActiveTaskContext& task_ctx,
                              std::string_view json_payload) {
    if (result_dir.empty() || !is_safe_result_filename(task_ctx.result_file)) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(result_dir, ec);
    if (ec) return false;
    const auto canonical_root = std::filesystem::weakly_canonical(result_dir, ec);
    if (ec) return false;
    const auto target_path = std::filesystem::weakly_canonical(canonical_root / task_ctx.result_file, ec);
    if (ec) return false;
    if (target_path.parent_path() != canonical_root) {
        return false;
    }
    if (std::filesystem::is_symlink(target_path, ec)) {
        return false;
    }

    // 原子重命名发生在 CustomAction 返回 MaaBool 之前，确保 MaaTaskerWait 返回瞬间结果已落盘可读。
    return common::write_file_atomic(
        target_path, json_payload, common::AtomicWriteMode::Fast, nullptr, /*create_parent_dirs=*/false);
}

} // namespace petit
