#include "petit/services/dialogue_service.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"

namespace petit::services {

namespace {

struct DialogueServiceProfile {
    std::vector<std::string> broadcast_keywords = {
        "每日星光播报", "星光播报", "每日播报", "嗒啦",
    };
    int max_dark_broadcast_clicks = DialogueService::kMaxDarkBroadcastClicks;
    int max_cream_fallback_clicks = DialogueService::kMaxCreamFallbackClicks;
    double dark_broadcast_min_diff = DialogueService::kDarkBroadcastMinDiff;
    double min_fallback_tap_gap_s = DialogueService::kMinFallbackTapGapS;
    int cream_miss_grace_frames = 2;
};

std::shared_ptr<const DialogueServiceProfile> load_dialogue_profile(const ResourceResolver* resolver) {
    static const auto kDef = std::make_shared<const DialogueServiceProfile>();
    if (resolver == nullptr) {
        return kDef;
    }
    struct CacheEntry {
        std::string fingerprint;
        std::shared_ptr<const DialogueServiceProfile> prof;
    };
    static std::mutex g_mtx;
    static CacheEntry g_cache;
    const std::string fp = common::TaskProfile::layer_fingerprint(resolver, "task_profiles/l2_guards.json");
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        if (g_cache.fingerprint == fp && g_cache.prof != nullptr) {
            return g_cache.prof;
        }
    }
    const auto prof = common::TaskProfile::load(resolver, "task_profiles/l2_guards.json");
    const auto sec = prof.root().section("dialogue_service");
    auto cfg = std::make_shared<DialogueServiceProfile>();
    const DialogueServiceProfile def{};
    cfg->broadcast_keywords = sec.read_string_list("broadcast_keywords", def.broadcast_keywords, true);
    cfg->max_dark_broadcast_clicks = sec.read_int("max_dark_broadcast_clicks", def.max_dark_broadcast_clicks, 1, 20);
    cfg->max_cream_fallback_clicks = sec.read_int("max_cream_fallback_clicks", def.max_cream_fallback_clicks, 1, 20);
    cfg->dark_broadcast_min_diff = sec.read_double("dark_broadcast_min_diff", def.dark_broadcast_min_diff, 0.1, 50.0);
    cfg->min_fallback_tap_gap_s = sec.read_double("min_fallback_tap_gap_s", def.min_fallback_tap_gap_s, 0.05, 5.0);
    cfg->cream_miss_grace_frames = sec.read_int("cream_miss_grace_frames", def.cream_miss_grace_frames, 0, 10);
    std::shared_ptr<const DialogueServiceProfile> out = std::move(cfg);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_cache.fingerprint = fp;
        g_cache.prof = out;
    }
    return out;
}

bool has_broadcast_keyword(const std::vector<std::string>& texts,
                           const std::vector<std::string>& kws) noexcept {
    for (const auto& t : texts) {
        if (common::contains_any(t, kws)) {
            return true;
        }
    }
    return false;
}

} // namespace

DialogueService::DialogueService(DialogueDetectHooks hooks) : hooks_(std::move(hooks)) {}

Rect DialogueService::broadcast_ocr_roi(const CoordMapper& mapper) {
    return mapper.map_roi({Anchor::BottomCenter, -460.0, -210.0, 920.0, 200.0});
}

Image DialogueService::extract_broadcast_core_gray(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || frame.channels() < 3) {
        return {};
    }
    const Rect base_core = mapper.map_roi({Anchor::BottomCenter, -250.0, -175.0, 505.0, 105.0});
    const Rect roi = CoordMapper::scale_bottom_anchored_roi(
                         base_core, mapper.safe_rect().bottom(), frame.height(), mapper.vertical_scale(), 0)
                         .clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return {};
    }
    const Image gray = to_gray8(frame.subview(roi));
    if (gray.empty()) {
        return {};
    }
    return resize(gray.view(), 64, 16, InterpMode::Area);
}

