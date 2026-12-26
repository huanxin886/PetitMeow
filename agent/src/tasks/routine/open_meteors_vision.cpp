#include "open_meteors_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"

namespace petit {

namespace open_meteors_detail {

namespace {

void replace_all_inplace(std::string& s, std::string_view from, std::string_view to) {
    if (from.empty()) return;
    std::size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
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

    // 步长 2 粗扫后做局部 3x3 精化，兼顾移动端吞吐与峰值精度。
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

std::optional<MeteorKind> classify_meteor_prediction(const BackpackSlotPrediction& pred,
                                                     const BackpackPrototypeBank& bank) {
    if (pred.canonical_name.empty()) return std::nullopt;
    // 直接复用详情标题严格分类器（精确匹配「飞流星」/「漂流星」，拒绝「飞流星碎片」等近似名）。
    if (auto k = classify_meteor_detail_title({OcrHit{pred.canonical_name, {}, 1.0}}); k.has_value()) {
        return k;
    }
    if (bank.names_match(pred.canonical_name, "飞流星")) {
        return MeteorKind::Flying;
    }
    if (bank.names_match(pred.canonical_name, "漂流星") ||
        bank.names_match(pred.canonical_name, "旅行漂流星")) {
        return MeteorKind::Drifting;
    }
    return std::nullopt;
}

}  // namespace

const char* meteor_kind_cn(MeteorKind k) noexcept {
    return (k == MeteorKind::Flying) ? "飞流星" : "漂流星";
}

bool kind_allowed(MeteorKind k, MeteorFilter filter) noexcept {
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

std::string normalize_ocr_text(std::string_view raw) {
    std::string out(raw);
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

    std::string cleaned;
    cleaned.reserve(out.size());
    for (std::size_t i = 0; i < out.size();) {
        const unsigned char c = static_cast<unsigned char>(out[i]);
        if (common::is_ascii_space(c) || c == '[' || c == ']' || c == '(' || c == ')' ||
            c == '<' || c == '>' || c == ':' || c == '.' || c == ',' || c == '-' ||
            c == '_' || c == '!' || c == '?' || c == '|') {
            ++i;
            continue;
        }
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
    std::initializer_list<std::string_view> forbid) {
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

OpenMeteorsProfile load_open_meteors_profile(const ResourceResolver* resolver) {
    OpenMeteorsProfile mp{};
    if (resolver == nullptr) return mp;
    const auto prof = common::TaskProfile::load(resolver, "task_profiles/routine.json");
    const auto sec = prof.root().section("open_meteors");
    auto to_rect = [](common::Rect720 r) { return Rect{r.x, r.y, r.w, r.h}; };
    auto to_pt = [](common::Point720 p) {
        return Point{static_cast<int>(std::lround(p.x)), static_cast<int>(std::lround(p.y))};
    };
    mp.hud_entry_roi = to_rect(sec.read_rect720("hud_entry_roi", 1060, 0, 220, 110));
    mp.bag_header_roi = to_rect(sec.read_rect720("bag_header_roi", 840, 0, 270, 82));
    mp.bag_footer_roi = to_rect(sec.read_rect720("bag_footer_roi", 840, 625, 360, 95));
    mp.bag_grid_roi = to_rect(sec.read_rect720("bag_grid_roi", 870, 50, 325, 615));
    mp.detail_open_roi = to_rect(sec.read_rect720("detail_open_roi", 560, 395, 340, 150));
    mp.postcard_claim_roi = to_rect(sec.read_rect720("postcard_claim_roi", 450, 515, 380, 145));
    mp.blocking_prompt_roi = to_rect(sec.read_rect720("blocking_prompt_roi", 300, 100, 680, 460));
    mp.hud_fallback_pt = to_pt(sec.read_point720("hud_fallback_pt", 1210.0, 56.0));
    mp.consumables_tab_pt = to_pt(sec.read_point720("consumables_tab_pt", 1222.0, 216.0));
    mp.close_x_pt = to_pt(sec.read_point720("close_x_pt", 1222.0, 30.0));
    mp.match_thr = sec.read_double("match_thr", kDefaultMatchThreshold, 0.40, 0.99);
    mp.max_scroll_pages = sec.read_int("max_scroll_pages", kMaxScrollPages, 1, 50);
    mp.max_open_failures = sec.read_int("max_open_failures", kMaxConsecutiveOpenFailures, 1, 20);
    mp.postcard_timeout_s = sec.read_double("postcard_timeout_s", kPostcardTimeoutS, 1.0, 30.0);
    mp.bag_tab_keywords = sec.read_string_list("bag_tab_keywords", mp.bag_tab_keywords, true);
    mp.blocking_keywords = sec.read_string_list("blocking_keywords", mp.blocking_keywords, true);
    return mp;
}

bool contains_any_keyword_vec(const std::vector<OcrHit>& hits, const std::vector<std::string>& kws) {
    if (kws.empty()) return false;
    for (const auto& h : hits) {
        const std::string norm = normalize_ocr_text(h.text);
        if (norm.empty()) continue;
        for (const auto& kw : kws) {
            const std::string nkw = normalize_ocr_text(kw);
            if (!nkw.empty() && norm.find(nkw) != std::string::npos) return true;
        }
    }
    return false;
}

std::vector<Rect> build_meteor_grid_slot_rois(
    const Rect& grid_roi_ref,
    double scale_x,
    double scale_y,
    int frame_w,
    int frame_h) {
    std::vector<Rect> rois;
    if (frame_w <= 0 || frame_h <= 0) return rois;

    // 默认 720p 背包网格直接对齐实机标定的 4x8 消耗品槽中心（与 portable_appliance 同源），
    // 避免把外围留白均匀等分造成底部行中心偏移；自定义 profile ROI 则按 4 列自适应切分正方形框。
    const bool is_default_grid =
        grid_roi_ref.x == kBagGridRoi.x && grid_roi_ref.y == kBagGridRoi.y &&
        grid_roi_ref.w == kBagGridRoi.w && grid_roi_ref.h == kBagGridRoi.h;
    if (is_default_grid) {
        static constexpr std::array<int, 4> kXs720{932, 1002, 1073, 1143};
        static constexpr std::array<int, 8> kYs720{100, 170, 240, 310, 380, 450, 520, 590};
        rois.reserve(kXs720.size() * kYs720.size());
        for (int cy720 : kYs720) {
            for (int cx720 : kXs720) {
                const Rect raw = scale_rect_ref(Rect{cx720 - 33, cy720 - 33, 66, 66},
                                                scale_x, scale_y, frame_w, frame_h);
                rois.push_back(BackpackItemRecognizer::make_square_icon_crop(raw, 0.5, 1.0));
            }
        }
        return rois;
    }

    const Rect grid_roi = scale_rect_ref(grid_roi_ref, scale_x, scale_y, frame_w, frame_h);
    if (grid_roi.empty()) return rois;
    constexpr int kCols = 4;
    const double cell_w = static_cast<double>(grid_roi.w) / static_cast<double>(kCols);
    const int rows = std::clamp(static_cast<int>(std::lround(static_cast<double>(grid_roi.h) / std::max(1.0, cell_w))),
                                1, 10);
    const double cell_h = static_cast<double>(grid_roi.h) / static_cast<double>(rows);
    rois.reserve(static_cast<std::size_t>(kCols * rows));
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            Rect cell{
                grid_roi.x + static_cast<int>(std::lround(c * cell_w)),
                grid_roi.y + static_cast<int>(std::lround(r * cell_h)),
                std::max(8, static_cast<int>(std::lround(cell_w))),
                std::max(8, static_cast<int>(std::lround(cell_h))),
            };
            cell = cell.clamped(frame_w, frame_h);
            rois.push_back(BackpackItemRecognizer::make_square_icon_crop(cell, 0.5, 0.92));
        }
    }
    return rois;
}

std::vector<MeteorCandidate> detect_meteors_in_grid(
    const ImageView& frame_bgr,
    const ImageView* flying_tpl,
    const ImageView* drifting_tpl,
    MeteorFilter filter,
    double scale_x,
    double scale_y,
    double threshold,
    const Rect& grid_roi_ref,
    const BackpackItemRecognizer* recognizer) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return {};

    // 优先使用共享 L1 背包物品识别器单批扫格；遇熔断/nullopt 或 0 命中且存在 Uncertain 槽位时回退 BGR 滑窗模板匹配。
    if (recognizer != nullptr && recognizer->ready() && !recognizer->circuit_open()) {
        const auto slot_rois = build_meteor_grid_slot_rois(
            grid_roi_ref, scale_x, scale_y, frame_bgr.width(), frame_bgr.height());
        if (!slot_rois.empty()) {
            BackpackScanOptions scan_opts{};
            scan_opts.tab = "Consumables";
            scan_opts.exclude_cards = true;
            if (const auto preds = recognizer->scan_slots(frame_bgr, slot_rois, scan_opts); preds.has_value()) {
                std::vector<MeteorCandidate> model_hits;
                bool has_uncertain = false;
                for (const auto& pred : *preds) {
                    if (pred.is_empty()) continue;
                    if (pred.is_high_confidence()) {
                        if (auto kind = classify_meteor_prediction(pred, recognizer->bank());
                            kind.has_value() && kind_allowed(*kind, filter)) {
                            model_hits.push_back(MeteorCandidate{
                                *kind,
                                pred.roi.center(),
                                static_cast<double>(std::clamp(pred.top1_cos, 0.0f, 1.0f)),
                            });
                        }
                    } else {
                        has_uncertain = true;
                    }
                }
                if (!model_hits.empty() || !has_uncertain) {
                    const int row_bucket = std::max(12, static_cast<int>(std::lround(kBaseRowBucket * scale_y)));
                    std::sort(model_hits.begin(), model_hits.end(),
                              [row_bucket](const MeteorCandidate& a, const MeteorCandidate& b) {
                                  const int ra = a.center.y / row_bucket;
                                  const int rb = b.center.y / row_bucket;
                                  if (ra != rb) return ra < rb;
                                  return a.center.x < b.center.x;
                              });
                    return model_hits;
                }
            }
        }
    }

    const bool use_fly = kind_allowed(MeteorKind::Flying, filter) && flying_tpl != nullptr && !flying_tpl->empty();
    const bool use_dri = kind_allowed(MeteorKind::Drifting, filter) && drifting_tpl != nullptr && !drifting_tpl->empty();
    if (!use_fly && !use_dri) return {};

    const double effective_threshold =
        (use_fly && use_dri) ? threshold : std::max(threshold, kSingleTemplateThreshold);

    const Rect grid_roi = scale_rect_ref(grid_roi_ref, scale_x, scale_y, frame_bgr.width(), frame_bgr.height());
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

    // 按得分降序执行跨类 Winner-Takes-All + NMS。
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

    // 行主序排序（按行桶自上而下，同行自左向右）。
    const int row_bucket = std::max(12, static_cast<int>(std::lround(kBaseRowBucket * scale_y)));
    std::sort(kept.begin(), kept.end(), [row_bucket](const MeteorCandidate& a, const MeteorCandidate& b) {
        const int ra = a.center.y / row_bucket;
        const int rb = b.center.y / row_bucket;
        if (ra != rb) return ra < rb;
        return a.center.x < b.center.x;
    });
    return kept;
}

}  // namespace open_meteors_detail

MeteorFilter OpenMeteorsConfig::parse_meteor_types(std::string_view raw) {
    const std::string lower = common::to_lower_ascii(common::compact_ascii_ws(raw));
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
            cfg.max_open = parse_max_open(common::parse_int(common::trim_ascii_view(v->as_string())).value_or(0));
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
    return open_meteors_detail::detect_meteors_in_grid(
        frame_bgr, flying_tpl, drifting_tpl, filter, scale_x, scale_y, threshold,
        open_meteors_detail::kBagGridRoi);
}

std::optional<MeteorKind> classify_meteor_detail_title(const std::vector<OcrHit>& hits) {
    for (const auto& h : hits) {
        const std::string norm = open_meteors_detail::normalize_ocr_text(h.text);
        if (norm == "飞流星") return MeteorKind::Flying;
        if (norm == "漂流星") return MeteorKind::Drifting;
    }
    return std::nullopt;
}

bool has_meteor_blocking_prompt(const std::vector<OcrHit>& hits) {
    return open_meteors_detail::contains_any_keyword(hits, {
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
    const Rect r = open_meteors_detail::scale_rect_ref(grid_roi, 1.0, 1.0, before_bgr.width(), before_bgr.height());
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

}  // namespace petit
