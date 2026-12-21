#include "chop_viewgen_ai.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <numbers>
#include <queue>

#include "petit/coastal_ai.hpp"

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kLegacyFullSpanDy = 1680.0;

// Canonical 1280x720 low-angle geometry constants (aligned with MaaPetit PR #787).
constexpr double kFeetX = 640.0;
constexpr double kFeetY = 560.0;
constexpr int kRailYMin = 582;
constexpr int kRailYMax = 716;
constexpr int kRailXMin = 430;
constexpr int kRailXMax = 850;
constexpr int kRailMaxRowSpan = 120;
constexpr int kRailMinFitRows = 10;
constexpr double kRailInlierTolPx = 14.0;
constexpr int kBottomContinueY = 678;
constexpr int kBottomContinueMinPx = 140;
constexpr int kStubXMin = 530;
constexpr int kStubXMax = 750;
constexpr int kStubMinPx = 80;

constexpr int kBranchYMin = 520;
constexpr int kBranchYMax = 720;
constexpr int kBranchMinSpanX = 180;
constexpr int kBranchLeftX = 540;
constexpr int kBranchRightX = 740;
constexpr int kBranchMinPx = 1100;
constexpr double kBranchMinDominance = 2.0;

constexpr int kDeadEndMinWlPx = 140;
constexpr int kDeadEndSoilXMin = 500;
constexpr int kDeadEndSoilXMax = 780;
constexpr int kDeadEndMaxBottomSoilPx = 180;
constexpr int kDeadEndMaxWlY = 692;

constexpr int kTileAreaMin = 420;
constexpr int kTileAreaMax = 26000;
constexpr double kTileCyMin = 450.0;
constexpr double kTileAbsDxMin = 75.0;
constexpr double kTileAbsDxMax = 420.0;
constexpr double kTileMergeDy = 36.0;
constexpr double kTileMergeDx = 140.0;
constexpr double kTileReadyYMin = 530.0;
constexpr double kTileReadyYMax = 574.0;
constexpr double kTileReadyTargetY = 550.0;
constexpr double kTileApproachYMax = 665.0;

void zero_rect(Image& mask, int x0, int y0, int x1, int y1) {
    if (mask.empty() || mask.channels() != 1) return;
    const int cx0 = std::clamp(x0, 0, mask.width());
    const int cy0 = std::clamp(y0, 0, mask.height());
    const int cx1 = std::clamp(x1, cx0, mask.width());
    const int cy1 = std::clamp(y1, cy0, mask.height());
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = 0;
        }
    }
}

void keep_only_rect(Image& mask, int x0, int y0, int x1, int y1) {
    if (mask.empty() || mask.channels() != 1) return;
    const int w = mask.width();
    const int h = mask.height();
    const int cx0 = std::clamp(x0, 0, w);
    const int cy0 = std::clamp(y0, 0, h);
    const int cx1 = std::clamp(x1, cx0, w);
    const int cy1 = std::clamp(y1, cy0, h);
    zero_rect(mask, 0, 0, w, cy0);
    zero_rect(mask, 0, cy1, w, h);
    zero_rect(mask, 0, cy0, cx0, cy1);
    zero_rect(mask, cx1, cy0, w, cy1);
}

// Separable 1D dilate/erode for rectangular structuring element (kw x kh), O(W*H).
Image morph_dilate_rect(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0) return {};
    const int rx = std::max(0, kw / 2);
    const int ry = std::max(0, kh / 2);
    Image tmp(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = tmp.row(y);
        int sum = 0;
        const int init_end = std::min(w - 1, rx);
        for (int x = 0; x <= init_end; ++x) {
            sum += (srow[x] != 0) ? 1 : 0;
        }
        for (int x = 0; x < w; ++x) {
            drow[x] = (sum > 0) ? 255 : 0;
            const int rem = x - rx;
            if (rem >= 0 && srow[rem] != 0) --sum;
            const int add = x + rx + 1;
            if (add < w && srow[add] != 0) ++sum;
        }
    }
    Image dst(w, h, PixelFormat::Gray8, 0);
    for (int x = 0; x < w; ++x) {
        int sum = 0;
        const int init_end = std::min(h - 1, ry);
        for (int y = 0; y <= init_end; ++y) {
            sum += (tmp.row(y)[x] != 0) ? 1 : 0;
        }
        for (int y = 0; y < h; ++y) {
            dst.row(y)[x] = (sum > 0) ? 255 : 0;
            const int rem = y - ry;
            if (rem >= 0 && tmp.row(rem)[x] != 0) --sum;
            const int add = y + ry + 1;
            if (add < h && tmp.row(add)[x] != 0) ++sum;
        }
    }
    return dst;
}

