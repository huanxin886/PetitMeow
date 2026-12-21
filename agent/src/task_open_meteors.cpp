#include "petit/task_open_meteors.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/png_loader.hpp"
#include "petit/tasks_v2.hpp"
#include "task_internal.hpp"

namespace petit {

namespace {

constexpr double kDefaultMatchThreshold = 0.80;
constexpr double kSingleTemplateThreshold = 0.85;
constexpr int kBaseNmsRadius = 28;
constexpr int kBaseRowBucket = 30;
constexpr int kMaxScrollPages = 12;
constexpr int kMaxConsecutiveOpenFailures = 4;
constexpr double kPostcardTimeoutS = 8.0;
constexpr double kOpenRetryAfterS = 1.8;
constexpr double kReturnBagTimeoutS = 4.5;

// Reference 1280x720 ROIs and interaction points from upstream #1195.
constexpr Rect kBagHudEntryRoi{1060, 0, 220, 110};
constexpr Rect kBagHeaderRoi{840, 0, 270, 82};
constexpr Rect kBagFooterRoi{840, 625, 360, 95};
constexpr Rect kBagMealPackRoi{0, 620, 280, 100};
constexpr Rect kBagGridRoi{870, 50, 325, 615};
constexpr Rect kDetailTitleRoi{560, 175, 320, 165};
constexpr Rect kDetailOpenBtnRoi{560, 395, 340, 150};
constexpr Rect kPostcardClaimBtnRoi{450, 515, 380, 145};
constexpr Rect kBlockingPromptRoi{300, 100, 680, 460};
constexpr Rect kBlockingConfirmRoi{380, 340, 520, 240};

constexpr Point kBagHudFallbackPt{1210, 56};
constexpr Point kBagConsumablesTabPt{1222, 216};
constexpr Point kBagCloseXPt{1222, 30};
constexpr Point kBagSwipeDownStart{1030, 540};
constexpr Point kBagSwipeDownEnd{1030, 220};
constexpr Point kSafeEmptyPt{640, 120};

const char* meteor_kind_cn(MeteorKind k) {
    return (k == MeteorKind::Flying) ? "飞流星" : "漂流星";
}

double clock_now_s(const TaskContext& ctx) {
    return (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
}

void sleep_ctx(TaskContext& ctx, double seconds) {
    if (seconds <= 0.0 || ctx.should_stop() || ctx.clock == nullptr) return;
    double rem = seconds;
    while (rem > 0.0 && !ctx.should_stop()) {
        const double step = std::min(rem, 0.10);
        ctx.clock->sleep_s(step);
        rem -= step;
    }
}

bool kind_allowed(MeteorKind k, MeteorFilter filter) {
    if (filter == MeteorFilter::All) return true;
    if (filter == MeteorFilter::Flying) return k == MeteorKind::Flying;
    return k == MeteorKind::Drifting;
}

Rect scale_rect_ref(const Rect& r, double sx, double sy, int frame_w, int frame_h) {
    int x = static_cast<int>(std::lround(r.x * sx));
    int y = static_cast<int>(std::lround(r.y * sy));
    int w = static_cast<int>(std::lround(r.w * sx));
    int h = static_cast<int>(std::lround(r.h * sy));
    x = std::clamp(x, 0, std::max(0, frame_w - 1));
    y = std::clamp(y, 0, std::max(0, frame_h - 1));
    w = std::clamp(w, 0, std::max(0, frame_w - x));
    h = std::clamp(h, 0, std::max(0, frame_h - y));
    return Rect{x, y, w, h};
}

Point scale_point_ref(const Point& p, double sx, double sy, int frame_w, int frame_h) {
    int x = static_cast<int>(std::lround(p.x * sx));
    int y = static_cast<int>(std::lround(p.y * sy));
    x = std::clamp(x, 0, std::max(0, frame_w - 1));
    y = std::clamp(y, 0, std::max(0, frame_h - 1));
    return Point{x, y};
}

void compute_frame_scales(const ImageView& frame, double& out_sx, double& out_sy) {
    if (frame.width() > 0 && frame.height() > 0) {
        out_sx = static_cast<double>(frame.width()) / 1280.0;
        out_sy = static_cast<double>(frame.height()) / 720.0;
    } else {
        out_sx = 1.0;
        out_sy = 1.0;
    }
}

void replace_all_inplace(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty()) return;
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string normalize_ocr_text(std::string_view raw) {
    std::string out(raw);
    // Traditional -> Simplified for meteor and UI keywords
    replace_all_inplace(out, "飛", "飞");
    replace_all_inplace(out, "開", "开");
    replace_all_inplace(out, "領", "领");
    replace_all_inplace(out, "滿", "满");
    replace_all_inplace(out, "欄", "栏");
    replace_all_inplace(out, "無", "无");
    replace_all_inplace(out, "達", "达");
    replace_all_inplace(out, "順", "顺");
    replace_all_inplace(out, "數", "数");
    replace_all_inplace(out, "獲", "获");
    replace_all_inplace(out, "攜", "携");
    replace_all_inplace(out, "確", "确");
    // Strip ASCII whitespace and common decoration punctuation
    std::string cleaned;
    cleaned.reserve(out.size());
    for (std::size_t i = 0; i < out.size();) {
        const unsigned char c = static_cast<unsigned char>(out[i]);
        if (std::isspace(c) || c == '[' || c == ']' || c == '(' || c == ')' ||
            c == '<' || c == '>' || c == ':' || c == '.' || c == ',' || c == '-' ||
            c == '_' || c == '!' || c == '?' || c == '|') {
            ++i;
            continue;
        }
        // Skip fullwidth Chinese brackets / punctuation (3-byte UTF-8)
        if (i + 3 <= out.size()) {
            const std::string_view tri(out.data() + i, 3);
            if (tri == "「" || tri == "」" || tri == "『" || tri == "』" ||
                tri == "【" || tri == "】" || tri == "（" || tri == "）" ||
                tri == "《" || tri == "》" || tri == "：" || tri == "。" ||
                tri == "，" || tri == "！" || tri == "？" || tri == "　") {
                i += 3;
                continue;
            }
        }
        cleaned.push_back(out[i]);
        ++i;
    }
    return cleaned;
}

bool contains_any_keyword(const std::vector<OcrHit>& hits, std::initializer_list<std::string_view> kws) {
    for (const auto& h : hits) {
        const std::string norm = normalize_ocr_text(h.text);
        if (norm.empty()) continue;
        for (const auto kw : kws) {
            if (norm.find(kw) != std::string::npos) return true;
        }
    }
    return false;
}

std::optional<OcrHit> find_action_button(
    const std::vector<OcrHit>& hits,
    std::string_view target,
    std::initializer_list<std::string_view> forbid = {}) {
    std::optional<OcrHit> best;
    for (const auto& h : hits) {
        const std::string norm = normalize_ocr_text(h.text);
        if (norm.empty()) continue;
        bool forbidden = false;
        for (const auto fb : forbid) {
            if (norm.find(fb) != std::string::npos) {
                forbidden = true;
                break;
            }
        }
        if (forbidden) continue;
        if (norm == target || norm.find(target) != std::string::npos) {
            if (!best.has_value() || (norm == target && normalize_ocr_text(best->text) != target) ||
                h.score > best->score) {
                best = h;
            }
        }
    }
    return best;
}

Image prepare_scaled_bgr_template(const ImageView& tpl, double sx, double sy) {
    Image bgr = to_bgr24(tpl);
    const int dst_w = std::max(8, static_cast<int>(std::lround(bgr.width() * sx)));
    const int dst_h = std::max(8, static_cast<int>(std::lround(bgr.height() * sy)));
    if (dst_w == bgr.width() && dst_h == bgr.height()) {
        return bgr;
    }
    return resize(bgr.view(), dst_w, dst_h, InterpMode::Bilinear);
}

struct RawHit {
    MeteorKind kind;
    int cx;
    int cy;
    double score;
};

void scan_template_in_grid(const ImageView& grid_bgr,
                           const Rect& grid_roi,
                           const Image& tpl_bgr,
                           MeteorKind kind,
                           double threshold,
                           std::vector<RawHit>& out_hits) {
    const int gw = grid_bgr.width();
    const int gh = grid_bgr.height();
    const int tw = tpl_bgr.width();
    const int th = tpl_bgr.height();
    if (tw <= 0 || th <= 0 || gw < tw || gh < th) return;

    const int max_x = gw - tw;
    const int max_y = gh - th;
    const double coarse_thresh = std::max(0.45, threshold - 0.14);

    // Coarse stride-2 scan followed by exact local 3x3 refinement for peak accuracy & mobile speed.
    constexpr int kStride = 2;
    for (int y = 0; y <= max_y; y += kStride) {
        for (int x = 0; x <= max_x; x += kStride) {
            const ImageView patch = grid_bgr.subview(Rect{x, y, tw, th});
            const double coarse = match_patch_score(patch, tpl_bgr.view(), MatchMethod::CCoeffNormed);
            if (coarse < coarse_thresh) continue;

            double best_s = coarse;
            int best_x = x;
            int best_y = y;
            const int rx0 = std::max(0, x - 1);
            const int ry0 = std::max(0, y - 1);
            const int rx1 = std::min(max_x, x + 1);
            const int ry1 = std::min(max_y, y + 1);
            for (int ry = ry0; ry <= ry1; ++ry) {
                for (int rx = rx0; rx <= rx1; ++rx) {
                    if (rx == x && ry == y) continue;
                    const double s = match_patch_score(
                        grid_bgr.subview(Rect{rx, ry, tw, th}),
                        tpl_bgr.view(),
                        MatchMethod::CCoeffNormed);
                    if (s > best_s) {
                        best_s = s;
                        best_x = rx;
                        best_y = ry;
                    }
                }
            }
            if (best_s >= threshold) {
                out_hits.push_back(RawHit{
                    kind,
                    grid_roi.x + best_x + tw / 2,
                    grid_roi.y + best_y + th / 2,
                    best_s,
                });
            }
        }
    }
}

bool is_bag_open(TaskContext& ctx, const ImageView& frame, double sx, double sy) {
    if (!ctx.ocr || frame.empty()) return false;
    const Rect header_roi = scale_rect_ref(kBagHeaderRoi, sx, sy, frame.width(), frame.height());
    const auto header_hits = ctx.ocr->recognize(frame, header_roi);
    if (contains_any_keyword(header_hits, {"消耗品", "工具", "材料", "家具", "服饰", "图鉴"})) {
        return true;
    }
    const Rect footer_roi = scale_rect_ref(kBagFooterRoi, sx, sy, frame.width(), frame.height());
    const auto footer_hits = ctx.ocr->recognize(frame, footer_roi);
    if (contains_any_keyword(footer_hits, {"默认顺序", "按品质", "按数量", "按获取", "排序"})) {
        return true;
    }
    const Rect meal_roi = scale_rect_ref(kBagMealPackRoi, sx, sy, frame.width(), frame.height());
    const auto meal_hits = ctx.ocr->recognize(frame, meal_roi);
    return contains_any_keyword(meal_hits, {"便携餐食包", "餐食包"});
}

bool is_consumables_tab_active(TaskContext& ctx, const ImageView& frame, double sx, double sy) {
    if (!ctx.ocr || frame.empty()) return false;
    const Rect header_roi = scale_rect_ref(kBagHeaderRoi, sx, sy, frame.width(), frame.height());
    const auto header_hits = ctx.ocr->recognize(frame, header_roi);
    return contains_any_keyword(header_hits, {"消耗品"});
}

bool ensure_bag_consumables_open(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.ocr) return false;
    for (int attempt = 0; attempt < 4 && !ctx.should_stop(); ++attempt) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return false;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);