void DialogueService::ensure_frame_perceived(perception::FramePerception& fp, const ServiceContext& ctx) {
    const FrameKey key = fp.frame_key();
    if (frame_cache_.valid && frame_cache_.key == key && fp.cached_dialogue().has_value()) {
        return;
    }

    // 通过 FramePerception 懒槽位确保同帧仅计算 1 次视觉特征。
    const auto& dp = fp.get_or_compute_dialogue([&](const ImageView& frame) -> perception::DialoguePerception {
        perception::DialoguePerception out{};
        frame_cache_ = FrameDetailCache{};
        frame_cache_.valid = true;
        frame_cache_.key = key;

        if (frame.empty() || ctx.mapper == nullptr) {
            return out;
        }
        const CoordMapper& mapper = *ctx.mapper;

        // 1. 优先跑主模板检测（detect 内部已校验奶油气泡与三点等待）。
        std::optional<DialogueHit> hit;
        if (hooks_.detect) {
            hit = hooks_.detect(frame, mapper);
        } else if (ctx.dialogue != nullptr) {
            hit = ctx.dialogue->detect(frame, mapper);
        }

        frame_cache_.hit = hit;
        if (hit.has_value()) {
            out.has_dialogue_hit = true;
            out.has_cream_bubble = true;
            out.choice_pills = hit->choice_boxes;
            out.confidence = std::max(hit->cc_score, hit->sq_score);
            if (hit->kind == DialogueKind::Choice && !hit->box.empty()) {
                out.advance_pt = hit->box.center();
            } else {
                out.advance_pt = mapper.point("dialogue_continue");
            }
            if (hooks_.compute_ink_signature) {
                frame_cache_.ink_sig = hooks_.compute_ink_signature(frame, mapper);
            } else {
                frame_cache_.ink_sig = DialogueDetector::compute_bubble_ink_signature(frame, mapper);
            }
            return out;
        }

        // 2. 模板未命中时检查奶油气泡体（仅 1 次）。
        const bool has_cream = hooks_.has_cream_bubble
                                   ? hooks_.has_cream_bubble(frame, mapper)
                                   : DialogueDetector::has_cream_bubble_body(frame, mapper);
        out.has_cream_bubble = has_cream;

        if (has_cream) {
            out.advance_pt = mapper.point("dialogue_continue");
            // 仅扫描 1 次选项胶囊（防 quote 模板漏检时误点选项）。
            out.choice_pills = hooks_.find_choice_pills
                                   ? hooks_.find_choice_pills(frame, mapper)
                                   : DialogueDetector::find_choice_pills(frame, mapper);
            // 无选项胶囊时检查是否处于三点等待波浪态。
            if (out.choice_pills.empty()) {
                if (hooks_.has_waiting_dots) {
                    frame_cache_.has_waiting_dots = hooks_.has_waiting_dots(frame, mapper);
                } else if (ctx.dialogue != nullptr) {
                    frame_cache_.has_waiting_dots = ctx.dialogue->has_waiting_dots(frame, mapper);
                } else {
                    static const DialogueDetector kFallbackDotsDetector{};
                    frame_cache_.has_waiting_dots = kFallbackDotsDetector.has_waiting_dots(frame, mapper);
                }
            }
            if (hooks_.compute_ink_signature) {
                frame_cache_.ink_sig = hooks_.compute_ink_signature(frame, mapper);
            } else {
                frame_cache_.ink_sig = DialogueDetector::compute_bubble_ink_signature(frame, mapper);
            }
            return out;
        }

        // 3. 无奶油气泡时仍需扫描 1 次选项胶囊（如纯深色胶囊「呼叫救援 / 取消」）与底部暗色星光播报框。
        out.choice_pills = hooks_.find_choice_pills
                               ? hooks_.find_choice_pills(frame, mapper)
                               : DialogueDetector::find_choice_pills(frame, mapper);
        out.has_dark_broadcast = hooks_.has_dark_broadcast
                                     ? hooks_.has_dark_broadcast(frame, mapper)
                                     : DialogueDetector::has_dark_broadcast_box(frame, mapper);
        if (out.has_dark_broadcast) {
            out.advance_pt = mapper.point("dialogue_continue");
        }
        return out;
    });

    // 若调用方外部已预先通过 store_dialogue 填充了槽位（未经过上方 lambda），补齐最小帧缓存键。
    if (!frame_cache_.valid || !(frame_cache_.key == key)) {
        frame_cache_ = FrameDetailCache{};
        frame_cache_.valid = true;
        frame_cache_.key = key;
        if (dp.has_dialogue_hit) {
            DialogueHit synth{};
            synth.kind = dp.choice_pills.empty() ? DialogueKind::Teardrop : DialogueKind::Choice;
            synth.choice_boxes = dp.choice_pills;
            if (!dp.choice_pills.empty()) {
                synth.box = dp.choice_pills.front();
            }
            frame_cache_.hit = std::move(synth);
        }
    }
}

