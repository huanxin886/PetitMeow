#include "petit/services/overlay_guard.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "overlay_network_internal.hpp"
#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"

namespace petit::services {

namespace {

constexpr double kRewardOwnedMinScore = 0.70;

bool has_pure_exit_confirm(const std::vector<std::string>& texts,
                           const std::vector<std::string>& kws) noexcept {
    for (const auto& t : texts) {
        if (common::contains_any(t, kws)) return true;
    }
    return false;
}

bool is_reward_owned_detail_hit_with(const OcrHit& hit, const Rect& owned_roi,
                                     std::string_view owned_prefix, double min_score) {
    if (hit.score < min_score || owned_roi.empty() || owned_prefix.empty()) return false;
    if (!hit.box.empty()) {
        const Point c = hit.box.center();
        if (c.x < owned_roi.x || c.x >= owned_roi.right() || c.y < owned_roi.y || c.y >= owned_roi.bottom()) {
            return false;
        }
    }
    const std::string compact = common::compact_ascii_ws(hit.text);
    if (compact.size() < owned_prefix.size() || compact.compare(0, owned_prefix.size(), owned_prefix) != 0) {
        return false;
    }
    std::size_t pos = owned_prefix.size();
    if (pos < compact.size()) {
        if (compact[pos] == ':') pos += 1;
        else if (pos + 3 <= compact.size() && compact.compare(pos, 3, "：") == 0) pos += 3;
    }
    while (pos < compact.size()) {
        const unsigned char c = static_cast<unsigned char>(compact[pos]);
        if ((c >= '0' && c <= '9') || c == ',') pos += 1;
        else if (pos + 3 <= compact.size() && compact.compare(pos, 3, "，") == 0) pos += 3;
        else return false;
    }
    return true;
}

bool has_reward_owned_detail_hits_with(const std::vector<OcrHit>& hits, const Rect& owned_roi,
                                       std::string_view owned_prefix, double min_score) {
    for (const auto& h : hits) {
        if (is_reward_owned_detail_hit_with(h, owned_roi, owned_prefix, min_score)) return true;
    }
    return false;
}

std::string join_texts(const std::vector<std::string>& texts) {
    std::string out;
    for (const auto& t : texts) {
        const std::string_view trimmed = common::trim_ascii_view(t);
        if (!trimmed.empty()) out.append(trimmed);
    }
    return out;
}

OverlayVerdict make_payment_blocked_verdict(std::string risk_category,
                                            std::string matched_text,
                                            std::string detail) {
    OverlayVerdict v{};
    v.kind = OverlayKind::PaymentRiskBlocked;
    v.error_code = ErrorCode::GuardPaymentRiskBlocked;
    v.safe_to_act = false;
    v.risk_category = std::move(risk_category);
    v.matched_text = std::move(matched_text);
    v.detail = std::move(detail);
    return v;
}

std::optional<OcrHit> find_safe_battle_pass_claim_hit(const std::vector<OcrHit>& hits,
                                                      const perception::UiLexicon& lexicon) {
    for (const auto& h : hits) {
        if (!h.text.empty() &&
            lexicon.contains_any(h.text, perception::LexiconCategory::BattlePassFreeClaim) &&
            lexicon.is_battle_pass_button_safe(h.text)) {
            return h;
        }
    }
    return std::nullopt;
}

} // namespace

Point reward_safe_blank_point(const CoordMapper& mapper) {
    return mapper.has_point("reward_blank")
               ? mapper.point("reward_blank")
               : mapper.map_point({Anchor::BottomLeft, 160.0, -180.0});
}

Rect reward_owned_detail_roi(const CoordMapper& mapper) {
    return mapper.has_roi("reward_item_owned")
               ? mapper.roi("reward_item_owned")
               : mapper.map_roi({Anchor::Center, 100.0, -150.0, 220.0, 150.0});
}

bool is_reward_owned_detail_hit(const OcrHit& hit, const Rect& owned_roi) {
    return is_reward_owned_detail_hit_with(hit, owned_roi, "持有", kRewardOwnedMinScore);
}

bool has_reward_owned_detail_hits(const std::vector<OcrHit>& hits, const Rect& owned_roi) {
    return has_reward_owned_detail_hits_with(hits, owned_roi, "持有", kRewardOwnedMinScore);
}

// ---- OverlayGuard 核心评估与受控执行 ----

OverlayGuard::OverlayGuard(SessionNetworkQuota* shared_quota, OverlayDetectHooks hooks)
    : quota_(shared_quota != nullptr ? shared_quota : &shared_session_network_quota()),
      hooks_(std::move(hooks)) {}

OverlayGuard::FrameKey OverlayGuard::make_frame_key(const perception::FramePerception& fp,
                                                    const OverlayEvalOptions& opts) noexcept {
    return FrameKey{
        fp.frame_key(),
        opts.check_network_modal,
        opts.require_network_visual_cue,
        opts.check_blocking_overlays,
        opts.check_friend_summary,
        opts.check_incoming_call,
    };
}

OverlayVerdict OverlayGuard::evaluate_overlay(
    perception::FramePerception& fp,
    const ServiceContext& ctx,
    const GuardPolicy& /*policy*/,
    double now_s,
    const OverlayEvalOptions& opts) {
    PETIT_OP_SPAN(common::OpCategory::GuardOverlay, "overlay_eval");
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return {};
    }

