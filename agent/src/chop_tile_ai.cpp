#include "chop_tile_ai.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include "petit/coastal_ai.hpp"

namespace petit {
namespace {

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

float sample_bilinear(const std::vector<float>& grid, int gw, int gh, double gx, double gy) noexcept {
    const double x = std::clamp(gx, 0.0, static_cast<double>(gw - 1));
    const double y = std::clamp(gy, 0.0, static_cast<double>(gh - 1));
    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(gw - 1, x0 + 1);
    const int y1 = std::min(gh - 1, y0 + 1);
    const double wx = x - static_cast<double>(x0);
    const double wy = y - static_cast<double>(y0);
    const float v00 = grid[static_cast<std::size_t>(y0) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(x0)];
    const float v10 = grid[static_cast<std::size_t>(y0) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(x1)];
    const float v01 = grid[static_cast<std::size_t>(y1) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(x0)];
    const float v11 = grid[static_cast<std::size_t>(y1) * static_cast<std::size_t>(gw) + static_cast<std::size_t>(x1)];
    const double top = static_cast<double>(v00) * (1.0 - wx) + static_cast<double>(v10) * wx;
    const double bot = static_cast<double>(v01) * (1.0 - wx) + static_cast<double>(v11) * wx;
    return static_cast<float>(top * (1.0 - wy) + bot * wy);
}

} // namespace

bool ChopTileSegmenterAI::load(const std::filesystem::path& model_path,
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

bool ChopTileSegmenterAI::load_from_resolver(const ResourceResolver& resolver,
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
                resolve_model_variant(resolver, "tree", {}, "chop_tile_seg", "int8");
            if (!int8_probe.path.empty() && int8_probe.resolved == ModelPrecision::Int8 && !int8_probe.fell_back) {
                effective_pref = "int8";
            }
        } else {
            const ResolvedModelVariant fp32_probe =
                resolve_model_variant(resolver, "tree", {}, "chop_tile_seg", "fp32");
            if (!fp32_probe.path.empty() && fp32_probe.resolved == ModelPrecision::Fp32 && !fp32_probe.fell_back) {
                effective_pref = "fp32";
            }
        }
    }

    const ResolvedModelVariant primary =
        resolve_model_variant(resolver, "tree", {}, "chop_tile_seg", effective_pref);
    if (primary.path.empty()) {
        reset();
        if (diag_warnings != nullptr) {
            diag_warnings->push_back("chop_tile_seg 模型文件缺失，自动回退传统规则");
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
            resolve_model_variant(resolver, "tree", {}, "chop_tile_seg", fb_pref);
        if (fb.path.empty() || fb.path == primary.path) {
            continue;
        }
        std::string fb_err;
        if (load(fb.path, safe_threads, &fb_err)) {
            if (resolved_filename_out != nullptr) {
                *resolved_filename_out = fb.filename;
            }
            if (diag_warnings != nullptr) {
                diag_warnings->push_back("chop_tile_seg 变体 " + primary.filename +
                                         " 加载失败(" + load_err + ")，已回退 " + fb.filename);
            }
            return true;
        }
        load_err += "; fallback(" + fb.filename + "): " + fb_err;
    }

    reset();
    if (diag_warnings != nullptr) {
        diag_warnings->push_back("chop_tile_seg 加载失败(" + primary.filename + "): " + load_err);
    }
    return false;
}

std::vector<float> ChopTileSegmenterAI::preprocess_frame(const ImageView& bgr_frame,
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
            // swapRB=True, scale=1/255（ImageNet Sub/Div 已内置于模型首层）。
            blob[0u * hw + idx] = static_cast<float>(r) * kInv255;
            blob[1u * hw + idx] = static_cast<float>(g) * kInv255;
            blob[2u * hw + idx] = static_cast<float>(b) * kInv255;
        }
    }
    return blob;
}