Image morph_erode_rect(const ImageView& src, int kw, int kh) {
    const int w = src.width();
    const int h = src.height();
    if (w <= 0 || h <= 0) return {};
    const int rx = std::max(0, kw / 2);
    const int ry = std::max(0, kh / 2);
    Image tmp(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = tmp.row(y);
        int zero_cnt = 0;
        const int init_end = std::min(w - 1, rx);
        for (int x = 0; x <= init_end; ++x) {
            if (srow[x] == 0) ++zero_cnt;
        }
        for (int x = 0; x < w; ++x) {
            drow[x] = (zero_cnt == 0) ? 255 : 0;
            const int rem = x - rx;
            if (rem >= 0 && srow[rem] == 0) --zero_cnt;
            const int add = x + rx + 1;
            if (add < w && srow[add] == 0) ++zero_cnt;
        }
    }
    Image dst(w, h, PixelFormat::Gray8, 0);
    for (int x = 0; x < w; ++x) {
        int zero_cnt = 0;
        const int init_end = std::min(h - 1, ry);
        for (int y = 0; y <= init_end; ++y) {
            if (tmp.row(y)[x] == 0) ++zero_cnt;
        }
        for (int y = 0; y < h; ++y) {
            dst.row(y)[x] = (zero_cnt == 0) ? 255 : 0;
            const int rem = y - ry;
            if (rem >= 0 && tmp.row(rem)[x] == 0) --zero_cnt;
            const int add = y + ry + 1;
            if (add < h && tmp.row(add)[x] == 0) ++zero_cnt;
        }
    }
    return dst;
}

Image morph_close_rect(const ImageView& src, int kw, int kh) {
    Image dilated = morph_dilate_rect(src, kw, kh);
    if (dilated.empty()) return {};
    return morph_erode_rect(dilated.view(), kw, kh);
}

struct LinearFit {
    bool ok = false;
    double slope = 0.0;     // dx / dy
    double intercept = 0.0; // x = slope * y + intercept
    int inliers = 0;
};

LinearFit fit_line_x_of_y(const std::vector<double>& ys, const std::vector<double>& xs) {
    LinearFit out{};
    const std::size_t n = ys.size();
    if (n < static_cast<std::size_t>(kRailMinFitRows)) return out;
    double my = 0.0;
    double mx = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        my += ys[i];
        mx += xs[i];
    }
    my /= static_cast<double>(n);
    mx /= static_cast<double>(n);
    double num = 0.0;
    double den = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double dy = ys[i] - my;
        num += dy * (xs[i] - mx);
        den += dy * dy;
    }
    if (den < 1e-6) return out;
    out.slope = num / den;
    out.intercept = mx - out.slope * my;
    out.inliers = static_cast<int>(n);
    out.ok = true;
    return out;
}

} // namespace

std::optional<double> normalize_low_angle_pitch_u(double val) noexcept {
    if (!std::isfinite(val) || val < 0.0) {
        return std::nullopt;
    }
    if (val == 0.0) {
        return 0.0;
    }
    if (val > 100.0) {
        val = val / kLegacyFullSpanDy;
    } else if (val > 1.0) {
        val = val / 100.0;
    }
    if (val < 0.15 || val > 0.95) {
        return std::nullopt;
    }
    return val;
}

std::optional<double> parse_low_angle_pitch_u(std::string_view raw) noexcept {
    std::string trimmed(raw);
    const auto first = trimmed.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return 0.55;
    }
    const auto last = trimmed.find_last_not_of(" \t\r\n");
    trimmed = trimmed.substr(first, last - first + 1);
    try {
        std::size_t pos = 0;
        const double val = std::stod(trimmed, &pos);
        if (pos != trimmed.size()) {
            return std::nullopt;
        }
        return normalize_low_angle_pitch_u(val);
    } catch (...) {
        return std::nullopt;
    }
}

bool is_valid_low_angle_pitch_u(double val) noexcept {
    return std::isfinite(val) && (val == 0.0 || (val >= 0.15 && val <= 0.95));
}

void BackwardChopMemory::remember_chopped(const LowAngleTile& tile) {
    if (tile.side == 0) return;
    for (auto& e : entries_) {
        if (e.side == tile.side &&
            std::abs(e.pred_cy - tile.cy) <= kSameRowAbsorbDyPx &&
            std::abs(e.pred_dx - tile.dx_from_feet) <= kLateralTolPx) {
            e.pred_dx = tile.dx_from_feet;
            e.pred_cy = tile.cy;
            e.missed_frames = 0;
            return;
        }
    }
    Entry entry{};
    entry.side = tile.side;
    entry.pred_dx = tile.dx_from_feet;
    entry.pred_cy = tile.cy;
    entry.missed_frames = 0;
    entries_.push_back(entry);
}

void BackwardChopMemory::advance_backward(double shift_px) {
    for (auto& e : entries_) {
        e.pred_cy -= shift_px;
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) {
        return e.pred_cy < kForgetY;
    }), entries_.end());
}

void BackwardChopMemory::observe(const std::vector<LowAngleTile>& visible_tiles) {
    for (auto& e : entries_) {
        bool matched = false;
        double best_dist = std::numeric_limits<double>::infinity();
        const LowAngleTile* best_tile = nullptr;
        for (const auto& t : visible_tiles) {
            if (t.side != e.side) continue;
            const double dy = e.pred_cy - t.cy; // positive when tile moved upward
            const double dx = std::abs(t.dx_from_feet - e.pred_dx);
            if (dx <= kLateralTolPx && dy >= -kDownwardTolPx && dy <= kUpwardMaxPx) {
                const double dist = std::abs(dy) + 0.35 * dx;
                if (dist < best_dist) {
                    best_dist = dist;
                    best_tile = &t;
                    matched = true;
                }
            }
        }
        if (matched && best_tile != nullptr) {
            e.pred_cy = best_tile->cy;
            e.pred_dx = best_tile->dx_from_feet;
            e.missed_frames = 0;
        } else {
            ++e.missed_frames;
        }
    }
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) {
        return e.pred_cy < kForgetY || e.missed_frames >= 6;
    }), entries_.end());
}