    const FrameKey key = make_frame_key(fp, opts);
    auto finalize_quota = [&](OverlayVerdict v) -> OverlayVerdict {
        if (v.kind == OverlayKind::NetworkDisconnect) {
            v.retries_in_window = quota_->retries_in_window(now_s);
            if (!quota_->can_attempt(now_s)) {
                v.network_quota_exhausted = true;
                v.safe_to_act = false;
                v.requires_stop = true;
                v.error_code = ErrorCode::GuardNetworkCircuitOpen;
                v.detail = quota_->config().enabled ? "network_quota_exhausted" : "network_reconnect_disabled";
            }
        }
        return v;
    };

    if (frame_cache_.valid && frame_cache_.key == key) {
        return finalize_quota(frame_cache_.base_verdict);
    }

    const ImageView& frame = fp.frame();
    const CoordMapper& mapper = *ctx.mapper;
    const perception::UiLexicon& lexicon = ctx.active_lexicon();

    // 视觉特征按项懒补算并写回 FramePerception::OverlayPerception：
    // - 同帧已测过的项绝不重复计算；
    // - 同帧后续变 opts 新开启某项预检时精准补算该项，绝不漏检；
    // - has_blocking_modal 仅反映居中弹窗预检/居中弹窗命中，不被来电或好友总结污染。
    const VisualFrameKey vkey = fp.frame_key();
    if (!visual_state_.valid || !(visual_state_.key == vkey)) {
        visual_state_ = VisualCheckState{};
        visual_state_.valid = true;
        visual_state_.key = vkey;
        if (fp.cached_overlay().has_value()) {
            const auto& existing = *fp.cached_overlay();
            const bool full_cached =
                !existing.detected_kind.empty() && !existing.detected_kind.starts_with("partial");
            visual_state_.incoming_call_checked = full_cached || existing.incoming_call_detected;
            visual_state_.friend_summary_checked = full_cached || existing.friend_summary_detected;
            visual_state_.center_modal_cue = existing.has_blocking_modal;
        }
    }

    perception::OverlayPerception base_ov =
        fp.cached_overlay().has_value()
            ? *fp.cached_overlay()
            : fp.get_or_compute_overlay([&](const ImageView&) -> perception::OverlayPerception {
                  return perception::OverlayPerception{};
              });

    bool ov_mutated = false;
    if (opts.check_incoming_call && !visual_state_.incoming_call_checked) {
        visual_state_.incoming_call_checked = true;
        const auto call_hit = hooks_.detect_incoming_call
                                  ? hooks_.detect_incoming_call(frame, mapper)
                                  : detect_incoming_call_popup(frame, mapper);
        if (call_hit.has_value()) {
            base_ov.incoming_call_detected = true;
            base_ov.incoming_call_hangup = call_hit->hangup;
            base_ov.incoming_call_answer = call_hit->answer;
        } else {
            base_ov.incoming_call_detected = false;
        }
        ov_mutated = true;
    }
    if (opts.check_friend_summary && !visual_state_.friend_summary_checked) {
        visual_state_.friend_summary_checked = true;
        const auto fhit = hooks_.detect_friend_summary
                              ? hooks_.detect_friend_summary(frame, mapper)
                              : detect_friend_summary_popup(frame, mapper);
        if (fhit.has_value()) {
            base_ov.friend_summary_detected = true;
            base_ov.friend_summary_close = fhit->close_pt;
            base_ov.friend_summary_score = fhit->score;
        } else {
            base_ov.friend_summary_detected = false;
        }
        ov_mutated = true;
    }
    if (opts.check_network_modal && opts.require_network_visual_cue && !visual_state_.center_modal_cue_checked) {
        visual_state_.center_modal_cue_checked = true;
        visual_state_.center_modal_cue = hooks_.detect_center_modal_cue
                                             ? hooks_.detect_center_modal_cue(frame, mapper)
                                             : detect_center_modal_cue_fast(frame, mapper);
        base_ov.has_blocking_modal = visual_state_.center_modal_cue;
        ov_mutated = true;
    }
    if (ov_mutated) {
        fp.store_overlay(base_ov);
    }

