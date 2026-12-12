#include "petit/coastal/tongs_catch_detector.hpp"

#include <algorithm>
#include <cmath>

#include "petit/png_loader.hpp"

namespace petit::coastal {

namespace {

double resolve_ui_scale(const ImageView& frame_bgr, const CoordMapper* mapper) {
    if (mapper != nullptr && mapper->scale() > 0.0) {
        return mapper->scale();
    }
    if (frame_bgr.height() > 0) {
        return static_cast<double>(frame_bgr.height()) / CoordMapper::kDefaultRefHeight;
    }
    return 1.0;
}

void split_bgra_template(const Image& raw, Image& out_bgr, Image& out_alpha) {
    out_bgr = {};
    out_alpha = {};
    if (raw.empty()) {
        return;
    }
    if (raw.channels() == 4) {
        out_bgr = to_bgr24(raw.view());
        out_alpha = extract_alpha_channel(raw.view());
    } else if (raw.channels() == 3) {
        out_bgr = raw.clone();
        out_alpha = Image(raw.width(), raw.height(), PixelFormat::Gray8, 255);
    }
}

struct SubMatchScore {
    double score = 0.0;
    double scale = 1.0;
    Point center_in_crop{};
};

SubMatchScore best_pyramid_score(
    const ImageView& crop_bgr,
    const std::vector<TongsCatchDetector::ScaledTemplate>& pyramid) {
    SubMatchScore best{};
    for (const auto& entry : pyramid) {
        if (entry.bgr.empty() || crop_bgr.width() < entry.bgr.width() ||
            crop_bgr.height() < entry.bgr.height()) {
            continue;
        }
        const MatchResult mr = match_template_best(
            crop_bgr, entry.bgr.view(), MatchMethod::CCoeffNormed, entry.alpha.view());
        if (mr.valid && std::isfinite(mr.score) && mr.score > best.score) {
            best.score = mr.score;
            best.scale = entry.scale;
            best.center_in_crop = {
                mr.location.x + entry.bgr.width() / 2,
                mr.location.y + entry.bgr.height() / 2,
            };
        }
    }
    return best;
}

} // namespace

Rect TongsCatchDetector::map_search_roi(const ImageView& frame_bgr, const CoordMapper* mapper) {
    if (frame_bgr.empty()) {
        return {};
    }
    if (mapper != nullptr) {
        // Anchor relative to the 16:9 viewport center inside safe_rect so 20:9 pillarboxed or
        // notch screens center the search window on the character rather than the raw left edge.
        const Rect safe = mapper->safe_rect();
        const double s = mapper->scale();
        const double cx = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
        const double cy = static_cast<double>(safe.y) + static_cast<double>(safe.h) * 0.5;
        const double dx720 = static_cast<double>(kCatchSearchRoi720.x) - 640.0;
        const double dy720 = static_cast<double>(kCatchSearchRoi720.y) - 360.0;
        const Rect mapped{
            static_cast<int>(std::lround(cx + dx720 * s)),
            static_cast<int>(std::lround(cy + dy720 * s)),
            static_cast<int>(std::lround(static_cast<double>(kCatchSearchRoi720.w) * s)),
            static_cast<int>(std::lround(static_cast<double>(kCatchSearchRoi720.h) * s)),
        };
        return mapped.clamped(frame_bgr.width(), frame_bgr.height());
    }

    const double s = resolve_ui_scale(frame_bgr, nullptr);
    const double cx = static_cast<double>(frame_bgr.width()) * 0.5;
    const double cy = static_cast<double>(frame_bgr.height()) * 0.5;
    const Rect scaled{
        static_cast<int>(std::lround(cx + (static_cast<double>(kCatchSearchRoi720.x) - 640.0) * s)),
        static_cast<int>(std::lround(cy + (static_cast<double>(kCatchSearchRoi720.y) - 360.0) * s)),
        static_cast<int>(std::lround(static_cast<double>(kCatchSearchRoi720.w) * s)),
        static_cast<int>(std::lround(static_cast<double>(kCatchSearchRoi720.h) * s)),
    };
    return scaled.clamped(frame_bgr.width(), frame_bgr.height());
}

std::vector<Rect> TongsCatchDetector::extract_yellow_candidates(const ImageView& frame_bgr,
                                                                const CoordMapper* mapper) {
    std::vector<Rect> candidates;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return candidates;
    }
    const Rect roi = map_search_roi(frame_bgr, mapper);
    if (roi.empty()) {
        return candidates;
    }

    const double ui_scale = resolve_ui_scale(frame_bgr, mapper);
    // Sample onto the normalized 400x230 half-720p grid so connected-component area/size thresholds
    // remain invariant across 720p, 1080p, and 1440p mobile virtual displays.
    const int half_w = std::max(1, static_cast<int>(std::lround(static_cast<double>(roi.w) / (2.0 * ui_scale))));
    const int half_h = std::max(1, static_cast<int>(std::lround(static_cast<double>(roi.h) / (2.0 * ui_scale))));
    const double step_x = static_cast<double>(roi.w) / static_cast<double>(half_w);
    const double step_y = static_cast<double>(roi.h) / static_cast<double>(half_h);