        if (is_consumables_tab_active(ctx, cap.value.view(), sx, sy)) {
            return true;
        }
        if (is_bag_open(ctx, cap.value.view(), sx, sy)) {
            const Point tab_pt = scale_point_ref(kBagConsumablesTabPt, sx, sy, cap.value.width(), cap.value.height());
            ctx.touch->click(tab_pt.x, tab_pt.y);
            sleep_ctx(ctx, 0.45);
            continue;
        }

        // Open backpack from main HUD
        const Rect hud_roi = scale_rect_ref(kBagHudEntryRoi, sx, sy, cap.value.width(), cap.value.height());
        const auto hud_hits = ctx.ocr->recognize(cap.value.view(), hud_roi);
        const auto bag_btn = find_action_button(hud_hits, "背包");
        const Point bag_pt = (bag_btn.has_value() && !bag_btn->box.empty())
                                 ? bag_btn->box.center()
                                 : scale_point_ref(kBagHudFallbackPt, sx, sy, cap.value.width(), cap.value.height());
        ctx.touch->click(bag_pt.x, bag_pt.y);
        sleep_ctx(ctx, 0.75);
    }

    if (ctx.should_stop()) return false;
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    double sx = 1.0, sy = 1.0;
    compute_frame_scales(cap.value.view(), sx, sy);
    return is_consumables_tab_active(ctx, cap.value.view(), sx, sy);
}