    perception::OverlayPerception updated_ov = base_ov;
    OverlayVerdict verdict{};

    auto store_and_return = [&](OverlayVerdict v) -> OverlayVerdict {
        const bool full_visual = visual_state_.incoming_call_checked && visual_state_.friend_summary_checked;
        const std::string_view kind_sv = overlay_kind_to_string(v.kind);
        updated_ov.detected_kind =
            full_visual ? std::string(kind_sv)
                        : (v.detected() ? ("partial:" + std::string(kind_sv)) : std::string("partial"));
        updated_ov.has_payment_risk = (v.kind == OverlayKind::PaymentRiskBlocked);
        updated_ov.has_monthly_card_popup = (v.kind == OverlayKind::MonthlyCardReward);
        updated_ov.has_battle_pass_popup = (v.kind == OverlayKind::BattlePassFreeClaim);
        const bool is_center_modal =
            v.kind == OverlayKind::NetworkFatalRisk ||
            v.kind == OverlayKind::PaymentRiskBlocked ||
            v.kind == OverlayKind::NetworkDisconnect ||
            v.kind == OverlayKind::BattlePassFreeClaim ||
            v.kind == OverlayKind::MonthlyCardReward ||
            v.kind == OverlayKind::RewardPopup ||
            v.kind == OverlayKind::GuideModal ||
            v.kind == OverlayKind::BlankCloseOverlay;
        updated_ov.has_blocking_modal = visual_state_.center_modal_cue || is_center_modal;
        fp.store_overlay(std::move(updated_ov));
        frame_cache_.valid = true;
        frame_cache_.key = key;
        frame_cache_.base_verdict = v;
        return finalize_quota(std::move(v));
    };

    // 统一经 FramePerception 单帧 ROI OCR 缓存查询（每个 ROI 同帧最多触发 1 次 OCR）。
    std::vector<OcrHit> modal_hits;
    std::vector<OcrHit> prompt_hits;
    std::vector<std::string> modal_texts;
    std::vector<std::string> prompt_texts;
    std::vector<std::string> combined_texts;

    const bool need_modal_ocr =
        ctx.ocr.valid() &&
        (opts.check_blocking_overlays ||
         (opts.check_network_modal && (!opts.require_network_visual_cue || visual_state_.center_modal_cue)));
    if (need_modal_ocr) {
        const auto mres = fp.get_ocr_roi(ctx.ocr, mapper.roi("blocking_modal"));
        if (mres.ok()) {
            modal_hits = mres.value;
            modal_texts = perception::extract_ocr_texts(modal_hits);
        }
    }
    if (ctx.ocr.valid() && opts.check_blocking_overlays) {
        const auto pres = fp.get_ocr_roi(ctx.ocr, mapper.roi("blocking_prompt"));
        if (pres.ok()) {
            prompt_hits = pres.value;
            prompt_texts = perception::extract_ocr_texts(prompt_hits);
        }
    }
    combined_texts.reserve(modal_texts.size() + prompt_texts.size());
    combined_texts.insert(combined_texts.end(), modal_texts.begin(), modal_texts.end());
    combined_texts.insert(combined_texts.end(), prompt_texts.begin(), prompt_texts.end());

    const auto guard_cfg = detail::load_overlay_guard_profile(ctx.resolver);
    const auto net_cfg = detail::load_overlay_network_profile(ctx.resolver);

    // 优先级 1：人工登录 / 异地顶号 / 验证码 / 账号封禁（0 点击 + 停机）。
    if (opts.check_network_modal && !combined_texts.empty()) {
        const std::string joined_lower = common::to_lower_ascii(join_texts(combined_texts));
        if (const std::string risk_cat = detail::detect_manual_login_risk(joined_lower, *net_cfg); !risk_cat.empty()) {
            verdict.kind = OverlayKind::NetworkFatalRisk;
            verdict.error_code = ErrorCode::GuardNetworkCircuitOpen;
            verdict.requires_stop = true;
            verdict.safe_to_act = false;
            verdict.risk_category = risk_cat;
            verdict.matched_text = join_texts(combined_texts);
            verdict.detail = "manual_login_or_security_risk";
            return store_and_return(std::move(verdict));
        }
    }