bool BackwardChopMemory::is_chopped(const LowAngleTile& tile) const noexcept {
    for (const auto& e : entries_) {
        if (e.side != tile.side) continue;
        const double dy = e.pred_cy - tile.cy;
        const double dx = std::abs(tile.dx_from_feet - e.pred_dx);
        if (dx <= kLateralTolPx &&
            (std::abs(dy) <= kStationaryDyPx || (dy >= -kDownwardTolPx && dy <= kSameRowAbsorbDyPx))) {
            return true;
        }
    }
    return false;
}

bool ChopViewGenSegmenterAI::load(const std::filesystem::path& model_path,
                                  int intra_threads,
                                  std::string* err_out) {
    if (!session_.load(model_path, std::max(1, intra_threads), err_out)) {
        return false;
    }
    input_tensor_name_ = "input";
    if (const std::string detected = session_.input_name(0); !detected.empty()) {
        input_tensor_name_ = detected;
    }
    return true;
}

bool ChopViewGenSegmenterAI::load_from_resolver(const ResourceResolver& resolver,
                                                std::string_view precision_pref,
                                                int intra_threads,
                                                std::vector<std::string>* diag_warnings,
                                                std::string* resolved_filename_out) {
    const int safe_threads = std::max(1, intra_threads);
    const ModelPrecision orig_req = parse_model_precision(precision_pref);
    std::string_view effective_pref = precision_pref;
    if (orig_req == ModelPrecision::Auto) {
        if (safe_threads <= 1) {
            const ResolvedModelVariant int8_probe =
                resolve_model_variant(resolver, "tree", {}, "chop_viewgen_seg", "int8");
            if (!int8_probe.path.empty() && int8_probe.resolved == ModelPrecision::Int8 && !int8_probe.fell_back) {
                effective_pref = "int8";
            }
        } else {
            const ResolvedModelVariant fp32_probe =
                resolve_model_variant(resolver, "tree", {}, "chop_viewgen_seg", "fp32");
            if (!fp32_probe.path.empty() && fp32_probe.resolved == ModelPrecision::Fp32 && !fp32_probe.fell_back) {
                effective_pref = "fp32";
            }
        }
    }

    const ResolvedModelVariant primary =
        resolve_model_variant(resolver, "tree", {}, "chop_viewgen_seg", effective_pref);
    if (primary.path.empty()) {
        reset();
        if (diag_warnings != nullptr) {
            diag_warnings->push_back("chop_viewgen_seg 模型文件缺失");
        }
        return false;
    }

    std::string load_err;
    if (load(primary.path, safe_threads, &load_err)) {
        if (resolved_filename_out != nullptr) {
            *resolved_filename_out = primary.filename;
        }
        return true;
    }

    const char* fallback_prefs[] = {"fp32", "fp16", "int8"};
    for (const char* fb_pref : fallback_prefs) {
        const ResolvedModelVariant fb =
            resolve_model_variant(resolver, "tree", {}, "chop_viewgen_seg", fb_pref);
        if (fb.path.empty() || fb.path == primary.path) {
            continue;
        }
        std::string fb_err;
        if (load(fb.path, safe_threads, &fb_err)) {
            if (resolved_filename_out != nullptr) {
                *resolved_filename_out = fb.filename;
            }
            if (diag_warnings != nullptr) {
                diag_warnings->push_back("chop_viewgen_seg 变体 " + primary.filename +
                                         " 加载失败(" + load_err + ")，已回退 " + fb.filename);
            }
            return true;
        }
        load_err += "; fallback(" + fb.filename + "): " + fb_err;
    }

    reset();
    if (diag_warnings != nullptr) {
        diag_warnings->push_back("chop_viewgen_seg 加载失败(" + primary.filename + "): " + load_err);
    }
    return false;
}

std::vector<float> ChopViewGenSegmenterAI::preprocess_frame(const ImageView& bgr_frame,
                                                            int input_w,
                                                            int input_h) {
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || input_w <= 0 || input_h <= 0) {
        return {};
    }
    const Image bgr = (bgr_frame.channels() == 3) ? Image::from_view(bgr_frame) : to_bgr24(bgr_frame);
    const Image small = (bgr.width() == input_w && bgr.height() == input_h)
                            ? bgr.clone()
                            : resize(bgr.view(), input_w, input_h, InterpMode::Area);
    if (small.empty()) {
        return {};
    }
    const std::size_t hw = static_cast<std::size_t>(input_w) * static_cast<std::size_t>(input_h);
    std::vector<float> blob(3u * hw, 0.0f);
    constexpr float kInv255 = 1.0f / 255.0f;
    for (int y = 0; y < input_h; ++y) {
        const std::uint8_t* row = small.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(input_w);
        for (int x = 0; x < input_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const std::uint8_t b = row[x * 3 + 0];
            const std::uint8_t g = row[x * 3 + 1];
            const std::uint8_t r = row[x * 3 + 2];
            // RGB / 255.0 (ImageNet normalization is baked into the ONNX graph).
            blob[0u * hw + idx] = static_cast<float>(r) * kInv255;
            blob[1u * hw + idx] = static_cast<float>(g) * kInv255;
            blob[2u * hw + idx] = static_cast<float>(b) * kInv255;
        }
    }
    return blob;
}

