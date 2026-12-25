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

// 将 OCR 框按阅读顺序（同行按 x 从左到右，跨行按 y 从上到下）排序，
// 防止 MaaOcrProvider 按 score 降序排列导致彩色高亮拆框（如青色鱼名与棕色前文）语序颠倒。
void sort_ocr_hits_reading_order(std::vector<OcrHit>& hits) {
    if (hits.size() <= 1u) return;
    int sum_h = 0;
    int cnt_h = 0;
    for (const auto& h : hits) {
        if (h.box.h > 0) {
            sum_h += h.box.h;
            ++cnt_h;
        }
    }
    const int line_tol = (cnt_h > 0) ? std::max(8, (sum_h / cnt_h) * 6 / 10) : 12;
    const auto y_mid = [](const OcrHit& h) noexcept {
        return h.box.y + h.box.h / 2;
    };
    // 严格弱序两阶段排序：先按 (y_mid, x) 全局排序，再按行锚点分桶并对每行按 x 升序排序，
    // 避免非传递的 |ya - yb| <= line_tol 放进 std::stable_sort 比较器引发未定义行为。
    std::stable_sort(hits.begin(), hits.end(), [&](const OcrHit& a, const OcrHit& b) {
        const int ya = y_mid(a);
        const int yb = y_mid(b);
        if (ya != yb) return ya < yb;
        return a.box.x < b.box.x;
    });
    std::size_t line_begin = 0;
    while (line_begin < hits.size()) {
        const int anchor_y = y_mid(hits[line_begin]);
        std::size_t line_end = line_begin + 1;
        while (line_end < hits.size() && (y_mid(hits[line_end]) - anchor_y) <= line_tol) {
            ++line_end;
        }
        if (line_end - line_begin > 1u) {
            std::stable_sort(hits.begin() + static_cast<std::ptrdiff_t>(line_begin),
                             hits.begin() + static_cast<std::ptrdiff_t>(line_end),
                             [](const OcrHit& a, const OcrHit& b) {
                                 return a.box.x < b.box.x;
                             });
        }
        line_begin = line_end;
    }
}

// 严格鱼塘模式（strict_pond_result=true）对话/吐司 OCR 提取（基于已识别 hits，避免同帧重复调 OCR）：
// - 拒绝任何断线词与低置信/越界碎片；
// - 兼容动词前缀（钓到/钓上/捕获/获得）、焕彩生态双行台词与彩色高亮拆框、数量前缀及纯 catch_toast 鱼名，避免误杀真鱼获与焕彩。
CatchOcrInfo strict_pond_extract_ocr_hits(std::vector<OcrHit> hits,
                                          Rect roi,
                                          bool dialogue,
                                          bool& out_line_snap,
                                          bool* out_friend_toast = nullptr) {
    CatchOcrInfo info{};
    if (roi.empty() || hits.empty()) return info;
    if (dialogue) {
        sort_ocr_hits_reading_order(hits);
    }
    std::vector<OcrHit> verified;
    std::vector<std::string> texts;
    bool any_verb_or_bracket_or_radiant = false;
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
        if (dialogue && !any_verb_or_bracket_or_radiant) {
            any_verb_or_bracket_or_radiant =
                t.find("钓到") != std::string::npos || t.find("钓上") != std::string::npos ||
                t.find("捕获") != std::string::npos || t.find("获得") != std::string::npos ||
                t.find("+") != std::string::npos || t.find("＋") != std::string::npos ||
                t.find("「") != std::string::npos || t.find("《") != std::string::npos ||
                is_radiant_catch_text({t});
        }
        verified.push_back(hit);
        texts.push_back(t);
    }
    if (verified.empty()) {
        return info;
    }
    if (dialogue && !any_verb_or_bracket_or_radiant && !is_radiant_catch_text(texts)) {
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
    // 对话气泡中即使青色鱼名暂未解析出，只要经置信度/边界校验的台词明确命中焕彩线索即点亮 is_radiant，避免吞掉自动截图。
    info.is_radiant = dialogue ? (parsed.is_radiant || is_radiant_catch_text(usable_texts))
                               : (info.name.has_value() && (parsed.is_radiant || is_radiant_catch_text(texts)));
    info.has_new_cue = dialogue && (parsed.has_new_cue || has_new_catch_cue_text(texts));
    return info;
}