void scroll_bag_grid(TaskContext& ctx, const ImageView& frame, bool down) {
    if (!ctx.touch || frame.empty()) return;
    double sx = 1.0, sy = 1.0;
    compute_frame_scales(frame, sx, sy);
    const Point p_start = scale_point_ref(down ? kBagSwipeDownStart : kBagSwipeDownEnd, sx, sy, frame.width(), frame.height());
    const Point p_end = scale_point_ref(down ? kBagSwipeDownEnd : kBagSwipeDownStart, sx, sy, frame.width(), frame.height());
    ctx.touch->swipe(p_start.x, p_start.y, p_end.x, p_end.y, 260);
    sleep_ctx(ctx, 0.45);
}

void scroll_bag_to_top(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch) return;
    for (int i = 0; i < 4 && !ctx.should_stop(); ++i) {
        auto before = ctx.frames->capture();
        if (!before.ok() || before.value.empty()) return;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(before.value.view(), sx, sy);
        const Rect grid_roi = scale_rect_ref(kBagGridRoi, sx, sy, before.value.width(), before.value.height());
        scroll_bag_grid(ctx, before.value.view(), /*down=*/false);
        auto after = ctx.frames->capture();
        if (!after.ok() || after.value.empty()) return;
        if (!bag_grid_changed(before.value.view(), after.value.view(), grid_roi)) {
            break;
        }
    }
}

