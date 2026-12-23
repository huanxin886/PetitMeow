#include "fishing_core.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace petit::detail {

double score_catch_toast_visual(const ImageView& fv, const CoordMapper& mapper) {
    return fishing_core::score_catch_toast_frame(fv, mapper);
}

namespace {

// 严格鱼塘模式（strict_pond_result=true）对话/吐司 OCR 提取：
// - 拒绝任何断线词与低置信/越界碎片；
// - 兼容动词前缀（钓到/钓上/捕获/获得）、数量前缀（+1 鱼名）及已通过备忘录过滤的纯 catch_toast 鱼名，避免误杀真鱼获。
CatchOcrInfo strict_pond_extract_ocr(TaskContext& ctx,
                                     const ImageView& frame,
                                     Rect roi,
                                     bool dialogue,
                                     bool& out_line_snap,
                                     bool* out_friend_toast = nullptr) {
    CatchOcrInfo info{};
    if (frame.empty() || !ctx.ocr || ctx.should_stop()) return info;
    roi = roi.clamped(frame.width(), frame.height());
    if (roi.empty()) return info;
    const auto hits = ocr_roi(ctx, frame, roi);
    std::vector<OcrHit> verified;
    std::vector<std::string> texts;
    for (const auto& hit : hits) {
        if (is_line_snap_texts({hit.text})) {
            out_line_snap = true;
            return {};
        }
        if (!dialogue && is_friend_catch_toast_text(hit.text)) {
            if (out_friend_toast != nullptr) *out_friend_toast = true;
            return {};
        }
        const double min_score = dialogue ? 0.70 : 0.65;
        if (!std::isfinite(hit.score) || hit.score < min_score || hit.box.w < 8 || hit.box.h < 5 ||
            hit.box.x < roi.x || hit.box.y < roi.y ||
            hit.box.w > roi.w || hit.box.h > roi.h ||
            hit.box.x > roi.right() - hit.box.w || hit.box.y > roi.bottom() - hit.box.h) {
            continue;
        }
        const auto& t = hit.text;
        const bool has_verb_or_bracket =
            t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
            t.find("捕获") != std::string::npos || t.find("获得") != std::string::npos ||
            t.find("+") != std::string::npos || t.find("＋") != std::string::npos ||
            (dialogue && (t.find("「") != std::string::npos || t.find("《") != std::string::npos));
        if (dialogue && !has_verb_or_bracket) {
            continue;
        }
        verified.push_back(hit);
        texts.push_back(t);
    }
    if (verified.empty()) {
        return info;
    }
    // 复用与 catch_ocr_hit_usable 一致的边界过滤后，统一交由 extract_catch_info 剥离【焕彩】与形容词修饰句。
    std::vector<std::string> usable_texts;
    usable_texts.reserve(verified.size());
    for (const auto& h : verified) {
        if (roi.w > 0 && roi.h > 0) {
            if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) continue;
            if (h.box.x - roi.x <= 4) continue;
        }
        usable_texts.push_back(h.text);
    }
    if (usable_texts.empty()) {
        return info;
    }
    const CatchOcrInfo parsed = extract_catch_info(usable_texts, dialogue);
    info.name = parsed.name;
    info.is_radiant = info.name.has_value() && (parsed.is_radiant || is_radiant_catch_text(texts));
    info.has_new_cue = dialogue && (parsed.has_new_cue || has_new_catch_cue_text(texts));
    return info;
}