const perception::DialoguePerception& DialogueService::perceive(
    perception::FramePerception& fp,
    const ServiceContext& ctx) {
    ensure_frame_perceived(fp, ctx);
    return *fp.cached_dialogue();
}

DialogueVerdict DialogueService::evaluate(
    perception::FramePerception& fp,
    const ServiceContext& ctx,
    const GuardPolicy& policy,
    double now_s) {
    PETIT_OP_SPAN(common::OpCategory::Dialogue, "dialogue_eval");
    DialogueVerdict verdict{};
    verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return verdict;
    }

    const FrameKey key = fp.frame_key();
    ensure_frame_perceived(fp, ctx);

    const bool is_new_frame = !last_state_frame_valid_ || !(last_state_frame_key_ == key);
    if (is_new_frame) {
        last_state_frame_valid_ = true;
        last_state_frame_key_ = key;
    }

    const auto dlg_cfg = load_dialogue_profile(ctx.resolver);
    const perception::DialoguePerception& dp = *fp.cached_dialogue();
    const ImageView& frame = fp.frame();
    const CoordMapper& mapper = *ctx.mapper;
    const perception::UiLexicon& lexicon = ctx.active_lexicon();

    auto commit_verdict = [](DialogueVerdict v) -> DialogueVerdict {
        return v;
    };

    // ---- 1. 工作台 / 沙滩纯奶油误报排除区（仅抑制无模板命中的纯奶油兜底） ----
    bool effective_cream = dp.has_cream_bubble;
    if (effective_cream && !dp.has_dialogue_hit) {
        if (policy.exclude_workbench_cream) {
            const bool workbench_hit =
                !policy.is_workbench_ui || policy.is_workbench_ui(frame, mapper);
            if (workbench_hit) {
                effective_cream = false;
                verdict.excluded_by_policy = true;
                verdict.detail = "workbench_cream_excluded";
            }
        }
        if (effective_cream && policy.exclude_beach_cream && dp.choice_pills.empty()) {
            const bool idle_hud = fp.cached_hud().has_value()
                                      ? fp.cached_hud()->is_idle_hud
                                      : ctx.probe_idle_hud(frame);
            const bool zero_hunger_visible =
                fp.cached_food().has_value()
                    ? fp.cached_food()->hunger_zero
                    : (ctx.food != nullptr &&
                       ctx.food->match_hunger_zero(frame, mapper) >= FoodVision::kZeroMaskCcThreshold);
            if (idle_hud || zero_hunger_visible) {
                effective_cream = false;
                verdict.excluded_by_policy = true;
                verdict.detail = "beach_cream_excluded";
            }
        }
    }

    // ---- 2. 模板命中或奶油气泡含选项胶囊 ----
    const bool has_template_hit = frame_cache_.hit.has_value();
    const bool is_choice =
        (has_template_hit && frame_cache_.hit->kind == DialogueKind::Choice) ||
        (effective_cream && !dp.choice_pills.empty());

    if (has_template_hit || is_choice) {
        verdict.bubble_active = true;
        if (is_new_frame) {
            rebound_guard_.on_bubble_visible(now_s);
            cream_miss_streak_ = 0;
        }

        if (is_choice) {
            verdict.kind = DialogueKind::Choice;
            const std::vector<Rect>& boxes =
                has_template_hit && !frame_cache_.hit->choice_boxes.empty()
                    ? frame_cache_.hit->choice_boxes
                    : dp.choice_pills;

            if (policy.pause_on_dialogue_choice) {
                if (is_new_frame) {
                    prev_choice_boxes_.clear();
                }
                verdict.status = DialogueStatus::PausedOnChoice;
                verdict.detail = "pause_on_choice";
                return commit_verdict(verdict);
            }

            if (rebound_guard_.should_block_advance(DialogueKind::Choice, now_s, frame_cache_.ink_sig)) {
                verdict.status = DialogueStatus::ReboundBlocked;
                verdict.detail = "choice_rebound_guard";
                return commit_verdict(verdict);
            }

            // 两帧胶囊位置稳定确认，防止选项滑入动画中途误选。
            const bool settled = boxes.empty() || dialogue_choice_boxes_settled(prev_choice_boxes_, boxes);
            if (!settled) {
                if (is_new_frame) {
                    prev_choice_boxes_ = boxes;
                    choice_empty_ocr_streak_ = 0;
                }
                verdict.status = DialogueStatus::ChoiceSettling;
                verdict.detail = "choice_boxes_settling";
                return commit_verdict(verdict);
            }

            // 经 FramePerception 缓存读取选项区 OCR，先查付费硬阻断，再查敏感选项黑名单；
            // OCR 失败时保守挂起（严禁 fail-open 绕过黑名单直接放行点击）。
            if (ctx.ocr.valid() &&
                (policy.skip_sensitive_dialogue_choices || !policy.custom_dialogue_blacklist.empty())) {
                const Rect menu_roi = dialogue_choice_menu_roi(
                    boxes, mapper.roi("dialogue_choice"), frame.width(), frame.height());
                const auto ocr_res = fp.get_ocr_roi(ctx.ocr, menu_roi);
                if (!ocr_res.ok()) {
                    verdict.status = DialogueStatus::ChoiceSettling;
                    verdict.error_code =
                        (ocr_res.code != ErrorCode::None) ? ocr_res.code : ErrorCode::PerceptionOcrFailed;
                    verdict.detail = "choice_ocr_failed_conservative";
                    return commit_verdict(verdict);
                }
                const std::vector<std::string> texts = perception::extract_ocr_texts(ocr_res.value);
                if (texts.empty() && choice_empty_ocr_streak_ < 1) {
                    if (is_new_frame) {
                        ++choice_empty_ocr_streak_;
                    }
                    verdict.status = DialogueStatus::ChoiceSettling;
                    verdict.detail = "choice_ocr_fade_in";
                    return commit_verdict(verdict);
                }
                if (is_new_frame) {
                    choice_empty_ocr_streak_ = 0;
                }
                if (lexicon.has_payment_or_forbid_risk(texts) || lexicon.has_exit_forbid(texts)) {
                    verdict.status = DialogueStatus::ForbidBlocked;
                    verdict.error_code = ErrorCode::GuardPaymentRiskBlocked;
                    verdict.detail = "choice_payment_or_exit_forbid";
                    return commit_verdict(verdict);
                }
                const auto blocked = lexicon.match_dialogue_blacklist(
                    texts, policy.skip_sensitive_dialogue_choices, policy.custom_dialogue_blacklist);
                if (blocked.has_value()) {
                    verdict.status = DialogueStatus::SensitiveChoiceBlocked;
                    verdict.matched_keyword = *blocked;
                    verdict.detail = "choice_blacklist_matched";
                    return commit_verdict(verdict);
                }
            }

            verdict.status = DialogueStatus::ReadyToAdvance;
            verdict.source = DialogueAdvanceSource::ChoicePill;
            if (has_template_hit && !frame_cache_.hit->box.empty()) {
                verdict.click_pt = frame_cache_.hit->box.center();
            } else if (!boxes.empty()) {
                verdict.click_pt = boxes.front().center();
            } else {
                verdict.click_pt = mapper.point("dialogue_continue");
            }
            return commit_verdict(verdict);
        }

        // 常规泪滴 / 逐字打字推进。
        if (is_new_frame) {
            prev_choice_boxes_.clear();
            choice_empty_ocr_streak_ = 0;
        }
        const DialogueKind kind = frame_cache_.hit->kind;
        verdict.kind = kind;
        if (kind == DialogueKind::Typing && !policy.tap_while_typing) {
            verdict.status = DialogueStatus::WaitingDots;
            verdict.detail = "typing_wait";
            return commit_verdict(verdict);
        }
        if (rebound_guard_.should_block_advance(kind, now_s, frame_cache_.ink_sig)) {
            verdict.status = DialogueStatus::ReboundBlocked;
            verdict.detail = "dialogue_rebound_guard";
            return commit_verdict(verdict);
        }
        verdict.status = DialogueStatus::ReadyToAdvance;
        verdict.source = DialogueAdvanceSource::TemplateHit;
        verdict.click_pt = mapper.point("dialogue_continue");
        return commit_verdict(verdict);
    }

    // ---- 3. 奶油气泡仍在但无模板命中：先查三点波浪，再走有界防漏检兜底 ----
    if (effective_cream) {
        verdict.bubble_active = true;
        if (frame_cache_.has_waiting_dots) {
            if (is_new_frame) {
                rebound_guard_.on_waiting_dots(now_s, frame_cache_.ink_sig);
                cream_miss_streak_ = 0;
                prev_choice_boxes_.clear();
            }
            verdict.status = DialogueStatus::WaitingDots;
            verdict.waiting_dots = true;
            verdict.detail = "waiting_dots";
            return commit_verdict(verdict);
        }

        // 检查底部播报/对话区是否命中付费/退出禁词（走 FramePerception 单帧 OCR 缓存；失败保守挂起不放行）。
        if (ctx.ocr.valid()) {
            const auto bcast_ocr = fp.get_ocr_roi(ctx.ocr, broadcast_ocr_roi(mapper));
            if (!bcast_ocr.ok()) {
                verdict.status = DialogueStatus::WaitingDots;
                verdict.error_code =
                    (bcast_ocr.code != ErrorCode::None) ? bcast_ocr.code : ErrorCode::PerceptionOcrFailed;
                verdict.detail = "cream_fallback_ocr_failed";
                return commit_verdict(verdict);
            }
            const auto texts = perception::extract_ocr_texts(bcast_ocr.value);
            if (lexicon.has_payment_or_forbid_risk(texts) || lexicon.has_exit_forbid(texts)) {
                verdict.status = DialogueStatus::ForbidBlocked;
                verdict.error_code = ErrorCode::GuardPaymentRiskBlocked;
                verdict.detail = "cream_fallback_forbid_blocked";
                return commit_verdict(verdict);
            }
        }

        if (is_new_frame) {
            rebound_guard_.on_bubble_visible(now_s);
            if (last_cream_fallback_sig_.valid &&
                DialogueDetector::bubble_ink_changed(last_cream_fallback_sig_, frame_cache_.ink_sig)) {
                cream_fallback_clicks_ = 0;
            }
            ++cream_miss_streak_;
        }

        if (cream_miss_streak_ <= dlg_cfg->cream_miss_grace_frames) {
            verdict.status = DialogueStatus::WaitingDots;
            verdict.detail = "cream_miss_grace";
            return commit_verdict(verdict);
        }
        if (cream_fallback_clicks_ >= dlg_cfg->max_cream_fallback_clicks) {
            verdict.status = DialogueStatus::ReboundBlocked;
            verdict.detail = "cream_fallback_limit";
            return commit_verdict(verdict);
        }
        if (rebound_guard_.in_close_rebound_window(now_s) ||
            (now_s - last_advance_s_) < dlg_cfg->min_fallback_tap_gap_s) {
            verdict.status = DialogueStatus::ReboundBlocked;
            verdict.detail = "cream_fallback_cooldown";
            return commit_verdict(verdict);
        }
        verdict.status = DialogueStatus::ReadyToAdvance;
        verdict.source = DialogueAdvanceSource::CreamFallback;
        verdict.kind = DialogueKind::Teardrop;
        verdict.click_pt = mapper.point("dialogue_continue");
        return commit_verdict(verdict);
    }

    // ---- 4. 暗色星光播报框 / 底部播报 OCR（含 3 次熔断与禁词硬阻断；OCR 失败保守挂起） ----
    if (dp.has_dark_broadcast) {
        const bool idle_hud = fp.cached_hud().has_value()
                                  ? fp.cached_hud()->is_idle_hud
                                  : ctx.probe_idle_hud(frame);
        bool ocr_broadcast_kw = false;
        if (ctx.ocr.valid()) {
            const auto bcast_ocr = fp.get_ocr_roi(ctx.ocr, broadcast_ocr_roi(mapper));
            if (!bcast_ocr.ok()) {
                verdict.status = DialogueStatus::WaitingDots;
                verdict.error_code =
                    (bcast_ocr.code != ErrorCode::None) ? bcast_ocr.code : ErrorCode::PerceptionOcrFailed;
                verdict.detail = "broadcast_ocr_failed";
                return commit_verdict(verdict);
            }
            const auto texts = perception::extract_ocr_texts(bcast_ocr.value);
            if (lexicon.has_payment_or_forbid_risk(texts) || lexicon.has_exit_forbid(texts)) {
                verdict.status = DialogueStatus::ForbidBlocked;
                verdict.error_code = ErrorCode::GuardPaymentRiskBlocked;
                verdict.detail = "broadcast_forbid_blocked";
                return commit_verdict(verdict);
            }
            ocr_broadcast_kw = has_broadcast_keyword(texts, dlg_cfg->broadcast_keywords);
        }

        if (ocr_broadcast_kw) {
            if (is_new_frame) {
                dark_broadcast_clicks_ = 0;
                dark_broadcast_tripped_ = false;
                last_dark_broadcast_gray_ = {};
                rebound_guard_.on_bubble_visible(now_s);
            }
            verdict.bubble_active = true;
            verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
            if (rebound_guard_.in_close_rebound_window(now_s)) {
                verdict.status = DialogueStatus::ReboundBlocked;
                verdict.detail = "broadcast_rebound_guard";
                return commit_verdict(verdict);
            }
            verdict.status = DialogueStatus::ReadyToAdvance;
            verdict.source = DialogueAdvanceSource::BroadcastOcr;
            verdict.kind = DialogueKind::Teardrop;
            verdict.click_pt = mapper.point("dialogue_continue");
            return commit_verdict(verdict);
        }

        if (!idle_hud) {
            if (dark_broadcast_tripped_ || dark_broadcast_clicks_ >= dlg_cfg->max_dark_broadcast_clicks) {
                dark_broadcast_tripped_ = true;
                verdict.status = DialogueStatus::DarkBroadcastTripped;
                verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
                verdict.detail = "dark_broadcast_circuit_tripped";
                return commit_verdict(verdict);
            }
            if (!frame_cache_.dark_gray_computed) {
                frame_cache_.dark_broadcast_gray = extract_broadcast_core_gray(frame, mapper);
                frame_cache_.dark_gray_computed = true;
            }
            if (!last_dark_broadcast_gray_.empty() && !frame_cache_.dark_broadcast_gray.empty() &&
                common::mean_absdiff_roi_gray(last_dark_broadcast_gray_.view(),
                                              frame_cache_.dark_broadcast_gray.view(),
                                              {},
                                              1,
                                              255.0) < dlg_cfg->dark_broadcast_min_diff) {
                dark_broadcast_tripped_ = true;
                verdict.status = DialogueStatus::DarkBroadcastTripped;
                verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
                verdict.detail = "dark_broadcast_frame_unchanged";
                return commit_verdict(verdict);
            }
            if (is_new_frame) {
                rebound_guard_.on_bubble_visible(now_s);
            }
            verdict.bubble_active = true;
            verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
            if (rebound_guard_.in_close_rebound_window(now_s)) {
                verdict.status = DialogueStatus::ReboundBlocked;
                verdict.detail = "dark_broadcast_rebound_guard";
                return commit_verdict(verdict);
            }
            verdict.status = DialogueStatus::ReadyToAdvance;
            verdict.source = DialogueAdvanceSource::DarkBroadcastVisual;
            verdict.kind = DialogueKind::Teardrop;
            verdict.click_pt = mapper.point("dialogue_continue");
            return commit_verdict(verdict);
        }
    }

    // ---- 5. 无有效对话：推进防回弹关窗状态机 ----
    if (is_new_frame) {
        rebound_guard_.on_bubble_absent(now_s);
        prev_choice_boxes_.clear();
        choice_empty_ocr_streak_ = 0;
        cream_miss_streak_ = 0;
        cream_fallback_clicks_ = 0;
        last_cream_fallback_sig_ = {};
        if (!dp.has_dark_broadcast) {
            dark_broadcast_clicks_ = 0;
            dark_broadcast_tripped_ = false;
            last_dark_broadcast_gray_ = {};
        }
    }
    return commit_verdict(verdict);
}