void ChopTileSegmenterAI::apply_chop_hud_and_player_mask(Image& mask, const CoordMapper* mapper) {
    if (mask.empty() || mask.channels() != 1) {
        return;
    }
    const int w = mask.width();
    const int h = mask.height();
    const Rect safe = (mapper != nullptr && !mapper->safe_rect().empty())
                          ? mapper->safe_rect()
                          : Rect{0, 0, w, h};
    const double sx = static_cast<double>(safe.w) / 1280.0;
    const double sy = static_cast<double>(safe.h) / 720.0;

    // 屏蔽四周 HUD（对齐上游 build_chop_hud_mask：左上小地图/状态、右上菜单、左下摇杆、右下动作键）。
    zero_rect(mask, safe.x, safe.y, safe.x + static_cast<int>(std::lround(230.0 * sx)),
              safe.y + static_cast<int>(std::lround(135.0 * sy)));
    zero_rect(mask, safe.right() - static_cast<int>(std::lround(260.0 * sx)), safe.y,
              safe.right(), safe.y + static_cast<int>(std::lround(120.0 * sy)));
    zero_rect(mask, safe.x, safe.bottom() - static_cast<int>(std::lround(220.0 * sy)),
              safe.x + static_cast<int>(std::lround(260.0 * sx)), safe.bottom());
    zero_rect(mask, safe.right() - static_cast<int>(std::lround(280.0 * sx)),
              safe.bottom() - static_cast<int>(std::lround(240.0 * sy)), safe.right(), safe.bottom());

    // 屏蔽角色中心立绘（对齐上游 build_player_sprite_mask，防止肤色/服饰触发沙土砖误检）。
    const int pcx = safe.x + safe.w / 2;
    const int pcy = safe.y + static_cast<int>(std::lround(safe.h * 0.48));
    const int half_w = std::max(12, static_cast<int>(std::lround(44.0 * sx)));
    const int top_h = std::max(16, static_cast<int>(std::lround(108.0 * sy)));
    const int bot_h = std::max(12, static_cast<int>(std::lround(48.0 * sy)));
    zero_rect(mask, pcx - half_w, pcy - top_h, pcx + half_w, pcy + bot_h);
}

std::optional<ChopTileSegResult> ChopTileSegmenterAI::postprocess_logits(const float* logits,
                                                                         int grid_w,
                                                                         int grid_h,
                                                                         int out_w,
                                                                         int out_h,
                                                                         double tile_thr,
                                                                         double soil_thr,
                                                                         bool mask_hud_and_player,
                                                                         const CoordMapper* mapper) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }
    const std::size_t hw = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + hw;
    const float* c2 = logits + 2u * hw;

    std::vector<float> prob_tile(hw, 0.0f);
    Image soil_small(grid_w, grid_h, PixelFormat::Gray8, 0);
    for (int y = 0; y < grid_h; ++y) {
        std::uint8_t* so_row = soil_small.row(y);
        const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = row_off + static_cast<std::size_t>(x);
            const double l0 = static_cast<double>(c0[idx]);
            const double l1 = static_cast<double>(c1[idx]);
            const double l2 = static_cast<double>(c2[idx]);
            if (!std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2)) {
                continue;
            }
            const double m = std::max({l0, l1, l2});
            const double e0 = std::exp(l0 - m);
            const double e1 = std::exp(l1 - m);
            const double e2 = std::exp(l2 - m);
            const double inv = 1.0 / (e0 + e1 + e2);
            prob_tile[idx] = static_cast<float>(e1 * inv);
            if (e2 * inv >= soil_thr) {
                so_row[x] = 255;
            }
        }
    }

    Image tile_mask(out_w, out_h, PixelFormat::Gray8, 0);
    const float thr_f = static_cast<float>(tile_thr);
    if (out_w == grid_w && out_h == grid_h) {
        for (int y = 0; y < out_h; ++y) {
            std::uint8_t* dst = tile_mask.row(y);
            const std::size_t row_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
            for (int x = 0; x < out_w; ++x) {
                if (prob_tile[row_off + static_cast<std::size_t>(x)] >= thr_f) {
                    dst[x] = 255;
                }
            }
        }
    } else {
        const double sx = static_cast<double>(grid_w) / static_cast<double>(out_w);
        const double sy = static_cast<double>(grid_h) / static_cast<double>(out_h);
        for (int y = 0; y < out_h; ++y) {
            std::uint8_t* dst = tile_mask.row(y);
            const double gy = (static_cast<double>(y) + 0.5) * sy - 0.5;
            for (int x = 0; x < out_w; ++x) {
                const double gx = (static_cast<double>(x) + 0.5) * sx - 0.5;
                if (sample_bilinear(prob_tile, grid_w, grid_h, gx, gy) >= thr_f) {
                    dst[x] = 255;
                }
            }
        }
    }

    if (mask_hud_and_player) {
        apply_chop_hud_and_player_mask(tile_mask, mapper);
    }

    Image soil_mask = (out_w == grid_w && out_h == grid_h)
                          ? std::move(soil_small)
                          : resize(soil_small.view(), out_w, out_h, InterpMode::Nearest);

    ChopTileSegResult res{};
    res.tile_px = count_nonzero(tile_mask.view());
    res.soil_px = count_nonzero(soil_mask.view());
    res.tile_mask = std::move(tile_mask);
    res.soil_mask = std::move(soil_mask);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    res.from_onnx = true;
    return res;
}