void scan_catch_toast_in_view(TaskContext& ctx,
                              const ImageView& view,
                              const Rect& primary_roi,
                              const Rect& wide_roi,
                              bool strict_pond,
                              bool need_radiant,
                              std::optional<std::string>& io_fish_name,
                              bool& io_is_radiant,
                              bool& io_explicit_verb,
                              bool& io_line_snap,
                              bool* io_friend_toast = nullptr) {
    if (view.empty() || !ctx.ocr) return;
    auto run_roi = [&](const Rect& roi) {
        const Rect cr = roi.clamped(view.width(), view.height());
        if (cr.empty()) return;
        if (strict_pond) {
            const CatchOcrInfo sinfo =
                strict_pond_extract_ocr(ctx, view, cr, /*dialogue=*/false, io_line_snap, io_friend_toast);
            if (io_line_snap) return;
            io_is_radiant = io_is_radiant || sinfo.is_radiant;
            if (sinfo.name.has_value() && !io_fish_name.has_value()) {
                io_fish_name = sinfo.name;
            }
            return;
        }
        std::vector<std::string> texts;
        for (const auto& h : ocr_roi(ctx, view, cr)) {
            if (!h.text.empty()) texts.push_back(h.text);
        }
        if (texts.empty()) return;
        if (is_line_snap_texts(texts)) {
            io_line_snap = true;
            return;
        }
        if (is_friend_catch_toast_texts(texts)) {
            if (io_friend_toast != nullptr) *io_friend_toast = true;
            return;
        }
        if (fishing_core::has_explicit_catch_verb_texts(texts)) {
            io_explicit_verb = true;
        }
        const CatchOcrInfo info = extract_catch_info(texts, /*dialogue_only=*/false);
        io_is_radiant = io_is_radiant || info.is_radiant;
        if (info.name.has_value() && !io_fish_name.has_value()) {
            io_fish_name = info.name;
        }
    };

    run_roi(primary_roi);
    if (io_line_snap) return;
    if ((!io_fish_name.has_value() || (need_radiant && !io_is_radiant)) && !(wide_roi == primary_roi)) {
        run_roi(wide_roi);
    }
}

void dismiss_new_catch_dialogue_loop(TaskContext& ctx,
                                     const SettleReelOptions& opts,
                                     const std::function<bool()>& can_run) {
    if (!opts.dismiss_new_catch_dialogue || !ctx.touch || !ctx.mapper || !ctx.clock) return;
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    const int max_clicks = opts.strict_pond_result
                               ? std::clamp(opts.max_dialogue_dismiss_clicks, 1, 4)
                               : std::max(1, opts.max_dialogue_dismiss_clicks);
    const double sleep_s = opts.strict_pond_result
                               ? std::min(0.45, opts.dialogue_dismiss_sleep_s)
                               : opts.dialogue_dismiss_sleep_s;
    int clear_cnt = 0;
    for (int k = 0; k < max_clicks && can_run(); ++k) {
        (void)ctx.touch->click(cont_pt.x, cont_pt.y);
        if (opts.strict_pond_result && (!ctx.frames || k + 1 >= max_clicks)) break;
        ctx.clock->sleep_s(sleep_s);
        if (!can_run() || !ctx.frames) break;
        auto c = ctx.frames->capture();
        if (!c.ok() || c.value.empty()) break;
        if (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(c.value.view(), *ctx.mapper)) {
            break;
        }
        if (ctx.dialogue == nullptr || !ctx.dialogue->detect(c.value.view(), *ctx.mapper).has_value()) {
            if (opts.strict_pond_result || ++clear_cnt >= 2) break;
            ctx.clock->sleep_s(0.35);
        } else {
            clear_cnt = 0;
        }
    }
}

} // namespace