void close_bag_to_main_hud(TaskContext& ctx) {
    if (!ctx.frames || !ctx.touch || !ctx.ocr) return;
    for (int i = 0; i < 3 && !ctx.should_stop(); ++i) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return;
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);
        if (!is_bag_open(ctx, cap.value.view(), sx, sy)) return;
        const Point close_pt = scale_point_ref(kBagCloseXPt, sx, sy, cap.value.width(), cap.value.height());
        ctx.touch->click(close_pt.x, close_pt.y);
        sleep_ctx(ctx, 0.45);
    }
}

void dismiss_blocking_modal(TaskContext& ctx, const ImageView& frame, double sx, double sy) {
    if (!ctx.touch || !ctx.ocr || frame.empty()) return;
    const Rect confirm_roi = scale_rect_ref(kBlockingConfirmRoi, sx, sy, frame.width(), frame.height());
    const auto hits = ctx.ocr->recognize(frame, confirm_roi);
    for (const std::string_view kw : {"确定", "确认", "知道了", "关闭", "取消"}) {
        if (auto btn = find_action_button(hits, kw); btn.has_value() && !btn->box.empty()) {
            const Point c = btn->box.center();
            ctx.touch->click(c.x, c.y);
            sleep_ctx(ctx, 0.4);
            return;
        }
    }
    const Point safe_pt = scale_point_ref(kSafeEmptyPt, sx, sy, frame.width(), frame.height());
    ctx.touch->click(safe_pt.x, safe_pt.y);
    sleep_ctx(ctx, 0.4);
}

enum class PostcardOutcome {
    Claimed,
    BlockedFull,
    Timeout,
    Stopped,
};

PostcardOutcome wait_and_claim_postcard(TaskContext& ctx, MeteorKind expected_kind) {
    const double started = clock_now_s(ctx);
    const double deadline = started + kPostcardTimeoutS;
    bool clicked_claim = false;
    bool retried_open = false;

    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return PostcardOutcome::Timeout;
        }
        const ImageView fv = cap.value.view();
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(fv, sx, sy);

        const Rect prompt_roi = scale_rect_ref(kBlockingPromptRoi, sx, sy, fv.width(), fv.height());
        const auto prompt_hits = ctx.ocr->recognize(fv, prompt_roi);
        if (has_meteor_blocking_prompt(prompt_hits)) {
            dismiss_blocking_modal(ctx, fv, sx, sy);
            return PostcardOutcome::BlockedFull;
        }

        const Rect claim_roi = scale_rect_ref(kPostcardClaimBtnRoi, sx, sy, fv.width(), fv.height());
        const auto claim_hits = ctx.ocr->recognize(fv, claim_roi);
        if (auto claim_btn = find_action_button(claim_hits, "领取", {"已领取", "无法领取"});
            claim_btn.has_value() && !claim_btn->box.empty()) {
            const Point c = claim_btn->box.center();
            ctx.touch->click(c.x, c.y);
            sleep_ctx(ctx, 0.55);
            clicked_claim = true;
            break;
        }

        const double elapsed = clock_now_s(ctx) - started;
        if (!retried_open && elapsed >= kOpenRetryAfterS) {
            const Rect title_roi = scale_rect_ref(kDetailTitleRoi, sx, sy, fv.width(), fv.height());
            const auto title_hits = ctx.ocr->recognize(fv, title_roi);
            if (classify_meteor_detail_title(title_hits) == expected_kind) {
                const Rect open_roi = scale_rect_ref(kDetailOpenBtnRoi, sx, sy, fv.width(), fv.height());
                const auto open_hits = ctx.ocr->recognize(fv, open_roi);
                if (auto open_btn = find_action_button(open_hits, "打开");
                    open_btn.has_value() && !open_btn->box.empty()) {
                    const Point c = open_btn->box.center();
                    ctx.touch->click(c.x, c.y);
                    sleep_ctx(ctx, 0.45);
                    retried_open = true;
                    continue;
                }
            }
        }

        if (clock_now_s(ctx) >= deadline) {
            return PostcardOutcome::Timeout;
        }
        sleep_ctx(ctx, 0.25);
    }

    if (ctx.should_stop()) return PostcardOutcome::Stopped;
    if (!clicked_claim) return PostcardOutcome::Timeout;

    // Wait for postcard fade-out back to backpack
    const double return_deadline = clock_now_s(ctx) + kReturnBagTimeoutS;
    bool retried_claim = false;
    while (!ctx.should_stop()) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return PostcardOutcome::Claimed;
        }
        const ImageView fv = cap.value.view();
        double sx = 1.0, sy = 1.0;
        compute_frame_scales(fv, sx, sy);

        if (is_bag_open(ctx, fv, sx, sy)) {
            return PostcardOutcome::Claimed;
        }
        if (!retried_claim) {
            const Rect claim_roi = scale_rect_ref(kPostcardClaimBtnRoi, sx, sy, fv.width(), fv.height());
            const auto claim_hits = ctx.ocr->recognize(fv, claim_roi);
            if (auto claim_btn = find_action_button(claim_hits, "领取", {"已领取", "无法领取"});
                claim_btn.has_value() && !claim_btn->box.empty()) {
                const Point c = claim_btn->box.center();
                ctx.touch->click(c.x, c.y);
                sleep_ctx(ctx, 0.55);
                retried_claim = true;
                continue;
            }
        }
        if (ctx.mapper != nullptr) {
            const auto p_hits = ctx.ocr->recognize(fv, ctx.mapper->roi("reward_prompt"));
            const auto t_hits = ctx.ocr->recognize(fv, ctx.mapper->roi("reward_title"));
            if (ClaimVision::is_reward_popup_prompt(p_hits) || ClaimVision::is_reward_popup_title(t_hits)) {
                const Point safe_pt = scale_point_ref(kSafeEmptyPt, sx, sy, fv.width(), fv.height());
                ctx.touch->click(safe_pt.x, safe_pt.y);
                sleep_ctx(ctx, 0.5);
                continue;
            }
        }
        if (clock_now_s(ctx) >= return_deadline) {
            return PostcardOutcome::Claimed;
        }
        sleep_ctx(ctx, 0.25);
    }

    return PostcardOutcome::Stopped;
}