void ChopViewGenSegmenterAI::apply_low_angle_masks(Image& white_line_mask,
                                                   Image& soil_mask,
                                                   Image& chop_tile_mask,
                                                   const CoordMapper* mapper) {
    auto mask_one = [&](Image& m, double y_min_frac, double x_min_frac, double x_max_frac) {
        if (m.empty() || m.channels() != 1) return;
        const int w = m.width();
        const int h = m.height();
        const Rect safe = (mapper != nullptr && !mapper->safe_rect().empty() &&
                           mapper->frame_width() == w && mapper->frame_height() == h)
                              ? mapper->safe_rect()
                              : Rect{0, 0, w, h};
        const double sx = static_cast<double>(safe.w) / 1280.0;
        const double sy = static_cast<double>(safe.h) / 720.0;

        // Keep only the low-angle corridor ROI.
        keep_only_rect(m,
                       safe.x + static_cast<int>(std::lround(safe.w * x_min_frac)),
                       safe.y + static_cast<int>(std::lround(safe.h * y_min_frac)),
                       safe.x + static_cast<int>(std::lround(safe.w * x_max_frac)),
                       safe.bottom());

        // HUD corners.
        zero_rect(m, safe.x, safe.y, safe.x + static_cast<int>(std::lround(230.0 * sx)),
                  safe.y + static_cast<int>(std::lround(135.0 * sy)));
        zero_rect(m, safe.right() - static_cast<int>(std::lround(260.0 * sx)), safe.y,
                  safe.right(), safe.y + static_cast<int>(std::lround(120.0 * sy)));
        zero_rect(m, safe.x, safe.bottom() - static_cast<int>(std::lround(220.0 * sy)),
                  safe.x + static_cast<int>(std::lround(260.0 * sx)), safe.bottom());
        zero_rect(m, safe.right() - static_cast<int>(std::lround(280.0 * sx)),
                  safe.bottom() - static_cast<int>(std::lround(240.0 * sy)), safe.right(), safe.bottom());

        // Low-angle player cutout: x in [0.43, 0.57], y in [0.34, 0.808] (PR #787).
        zero_rect(m,
                  safe.x + static_cast<int>(std::lround(safe.w * 0.43)),
                  safe.y + static_cast<int>(std::lround(safe.h * 0.34)),
                  safe.x + static_cast<int>(std::lround(safe.w * 0.57)),
                  safe.y + static_cast<int>(std::lround(safe.h * 0.808)));
    };

    mask_one(white_line_mask, 0.694, 0.085, 0.915);
    mask_one(soil_mask, 0.694, 0.085, 0.915);
    mask_one(chop_tile_mask, 0.625, 0.105, 0.895);
}

std::optional<ChopViewGenSegResult> ChopViewGenSegmenterAI::postprocess_logits(
    const float* logits,
    int grid_w,
    int grid_h,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }
    const std::size_t hw = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits + 0u * hw;
    const float* c1 = logits + 1u * hw;
    const float* c2 = logits + 2u * hw;
    const float* c3 = logits + 3u * hw;
    const float* c4 = logits + 4u * hw;

    Image wl_small(grid_w, grid_h, PixelFormat::Gray8, 0);
    Image water_small(grid_w, grid_h, PixelFormat::Gray8, 0);
    Image soil_small(grid_w, grid_h, PixelFormat::Gray8, 0);
    Image tile_small(grid_w, grid_h, PixelFormat::Gray8, 0);

    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* wl_row = wl_small.row(y);
        std::uint8_t* wa_row = water_small.row(y);
        std::uint8_t* so_row = soil_small.row(y);
        std::uint8_t* ti_row = tile_small.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const double l0 = static_cast<double>(c0[idx]);
            const double l1 = static_cast<double>(c1[idx]);
            const double l2 = static_cast<double>(c2[idx]);
            const double l3 = static_cast<double>(c3[idx]);
            const double l4 = static_cast<double>(c4[idx]);
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2) ||
                !std::isfinite(l3) || !std::isfinite(l4)) {
                continue;
            }
            const double m = std::max({l0, l1, l2, l3, l4});
            const double e0 = std::exp(l0 - m);
            const double e1 = std::exp(l1 - m);
            const double e2 = std::exp(l2 - m);
            const double e3 = std::exp(l3 - m);
            const double e4 = std::exp(l4 - m);
            const double inv = 1.0 / (e0 + e1 + e2 + e3 + e4);
            const double p1 = e1 * inv;
            const double p2 = e2 * inv;
            const double p3 = e3 * inv;
            const double p4 = e4 * inv;

            // White line takes priority over soil and chop_tile at borders (PR #787).
            if (p1 >= white_line_thr && l1 >= l0 && l1 >= l2 && l1 >= l3 && l1 >= l4) {
                wl_row[x] = 255;
            } else if (p2 >= water_thr && l2 >= l0 && l2 >= l1 && l2 >= l3 && l2 >= l4) {
                wa_row[x] = 255;
            } else if (p3 >= soil_thr && l3 >= l0 && l3 >= l1 && l3 >= l2 && l3 >= l4) {
                so_row[x] = 255;
            } else if (p4 >= tile_thr && l4 >= l0 && l4 >= l1 && l4 >= l2 && l4 >= l3) {
                ti_row[x] = 255;
            }
        }
    }

    auto maybe_resize = [&](Image&& small) -> Image {
        if (out_w == grid_w && out_h == grid_h) return std::move(small);
        return resize(small.view(), out_w, out_h, InterpMode::Nearest);
    };

    ChopViewGenSegResult res{};
    res.white_line_mask = maybe_resize(std::move(wl_small));
    res.water_mask = maybe_resize(std::move(water_small));
    res.soil_mask = maybe_resize(std::move(soil_small));
    res.chop_tile_mask = maybe_resize(std::move(tile_small));

    if (apply_roi_and_hud) {
        apply_low_angle_masks(res.white_line_mask, res.soil_mask, res.chop_tile_mask, mapper);
    }

    res.white_line_px = count_nonzero(res.white_line_mask.view());
    res.water_px = count_nonzero(res.water_mask.view());
    res.soil_px = count_nonzero(res.soil_mask.view());
    res.chop_tile_px = count_nonzero(res.chop_tile_mask.view());
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    res.from_onnx = true;
    return res;
}