DialogueAdvanceResult DialogueService::advance(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy) {
    PETIT_OP_SPAN(common::OpCategory::Dialogue, "dialogue_advance");
    DialogueAdvanceResult res{};
    if (ctx.should_stop()) {
        res.error_code = ErrorCode::TaskCancelled;
        res.message = "dialogue_service: stopped";
        return res;
    }
    const double now_s = ctx.clock.now_s();
    res.verdict = evaluate(fp, ctx, policy, now_s);
    res.error_code = res.verdict.error_code;

    if (!res.verdict.should_advance()) {
        res.message = res.verdict.detail;
        return res;
    }

    if (!policy.can_act_dialogue()) {
        res.deferred_by_policy = true;
        res.message = "dialogue_service: deferred by GuardPolicy";
        return res;
    }

    if (ctx.touch == nullptr || ctx.mapper == nullptr) {
        res.error_code = ErrorCode::EnvRuntimeUnavailable;
        res.message = "dialogue_service: touch or mapper unavailable";
        return res;
    }

    policy.prepare_touch_safely(ctx.touch);
    if (!ctx.touch->click(res.verdict.click_pt.x, res.verdict.click_pt.y)) {
        res.error_code = ErrorCode::TaskInternalError;
        res.message = "dialogue_service: touch click failed";
        return res;
    }

    const double after_s = ctx.clock.now_s();
    last_advance_s_ = after_s;
    rebound_guard_.on_advanced(res.verdict.kind, after_s, frame_cache_.ink_sig);

    if (res.verdict.source == DialogueAdvanceSource::ChoicePill) {
        prev_choice_boxes_.clear();
        choice_empty_ocr_streak_ = 0;
    } else if (res.verdict.source == DialogueAdvanceSource::CreamFallback) {
        ++cream_fallback_clicks_;
        last_cream_fallback_sig_ = frame_cache_.ink_sig;
    } else if (res.verdict.source == DialogueAdvanceSource::DarkBroadcastVisual) {
        if (!frame_cache_.dark_gray_computed) {
            frame_cache_.dark_broadcast_gray = extract_broadcast_core_gray(fp.frame(), *ctx.mapper);
            frame_cache_.dark_gray_computed = true;
        }
        last_dark_broadcast_gray_ = Image::from_view(frame_cache_.dark_broadcast_gray.view());
        ++dark_broadcast_clicks_;
        res.verdict.dark_broadcast_clicks = dark_broadcast_clicks_;
        const auto dlg_cfg = load_dialogue_profile(ctx.resolver);
        if (dark_broadcast_clicks_ >= dlg_cfg->max_dark_broadcast_clicks) {
            dark_broadcast_tripped_ = true;
        }
    }

    res.acted = true;
    res.message = "dialogue_advanced";
    return res;
}

void DialogueService::reset() noexcept {
    rebound_guard_.reset();
    frame_cache_ = FrameDetailCache{};
    prev_choice_boxes_.clear();
    choice_empty_ocr_streak_ = 0;
    dark_broadcast_clicks_ = 0;
    dark_broadcast_tripped_ = false;
    last_dark_broadcast_gray_ = {};
    cream_miss_streak_ = 0;
    cream_fallback_clicks_ = 0;
    last_cream_fallback_sig_ = {};
    last_advance_s_ = -1e9;
    last_state_frame_valid_ = false;
}

} // namespace petit::services