bool is_skipped_point(const Point& pt, const std::vector<Point>& skipped, int rx, int ry) {
    for (const auto& s : skipped) {
        if (std::abs(pt.x - s.x) <= rx && std::abs(pt.y - s.y) <= ry) {
            return true;
        }
    }
    return false;
}

}  // namespace

MeteorFilter OpenMeteorsConfig::parse_meteor_types(std::string_view raw) {
    std::string lower;
    lower.reserve(raw.size());
    for (unsigned char c : raw) {
        if (!std::isspace(c)) lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower == "flying" || lower == "fly" || raw == "飞流星") return MeteorFilter::Flying;
    if (lower == "drifting" || lower == "drift" || raw == "漂流星") return MeteorFilter::Drifting;
    return MeteorFilter::All;
}

int OpenMeteorsConfig::parse_max_open(int raw) {
    if (raw <= 0) return 0;
    return std::min(raw, kHardMaxOpen);
}

OpenMeteorsConfig OpenMeteorsConfig::from_json(const JsonValue& p) {
    OpenMeteorsConfig cfg;
    if (!p.is_object()) return cfg;
    if (const auto* v = p.find("meteor_types"); v && v->is_string()) {
        cfg.meteor_types = parse_meteor_types(v->as_string());
    }
    if (const auto* v = p.find("max_open")) {
        if (v->is_number()) {
            cfg.max_open = parse_max_open(static_cast<int>(v->as_double()));
        } else if (v->is_string()) {
            try {
                cfg.max_open = parse_max_open(std::stoi(v->as_string()));
            } catch (...) {
                cfg.max_open = 0;
            }
        }
    }
    return cfg;
}