    // 优先级 2：纯退出确认弹窗与严格付费/充值/开通/进阶/解锁硬阻断（无条件零点击，报 GUARD_PAYMENT_RISK_BLOCKED）。
    // 注意：网络断线双按钮弹窗左侧按钮为「退出游戏」、右侧为「重新连接」，故不能用裸「退出游戏」先于断线判定拦截。
    if (!combined_texts.empty()) {
        const perception::BattlePassVerdict bp = lexicon.evaluate_battle_pass(combined_texts);
        // 仅在非通行证每日福利卡弹窗上过滤严格匹配的低天数续期提醒行，其余全部文本照常执行完整 BattlePassPayForbid 硬阻断。
        const std::vector<std::string> pay_check_texts =
            bp.is_battle_pass ? combined_texts : filter_daily_card_low_days_renewal_lines(combined_texts);
        const bool has_pure_exit = has_pure_exit_confirm(combined_texts, guard_cfg->pure_exit_confirm_keywords);
        const bool has_strict_pay =
            lexicon.contains_any(pay_check_texts, perception::LexiconCategory::BattlePassPayForbid);
        if (has_pure_exit || has_strict_pay || (bp.is_battle_pass && bp.blocked_by_pay_forbid)) {
            return store_and_return(make_payment_blocked_verdict(
                has_pure_exit ? "pure_exit" : "payment_risk",
                (bp.is_battle_pass && !bp.matched_forbid.empty()) ? bp.matched_forbid : join_texts(combined_texts),
                (bp.is_battle_pass && bp.blocked_by_pay_forbid)
                    ? "battle_pass_payment_risk_blocked"
                    : (has_pure_exit ? "pure_exit_blocked" : "payment_or_forbid_blocked")));
        }

        // 优先级 3：网络断线重连弹窗（内部严格避开左侧退出/取消与付费按钮）。
        if (opts.check_network_modal) {
            if (const auto btn = detail::locate_safe_reconnect_button(modal_hits, mapper, lexicon, *net_cfg); btn.has_value()) {
                verdict.kind = OverlayKind::NetworkDisconnect;
                verdict.safe_to_act = true;
                verdict.action_pt = *btn;
                verdict.matched_text = join_texts(modal_texts);
                verdict.detail = "network_disconnect_detected";
                return store_and_return(std::move(verdict));
            }
        }

        // 非网络断线弹窗：补齐常规遮罩完整禁词拦截（含「退出游戏」「消耗」「前往」及 PR #1062 EN/VI 购买词，仅过滤真实每日福利卡低天数续期行）。
        const bool has_exit = lexicon.has_exit_forbid(combined_texts);
        const bool has_overlay_forbid =
            has_blocking_overlay_forbid_texts(combined_texts) ||
            lexicon.has_payment_or_forbid_risk(pay_check_texts);
        if (has_exit || has_overlay_forbid) {
            return store_and_return(make_payment_blocked_verdict(
                has_exit ? "pure_exit" : "payment_risk",
                join_texts(combined_texts),
                has_exit ? "pure_exit_blocked" : "payment_or_forbid_blocked"));
        }

        // 优先级 4：通行证 / 战令免费安全领取（已排除一切 pay_forbid 词）。
        if (opts.check_blocking_overlays && bp.safe_to_claim()) {
            std::optional<OcrHit> claim_hit = find_safe_battle_pass_claim_hit(prompt_hits, lexicon);
            if (!claim_hit.has_value()) {
                claim_hit = find_safe_battle_pass_claim_hit(modal_hits, lexicon);
            }
            verdict.kind = OverlayKind::BattlePassFreeClaim;
            verdict.safe_to_act = true;
            verdict.action_pt = (claim_hit.has_value() && !claim_hit->box.empty())
                                    ? claim_hit->box.center()
                                    : reward_safe_blank_point(mapper);
            verdict.matched_text = bp.matched_free_claim;
            verdict.detail = "battle_pass_free_claim";
            return store_and_return(std::move(verdict));
        }

        // 优先级 5：月卡 / 季卡每日福利安全领奖（已通过上方完整付费/退出硬阻断，支持 PR #1062 并排拆行与英文季卡）。
        if (opts.check_blocking_overlays &&
            (lexicon.is_safe_monthly_card_overlay(combined_texts) ||
             is_daily_card_overlay_texts(combined_texts))) {
            verdict.kind = OverlayKind::MonthlyCardReward;
            verdict.safe_to_act = true;
            verdict.action_pt = reward_safe_blank_point(mapper);
            verdict.matched_text = join_texts(combined_texts);
            verdict.detail = "monthly_card_safe_reward";
            return store_and_return(std::move(verdict));
        }
    }