    Image yellow_mask(half_w, half_h, PixelFormat::Gray8, 0);
    int nonzero_count = 0;
    for (int hy = 0; hy < half_h; ++hy) {
        const int sy = std::min(roi.bottom() - 1, roi.y + static_cast<int>(hy * step_y));
        const std::uint8_t* src_row = frame_bgr.row(sy);
        std::uint8_t* dst_row = yellow_mask.row(hy);
        for (int hx = 0; hx < half_w; ++hx) {
            const int sx = std::min(roi.right() - 1, roi.x + static_cast<int>(hx * step_x));
            const std::uint8_t* px = src_row + static_cast<std::size_t>(sx) * static_cast<std::size_t>(frame_bgr.channels());
            std::uint8_t h = 0;
            std::uint8_t s = 0;
            std::uint8_t v = 0;
            bgr_to_hsv_pixel(px[0], px[1], px[2], h, s, v);
            if (h >= kYellowHueMin && h <= kYellowHueMax && s >= kYellowSatMin && v >= kYellowValMin) {
                dst_row[hx] = 255;
                ++nonzero_count;
            }
        }
    }

    if (nonzero_count < kMinHalfResYellowPixels) {
        return candidates;
    }

    const int pad_px = std::max(4, static_cast<int>(std::lround(12.0 * ui_scale)));
    const std::vector<ComponentStat> stats = connected_components(yellow_mask.view());
    for (const ComponentStat& comp : stats) {
        if (comp.area < 55 || comp.area > 1350 || comp.w < 10 || comp.h < 10 || comp.w > 48 || comp.h > 50) {
            continue;
        }
        const double aspect = static_cast<double>(comp.w) / static_cast<double>(std::max(1, comp.h));
        if (aspect < 0.60 || aspect > 1.45) {
            continue;
        }

        const int x0 = std::max(roi.x, roi.x + static_cast<int>(std::floor(comp.x * step_x)) - pad_px);
        const int y0 = std::max(roi.y, roi.y + static_cast<int>(std::floor(comp.y * step_y)) - pad_px);
        const int x1 = std::min(roi.right(), roi.x + static_cast<int>(std::ceil((comp.x + comp.w) * step_x)) + pad_px);
        const int y1 = std::min(roi.bottom(), roi.y + static_cast<int>(std::ceil((comp.y + comp.h) * step_y)) + pad_px);
        if (x1 > x0 && y1 > y0) {
            candidates.push_back(Rect{x0, y0, x1 - x0, y1 - y0});
        }
    }
    return candidates;
}

std::vector<TongsCatchDetector::ScaledTemplate> TongsCatchDetector::build_pyramid(
    const Image& base_bgr,
    const Image& base_alpha,
    double ui_scale) {
    std::vector<ScaledTemplate> out;
    if (base_bgr.empty() || base_alpha.empty()) {
        return out;
    }
    out.reserve(kCatchScales.size());
    for (double rel_scale : kCatchScales) {
        const double eff_scale = rel_scale * ui_scale;
        const int sw = std::max(16, static_cast<int>(std::lround(base_bgr.width() * eff_scale)));
        const int sh = std::max(16, static_cast<int>(std::lround(base_bgr.height() * eff_scale)));
        ScaledTemplate item;
        item.scale = rel_scale;
        if (sw == base_bgr.width() && sh == base_bgr.height()) {
            item.bgr = base_bgr.clone();
            item.alpha = base_alpha.clone();
        } else {
            const InterpMode mode = (eff_scale < 1.0) ? InterpMode::Area : InterpMode::Bicubic;
            item.bgr = resize(base_bgr.view(), sw, sh, mode);
            item.alpha = resize(base_alpha.view(), sw, sh, InterpMode::Nearest);
        }
        out.push_back(std::move(item));
    }
    return out;
}

Result<bool> TongsCatchDetector::load_from_resolver(const ResourceResolver& resolver) {
    bool loaded_any = false;
    if (const auto tongs_path = resolver.resolve_image("exploration/tongs_catch_icon.png"); tongs_path.has_value()) {
        auto img = load_png_file(*tongs_path);
        if (!img.ok()) {
            return Result<bool>::failure("failed to decode tongs_catch_icon.png: " + img.error);
        }
        set_tongs_template(img.value);
        loaded_any = tongs_ready();
    }
    if (const auto bug_path = resolver.resolve_image("exploration/bug_catch_icon.png"); bug_path.has_value()) {
        auto img = load_png_file(*bug_path);
        if (!img.ok()) {
            return Result<bool>::failure("failed to decode bug_catch_icon.png: " + img.error);
        }
        set_bug_net_template(img.value);
        loaded_any = loaded_any || bug_net_ready();
    }
    if (!loaded_any) {
        return Result<bool>::failure("neither tongs_catch_icon.png nor bug_catch_icon.png found");
    }
    return Result<bool>::success(true);
}

void TongsCatchDetector::set_tongs_template(const Image& bgra_icon) {
    split_bgra_template(bgra_icon, tongs_base_bgr_, tongs_base_alpha_);
    tongs_pyramid_1x_ = build_pyramid(tongs_base_bgr_, tongs_base_alpha_, 1.0);
}