std::optional<ChopTileSegResult> ChopTileSegmenterAI::segment(const ImageView& bgr_frame,
                                                              int out_w,
                                                              int out_h,
                                                              double tile_thr,
                                                              double soil_thr,
                                                              bool mask_hud_and_player,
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
                                  tile_thr, soil_thr, mask_hud_and_player, mapper);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

std::vector<ChopTileCandidate> extract_chop_tile_candidates(const ImageView& tile_mask,
                                                            Point feet,
                                                            double heading,
                                                            double scale) {
    std::vector<ChopTileCandidate> out;
    if (tile_mask.empty() || tile_mask.channels() != 1 || !std::isfinite(heading) ||
        !std::isfinite(scale) || scale <= 0.1) {
        return out;
    }
    const int w = tile_mask.width();
    const int h = tile_mask.height();
    const double inv_scale = 1.0 / scale;
    const double inv_area_scale = inv_scale * inv_scale;
    const double ux = std::cos(heading);
    const double uy = std::sin(heading);

    // 仅扫描脚下周围 240px（720p 归一化）窗口，兼顾速度与路侧站点范围。
    const int win_r = static_cast<int>(std::ceil(240.0 * scale));
    const int x0 = std::max(0, feet.x - win_r);
    const int y0 = std::max(0, feet.y - win_r);
    const int x1 = std::min(w, feet.x + win_r);
    const int y1 = std::min(h, feet.y + win_r);
    const int rw = x1 - x0;
    const int rh = y1 - y0;
    if (rw <= 0 || rh <= 0) {
        return out;
    }

    std::vector<std::uint8_t> visited(static_cast<std::size_t>(rw) * static_cast<std::size_t>(rh), 0);
    std::vector<Point> comp;
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* row = tile_mask.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::size_t idx =
                static_cast<std::size_t>(y - y0) * static_cast<std::size_t>(rw) + static_cast<std::size_t>(x - x0);
            if (row[x] == 0 || visited[idx]) {
                continue;
            }
            comp.clear();
            comp.push_back({x, y});
            visited[idx] = 1;
            int bx0 = x, bx1 = x, by0 = y, by1 = y;
            double sum_x = 0.0;
            double sum_y = 0.0;
            for (std::size_t qi = 0; qi < comp.size(); ++qi) {
                const Point q = comp[qi];
                sum_x += static_cast<double>(q.x);
                sum_y += static_cast<double>(q.y);
                if (q.x < bx0) bx0 = q.x;
                if (q.x > bx1) bx1 = q.x;
                if (q.y < by0) by0 = q.y;
                if (q.y > by1) by1 = q.y;
                for (int dy8 = -1; dy8 <= 1; ++dy8) {
                    const int ny = q.y + dy8;
                    if (ny < y0 || ny >= y1) continue;
                    const std::uint8_t* nrow = tile_mask.row(ny);
                    for (int dx8 = -1; dx8 <= 1; ++dx8) {
                        if (dx8 == 0 && dy8 == 0) continue;
                        const int nx = q.x + dx8;
                        if (nx < x0 || nx >= x1) continue;
                        const std::size_t ni =
                            static_cast<std::size_t>(ny - y0) * static_cast<std::size_t>(rw) +
                            static_cast<std::size_t>(nx - x0);
                        if (nrow[nx] == 0 || visited[ni]) continue;
                        visited[ni] = 1;
                        comp.push_back({nx, ny});
                    }
                }
            }

            const double area_720 = static_cast<double>(comp.size()) * inv_area_scale;
            const double bw_720 = static_cast<double>(bx1 - bx0 + 1) * inv_scale;
            const double bh_720 = static_cast<double>(by1 - by0 + 1) * inv_scale;
            const double fill = area_720 / std::max(1.0, bw_720 * bh_720);
            if (bw_720 > ChopTileThresholds::kTaskMaxBoxW720 ||
                bh_720 > ChopTileThresholds::kTaskMaxBoxH720) {
                continue;
            }

            const bool is_whole = (area_720 >= static_cast<double>(ChopTileThresholds::kTaskMinAreaPx720));
            const bool is_partial =
                !is_whole &&
                area_720 >= static_cast<double>(ChopTileThresholds::kTaskPartialMinAreaPx720) &&
                std::min(bw_720, bh_720) >= static_cast<double>(ChopTileThresholds::kTaskPartialMinSidePx720) &&
                fill >= ChopTileThresholds::kTaskPartialMinFill;
            if (!is_whole && !is_partial) {
                continue;
            }
            if (is_whole && fill < 0.30) {
                continue;
            }

            const double cx = sum_x / static_cast<double>(comp.size());
            const double cy = sum_y / static_cast<double>(comp.size());
            const double dx_720 = (cx - static_cast<double>(feet.x)) * inv_scale;
            const double dy_720 = (cy - static_cast<double>(feet.y)) * inv_scale;
            const double along_720 = ux * dx_720 + uy * dy_720;
            const double across_720 = -uy * dx_720 + ux * dy_720;

            const double abs_across = std::abs(across_720);
            if (abs_across < ChopTileThresholds::kTaskSideDxMin720 ||
                abs_across > ChopTileThresholds::kTaskSideDxMax720) {
                continue;
            }
            if (is_partial && std::abs(along_720) > ChopTileThresholds::kTaskPartialMaxDy720) {
                continue;
            }

            ChopTileCandidate cand{};
            cand.side = (across_720 < 0.0) ? -1 : 1;
            cand.center = {static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))};
            cand.along_720 = along_720;
            cand.across_720 = across_720;
            cand.area_px_720 = area_720;
            cand.bbox_w_720 = bw_720;
            cand.bbox_h_720 = bh_720;
            cand.fill_ratio = fill;
            cand.is_partial = is_partial;
            out.push_back(cand);
        }
    }
    return out;
}