    // 优先级 6：教学「知道了」 / 领奖遮挡 / 唯一「点击空白处关闭」。
    if (opts.check_blocking_overlays && !combined_texts.empty()) {
        const bool has_guide_ctx = lexicon.has_guide_modal_context(combined_texts);
        auto find_guide_btn = [&](const std::vector<OcrHit>& hits) -> std::optional<Point> {
            for (const auto& h : hits) {
                if (lexicon.is_guide_modal_button(h.text, has_guide_ctx) && !h.box.empty()) {
                    return h.box.center();
                }
            }
            return std::nullopt;
        };
        std::optional<Point> guide_pt = find_guide_btn(modal_hits);
        if (!guide_pt.has_value()) {
            guide_pt = find_guide_btn(prompt_hits);
        }
        if (guide_pt.has_value()) {
            verdict.kind = OverlayKind::GuideModal;
            verdict.safe_to_act = true;
            verdict.action_pt = *guide_pt;
            verdict.detail = "guide_modal";
            return store_and_return(std::move(verdict));
        }

        const bool has_prompt = lexicon.contains_any(prompt_texts, perception::LexiconCategory::BlockingOverlayPrompt);
        const bool has_title = lexicon.contains_any(modal_texts, perception::LexiconCategory::BlockingOverlayTitle);
        const bool has_blank = lexicon.contains_any(combined_texts, perception::LexiconCategory::BlankClosePrompt);

        if (has_prompt || has_title ||
            (ctx.is_reward_visual_overlay && ctx.is_reward_visual_overlay(frame, mapper))) {
            verdict.kind = OverlayKind::RewardPopup;
            verdict.safe_to_act = true;
            verdict.action_pt = reward_safe_blank_point(mapper);
            verdict.detail = "reward_overlay";
            return store_and_return(std::move(verdict));
        }

        if (has_blank) {
            std::vector<OcrHit> blank_hits;
            for (const auto& h : prompt_hits) {
                if (lexicon.contains_any(h.text, perception::LexiconCategory::BlankClosePrompt)) {
                    blank_hits.push_back(h);
                }
            }
            if (blank_hits.empty()) {
                for (const auto& h : modal_hits) {
                    if (lexicon.contains_any(h.text, perception::LexiconCategory::BlankClosePrompt)) {
                        blank_hits.push_back(h);
                    }
                }
            }
            if (blank_hits.size() == 1u) {
                verdict.kind = OverlayKind::BlankCloseOverlay;
                verdict.safe_to_act = true;
                verdict.action_pt = blank_hits.front().box.empty()
                                        ? mapper.point("blocking_dismiss")
                                        : blank_hits.front().box.center();
                verdict.detail = "unique_blank_close";
                return store_and_return(std::move(verdict));
            }
        }
    }

    // 优先级 7：好友互动总结。
    if (opts.check_friend_summary) {
        if (base_ov.friend_summary_detected) {
            bool confirmed = !ctx.ocr.valid();
            if (ctx.ocr.valid()) {
                const auto tres = fp.get_ocr_roi(ctx.ocr, mapper.map_roi(kFriendSummaryTitleRoiSpec));
                if (tres.ok()) {
                    const auto title_texts = perception::extract_ocr_texts(tres.value);
                    if (lexicon.has_exit_forbid(title_texts) || lexicon.has_payment_or_forbid_risk(title_texts)) {
                        verdict.kind = OverlayKind::PaymentRiskBlocked;
                        verdict.error_code = ErrorCode::GuardPaymentRiskBlocked;
                        verdict.detail = "friend_summary_forbid_blocked";
                        return store_and_return(std::move(verdict));
                    }
                    confirmed = lexicon.is_friend_summary(title_texts);
                }
            }
            if (confirmed) {
                verdict.kind = OverlayKind::FriendSummary;
                verdict.safe_to_act = true;
                verdict.action_pt = base_ov.friend_summary_close;
                verdict.detail = "friend_summary_visual_confirmed";
                return store_and_return(std::move(verdict));
            }
        } else if (!combined_texts.empty() && lexicon.is_friend_summary(combined_texts)) {
            verdict.kind = OverlayKind::FriendSummary;
            verdict.safe_to_act = true;
            verdict.action_pt = locate_friend_summary_close_button(frame, mapper)
                                    .value_or(mapper.map_point(kFriendSummaryClosePointSpec));
            verdict.detail = "friend_summary_ocr_confirmed";
            return store_and_return(std::move(verdict));
        }
    }

    // 优先级 8：右上角友邻来电胶囊。
    if (opts.check_incoming_call && base_ov.incoming_call_detected) {
        verdict.kind = OverlayKind::IncomingCall;
        verdict.safe_to_act = true;
        verdict.action_pt = base_ov.incoming_call_hangup;
        verdict.detail = "incoming_call";
        return store_and_return(std::move(verdict));
    }

    return store_and_return(std::move(verdict));
}