CatchOcrInfo strict_pond_extract_ocr(TaskContext& ctx,
                                     const ImageView& frame,
                                     Rect roi,
                                     bool dialogue,
                                     bool& out_line_snap,
                                     bool* out_friend_toast = nullptr) {
    if (frame.empty() || !ctx.ocr || ctx.should_stop()) return {};
    roi = roi.clamped(frame.width(), frame.height());
    if (roi.empty()) return {};
    return strict_pond_extract_ocr_hits(ocr_roi(ctx, frame, roi), roi, dialogue, out_line_snap, out_friend_toast);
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

        // 复核新图鉴/焕彩对话帧不含断线词，且在逐字打字尚未出完时执行有界补等（最多 3 拍 × 0.25s），
        // 避免首帧仅打出「呼、哈……」便直接 OCR 漏判焕彩或截下半成品文字气泡。
        const Rect droi = ctx.mapper->bottom_anchored_roi("dialogue_text", 4);
        struct DialogueEval {
            bool saw_snap = false;
            std::vector<std::string> dtexts;
            std::string joined_text;
            CatchOcrInfo info{};
            bool has_evidence = false;
        };
        auto eval_dialogue = [&](const ImageView& view) -> DialogueEval {
            DialogueEval ev{};
            auto raw_hits = ocr_roi(ctx, view, droi);
            sort_ocr_hits_reading_order(raw_hits);
            for (const auto& h : raw_hits) {
                if (!h.text.empty()) {
                    ev.dtexts.push_back(h.text);
                    ev.joined_text += h.text;
                }
            }
            if (is_line_snap_texts(ev.dtexts) || is_line_snap_in_frame(ctx, view)) {
                ev.saw_snap = true;
                return ev;
            }
            if (opts.strict_pond_result) {
                bool snap = false;
                const Rect clamped_droi = droi.clamped(view.width(), view.height());
                ev.info = strict_pond_extract_ocr_hits(std::move(raw_hits), clamped_droi, /*dialogue=*/true, snap);
                if (snap) {
                    ev.saw_snap = true;
                    return ev;
                }
                ev.has_evidence = ev.info.name.has_value() || ev.info.is_radiant ||
                                  fishing_core::has_new_catch_dialogue_evidence(ev.dtexts);
                return ev;
            }
            ev.info = extract_catch_info(ev.dtexts, /*dialogue_only=*/true);
            ev.has_evidence = ev.info.name.has_value() || ev.info.is_radiant ||
                              fishing_core::has_new_catch_dialogue_evidence(ev.dtexts);
            return ev;
        };

        DialogueEval best = eval_dialogue(dlg_view);
        if (best.saw_snap) {
            nc.outcome = SettledReelOutcome::Escaped;
            nc.confirmed_by_line_snap_ocr = true;
            return nc;
        }

        auto dialogue_complete = [&](const DialogueEval& ev) -> bool {
            return ev.info.name.has_value() && (!opts.radiant_screenshot || ev.info.is_radiant);
        };
        if (ctx.frames != nullptr && can_run() && !dialogue_complete(best)) {
            std::string prev_joined = best.joined_text;
            int stable_same_polls = 0;
            for (int wait_i = 0; wait_i < 3 && can_run() && !dialogue_complete(best); ++wait_i) {
                ctx.clock->sleep_s(0.25);
                if (!can_run()) break;
                auto live = ctx.frames->capture();
                if (!live.ok() || live.value.empty()) break;
                std::optional<DialogueHit> live_dhit;
                if (ctx.dialogue != nullptr) {
                    live_dhit = ctx.dialogue->detect(live.value.view(), *ctx.mapper);
                    if (!live_dhit.has_value() || live_dhit->kind == DialogueKind::Choice) {
                        break;
                    }
                }
                DialogueEval cur = eval_dialogue(live.value.view());
                if (cur.saw_snap) {
                    nc.outcome = SettledReelOutcome::Escaped;
                    nc.confirmed_by_line_snap_ocr = true;
                    return nc;
                }
                const bool gained_rad = cur.info.is_radiant && !best.info.is_radiant;
                const bool gained_name = cur.info.name.has_value() && !best.info.name.has_value();
                const bool gained_ev = cur.has_evidence && !best.has_evidence;
                const bool text_grew = cur.joined_text.size() > best.joined_text.size();
                if (gained_rad || gained_name || gained_ev || text_grew) {
                    if (cur.info.name.has_value()) best.info.name = cur.info.name;
                    best.info.is_radiant = best.info.is_radiant || cur.info.is_radiant;
                    best.info.has_new_cue = best.info.has_new_cue || cur.info.has_new_cue;
                    best.has_evidence = best.has_evidence || cur.has_evidence;
                    if (text_grew || best.dtexts.empty()) {
                        best.dtexts = std::move(cur.dtexts);
                        best.joined_text = cur.joined_text;
                    }
                    if (best.info.is_radiant) {
                        nc.radiant_live_frame = live.value.clone();
                    }
                } else if (best.info.is_radiant && nc.radiant_live_frame.empty() &&
                           live_dhit.has_value() && live_dhit->kind == DialogueKind::Teardrop) {
                    nc.radiant_live_frame = live.value.clone();
                }

                if (cur.joined_text == prev_joined) {
                    ++stable_same_polls;
                    const bool teardrop_ready =
                        live_dhit.has_value() && live_dhit->kind == DialogueKind::Teardrop;
                    if ((!cur.joined_text.empty() && (teardrop_ready || stable_same_polls >= 2)) ||
                        (cur.joined_text.empty() && stable_same_polls >= 2 && !best.has_evidence)) {
                        break;
                    }
                } else {
                    prev_joined = cur.joined_text;
                    stable_same_polls = 0;
                }
            }
        }

        if (opts.strict_pond_result) {
            const bool flavor_new_catch =
                (rr.outcome == ReelOutcome::NewCatch) && !best.dtexts.empty() &&
                (ctx.dialogue != nullptr && ctx.dialogue->detect(dlg_view, *ctx.mapper).has_value());
            if (!best.info.name.has_value() && !best.info.is_radiant && !flavor_new_catch) {
                nc.outcome = SettledReelOutcome::Escaped;
                return nc;
            }
            nc.outcome = SettledReelOutcome::Caught;
            nc.fish_name = best.info.name;
            nc.is_radiant = best.info.is_radiant;
            const bool has_new_cue = best.info.has_new_cue || has_new_catch_cue_text(best.dtexts);
            nc.is_new_catch = (!nc.is_radiant) || has_new_cue;
            dismiss_new_catch_dialogue_loop(ctx, opts, can_run);
            if (opts.radiant_screenshot && !nc.is_radiant && can_run()) {
                bool dummy_verb = false;
                bool dummy_snap = false;
                for (const auto& tf : rr.catch_toast_frames) {
                    if (tf.empty()) continue;
                    scan_catch_toast_in_view(ctx, tf.img.view(),
                                             roi_in_crop(primary_roi, tf.origin),
                                             roi_in_crop(wide_roi, tf.origin),
                                             /*strict_pond=*/false, opts.radiant_screenshot,
                                             nc.fish_name, nc.is_radiant, dummy_verb, dummy_snap);
                    if (nc.is_radiant) break;
                }
            }
            return nc;
        }
        if (!best.has_evidence) {
            nc.outcome = SettledReelOutcome::Escaped;
            return nc;
        }
        if (need_ocr) {
            nc.fish_name = best.info.name;
            nc.is_radiant = best.info.is_radiant;
        }

        nc.outcome = SettledReelOutcome::Caught;
        nc.is_new_catch = (!best.info.is_radiant) || best.info.has_new_cue;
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
        // scan_catch_toast_in_view 已在同帧（need_radiant 且未命中时）同时覆盖 primary_roi 与 wide_roi；
        // 一旦读出具体鱼名或显式上鱼动词即可立即早退，杜绝开启 radiant_screenshot 时每条普通鱼扫完所有帧+断线大框+补等窗口导致卡顿 2-3 秒。
        if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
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
    if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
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

SettleReelResult settle_reel_outcome_offline_ocr(TaskContext& ctx,
                                                 const ReelResult& rr,
                                                 const SettleReelOptions& opts) {
    SettleReelResult out{};
    if (!ctx.mapper) {
        out.outcome = SettledReelOutcome::Escaped;
        return out;
    }
    const bool need_ocr =
        (ctx.ocr != nullptr) && (opts.ocr_catch_name || opts.radiant_screenshot || opts.strict_pond_result);
    const Rect primary_roi = ctx.mapper->roi("catch_toast");
    const Rect wide_roi{
        std::max(0, primary_roi.x - primary_roi.w / 6),
        std::max(0, primary_roi.y - primary_roi.h),
        primary_roi.w + primary_roi.w / 3,
        primary_roi.h * 2 + primary_roi.h / 2,
    };
    bool saw_explicit_verb = false;
    bool saw_line_snap = false;
    bool saw_friend_toast = false;
    const bool stale_end_frame_blocked = rr.had_stale_baseline_toast && !rr.saw_toast_visual_pop_in;
    auto try_scan = [&](const ImageView& view, const Rect& p_roi, const Rect& w_roi) -> bool {
        scan_catch_toast_in_view(ctx, view, p_roi, w_roi,
                                 opts.strict_pond_result, opts.radiant_screenshot,
                                 out.fish_name, out.is_radiant, saw_explicit_verb, saw_line_snap,
                                 &saw_friend_toast);
        if (saw_line_snap) {
            out.outcome = SettledReelOutcome::Escaped;
            out.confirmed_by_line_snap_ocr = true;
            return true;
        }
        if (out.fish_name.has_value() || saw_explicit_verb || out.is_radiant) {
            out.outcome = SettledReelOutcome::Caught;
            return true;
        }
        return false;
    };

    if (need_ocr) {
        for (const auto& tf : rr.catch_toast_frames) {
            if (tf.empty()) continue;
            if (try_scan(tf.img.view(), roi_in_crop(primary_roi, tf.origin), roi_in_crop(wide_roi, tf.origin))) {
                return out;
            }
        }
        if (!stale_end_frame_blocked && !rr.end_frame.empty() &&
            try_scan(rr.end_frame.view(), primary_roi, wide_roi)) {
            return out;
        }
    }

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

    const bool allow_visual_fallback =
        ((!opts.ocr_catch_name || ctx.ocr == nullptr) && !opts.strict_pond_result) ||
        opts.allow_visual_toast_fallback;
    if (allow_visual_fallback && rr.saw_toast_visual_pop_in && !rr.ended_near_red_tension && !saw_friend_toast) {
        out.outcome = SettledReelOutcome::Caught;
        out.confirmed_by_visual_toast = true;
        return out;
    }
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