void TongsCatchDetector::set_bug_net_template(const Image& bgra_icon) {
    split_bgra_template(bgra_icon, bug_base_bgr_, bug_base_alpha_);
    bug_pyramid_1x_ = build_pyramid(bug_base_bgr_, bug_base_alpha_, 1.0);
}

std::optional<CatchIconHit> TongsCatchDetector::match_candidates(
    CatchToolKind kind,
    const ImageView& frame_bgr,
    double ui_scale,
    const Image& primary_bgr,
    const Image& primary_alpha,
    const std::vector<ScaledTemplate>* prebuilt_1x,
    const Image& rival_bgr,
    const Image& rival_alpha,
    const std::vector<ScaledTemplate>* rival_1x,
    const std::vector<Rect>& candidates) {
    if (frame_bgr.empty() || primary_bgr.empty() || candidates.empty()) {
        return std::nullopt;
    }

    const Image frame_bgr24 = (frame_bgr.channels() == 3) ? Image{} : to_bgr24(frame_bgr);
    const ImageView src_view = (frame_bgr.channels() == 3) ? frame_bgr : frame_bgr24.view();

    const bool use_prebuilt = ( std::abs(ui_scale - 1.0) <= 1e-3 && prebuilt_1x != nullptr && !prebuilt_1x->empty() );
    std::vector<ScaledTemplate> dynamic_primary;
    if (!use_prebuilt) {
        dynamic_primary = build_pyramid(primary_bgr, primary_alpha, ui_scale);
    }
    const auto& primary_pyr = use_prebuilt ? *prebuilt_1x : dynamic_primary;

    const bool has_rival = !rival_bgr.empty();
    const bool use_rival_prebuilt = (has_rival && std::abs(ui_scale - 1.0) <= 1e-3 &&
                                     rival_1x != nullptr && !rival_1x->empty());
    std::vector<ScaledTemplate> dynamic_rival;
    if (has_rival && !use_rival_prebuilt) {
        dynamic_rival = build_pyramid(rival_bgr, rival_alpha, ui_scale);
    }
    const auto* rival_pyr = has_rival ? (use_rival_prebuilt ? rival_1x : &dynamic_rival) : nullptr;

    std::optional<CatchIconHit> best_hit;
    for (const Rect& box : candidates) {
        const Rect clamped = box.clamped(src_view.width(), src_view.height());
        if (clamped.empty()) {
            continue;
        }
        const ImageView sub = src_view.subview(clamped);
        const SubMatchScore primary = best_pyramid_score(sub, primary_pyr);
        if (primary.score < kCatchIconThreshold) {
            continue;
        }
        if (rival_pyr != nullptr) {
            const SubMatchScore rival = best_pyramid_score(sub, *rival_pyr);
            if (primary.score < rival.score + kRivalMargin) {
                continue;
            }
        }
        if (!best_hit.has_value() || primary.score > best_hit->score) {
            CatchIconHit hit;
            hit.tool = kind;
            hit.score = primary.score;
            hit.matched_scale = primary.scale;
            hit.center = {clamped.x + primary.center_in_crop.x, clamped.y + primary.center_in_crop.y};
            hit.candidate_box = clamped;
            best_hit = hit;
        }
    }
    return best_hit;
}

std::optional<CatchIconHit> TongsCatchDetector::detect_tongs(
    const ImageView& frame_bgr,
    const CoordMapper* mapper,
    const std::vector<Rect>* shared_candidates) const {
    if (!tongs_ready() || frame_bgr.empty()) {
        return std::nullopt;
    }
    std::vector<Rect> local_candidates;
    if (shared_candidates == nullptr) {
        local_candidates = extract_yellow_candidates(frame_bgr, mapper);
        shared_candidates = &local_candidates;
    }
    return match_candidates(CatchToolKind::Tongs,
                            frame_bgr,
                            resolve_ui_scale(frame_bgr, mapper),
                            tongs_base_bgr_,
                            tongs_base_alpha_,
                            &tongs_pyramid_1x_,
                            bug_base_bgr_,
                            bug_base_alpha_,
                            &bug_pyramid_1x_,
                            *shared_candidates);
}

std::optional<CatchIconHit> TongsCatchDetector::detect_bug_net(
    const ImageView& frame_bgr,
    const CoordMapper* mapper,
    const std::vector<Rect>* shared_candidates) const {
    if (!bug_net_ready() || frame_bgr.empty()) {
        return std::nullopt;
    }
    std::vector<Rect> local_candidates;
    if (shared_candidates == nullptr) {
        local_candidates = extract_yellow_candidates(frame_bgr, mapper);
        shared_candidates = &local_candidates;
    }
    return match_candidates(CatchToolKind::BugNet,
                            frame_bgr,
                            resolve_ui_scale(frame_bgr, mapper),
                            bug_base_bgr_,
                            bug_base_alpha_,
                            &bug_pyramid_1x_,
                            tongs_base_bgr_,
                            tongs_base_alpha_,
                            &tongs_pyramid_1x_,
                            *shared_candidates);
}

} // namespace petit::coastal