std::vector<ChopTileCandidate> ChopTileTrustTracker::update_and_filter(
    const std::vector<ChopTileCandidate>& fresh,
    double step_along_720,
    double step_across_720) {
    constexpr double kMatchTol720 = 48.0;
    constexpr int kMaxMisses = 2;

    for (auto& s : seen_) {
        s.pred_along_720 -= step_along_720;
        s.pred_across_720 -= step_across_720;
        ++s.misses;
    }

    std::vector<bool> track_matched(seen_.size(), false);
    std::vector<ChopTileCandidate> trusted;
    trusted.reserve(fresh.size());

    for (const auto& t : fresh) {
        int best_idx = -1;
        double best_dist = kMatchTol720;
        for (std::size_t i = 0; i < seen_.size(); ++i) {
            if (track_matched[i] || seen_[i].side != t.side) {
                continue;
            }
            const double d = std::hypot(seen_[i].pred_along_720 - t.along_720,
                                        seen_[i].pred_across_720 - t.across_720);
            if (d <= best_dist) {
                best_dist = d;
                best_idx = static_cast<int>(i);
            }
        }
        int hits = 1;
        if (best_idx >= 0) {
            auto& s = seen_[static_cast<std::size_t>(best_idx)];
            track_matched[static_cast<std::size_t>(best_idx)] = true;
            s.pred_along_720 = t.along_720;
            s.pred_across_720 = t.across_720;
            s.misses = 0;
            ++s.hits;
            hits = s.hits;
        } else {
            seen_.push_back(SeenTile{t.side, t.along_720, t.across_720, 1, 0});
            track_matched.push_back(true);
            hits = 1;
        }

        // 完整砖直接信任；树冠遮挡露角半块砖须连续至少两帧确认（hits >= 2）才允许进站。
        if (!t.is_partial || hits >= ChopTileThresholds::kSeenTileMinHits) {
            trusted.push_back(t);
        }
    }

    seen_.erase(std::remove_if(seen_.begin(), seen_.end(),
                               [](const SeenTile& s) { return s.misses > kMaxMisses; }),
                seen_.end());
    return trusted;
}