SettleReelResult settle_reel_outcome(TaskContext& ctx,
                                     const ReelResult& rr,
                                     const SettleReelOptions& opts) {
    SettleReelResult out{};
    if (!ctx.mapper || !ctx.clock) {
        out.outcome = SettledReelOutcome::Escaped;
        return out;
    }
    const auto can_run = [&]() -> bool {
        if (ctx.should_stop()) return false;
        if (ctx.clock->now_s() >= opts.deadline_s) return false;
        if (opts.can_continue && !opts.can_continue()) return false;
        return true;
    };
    const bool need_ocr =
        (ctx.ocr != nullptr) && (opts.ocr_catch_name || opts.radiant_screenshot || opts.strict_pond_result);
    const Rect primary_roi = ctx.mapper->roi("catch_toast");
    const Rect wide_roi{
        std::max(0, primary_roi.x - primary_roi.w / 6),
        std::max(0, primary_roi.y - primary_roi.h),
        primary_roi.w + primary_roi.w / 3,
        primary_roi.h * 2 + primary_roi.h / 2,
    };

    auto settle_as_new_catch_dialogue = [&](const ImageView& dlg_view) -> SettleReelResult {
        SettleReelResult nc{};
        // 10c C1：防御选项气泡（Choice）与空帧/无 OCR 空证被误结算为新图鉴上鱼并误点选项。
        if (dlg_view.empty() || ctx.ocr == nullptr) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (ctx.dialogue != nullptr) {
            if (const auto dhit = ctx.dialogue->detect(dlg_view, *ctx.mapper);
                dhit.has_value() && dhit->kind == DialogueKind::Choice) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
        }

        // 复核新图鉴对话帧不含断线词，且具备正向渔获/新图鉴证据，禁止非严格空证直接判 Caught。
        const Rect droi = ctx.mapper->bottom_anchored_roi("dialogue_text", 4);
        std::vector<std::string> dtexts;
        for (const auto& h : ocr_roi(ctx, dlg_view, droi)) {
            if (!h.text.empty()) dtexts.push_back(h.text);
        }
        if (is_line_snap_texts(dtexts) || is_line_snap_in_frame(ctx, dlg_view)) {
            nc.outcome = SettledReelOutcome::Escaped;
            nc.confirmed_by_line_snap_ocr = true;
            return nc;
        }
        if (opts.strict_pond_result) {
            bool saw_snap = false;
            const CatchOcrInfo sinfo = strict_pond_extract_ocr(ctx, dlg_view, droi, /*dialogue=*/true, saw_snap);
            if (saw_snap) {
                nc.outcome = SettledReelOutcome::Escaped;
                nc.confirmed_by_line_snap_ocr = true;
                return nc;
            }
            const bool flavor_new_catch =
                (rr.outcome == ReelOutcome::NewCatch) && !dtexts.empty() &&
                (ctx.dialogue != nullptr && ctx.dialogue->detect(dlg_view, *ctx.mapper).has_value());
            if (!sinfo.name.has_value() && !flavor_new_catch) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
            nc.outcome = SettledReelOutcome::Caught;
            nc.fish_name = sinfo.name;
            nc.is_radiant = sinfo.is_radiant;
            const bool has_new_cue = sinfo.has_new_cue || has_new_catch_cue_text(dtexts);
            nc.is_new_catch = (!nc.is_radiant) || has_new_cue;
            dismiss_new_catch_dialogue_loop(ctx, opts, can_run);
            return nc;
        }
        const CatchOcrInfo info = extract_catch_info(dtexts, /*dialogue_only=*/true);
        if (!info.name.has_value() && !fishing_core::has_new_catch_dialogue_evidence(dtexts)) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (need_ocr) {
            nc.fish_name = info.name;
            nc.is_radiant = info.is_radiant;
        }

        nc.outcome = SettledReelOutcome::Caught;
        nc.is_new_catch = (!info.is_radiant) || info.has_new_cue;
        dismiss_new_catch_dialogue_loop(ctx, opts, can_run);

        if (need_ocr && can_run() && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
            bool dummy_verb = false;
            bool dummy_snap = false;
            for (const auto& tf : rr.catch_toast_frames) {
                if (tf.empty()) continue;
                scan_catch_toast_in_view(ctx, tf.img.view(),
                                         roi_in_crop(primary_roi, tf.origin),
                                         roi_in_crop(wide_roi, tf.origin),
                                         /*strict_pond=*/false, opts.radiant_screenshot,
                                         nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                if (nc.fish_name.has_value() && (!opts.radiant_screenshot || nc.is_radiant)) {
                    break;
                }
            }
            if (ctx.frames && (!nc.fish_name.has_value() || (opts.radiant_screenshot && !nc.is_radiant))) {
                if (auto c = ctx.frames->capture(); c.ok() && !c.value.empty()) {
                    const bool prev_rad = nc.is_radiant;
                    scan_catch_toast_in_view(ctx, c.value.view(), primary_roi, wide_roi,
                                             /*strict_pond=*/false, opts.radiant_screenshot,
                                             nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                    if (nc.is_radiant && !prev_rad) {
                        nc.radiant_live_frame = std::move(c.value);
                    }
                }
            }
        }
        return nc;
    };

    if (rr.outcome == ReelOutcome::NewCatch) {
        return settle_as_new_catch_dialogue(rr.dialogue_frame.view());
    }

    // ---- ReelOutcome::Caught（收线回空闲 HUD）：正向获鱼证据 + 断线硬否决，彻底废除空证默认上鱼 ----
    bool saw_explicit_verb = false;
    bool saw_line_snap = false;
    bool saw_friend_toast = false;
    const bool stale_end_frame_blocked = rr.had_stale_baseline_toast && !rr.saw_toast_visual_pop_in;
    auto try_scan_toast = [&](const ImageView& view, const Rect& p_roi, const Rect& w_roi,
                              const Image* live_for_radiant = nullptr) -> bool {
        const bool prev_rad = out.is_radiant;
        scan_catch_toast_in_view(ctx, view, p_roi, w_roi,
                                 opts.strict_pond_result, opts.radiant_screenshot,
                                 out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                 &saw_friend_toast);
        if (saw_line_snap) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return true;
        }
        if (live_for_radiant != nullptr && out.is_radiant && !prev_rad) {
            out.radiant_live_frame = live_for_radiant->clone();
        }
        if ((out.fish_name.has_value() || saw_explicit_verb) &&
            (!opts.radiant_screenshot || out.is_radiant)) {
            out.outcome = SettledReelOutcome::Caught;
            return true;
        }
        return false;
    };

    if (need_ocr) {
        for (const auto& tf : rr.catch_toast_frames) {
            if (tf.empty() || !can_run()) continue;
            if (try_scan_toast(tf.img.view(), roi_in_crop(primary_roi, tf.origin),
                               roi_in_crop(wide_roi, tf.origin))) {
                return out;
            }
        }
        if (!stale_end_frame_blocked && !rr.end_frame.empty() && can_run() &&
            try_scan_toast(rr.end_frame.view(), primary_roi, wide_roi)) {
            return out;
        }
    }

    // 2. 关闭鱼名识别且未开焕彩截图（或无 OCR）时，若收线期已相对基线新弹出左栏暗底白字且非红线爆张力退出，零 OCR 零延时放行真鱼获。
    bool visual_pop_in = rr.saw_toast_visual_pop_in;
    if (!need_ocr && !opts.strict_pond_result && visual_pop_in && !rr.ended_near_red_tension) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }

    // 3. 未在快速路径确认鱼获：零延时核查过渡裁剪帧（snap_check_crops 已含 end_frame 扩展裁剪，避免重复扫 end_frame）。
    if (ctx.ocr != nullptr) {
        const bool snap_hit = !rr.snap_check_crops.empty()
                                  ? is_line_snap_in_frames(ctx, rr.snap_check_crops)
                                  : (!rr.end_frame.empty() && is_line_snap_in_frame(ctx, rr.end_frame.view()));
        if (snap_hit) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
    }

    // 4. 尚未见鱼名也未见断线词：进入有界补等窗口（最多 1.2s，每 150ms 轮询一次），
    //    并发捕获延迟弹出的新图鉴、延迟浮现的鱼名（含未入库新鱼种）或延迟出现的断线横幅。
    const double end_toast_score =
        rr.end_frame.empty() ? 0.0 : fishing_core::score_catch_toast_frame(rr.end_frame.view(), *ctx.mapper);
    Image end_toast_crop;
    if (!rr.end_frame.empty()) {
        const Rect cr = primary_roi.clamped(rr.end_frame.width(), rr.end_frame.height());
        if (!cr.empty()) {
            end_toast_crop = rr.end_frame.crop(cr);
        }
    }
    const bool allow_visual_fallback =
        ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
        opts.allow_visual_toast_fallback;
    const double wait_t0 = ctx.clock->now_s();
    const double poll_s = std::clamp(opts.post_wait_poll_s, 0.05, 0.30);
    const double max_wait_s = std::clamp(opts.max_post_wait_s, 0.0, 2.5);
    while (ctx.frames && can_run() && (ctx.clock->now_s() - wait_t0) < max_wait_s) {
        const double remain = max_wait_s - (ctx.clock->now_s() - wait_t0);
        const double step_s = std::min(poll_s, std::max(0.0, remain));
        if (step_s > 1e-4) {
            ctx.clock->sleep_s(step_s);
        }
        if (!can_run()) break;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView lv = cap.value.view();

        if (fishing_core::is_non_choice_dialogue(ctx.dialogue, lv, *ctx.mapper)) {
            return settle_as_new_catch_dialogue(lv);
        }
        if (ctx.ocr != nullptr && is_line_snap_in_frame(ctx, lv)) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return out;
        }
        if (need_ocr && try_scan_toast(lv, primary_roi, wide_roi, &cap.value)) {
            return out;
        }
        if (allow_visual_fallback && !visual_pop_in && !rr.ended_near_red_tension) {
            const double live_ts = fishing_core::score_catch_toast_frame(lv, *ctx.mapper);
            const Rect cr = primary_roi.clamped(lv.width(), lv.height());
            if (live_ts > 0.0 && !cr.empty()) {
                const Image live_crop = cap.value.crop(cr);
                if (fishing_core::is_new_catch_toast_pop_in(live_ts, live_crop.view(),
                                                            end_toast_score, end_toast_crop.view())) {
                    visual_pop_in = true;
                    if (!need_ocr) {
                        out.outcome = SettledReelOutcome::Caught;
                        out.confirmed_by_visual_toast = true;
                        return out;
                    }
                }
            }
        }
    }

    if (ctx.should_stop()) {
        out.outcome = SettledReelOutcome::Stopped;
        return out;
    }
    if (out.fish_name.has_value() || saw_explicit_verb) {
        out.outcome = SettledReelOutcome::Caught;
        return out;
    }
    if (allow_visual_fallback && visual_pop_in && !rr.ended_near_red_tension && !saw_friend_toast) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }
    // Fail-Closed：有界窗口内无鱼名、无明确战利品词、无视觉吐司弹出 -> 一律判 Escaped，绝不产出「未知渔获」！
    out.outcome = SettledReelOutcome::Escaped;
    return out;
}

} // namespace petit::detail