std::optional<ChopViewGenSegResult> ChopViewGenSegmenterAI::segment(
    const ImageView& bgr_frame,
    int out_w,
    int out_h,
    double white_line_thr,
    double water_thr,
    double soil_thr,
    double tile_thr,
    bool apply_roi_and_hud,
    const CoordMapper* mapper) const {
    if (!ready() || bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }
    const int target_w = (out_w > 0) ? out_w : bgr_frame.width();
    const int target_h = (out_h > 0) ? out_h : bgr_frame.height();
    const std::vector<float> input = preprocess_frame(bgr_frame, kInputW, kInputH);
    if (input.empty()) {
        return std::nullopt;
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    const char* in_name = input_tensor_name_.empty() ? "input" : input_tensor_name_.c_str();
    if (!session_.run_float(in_name, input.data(), in_shape, "logits", out_data, out_shape)) {
        return std::nullopt;
    }

    int grid_h = 0;
    int grid_w = 0;
    if (out_shape.size() == 4 && out_shape[0] == 1 && out_shape[1] >= kNumClasses) {
        grid_h = static_cast<int>(out_shape[2]);
        grid_w = static_cast<int>(out_shape[3]);
    } else if (out_shape.size() == 3 && out_shape[0] >= kNumClasses) {
        grid_h = static_cast<int>(out_shape[1]);
        grid_w = static_cast<int>(out_shape[2]);
    } else {
        return std::nullopt;
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || out_data.size() < expected) {
        return std::nullopt;
    }

    auto res = postprocess_logits(out_data.data(), grid_w, grid_h, target_w, target_h,
                                  white_line_thr, water_thr, soil_thr, tile_thr,
                                  apply_roi_and_hud, mapper);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

LowAngleObs analyze_low_angle_masks(const ImageView& white_line_mask,
                                    const ImageView& soil_mask,
                                    const ImageView& chop_tile_mask,
                                    const BackwardChopMemory* memory) {
    LowAngleObs obs{};
    if (white_line_mask.empty() || white_line_mask.channels() != 1) {
        return obs;
    }
    const int w = white_line_mask.width();
    const int h = white_line_mask.height();

    // 1. Scan white line statistics, rail rows, bottom continuation, and branch corridor.
    std::vector<double> row_ys;
    std::vector<double> row_xs;
    row_ys.reserve(static_cast<std::size_t>(std::max(0, kRailYMax - kRailYMin + 1)));
    row_xs.reserve(row_ys.capacity());

    int bottom_wl_px = 0;
    int stub_px = 0;
    double stub_sum_x = 0.0;

    int branch_min_x = w;
    int branch_max_x = -1;
    int branch_left_px = 0;
    int branch_right_px = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = white_line_mask.row(y);
        int rail_x_min = w;
        int rail_x_max = -1;
        int rail_cnt = 0;
        double rail_sum_x = 0.0;

        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) continue;
            ++obs.white_line_px;
            if (y > obs.wl_y_max) obs.wl_y_max = y;
            if (y >= kBottomContinueY) ++bottom_wl_px;

            if (y >= kRailYMin && y <= kRailYMax) {
                if (x >= kRailXMin && x <= kRailXMax) {
                    if (x < rail_x_min) rail_x_min = x;
                    if (x > rail_x_max) rail_x_max = x;
                    rail_sum_x += static_cast<double>(x);
                    ++rail_cnt;
                }
                if (x >= kStubXMin && x <= kStubXMax) {
                    stub_sum_x += static_cast<double>(x);
                    ++stub_px;
                }
            }

            if (y >= kBranchYMin && y < kBranchYMax) {
                if (x < branch_min_x) branch_min_x = x;
                if (x > branch_max_x) branch_max_x = x;
                if (x < kBranchLeftX) ++branch_left_px;
                else if (x >= kBranchRightX) ++branch_right_px;
            }
        }

        if (rail_cnt > 0 && (rail_x_max - rail_x_min) <= kRailMaxRowSpan) {
            row_ys.push_back(static_cast<double>(y));
            row_xs.push_back(rail_sum_x / static_cast<double>(rail_cnt));
        }
    }

    obs.bottom_continues = (bottom_wl_px >= kBottomContinueMinPx);

    // 2-pass linear rail fit (inlier tolerance <= 14.0 px).
    if (const LinearFit pass1 = fit_line_x_of_y(row_ys, row_xs); pass1.ok) {
        std::vector<double> in_ys;
        std::vector<double> in_xs;
        in_ys.reserve(row_ys.size());
        in_xs.reserve(row_xs.size());
        for (std::size_t i = 0; i < row_ys.size(); ++i) {
            const double pred = pass1.slope * row_ys[i] + pass1.intercept;
            if (std::abs(row_xs[i] - pred) <= kRailInlierTolPx) {
                in_ys.push_back(row_ys[i]);
                in_xs.push_back(row_xs[i]);
            }
        }
        const LinearFit pass2 = fit_line_x_of_y(in_ys, in_xs);
        const LinearFit& best = pass2.ok ? pass2 : pass1;
        obs.valid_rail = true;
        obs.rail_fit_rows = best.inliers;
        obs.rail_x_at_feet = best.slope * kFeetY + best.intercept;
        obs.rail_x_at_bottom = best.slope * 700.0 + best.intercept;
        obs.rail_angle_deg = std::atan(best.slope) * (180.0 / kPi);
    } else if (stub_px >= kStubMinPx) {
        obs.has_stub = true;
        obs.rail_x_at_feet = stub_sum_x / static_cast<double>(stub_px);
        obs.rail_x_at_bottom = obs.rail_x_at_feet;
        obs.rail_angle_deg = 0.0;
    }

    // 2. 90-degree corner branch detection.
    const int branch_span = (branch_max_x >= branch_min_x) ? (branch_max_x - branch_min_x) : 0;
    if (branch_span >= kBranchMinSpanX) {
        const int dom = std::max(branch_left_px, branch_right_px);
        const int minor = std::max(1, std::min(branch_left_px, branch_right_px));
        if (dom >= kBranchMinPx && static_cast<double>(dom) / static_cast<double>(minor) >= kBranchMinDominance) {
            if (branch_right_px > branch_left_px) {
                obs.branch_side = +1;
                obs.turn_sign = -1; // right branch -> CCW camera turn
                obs.branch_px = branch_right_px;
            } else {
                obs.branch_side = -1;
                obs.turn_sign = +1; // left branch -> CW camera turn
                obs.branch_px = branch_left_px;
            }
        }
    }

    // 3. Bottom tilled soil count & dead-end check.
    if (!soil_mask.empty() && soil_mask.channels() == 1) {
        const int sy0 = std::clamp(kBottomContinueY, 0, soil_mask.height());
        const int sx0 = std::clamp(kDeadEndSoilXMin, 0, soil_mask.width());
        const int sx1 = std::clamp(kDeadEndSoilXMax, sx0, soil_mask.width());
        for (int y = sy0; y < soil_mask.height(); ++y) {
            const std::uint8_t* row = soil_mask.row(y);
            for (int x = sx0; x < sx1; ++x) {
                if (row[x] != 0) ++obs.bottom_soil_px;
            }
        }
    }
    obs.dead_end = (obs.white_line_px >= kDeadEndMinWlPx &&
                    !obs.bottom_continues &&
                    obs.branch_side == 0 &&
                    obs.bottom_soil_px < kDeadEndMaxBottomSoilPx &&
                    obs.wl_y_max < kDeadEndMaxWlY);

    // 4. Chop-tile extraction: 19x5 morph close -> 8-connected components -> same-row merge.
    if (!chop_tile_mask.empty() && chop_tile_mask.channels() == 1) {
        const Image closed = morph_close_rect(chop_tile_mask, 19, 5);
        const int tw = closed.width();
        const int th = closed.height();
        std::vector<std::uint8_t> visited(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th), 0);
        std::vector<int> qx;
        std::vector<int> qy;
        qx.reserve(4096);
        qy.reserve(4096);

        std::vector<LowAngleTile> raw_tiles;
        const int y_start = std::clamp(static_cast<int>(kTileCyMin) - 60, 0, th);
        for (int y = y_start; y < th; ++y) {
            const std::uint8_t* row = closed.row(y);
            const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(tw);
            for (int x = 0; x < tw; ++x) {
                if (row[x] == 0 || visited[roff + static_cast<std::size_t>(x)] != 0) continue;
                qx.clear();
                qy.clear();
                qx.push_back(x);
                qy.push_back(y);
                visited[roff + static_cast<std::size_t>(x)] = 1;

                int min_x = x, max_x = x, min_y = y, max_y = y;
                double sum_x = 0.0, sum_y = 0.0;
                int area = 0;

                for (std::size_t head = 0; head < qx.size(); ++head) {
                    const int cx = qx[head];
                    const int cy = qy[head];
                    ++area;
                    sum_x += static_cast<double>(cx);
                    sum_y += static_cast<double>(cy);
                    if (cx < min_x) min_x = cx;
                    if (cx > max_x) max_x = cx;
                    if (cy < min_y) min_y = cy;
                    if (cy > max_y) max_y = cy;

                    for (int dy = -1; dy <= 1; ++dy) {
                        const int ny = cy + dy;
                        if (ny < 0 || ny >= th) continue;
                        const std::uint8_t* nrow = closed.row(ny);
                        const std::size_t noff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(tw);
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = cx + dx;
                            if (nx < 0 || nx >= tw) continue;
                            const std::size_t nidx = noff + static_cast<std::size_t>(nx);
                            if (nrow[nx] != 0 && visited[nidx] == 0) {
                                visited[nidx] = 1;
                                qx.push_back(nx);
                                qy.push_back(ny);
                            }
                        }
                    }
                }

                if (area < kTileAreaMin || area > kTileAreaMax) continue;
                const double cx = sum_x / static_cast<double>(area);
                const double cy = sum_y / static_cast<double>(area);
                const double dx_feet = cx - kFeetX;
                if (cy < kTileCyMin || std::abs(dx_feet) < kTileAbsDxMin || std::abs(dx_feet) > kTileAbsDxMax) {
                    continue;
                }
                LowAngleTile t{};
                t.side = (dx_feet < 0.0) ? -1 : +1;
                t.cx = cx;
                t.cy = cy;
                t.dx_from_feet = dx_feet;
                t.area = area;
                t.bbox = Rect{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
                raw_tiles.push_back(t);
            }
        }

        // Merge same-row fragments (`dy <= 36`, `dx <= 140`, same side).
        std::sort(raw_tiles.begin(), raw_tiles.end(), [](const LowAngleTile& a, const LowAngleTile& b) {
            return a.area > b.area;
        });
        std::vector<bool> merged(raw_tiles.size(), false);
        for (std::size_t i = 0; i < raw_tiles.size(); ++i) {
            if (merged[i]) continue;
            LowAngleTile cur = raw_tiles[i];
            merged[i] = true;
            bool changed = true;
            while (changed) {
                changed = false;
                for (std::size_t j = 0; j < raw_tiles.size(); ++j) {
                    if (merged[j]) continue;
                    const auto& o = raw_tiles[j];
                    if (o.side != cur.side) continue;
                    if (std::abs(o.cy - cur.cy) <= kTileMergeDy &&
                        std::abs(o.cx - cur.cx) <= kTileMergeDx) {
                        const int total_area = cur.area + o.area;
                        cur.cx = (cur.cx * cur.area + o.cx * o.area) / static_cast<double>(total_area);
                        cur.cy = (cur.cy * cur.area + o.cy * o.area) / static_cast<double>(total_area);
                        cur.dx_from_feet = cur.cx - kFeetX;
                        const int bx0 = std::min(cur.bbox.x, o.bbox.x);
                        const int by0 = std::min(cur.bbox.y, o.bbox.y);
                        const int bx1 = std::max(cur.bbox.right(), o.bbox.right());
                        const int by1 = std::max(cur.bbox.bottom(), o.bbox.bottom());
                        cur.bbox = Rect{bx0, by0, bx1 - bx0, by1 - by0};
                        cur.area = total_area;
                        merged[j] = true;
                        changed = true;
                    }
                }
            }
            obs.tiles.push_back(cur);
        }

        // Select ready_tile (`cy in [530, 574]`, closest to 550) and approach_tile (`cy in (574, 665]`).
        double best_ready_dist = std::numeric_limits<double>::infinity();
        double best_approach_cy = std::numeric_limits<double>::infinity();
        for (const auto& t : obs.tiles) {
            if (memory != nullptr && memory->is_chopped(t)) {
                continue;
            }
            if (t.cy >= kTileReadyYMin && t.cy <= kTileReadyYMax) {
                const double dist = std::abs(t.cy - kTileReadyTargetY);
                if (dist < best_ready_dist) {
                    best_ready_dist = dist;
                    obs.ready_tile = t;
                }
            } else if (t.cy > kTileReadyYMax && t.cy <= kTileApproachYMax) {
                if (t.cy < best_approach_cy) {
                    best_approach_cy = t.cy;
                    obs.approach_tile = t;
                }
            }
        }
    }

    return obs;
}