std::vector<MeteorCandidate> detect_meteors(
    const ImageView& frame_bgr,
    const ImageView* flying_tpl,
    const ImageView* drifting_tpl,
    MeteorFilter filter,
    double scale_x,
    double scale_y,
    double threshold) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};

    const bool use_fly = kind_allowed(MeteorKind::Flying, filter) && flying_tpl != nullptr && !flying_tpl->empty();
    const bool use_dri = kind_allowed(MeteorKind::Drifting, filter) && drifting_tpl != nullptr && !drifting_tpl->empty();
    if (!use_fly && !use_dri) return {};

    const double effective_threshold =
        (use_fly && use_dri) ? threshold : std::max(threshold, kSingleTemplateThreshold);

    const Rect grid_roi = scale_rect_ref(kBagGridRoi, scale_x, scale_y, frame_bgr.width(), frame_bgr.height());
    if (grid_roi.empty()) return {};

    const Image grid_bgr = to_bgr24(frame_bgr.subview(grid_roi));
    std::vector<RawHit> raw_hits;

    if (use_fly) {
        const Image tpl = prepare_scaled_bgr_template(*flying_tpl, scale_x, scale_y);
        scan_template_in_grid(grid_bgr.view(), grid_roi, tpl, MeteorKind::Flying, effective_threshold, raw_hits);
    }
    if (use_dri) {
        const Image tpl = prepare_scaled_bgr_template(*drifting_tpl, scale_x, scale_y);
        scan_template_in_grid(grid_bgr.view(), grid_roi, tpl, MeteorKind::Drifting, effective_threshold, raw_hits);
    }

    if (raw_hits.empty()) return {};

    // Sort descending by score for Winner-Takes-All + NMS across both meteor kinds.
    std::sort(raw_hits.begin(), raw_hits.end(), [](const RawHit& a, const RawHit& b) {
        return a.score > b.score;
    });

    const int nms_r = std::max(14, static_cast<int>(std::lround(kBaseNmsRadius * std::min(scale_x, scale_y))));
    const int nms_r2 = nms_r * nms_r;

    std::vector<MeteorCandidate> kept;
    for (const auto& h : raw_hits) {
        bool suppressed = false;
        for (const auto& k : kept) {
            const int dx = h.cx - k.center.x;
            const int dy = h.cy - k.center.y;
            if (dx * dx + dy * dy <= nms_r2) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) {
            kept.push_back(MeteorCandidate{h.kind, Point{h.cx, h.cy}, h.score});
        }
    }

    // Row-major sort (top-to-bottom in row buckets, left-to-right within each row).
    const int row_bucket = std::max(12, static_cast<int>(std::lround(kBaseRowBucket * scale_y)));
    std::sort(kept.begin(), kept.end(), [row_bucket](const MeteorCandidate& a, const MeteorCandidate& b) {
        const int ra = a.center.y / row_bucket;
        const int rb = b.center.y / row_bucket;
        if (ra != rb) return ra < rb;
        return a.center.x < b.center.x;
    });
    return kept;
}

std::optional<MeteorKind> classify_meteor_detail_title(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        const std::string norm = normalize_ocr_text(h.text);
        if (norm == "飞流星") return MeteorKind::Flying;
        if (norm == "漂流星") return MeteorKind::Drifting;
    }
    return std::nullopt;
}

bool has_meteor_blocking_prompt(const std::vector<OcrHit>& hits) {
    return contains_any_keyword(hits, {
        "背包已满",
        "背包空间不足",
        "栏位不足",
        "容量已满",
        "空间不足",
        "无法打开",
        "已达上限",
    });
}

bool bag_grid_changed(const ImageView& before_bgr,
                      const ImageView& after_bgr,
                      const Rect& grid_roi) {
    if (before_bgr.empty() || after_bgr.empty()) return false;
    if (before_bgr.width() != after_bgr.width() || before_bgr.height() != after_bgr.height()) return true;
    const Rect r = scale_rect_ref(grid_roi, 1.0, 1.0, before_bgr.width(), before_bgr.height());
    if (r.empty()) return false;

    const int ch = std::min({before_bgr.channels(), after_bgr.channels(), 3});
    if (ch <= 0) return false;

    std::uint64_t sum_diff = 0;
    std::uint64_t count = 0;
    for (int y = r.y; y < r.y + r.h; y += 4) {
        const std::uint8_t* rb = before_bgr.row(y);
        const std::uint8_t* ra = after_bgr.row(y);
        for (int x = r.x; x < r.x + r.w; x += 4) {
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * before_bgr.channels();
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * after_bgr.channels();
            for (int c = 0; c < ch; ++c) {
                sum_diff += static_cast<std::uint64_t>(std::abs(static_cast<int>(pb[c]) - static_cast<int>(pa[c])));
                ++count;
            }
        }
    }
    if (count == 0) return false;
    return (static_cast<double>(sum_diff) / static_cast<double>(count)) >= 4.0;
}