ChopStationPick pick_trusted_chop_station(const std::vector<ChopTileCandidate>& trusted,
                                          double max_abs_along_720) {
    bool has_left = false;
    bool has_right = false;
    double best_left_along = std::numeric_limits<double>::infinity();
    double best_right_along = std::numeric_limits<double>::infinity();
    Point left_pt{};
    Point right_pt{};

    for (const auto& t : trusted) {
        const double abs_a = std::abs(t.along_720);
        if (abs_a > max_abs_along_720) {
            continue;
        }
        if (t.side < 0) {
            if (!has_left || abs_a < best_left_along) {
                has_left = true;
                best_left_along = abs_a;
                left_pt = t.center;
            }
        } else if (t.side > 0) {
            if (!has_right || abs_a < best_right_along) {
                has_right = true;
                best_right_along = abs_a;
                right_pt = t.center;
            }
        }
    }

    ChopStationPick pick{};
    if (has_left && has_right) {
        pick.ambiguous = true;
        return pick;
    }
    if (has_left) {
        pick.found = true;
        pick.side = -1;
        pick.station = left_pt;
    } else if (has_right) {
        pick.found = true;
        pick.side = 1;
        pick.station = right_pt;
    }
    return pick;
}

std::optional<CornerLegFit> fit_corner_anchored_leg(const std::vector<std::pair<int, double>>& row_points,
                                                    double ox,
                                                    double oy,
                                                    double scale) {
    if (static_cast<int>(row_points.size()) < ChopTileThresholds::kLegMinInlierRows ||
        !std::isfinite(ox) || !std::isfinite(oy) || !std::isfinite(scale) || scale <= 0.1) {
        return std::nullopt;
    }

    const double inlier_tol = ChopTileThresholds::kLegInlierPx720 * scale;
    const double near_px = ChopTileThresholds::kLegNearPx720 * scale;
    const double dist_div = 20.0 * scale;

    const std::size_t n = row_points.size();
    const std::size_t step = std::max<std::size_t>(1, n / 40);
    std::optional<CornerLegFit> best;

    for (std::size_t i = 0; i < n; i += step) {
        const double y1 = static_cast<double>(row_points[i].first);
        const double x1 = row_points[i].second;
        for (std::size_t j = i + 1; j < n; j += step) {
            const double y2 = static_cast<double>(row_points[j].first);
            const double dy = y2 - y1;
            if (std::abs(dy) < 12.0 * scale) {
                continue;
            }
            const double x2 = row_points[j].second;
            const double b = (x2 - x1) / dy;
            if (std::abs(b) > 0.75) {
                continue;
            }
            const double a = x1 + b * (oy - y1);
            int cnt = 0;
            for (const auto& pt : row_points) {
                const double pred_x = a + b * (static_cast<double>(pt.first) - oy);
                if (std::abs(pt.second - pred_x) <= inlier_tol) {
                    ++cnt;
                }
            }
            if (cnt < ChopTileThresholds::kLegMinInlierRows) {
                continue;
            }
            const double foot_dist = std::abs(a - ox);
            const bool is_near = (foot_dist <= near_px);
            const double score = static_cast<double>(cnt) - (foot_dist / dist_div) + (is_near ? 1000.0 : 0.0);
            if (!best.has_value() || score > best->score) {
                best = CornerLegFit{a, b, cnt, score, is_near};
            }
        }
    }
    return best;
}

} // namespace petit