OverlayHandleResult OverlayGuard::dismiss_reward_popup_loop(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy,
    int max_taps,
    bool assume_already_clicked,
    int required_clean_frames) {
    PETIT_OP_SPAN(common::OpCategory::GuardOverlay, "dismiss_reward");
    OverlayHandleResult res{};
    res.kind = OverlayKind::RewardPopup;
    // 内部复核循环使用局部 FramePerception，绝不把栈上临时 Image 视图写入调用方 fp（防 UAF）；
    // 一旦期间产生点击或返回键变更画面状态，退出前统一失效调用方 fp 槽位并清本守卫帧缓存。
    struct CallerFpInvalidateGuard {
        OverlayGuard& self;
        perception::FramePerception& caller_fp;
        const OverlayHandleResult& result;
        ~CallerFpInvalidateGuard() noexcept {
            if (result.handled || result.clicks > 0 || result.back_fallbacks > 0) {
                caller_fp.invalidate();
                self.reset_frame_cache();
            }
        }
    } caller_fp_guard{*this, fp, res};

    if (!policy.can_act_overlay()) {
        res.deferred_by_policy = true;
        res.message = "overlay_guard: reward dismiss deferred by GuardPolicy";
        return res;
    }
    if (ctx.touch == nullptr || ctx.mapper == nullptr || !ctx.capture_frame) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "overlay_guard: runtime dependencies unavailable";
        return res;
    }

    policy.prepare_touch_safely(ctx.touch);
    const auto guard_cfg = detail::load_overlay_guard_profile(ctx.resolver);
    const int tap_limit = std::clamp(max_taps, 1, 8);
    const Point blank_pt = reward_safe_blank_point(*ctx.mapper);
    const Rect owned_roi = reward_owned_detail_roi(*ctx.mapper);
    const perception::UiLexicon& lexicon = ctx.active_lexicon();

    bool had_prior_click = assume_already_clicked;
    int consecutive_popup_frames = 0;
    int clean_confirm_streak = 0;
    const int need_clean_frames = std::clamp(required_clean_frames, 1, 3);
    const int max_detail_recoveries = guard_cfg->max_reward_detail_recoveries;
    const int max_rounds = tap_limit + max_detail_recoveries + need_clean_frames + 2;
    perception::FramePerception local_fp;

    for (int round = 0; round < max_rounds; ++round) {
        if (ctx.should_stop()) {
            res.error_code = ErrorCode::TaskCancelled;
            res.message = "overlay_guard: stopped";
            return res;
        }
        auto cap = ctx.capture_scoped(local_fp);
        if (!cap.ok()) {
            res.error_code = cap.code;
            res.message = cap.error;
            return res;
        }

        std::vector<OcrHit> owned_hits;
        std::vector<std::string> all_texts;
        bool ocr_failed = false;
        ErrorCode ocr_err = ErrorCode::None;
        if (ctx.ocr.valid()) {
            auto collect_roi = [&](const Rect& r, std::vector<OcrHit>* out_hits = nullptr) {
                const auto o = local_fp.get_ocr_roi(ctx.ocr, r);
                if (!o.ok()) {
                    ocr_failed = true;
                    if (ocr_err == ErrorCode::None) {
                        ocr_err = o.code;
                    }
                    return;
                }
                if (out_hits != nullptr) {
                    *out_hits = o.value;
                }
                auto tx = perception::extract_ocr_texts(o.value);
                all_texts.insert(all_texts.end(), tx.begin(), tx.end());
            };
            collect_roi(ctx.mapper->roi("reward_prompt"));
            collect_roi(ctx.mapper->roi("reward_title"));
            collect_roi(ctx.mapper->roi("blocking_modal"));
            if (ctx.mapper->has_roi("center_dialog")) {
                collect_roi(ctx.mapper->roi("center_dialog"));
            }
            if (had_prior_click) {
                collect_roi(owned_roi, &owned_hits);
            }
        }

        const bool has_owned_detail =
            had_prior_click && has_reward_owned_detail_hits_with(
                                   owned_hits, owned_roi, guard_cfg->reward_owned_prefix, guard_cfg->reward_owned_min_score);
        const bool has_reward_text =
            lexicon.contains_any(all_texts, perception::LexiconCategory::BlockingOverlayPrompt) ||
            lexicon.contains_any(all_texts, perception::LexiconCategory::BlockingOverlayTitle) ||
            lexicon.is_monthly_card_overlay(all_texts) ||
            is_daily_card_overlay_texts(all_texts);
        const bool has_reward_visual =
            ctx.is_reward_visual_overlay && ctx.is_reward_visual_overlay(local_fp.frame(), *ctx.mapper);
        if (ocr_failed) {
            res.cleared = false;
            res.error_code = (ocr_err != ErrorCode::None) ? ocr_err : ErrorCode::PerceptionOcrFailed;
            res.message = "overlay_guard: reward popup verification OCR failed";
            return res;
        }
        if (!has_owned_detail && !has_reward_text && !has_reward_visual) {
            ++clean_confirm_streak;
            // 月卡/季卡双卡首击后第二层「获得物品 / 恭喜获得」弹窗可能晚于 0.45s 淡入：
            // 仅当调用方显式要求多帧清场复核（required_clean_frames >= 2）时，再短等 0.35s 复核确认彻底清场。
            if (had_prior_click && clean_confirm_streak < need_clean_frames && round + 1 < max_rounds) {
                ctx.clock.sleep_s(0.35);
                continue;
            }
            res.cleared = true;
            return res;
        }
        clean_confirm_streak = 0;

        const bool is_battle_pass_title =
            lexicon.contains_any(all_texts, perception::LexiconCategory::BattlePassTitle);
        const std::vector<std::string> pay_check_texts =
            is_battle_pass_title ? all_texts : filter_daily_card_low_days_renewal_lines(all_texts);
        if (lexicon.has_exit_forbid(all_texts) ||
            has_blocking_overlay_forbid_texts(all_texts) ||
            lexicon.has_payment_or_forbid_risk(pay_check_texts) ||
            lexicon.contains_any(pay_check_texts, perception::LexiconCategory::BattlePassPayForbid)) {
            res.blocked_unsafe = true;
            res.cleared = false;
            res.error_code = ErrorCode::GuardPaymentRiskBlocked;
            res.message = "overlay_guard: reward popup hit payment/forbid risk";
            ctx.emit_warn("[GUARD_PAYMENT_RISK_BLOCKED] 领奖弹窗命中付费/风险关键词，已零点击阻断");
            return res;
        }

        res.handled = true;
        if (has_owned_detail) {
            consecutive_popup_frames = 0;
            if (res.detail_recoveries >= max_detail_recoveries) {
                res.error_code = ErrorCode::GuardOverlayTimeout;
                res.message = "overlay_guard: reward item detail recovery limit exceeded";
                return res;
            }
            if (!ctx.touch->click(blank_pt.x, blank_pt.y)) {
                res.error_code = ErrorCode::TaskInternalError;
                res.message = "overlay_guard: reward owned detail dismiss click failed";
                return res;
            }
            ++res.detail_recoveries;
            ++res.clicks;
            ctx.emit_log("领奖后检测到物品详情「持有」，点击左侧空白 (" +
                         std::to_string(blank_pt.x) + "," + std::to_string(blank_pt.y) +
                         ") 关闭（第 " + std::to_string(res.detail_recoveries) + "/" +
                         std::to_string(max_detail_recoveries) + " 次）");
            ctx.clock.sleep_s(guard_cfg->dismiss_sleep_s);
            continue;
        }

        ++consecutive_popup_frames;
        if (consecutive_popup_frames >= 2 && policy.allow_back_key && res.back_fallbacks == 0) {
            if (ctx.touch->click_key(common::kAndroidKeyBack)) {
                ++res.back_fallbacks;
                had_prior_click = true;
                ctx.emit_log("左侧空白点击后领奖弹窗仍未消失，已触发返回键兜底（第 1 次）");
                ctx.clock.sleep_s(guard_cfg->dismiss_sleep_s);
                continue;
            }
        }

        if ((res.clicks - res.detail_recoveries) >= tap_limit) {
            res.error_code = ErrorCode::GuardOverlayTimeout;
            res.message = "overlay_guard: reward popup dismiss limit exceeded";
            return res;
        }

        if (!ctx.touch->click(blank_pt.x, blank_pt.y)) {
            res.error_code = ErrorCode::TaskInternalError;
            res.message = "overlay_guard: reward blank click failed";
            return res;
        }
        ++res.clicks;
        had_prior_click = true;
        ctx.clock.sleep_s(guard_cfg->dismiss_sleep_s);
    }

    res.error_code = ErrorCode::GuardOverlayTimeout;
    res.message = "overlay_guard: reward popup loop exceeded";
    return res;
}