LowAngleRouteEndKind classify_low_angle_route_end(const ImageView& bgr_frame,
                                                  const LowAngleObs& obs) {
    if (bgr_frame.empty() || (!obs.valid_rail && !obs.has_stub) || obs.wl_y_max <= 0) {
        return LowAngleRouteEndKind::Uncertain;
    }

    Image owned_bgr;
    ImageView bgr = bgr_frame;
    if (bgr.channels() != 3) {
        owned_bgr = to_bgr24(bgr);
        bgr = owned_bgr.view();
    }
    Image resized;
    if (bgr.width() != 1280 || bgr.height() != 720) {
        resized = resize(bgr, 1280, 720, InterpMode::Bilinear);
        bgr = resized.view();
    }

    const double slope = std::tan(obs.rail_angle_deg * (kPi / 180.0));
    constexpr int kHalfStripeWin = 70;
    constexpr int kShoulderW = 10;
    constexpr int kHalfGroundWin = 80; // 161 px: [0,42), [59,102), [119,161)
    constexpr int kSliceLen = 2 * kHalfStripeWin + 1; // 141
    constexpr int kMinConsecStripeRows = 8;
    constexpr int kMinGroundRows = 18;

    auto median_u8_slice = [](std::vector<std::uint8_t>& vals) -> double {
        if (vals.empty()) return 0.0;
        const std::size_t mid = vals.size() / 2u;
        std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
        if (vals.size() % 2u == 1u) {
            return static_cast<double>(vals[mid]);
        }
        const std::uint8_t hi = vals[mid];
        const std::uint8_t lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
        return 0.5 * (static_cast<double>(lo) + static_cast<double>(hi));
    };

    int consec_stripe_rows = 0;
    const int ground_y_start = std::max(kBottomContinueY, obs.wl_y_max + 8);
    int ground_rows = 0;
    int grass_cnt[3] = {0, 0, 0};
    int snow_cnt[3] = {0, 0, 0};
    constexpr int kBandStart[3] = {0, 59, 119};
    constexpr int kBandEnd[3] = {42, 102, 161};

    std::uint8_t row_h[2 * kHalfGroundWin + 1];
    std::uint8_t row_s[2 * kHalfGroundWin + 1];
    std::uint8_t row_v[2 * kHalfGroundWin + 1];
    std::vector<std::uint8_t> buf;
    buf.reserve(80);

    for (int y = kBottomContinueY; y < 720; ++y) {
        const int center = static_cast<int>(std::lround(
            obs.rail_x_at_feet + slope * (static_cast<double>(y) - kFeetY)));
        if (center - 85 < 0 || center + 85 >= 1280) {
            return LowAngleRouteEndKind::Uncertain;
        }

        const std::uint8_t* px = bgr.row(y);
        const int gx0 = center - kHalfGroundWin;
        for (int i = 0; i < 2 * kHalfGroundWin + 1; ++i) {
            const std::uint8_t* p = px + static_cast<std::size_t>(gx0 + i) * 3u;
            bgr_to_hsv_pixel(p[0], p[1], p[2], row_h[i], row_s[i], row_v[i]);
        }

        // Stripe slice corresponds to offset +10 inside row_s/row_v (since 80 - 70 = 10).
        constexpr int kStripeOff = kHalfGroundWin - kHalfStripeWin; // 10
        bool row_has_stripe = false;
        int x = 0;
        while (x < kSliceLen) {
            const std::uint8_t s0 = row_s[kStripeOff + x];
            const std::uint8_t v0 = row_v[kStripeOff + x];
            if (!(s0 <= 95 && v0 >= 75)) {
                ++x;
                continue;
            }
            const int left = x;
            while (x < kSliceLen &&
                   row_s[kStripeOff + x] <= 95 &&
                   row_v[kStripeOff + x] >= 75) {
                ++x;
            }
            const int right = x;
            const int run_w = right - left;
            const double run_center = 0.5 * static_cast<double>(left + right);
            if (run_w < 10 || run_w > 76 || std::abs(run_center - static_cast<double>(kHalfStripeWin)) > 34.0) {
                continue;
            }

            // Compute median S and V of stripe, left shoulder, and right shoulder.
            auto med_range = [&](const std::uint8_t* arr, int a, int b) -> double {
                buf.assign(arr + a, arr + b);
                return median_u8_slice(buf);
            };
            const int gl = kStripeOff + left;
            const int gr = kStripeOff + right;
            const double s_stripe = med_range(row_s, gl, gr);
            const double v_stripe = med_range(row_v, gl, gr);
            const double s_lsh = med_range(row_s, gl - kShoulderW, gl);
            const double v_lsh = med_range(row_v, gl - kShoulderW, gl);
            const double s_rsh = med_range(row_s, gr, gr + kShoulderW);
            const double v_rsh = med_range(row_v, gr, gr + kShoulderW);

            const bool left_ok = (s_lsh - s_stripe >= 30.0) || (v_stripe - v_lsh >= 30.0);
            const bool right_ok = (s_rsh - s_stripe >= 30.0) || (v_stripe - v_rsh >= 30.0);
            if (left_ok && right_ok) {
                row_has_stripe = true;
                break;
            }
        }

        if (row_has_stripe) {
            if (++consec_stripe_rows >= kMinConsecStripeRows) {
                return LowAngleRouteEndKind::Continuation;
            }
        } else {
            consec_stripe_rows = 0;
        }

        if (y >= ground_y_start) {
            ++ground_rows;
            for (int b = 0; b < 3; ++b) {
                for (int i = kBandStart[b]; i < kBandEnd[b]; ++i) {
                    const std::uint8_t hv = row_h[i];
                    const std::uint8_t sv = row_s[i];
                    const std::uint8_t vv = row_v[i];
                    if (hv >= 26 && hv <= 90 && sv >= 65 && vv >= 45) {
                        ++grass_cnt[b];
                    }
                    if (sv <= 55 && vv >= 95) {
                        ++snow_cnt[b];
                    }
                }
            }
        }
    }

    if (!obs.dead_end || ground_rows < kMinGroundRows) {
        return LowAngleRouteEndKind::Uncertain;
    }

    bool all_grass = true;
    bool all_snow = true;
    for (int b = 0; b < 3; ++b) {
        const double denom = static_cast<double>(ground_rows * (kBandEnd[b] - kBandStart[b]));
        if (static_cast<double>(grass_cnt[b]) / denom < 0.82) all_grass = false;
        if (static_cast<double>(snow_cnt[b]) / denom < 0.82) all_snow = false;
    }
    if (all_grass || all_snow) {
        return LowAngleRouteEndKind::ClearEnd;
    }
    return LowAngleRouteEndKind::Uncertain;
}

} // namespace petit
