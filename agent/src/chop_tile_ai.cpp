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

void zero_prob_rect(std::vector<float>& prob, int w, int h, int x0, int y0, int x1, int y1) {
    const int cx0 = std::clamp(x0, 0, w);
    const int cy0 = std::clamp(y0, 0, h);
    const int cx1 = std::clamp(x1, cx0, w);
    const int cy1 = std::clamp(y1, cy0, h);
    for (int y = cy0; y < cy1; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = cx0; x < cx1; ++x) {
            prob[off + static_cast<std::size_t>(x)] = 0.0f;
        }
    }
}

void apply_chop_hud_and_player_mask_prob(std::vector<float>& prob, int w, int h, const CoordMapper* mapper) {
    const Rect safe = (mapper != nullptr && !mapper->safe_rect().empty())
                          ? mapper->safe_rect()
                          : Rect{0, 0, w, h};
    const double sx = static_cast<double>(safe.w) / 1280.0;
    const double sy = static_cast<double>(safe.h) / 720.0;
    zero_prob_rect(prob, w, h, safe.x, safe.y, safe.x + static_cast<int>(std::lround(230.0 * sx)),
                   safe.y + static_cast<int>(std::lround(135.0 * sy)));
    zero_prob_rect(prob, w, h, safe.right() - static_cast<int>(std::lround(260.0 * sx)), safe.y,
                   safe.right(), safe.y + static_cast<int>(std::lround(120.0 * sy)));
    zero_prob_rect(prob, w, h, safe.x, safe.bottom() - static_cast<int>(std::lround(220.0 * sy)),
                   safe.x + static_cast<int>(std::lround(260.0 * sx)), safe.bottom());
    zero_prob_rect(prob, w, h, safe.right() - static_cast<int>(std::lround(280.0 * sx)),
                   safe.bottom() - static_cast<int>(std::lround(240.0 * sy)), safe.right(), safe.bottom());
    const int pcx = safe.x + safe.w / 2;
    const int pcy = safe.y + static_cast<int>(std::lround(safe.h * 0.48));
    const int half_w = std::max(12, static_cast<int>(std::lround(44.0 * sx)));
    const int top_h = std::max(16, static_cast<int>(std::lround(108.0 * sy)));
    const int bot_h = std::max(12, static_cast<int>(std::lround(48.0 * sy)));
    zero_prob_rect(prob, w, h, pcx - half_w, pcy - top_h, pcx + half_w, pcy + bot_h);
}

// 双阈值滞后连通域补全：仅保留包含至少一个 prob >= seed_thr 像素的 prob >= grow_thr 8-连通域。
Image hysteresis_tile_mask(const std::vector<float>& prob, int w, int h, double seed_thr, double grow_thr) {
    Image out(w, h, PixelFormat::Gray8, 0);
    const float s_thr = static_cast<float>(seed_thr);
    const float g_thr = static_cast<float>(std::min(seed_thr, grow_thr));
    if (g_thr >= s_thr) {
        for (int y = 0; y < h; ++y) {
            std::uint8_t* dst = out.row(y);
            const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = 0; x < w; ++x) {
                if (prob[off + static_cast<std::size_t>(x)] >= s_thr) dst[x] = 255;
            }
        }
        return out;
    }
    std::vector<int> qx;
    std::vector<int> qy;
    qx.reserve(4096);
    qy.reserve(4096);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* dst = out.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (prob[off + static_cast<std::size_t>(x)] >= s_thr) {
                dst[x] = 255;
                qx.push_back(x);
                qy.push_back(y);
            }
        }
    }
    for (std::size_t head = 0; head < qx.size(); ++head) {
        const int cx = qx[head];
        const int cy = qy[head];
        for (int dy = -1; dy <= 1; ++dy) {
            const int ny = cy + dy;
            if (ny < 0 || ny >= h) continue;
            std::uint8_t* nrow = out.row(ny);
            const std::size_t noff = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = cx + dx;
                if (nx < 0 || nx >= w || nrow[nx] != 0) continue;
                if (prob[noff + static_cast<std::size_t>(nx)] >= g_thr) {
                    nrow[nx] = 255;
                    qx.push_back(nx);
                    qy.push_back(ny);
                }
            }
        }
    }
    return out;
}

std::optional<ChopTileSegResult> ChopTileSegmenterAI::postprocess_logits(const float* logits,
                                                                         int grid_w,
                                                                         int grid_h,
                                                                         int out_w,
                                                                         int out_h,
                                                                         double tile_thr,
                                                                         double soil_thr,
                                                                         bool mask_hud_and_player,
                                                                         const CoordMapper* mapper,
                                                                         double grow_thr) {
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

    std::vector<float> prob_full;
    const std::vector<float>* prob_ptr = &prob_tile;
    if (out_w != grid_w || out_h != grid_h) {
        prob_full.resize(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h), 0.0f);
        const double sx = static_cast<double>(grid_w) / static_cast<double>(out_w);
        const double sy = static_cast<double>(grid_h) / static_cast<double>(out_h);
        for (int y = 0; y < out_h; ++y) {
            const double gy = (static_cast<double>(y) + 0.5) * sy - 0.5;
            const std::size_t dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(out_w);
            for (int x = 0; x < out_w; ++x) {
                const double gx = (static_cast<double>(x) + 0.5) * sx - 0.5;
                prob_full[dst_off + static_cast<std::size_t>(x)] = sample_bilinear(prob_tile, grid_w, grid_h, gx, gy);
            }
        }
        prob_ptr = &prob_full;
    }

    // 先在概率图上屏蔽 HUD 与角色立绘，再做双阈值滞后补全（避免 HUD/角色内高分种子向路侧溢出）。
    std::vector<float> masked_prob;
    if (mask_hud_and_player) {
        masked_prob = *prob_ptr;
        apply_chop_hud_and_player_mask_prob(masked_prob, out_w, out_h, mapper);
        prob_ptr = &masked_prob;
    }
    Image tile_mask = hysteresis_tile_mask(*prob_ptr, out_w, out_h, tile_thr, grow_thr);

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
                                                              const CoordMapper* mapper,
                                                              double grow_thr) const {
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
                                  tile_thr, soil_thr, mask_hud_and_player, mapper, grow_thr);
    if (res.has_value()) {
        res->src_width = bgr_frame.width();
        res->src_height = bgr_frame.height();
    }
    return res;
}

} // namespace petit