OverlayHandleResult OverlayGuard::handle_overlay(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const OverlayVerdict& verdict,
    const GuardPolicy& policy) {
    PETIT_OP_SPAN(common::OpCategory::GuardOverlay, "overlay_handle");
    OverlayHandleResult res{};
    res.kind = verdict.kind;
    res.error_code = verdict.error_code;
    res.retries_in_window = verdict.retries_in_window;
    // 任意触控发生后统一失效调用方 fp 感知槽位（同时保持其自有 frame 视图有效不悬空）。
    struct CallerFpInvalidateGuard {
        OverlayGuard& self;
        perception::FramePerception& caller_fp;
        const OverlayHandleResult& result;
        ~CallerFpInvalidateGuard() noexcept {
            if (result.handled || result.clicks > 0 || result.back_fallbacks > 0) {
                caller_fp.invalidate();
                self.reset_frame_cache();
            }
        }
    } caller_fp_guard{*this, fp, res};

    if (!verdict.detected()) {
        res.cleared = true;
        return res;
    }
    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "overlay_guard: stopped";
        return res;
    }

    if (verdict.kind == OverlayKind::NetworkFatalRisk) {
        policy.prepare_touch_safely(ctx.touch);
        res.blocked_unsafe = true;
        res.requires_stop = true;
        res.error_code = ErrorCode::GuardNetworkCircuitOpen;
        res.message = "overlay_guard: fatal manual login or security risk blocked";
        ctx.emit_risk(verdict.risk_category.empty() ? "manual_login" : verdict.risk_category, res.message);
        return res;
    }
    if (verdict.kind == OverlayKind::PaymentRiskBlocked) {
        res.blocked_unsafe = true;
        res.error_code = ErrorCode::GuardPaymentRiskBlocked;
        res.message = "overlay_guard: payment/forbid risk blocked without click";
        ctx.emit_warn("[GUARD_PAYMENT_RISK_BLOCKED] 命中付费/开通/进阶/退出风险词，已严格拦截零点击");
        return res;
    }
    if (verdict.kind == OverlayKind::NetworkDisconnect) {
        return handle_network_disconnect(ctx, fp, verdict, policy);
    }

    const auto guard_cfg = detail::load_overlay_guard_profile(ctx.resolver);
    if (verdict.kind == OverlayKind::IncomingCall) {
        if (!policy.can_act_incoming_call()) {
            res.deferred_by_policy = true;
            res.message = "overlay_guard: incoming call deferred by GuardPolicy";
            return res;
        }
        if (ctx.touch == nullptr) {
            res.error_code = ErrorCode::EnvRuntimeUnavailable;
            res.message = "overlay_guard: touch unavailable";
            return res;
        }
        policy.prepare_touch_safely(ctx.touch);
        const int contact = (!policy.release_joystick_before_act &&
                             ctx.touch->is_pressed(0) &&
                             ctx.touch->capability().max_contacts > 2)
                                ? 2
                                : 0;
        if (!ctx.touch->click(verdict.action_pt.x, verdict.action_pt.y, contact)) {
            res.error_code = ErrorCode::TaskInternalError;
            res.message = "overlay_guard: incoming call click failed";
            return res;
        }
        res.handled = true;
        res.cleared = true;
        res.clicks = 1;
        res.message = "incoming_call_hung_up";
        ctx.clock.sleep_s(guard_cfg->call_hangup_sleep_s);
        return res;
    }

    if (!policy.can_act_overlay()) {
        res.deferred_by_policy = true;
        res.message = "overlay_guard: overlay dismiss deferred by GuardPolicy";
        return res;
    }
    if (!verdict.safe_to_act) {
        res.blocked_unsafe = true;
        res.error_code = (verdict.error_code != ErrorCode::None) ? verdict.error_code : ErrorCode::GuardPaymentRiskBlocked;
        res.message = "overlay_guard: verdict not marked safe_to_act";
        return res;
    }
    if (ctx.touch == nullptr) { res.error_code = ErrorCode::EnvRuntimeUnavailable; res.message = "overlay_guard: touch unavailable"; return res; }

    policy.prepare_touch_safely(ctx.touch);
    if (!ctx.touch->click(verdict.action_pt.x, verdict.action_pt.y)) {
        res.error_code = ErrorCode::TaskInternalError;
        res.message = "overlay_guard: overlay click failed";
        return res;
    }
    res.handled = true;
    res.clicks = 1;

    if (verdict.kind == OverlayKind::FriendSummary) {
        ctx.clock.sleep_s(guard_cfg->friend_summary_sleep_s);
        res.cleared = true;
        res.message = "friend_summary_closed";
        return res;
    }
    if (verdict.kind == OverlayKind::GuideModal || verdict.kind == OverlayKind::BlankCloseOverlay) {
        ctx.clock.sleep_s(guard_cfg->dismiss_sleep_s);
        res.cleared = true;
        res.message = (verdict.kind == OverlayKind::GuideModal) ? "guide_modal_closed" : "blank_close_dismissed";
        return res;
    }

    ctx.clock.sleep_s(guard_cfg->dismiss_sleep_s);
    if (ctx.capture_frame) {
        const int post_clean_frames = (verdict.kind == OverlayKind::MonthlyCardReward) ? 2 : 1;
        const OverlayHandleResult post = dismiss_reward_popup_loop(
            ctx, fp, policy, /*max_taps=*/3, /*assume_already_clicked=*/true, post_clean_frames);
        res.clicks += post.clicks;
        res.detail_recoveries = post.detail_recoveries;
        res.back_fallbacks = post.back_fallbacks;
        res.blocked_unsafe = post.blocked_unsafe;
        res.cleared = post.cleared;
        res.error_code = post.error_code;
        if (!post.cleared && !post.message.empty()) {
            res.message = post.message;
        }
        return res;
    }

    res.cleared = true;
    res.message = std::string(overlay_kind_to_string(verdict.kind)) + "_handled";
    return res;
}

} // namespace petit::services