OpenMeteorsResult run_open_meteors(
    TaskContext& ctx,
    const OpenMeteorsConfig& cfg,
    const Image* flying_tpl_override,
    const Image* drifting_tpl_override) {
    OpenMeteorsResult res;
    if (!ctx.frames || !ctx.touch || !ctx.ocr) {
        res.stop_reason = "missing_runtime";
        res.message = "【自动打开流星】运行上下文缺失，无法执行。";
        return res;
    }

    Image loaded_fly;
    Image loaded_dri;
    const Image* fly_ptr = flying_tpl_override;
    const Image* dri_ptr = drifting_tpl_override;

    if (fly_ptr == nullptr && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("ui/meteor_flying.png"); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                loaded_fly = std::move(img.value);
                fly_ptr = &loaded_fly;
            }
        }
    }
    if (dri_ptr == nullptr && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("ui/meteor_drifting.png"); p.has_value()) {
            if (auto img = load_png_file(*p); img.ok() && !img.value.empty()) {
                loaded_dri = std::move(img.value);
                dri_ptr = &loaded_dri;
            }
        }
    }

    const bool need_fly = kind_allowed(MeteorKind::Flying, cfg.meteor_types);
    const bool need_dri = kind_allowed(MeteorKind::Drifting, cfg.meteor_types);
    if ((need_fly && (fly_ptr == nullptr || fly_ptr->empty())) ||
        (need_dri && (dri_ptr == nullptr || dri_ptr->empty()))) {
        res.stop_reason = "missing_template";
        res.message = "缺少流星图标模板资源，无法执行【自动打开流星】。";
        detail::emit_err(ctx, res.message);
        return res;
    }

    const int limit = OpenMeteorsConfig::parse_max_open(cfg.max_open);
    const int effective_limit = (limit > 0) ? std::min(limit, OpenMeteorsConfig::kHardMaxOpen)
                                            : OpenMeteorsConfig::kHardMaxOpen;

    detail::emit_info(ctx, "开始执行【自动打开流星】……");

    if (!ensure_bag_consumables_open(ctx)) {
        if (ctx.should_stop()) {
            res.stop_reason = "stopped";
            res.message = "【自动打开流星】已停止。";
            return res;
        }
        res.stop_reason = "bag_open_failed";
        res.message = "未能打开背包或切换到「消耗品」页签，已安全退出。";
        detail::emit_err(ctx, res.message);
        close_bag_to_main_hud(ctx);
        return res;
    }

    scroll_bag_to_top(ctx);

    std::vector<Point> skipped_points;
    int scroll_pages = 0;
    int no_change_scrolls = 0;
    int consecutive_failures = 0;
    std::string stop_reason = "completed";

    while (!ctx.should_stop()) {
        if (res.total_opened() >= effective_limit) {
            stop_reason = (limit > 0) ? "max_open_reached" : "hard_limit_reached";
            break;
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            stop_reason = "capture_failed";
            break;
        }

        double sx = 1.0, sy = 1.0;
        compute_frame_scales(cap.value.view(), sx, sy);

        if (!is_bag_open(ctx, cap.value.view(), sx, sy)) {
            if (!ensure_bag_consumables_open(ctx)) {
                stop_reason = ctx.should_stop() ? "stopped" : "bag_lost";
                break;
            }
            cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                stop_reason = "capture_failed";
                break;
            }
            compute_frame_scales(cap.value.view(), sx, sy);
        }

        const ImageView fly_view = (fly_ptr != nullptr && !fly_ptr->empty()) ? fly_ptr->view() : ImageView{};
        const ImageView dri_view = (dri_ptr != nullptr && !dri_ptr->empty()) ? dri_ptr->view() : ImageView{};
        const auto candidates = detect_meteors(
            cap.value.view(),
            fly_view.empty() ? nullptr : &fly_view,
            dri_view.empty() ? nullptr : &dri_view,
            cfg.meteor_types,
            sx,
            sy,
            kDefaultMatchThreshold);

        const int skip_rx = std::max(16, static_cast<int>(std::lround(24.0 * sx)));
        const int skip_ry = std::max(16, static_cast<int>(std::lround(24.0 * sy)));

        std::optional<MeteorCandidate> next_cand;
        for (const auto& c : candidates) {
            if (!is_skipped_point(c.center, skipped_points, skip_rx, skip_ry)) {
                next_cand = c;
                break;
            }
        }

        if (!next_cand.has_value()) {
            if (scroll_pages >= kMaxScrollPages) {
                stop_reason = "max_scroll_pages";
                break;
            }
            const Rect grid_roi = scale_rect_ref(kBagGridRoi, sx, sy, cap.value.width(), cap.value.height());
            scroll_bag_grid(ctx, cap.value.view(), /*down=*/true);
            auto after = ctx.frames->capture();
            if (after.ok() && !after.value.empty() &&
                bag_grid_changed(cap.value.view(), after.value.view(), grid_roi)) {
                ++scroll_pages;
                no_change_scrolls = 0;
                skipped_points.clear();
            } else {
                ++no_change_scrolls;
                if (no_change_scrolls >= 2) {
                    stop_reason = "completed";
                    break;
                }
            }
            continue;
        }

        // Stage 2: Click candidate slot and verify item detail bubble via OCR.
        ctx.touch->click(next_cand->center.x, next_cand->center.y);
        sleep_ctx(ctx, 0.45);
        if (ctx.should_stop()) {
            stop_reason = "stopped";
            break;
        }

        std::optional<MeteorKind> confirmed_kind;
        Image detail_frame;
        for (int verify_try = 0; verify_try < 2 && !ctx.should_stop(); ++verify_try) {
            auto dcap = ctx.frames->capture();
            if (!dcap.ok() || dcap.value.empty()) break;
            double dsx = 1.0, dsy = 1.0;
            compute_frame_scales(dcap.value.view(), dsx, dsy);
            const Rect title_roi = scale_rect_ref(kDetailTitleRoi, dsx, dsy, dcap.value.width(), dcap.value.height());
            const auto title_hits = ctx.ocr->recognize(dcap.value.view(), title_roi);
            auto k = classify_meteor_detail_title(title_hits);
            if (k.has_value() && kind_allowed(*k, cfg.meteor_types)) {
                confirmed_kind = k;
                detail_frame = std::move(dcap.value);
                break;
            }
            sleep_ctx(ctx, 0.25);
        }

        if (ctx.should_stop()) {
            stop_reason = "stopped";
            break;
        }
        if (!confirmed_kind.has_value() || detail_frame.empty()) {
            skipped_points.push_back(next_cand->center);
            continue;
        }

        // Stage 3: Locate and click 「打开」 in detail bubble.
        double dsx = 1.0, dsy = 1.0;
        compute_frame_scales(detail_frame.view(), dsx, dsy);
        const Rect open_roi = scale_rect_ref(kDetailOpenBtnRoi, dsx, dsy, detail_frame.width(), detail_frame.height());
        const auto open_hits = ctx.ocr->recognize(detail_frame.view(), open_roi);
        const auto open_btn = find_action_button(open_hits, "打开");
        if (!open_btn.has_value() || open_btn->box.empty()) {
            skipped_points.push_back(next_cand->center);
            ++consecutive_failures;
            if (consecutive_failures >= kMaxConsecutiveOpenFailures) {
                stop_reason = "open_button_missing";
                break;
            }
            continue;
        }

        const Point open_pt = open_btn->box.center();
        ctx.touch->click(open_pt.x, open_pt.y);
        sleep_ctx(ctx, 0.45);

        const PostcardOutcome outcome = wait_and_claim_postcard(ctx, *confirmed_kind);
        if (outcome == PostcardOutcome::Stopped) {
            stop_reason = "stopped";
            break;
        }
        if (outcome == PostcardOutcome::BlockedFull) {
            stop_reason = "backpack_full";
            break;
        }
        if (outcome == PostcardOutcome::Claimed) {
            if (*confirmed_kind == MeteorKind::Flying) {
                ++res.opened_flying;
            } else {
                ++res.opened_drifting;
            }
            consecutive_failures = 0;
            no_change_scrolls = 0;
            skipped_points.clear();
            detail::emit_info(
                ctx,
                std::string("已打开 ") + meteor_kind_cn(*confirmed_kind) +
                    "（累计 " + std::to_string(res.total_opened()) + " 个：飞流星 " +
                    std::to_string(res.opened_flying) + "，漂流星 " +
                    std::to_string(res.opened_drifting) + "）。");
            continue;
        }

        skipped_points.push_back(next_cand->center);
        ++consecutive_failures;
        if (consecutive_failures >= kMaxConsecutiveOpenFailures) {
            stop_reason = "postcard_timeout";
            break;
        }
    }

    if (ctx.should_stop()) {
        stop_reason = "stopped";
    } else {
        close_bag_to_main_hud(ctx);
    }

    res.stop_reason = stop_reason;
    res.succeeded = (stop_reason == "completed" ||
                     stop_reason == "max_open_reached" ||
                     stop_reason == "hard_limit_reached" ||
                     stop_reason == "backpack_full" ||
                     stop_reason == "max_scroll_pages");

    const int total = res.total_opened();
    const std::string stats = "飞流星 " + std::to_string(res.opened_flying) +
                              " 个，漂流星 " + std::to_string(res.opened_drifting) + " 个";
    if (stop_reason == "stopped") {
        res.message = "【自动打开流星】已停止：本次共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (!res.succeeded) {
        res.message = "【自动打开流星】执行失败（" + stop_reason + "）：本次已打开 " +
                      std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (stop_reason == "backpack_full") {
        res.message = "【自动打开流星】检测到背包已满或无法继续打开，已安全停止：本次共打开 " +
                      std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (stop_reason == "max_open_reached") {
        res.message = "【自动打开流星】已达到单次上限（" + std::to_string(limit) +
                      " 个）：本次共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    } else if (total == 0) {
        res.message = "【自动打开流星】完成：背包消耗品中未发现可打开的目标流星。";
    } else {
        res.message = "【自动打开流星】完成：共打开 " + std::to_string(total) + " 个流星（" + stats + "）。";
    }

    return res;
}

}  // namespace petit