namespace petit::fishing_core {

std::string apply_settled_catch_record(TaskContext& ctx,
                                       bool ocr_catch_name,
                                       const RadiantScreenshotConfig& rcfg,
                                       const ReelResult& rr,
                                       const detail::SettleReelResult& settled,
                                       std::string_view mode_tag,
                                       int& total_catches,
                                       int& new_catches,
                                       int& radiant_catches,
                                       std::map<std::string, int>& harvest_counts,
                                       std::optional<std::string>* out_recorded_name) {
    ++total_catches;
    if (settled.is_new_catch) ++new_catches;
    const std::optional<std::string> recorded_name = ocr_catch_name ? settled.fish_name : std::nullopt;
    if (recorded_name.has_value()) {
        harvest_counts[*recorded_name] += 1;
    }
    if (out_recorded_name != nullptr) {
        *out_recorded_name = recorded_name;
    }
    if (settled.is_radiant) {
        ++radiant_catches;
        save_settled_radiant_screenshot(ctx, rcfg, rr, settled, recorded_name, mode_tag);
    }
    std::string display = recorded_name.has_value()
                              ? *recorded_name
                              : std::string(ocr_catch_name ? "已上鱼（待图鉴识别）" : "已上鱼（未开启鱼名识别）");
    if (settled.is_radiant) display += "【焕彩】";
    if (settled.is_new_catch) display += "（新图鉴！）";
    return display;
}

} // namespace petit::fishing_core
