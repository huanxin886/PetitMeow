// 体素地图水域与悬崖分层：环岛外海（含黄昏橄榄绿平滑分支）、内陆河水/瀑布/木桥、四向相对悬崖与窄/宽水缩颈分离。
#include "voxel_detector_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/spherical_stitch.hpp"

namespace petit::nav::voxel_detail {

namespace {

bool has_nonzero_in_rect(const std::vector<std::uint8_t>& mask,
                         int w,
                         int h,
                         int x0,
                         int y0,
                         int x1,
                         int y1) {
    if (mask.empty()) {
        return false;
    }
    x0 = std::clamp(x0, 0, w);
    x1 = std::clamp(x1, 0, w);
    y0 = std::clamp(y0, 0, h);
    y1 = std::clamp(y1, 0, h);
    for (int y = y0; y < y1; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = x0; x < x1; ++x) {
            if (mask[off + static_cast<std::size_t>(x)] != 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

// 从有效外边界（图像四边及紧邻外部无效黑边的像素）做 4-连通泛洪提取大片环岛外海：
// 晴/暗夜优先采用蓝青/暗角外海；黄昏暖光外海蓝青占比极低时自动切入蓝青∪橄榄绿外海，
// 既根治黄昏外海漏检导致 WaterDeep=0 与假建筑，又避免日间绿草岛被橄榄绿误吞。
std::vector<std::uint8_t> build_exterior_ocean_mask(const ImageView& bgr,
                                                    const ColorField& f,
                                                    std::vector<std::uint8_t>& out_outer_border) {
    const int w = f.w;
    const int h = f.h;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> ext_ocean(n, 0);
    out_outer_border.assign(n, 0);
    if (w < 8 || h < 8 || bgr.empty() || bgr.channels() < 3) {
        return ext_ocean;
    }

    // 1. 仅从图像四边泛洪 f.valid==0 确定外部无效画布黑边，排除岛内孤立极暗树影像素。
    std::vector<std::uint8_t> ext_invalid(n, 0);
    if (f.has_invalid) {
        std::vector<int> iq;
        iq.reserve(static_cast<std::size_t>(w + h) * 2u);
        auto push_inv = [&](int x, int y) {
            const auto idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(x);
            if (f.valid[idx] == 0 && ext_invalid[idx] == 0) {
                ext_invalid[idx] = 1;
                iq.push_back(static_cast<int>(idx));
            }
        };
        for (int x = 0; x < w; ++x) {
            push_inv(x, 0);
            push_inv(x, h - 1);
        }
        for (int y = 1; y < h - 1; ++y) {
            push_inv(0, y);
            push_inv(w - 1, y);
        }
        for (std::size_t head = 0; head < iq.size(); ++head) {
            const int cur = iq[head];
            const int cx = cur % w;
            const int cy = cur / w;
            if (cx > 0) push_inv(cx - 1, cy);
            if (cx + 1 < w) push_inv(cx + 1, cy);
            if (cy > 0) push_inv(cx, cy - 1);
            if (cy + 1 < h) push_inv(cx, cy + 1);
        }
    }

    // 2. 构建有效外边界标记与蓝青/黄昏橄榄绿候选掩膜。
    std::vector<std::uint8_t> blue_cand(n, 0);
    std::vector<std::uint8_t> sunset_cand(n, 0);
    std::size_t valid_px = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            if (f.valid[idx] == 0) continue;
            ++valid_px;
            const bool touches_edge = (x == 0 || x == w - 1 || y == 0 || y == h - 1) ||
                                      (x > 0 && ext_invalid[idx - 1u] != 0) ||
                                      (x + 1 < w && ext_invalid[idx + 1u] != 0) ||
                                      (y > 0 && ext_invalid[idx - static_cast<std::size_t>(w)] != 0) ||
                                      (y + 1 < h && ext_invalid[idx + static_cast<std::size_t>(w)] != 0);
            if (touches_edge) {
                out_outer_border[idx] = 1;
            }

            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            const int b = static_cast<int>(p[0]);
            const int g = static_cast<int>(p[1]);
            const int r = static_cast<int>(p[2]);
            const std::uint8_t hh = f.h_u8[idx];
            const std::uint8_t ss = f.s_u8[idx];
            const std::uint8_t vv = f.v_u8[idx];
            const std::uint8_t aa = f.a_u8[idx];
            const std::uint8_t bb = f.b_u8[idx];

            // 排除南部高亮度翠青退潮赶海浅滩（H∈[74,89], V>=155, G-B>=18），防止浅滩并入外海深水。
            const bool is_bright_tidal_flat = (hh >= 74 && hh <= 89 && vv >= 155 && (g - b) >= 18);
            const bool is_blue = (!is_bright_tidal_flat && hh >= 72 && hh <= 122 && ss >= 128 && aa <= 114) ||
                                 (hh >= 99 && hh <= 115 && ss >= 115 && bb <= 100) ||
                                 (hh >= 92 && hh <= 125 && ss >= 165 && aa <= 130) ||
                                 (hh >= 85 && hh <= 126 && vv <= 48 && ss >= 100);
            const bool is_sunset_olive = (hh >= 40 && hh <= 74 && ss >= 95 && vv >= 20 &&
                                          (g - r) >= 12 && (g - b) >= 8);
            if (is_blue) blue_cand[idx] = 1;
            if (is_sunset_olive) sunset_cand[idx] = 1;
        }
    }

    const std::size_t min_area = std::max<std::size_t>(800u, n / 80u);
    const int min_border = std::max(24, std::min(w, h) / 6);

    auto flood_exterior = [&](const std::vector<std::uint8_t>& cand,
                              double max_valid_ratio,
                              bool require_smooth,
                              std::vector<std::uint8_t>& out_mask) -> std::size_t {
        out_mask.assign(n, 0);
        std::vector<std::uint8_t> visited(n, 0);
        std::vector<int> q;
        q.reserve(4096);
        const std::size_t max_area =
            static_cast<std::size_t>(std::floor(static_cast<double>(std::max<std::size_t>(1u, valid_px)) * max_valid_ratio));
        std::size_t total = 0;

        auto lum_at = [&](int x, int y) -> int {
            const std::uint8_t* p = bgr.row(y) + static_cast<std::size_t>(x) * 3u;
            return (29 * static_cast<int>(p[0]) + 150 * static_cast<int>(p[1]) + 77 * static_cast<int>(p[2])) >> 8;
        };
        auto comp_is_smooth = [&](const std::vector<int>& comp) -> bool {
            std::array<int, 256> hist{};
            int g_total = 0;
            int smooth_cnt = 0;
            const std::size_t q_step = std::max<std::size_t>(1u, comp.size() / 8192u);
            for (std::size_t k = 0; k < comp.size(); k += q_step) {
                const int cur = comp[k];
                const int cx = cur % w;
                const int cy = cur / w;
                if (cx + 1 >= w || cy + 1 >= h) continue;
                const auto idx_r = static_cast<std::size_t>(cur + 1);
                const auto idx_d = static_cast<std::size_t>(cur + w);
                if (f.valid[idx_r] == 0 || f.valid[idx_d] == 0) continue;
                const int lc = lum_at(cx, cy);
                const int grad = (std::abs(lum_at(cx + 1, cy) - lc) + std::abs(lum_at(cx, cy + 1) - lc) + 1) / 2;
                const int g_bin = std::clamp(grad, 0, 255);
                ++hist[static_cast<std::size_t>(g_bin)];
                ++g_total;
                if (g_bin <= 6) ++smooth_cnt;
            }
            if (g_total < 16) return false;
            const int target = g_total / 2;
            int acc = 0;
            int med_g = 255;
            for (int b = 0; b < 256; ++b) {
                acc += hist[static_cast<std::size_t>(b)];
                if (acc > target) {
                    med_g = b;
                    break;
                }
            }
            return static_cast<double>(med_g) <= 4.5 &&
                   (static_cast<double>(smooth_cnt) / static_cast<double>(g_total)) >= 0.72;
        };

        for (std::size_t i = 0; i < n; ++i) {
            if (out_outer_border[i] == 0 || cand[i] == 0 || visited[i] != 0) continue;
            visited[i] = 1;
            q.clear();
            q.push_back(static_cast<int>(i));
            int border_hits = 0;
            for (std::size_t head = 0; head < q.size(); ++head) {
                const int cur = q[head];
                const auto cidx = static_cast<std::size_t>(cur);
                if (out_outer_border[cidx] != 0) ++border_hits;
                const int cx = cur % w;
                const int cy = cur / w;
                auto try_push = [&](int nx, int ny) {
                    const auto nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                      static_cast<std::size_t>(nx);
                    if (visited[nidx] == 0 && cand[nidx] != 0) {
                        visited[nidx] = 1;
                        q.push_back(static_cast<int>(nidx));
                    }
                };
                if (cx > 0) try_push(cx - 1, cy);
                if (cx + 1 < w) try_push(cx + 1, cy);
                if (cy > 0) try_push(cx, cy - 1);
                if (cy + 1 < h) try_push(cx, cy + 1);
            }
            if (q.size() >= min_area && border_hits >= min_border && q.size() <= max_area &&
                (!require_smooth || comp_is_smooth(q))) {
                for (const int idx_i : q) {
                    out_mask[static_cast<std::size_t>(idx_i)] = 1;
                }
                total += q.size();
            }
        }
        return total;
    };

    std::vector<std::uint8_t> blue_ext;
    const std::size_t blue_px = flood_exterior(blue_cand, 1.0, false, blue_ext);
    // 若外圈已有成片蓝青外海（>=5% 有效面积）或未通过暖黄昏色温门控，严禁并入橄榄绿以防日间绿草泛洪。
    const std::size_t blue_dominant_thr = std::max<std::size_t>(min_area, valid_px / 20u);
    if (blue_px >= blue_dominant_thr || !petit::nav::detail::is_warm_sunset_map_scene(bgr)) {
        return blue_ext;
    }

    std::vector<std::uint8_t> union_cand(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (blue_cand[i] != 0 || sunset_cand[i] != 0) {
            union_cand[i] = 1;
        }
    }
    std::vector<std::uint8_t> union_ext;
    // 叠加连通域平滑度门控（中位梯度 <= 4.5）+ 94% 有效面积上限，精准隔离平滑黄昏外海与内陆绿树林。
    const std::size_t union_px = flood_exterior(union_cand, 0.94, true, union_ext);
    return (union_px > blue_px) ? std::move(union_ext) : std::move(blue_ext);
}

void extract_water_and_bridge(const ImageView& bgr,
                              const ColorField& f,
                              const std::vector<std::uint8_t>& bldg_mask,
                              const std::vector<std::uint8_t>& exterior_ocean_mask,
                              std::vector<std::uint8_t>& out_water,
                              std::vector<std::uint8_t>& out_bridge) {
    const int w = f.w;
    const int h = f.h;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> water_init(n, 0);
    std::vector<std::uint8_t> brown_init(n, 0);
    auto is_tidal_flat_at = [&](std::size_t idx) -> bool {
        if (bgr.empty() || bgr.channels() < 3) return false;
        const int px = static_cast<int>(idx % static_cast<std::size_t>(w));
        const int py = static_cast<int>(idx / static_cast<std::size_t>(w));
        const std::uint8_t* p = bgr.row(py) + static_cast<std::size_t>(px) * static_cast<std::size_t>(bgr.channels());
        const int b = static_cast<int>(p[0]);
        const int g = static_cast<int>(p[1]);
        return f.h_u8[idx] >= 74 && f.h_u8[idx] <= 89 && f.v_u8[idx] >= 158 && (g - b) >= 18;
    };

    for (std::size_t i = 0; i < n; ++i) {
        const bool ext_ocean = (!exterior_ocean_mask.empty() && exterior_ocean_mask[i] != 0);
        const bool non_bldg = (bldg_mask[i] == 0);
        const bool tidal_flat = is_tidal_flat_at(i);
        const std::uint8_t hh = f.h_u8[i];
        const std::uint8_t ss = f.s_u8[i];
        const std::uint8_t vv = f.v_u8[i];
        const std::uint8_t aa = f.a_u8[i];
        const std::uint8_t bb = f.b_u8[i];

        // 内陆河水/深绿水潭高饱和水核（实测 H≈83,S≈172,V≈128；严守 non_bldg 与 !tidal_flat 保护青屋与南部赶海浅滩）+ 外圈深蓝/暗海 + 黄昏外海掩膜。
        const bool river_raw = non_bldg && !tidal_flat && f.valid[i] != 0 &&
                               hh >= 72 && hh <= 122 && ss >= 115 && vv >= 35 &&
                               aa <= 118 && !(vv >= 210 && ss < 185);
        const bool deep_ocean = non_bldg && !tidal_flat && f.valid[i] != 0 && hh >= 92 && hh <= 125 && vv >= 8 &&
                                aa <= 130 && ((ss >= 165 && vv <= 145) || (ss >= 195 && vv <= 185));
        if (ext_ocean || river_raw || deep_ocean) {
            water_init[i] = 1;
        }
        // 木桥候选：兼容暖棕木桥及跨水灰棕/暗阴影木桥（低饱和分支在下方严格要求双侧临水并限亮防误吞亮沙滩）。
        const bool warm_wood = (hh >= 8 && hh <= 28 && ss >= 48 && vv >= 58 && aa >= 120 && bb >= 134);
        const bool weathered_wood = (hh >= 7 && hh <= 32 && ss >= 30 && vv >= 55 && vv <= 195 && aa >= 118 && bb >= 130);
        if (warm_wood || weathered_wood) {
            brown_init[i] = 1;
        }
    }

    std::vector<std::uint8_t> water_raw = morph_open_u8(morph_close_u8(water_init, w, h, 3), w, h, 3);
    // 对紧邻水核 15px 内的贴岸阴影河水/深绿水潭（实测 H≈87,S≈109,V≈104）执行受限连通生长，严守 non_bldg 保护青屋。
    {
        std::vector<std::uint8_t> bank_cand(n, 0);
        bool any_seed = false;
        bool any_bank = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (water_raw[i] != 0) any_seed = true;
            if (f.valid[i] != 0 && bldg_mask[i] == 0 && water_raw[i] == 0 && !is_tidal_flat_at(i) &&
                f.h_u8[i] >= 68 && f.h_u8[i] <= 125 && f.s_u8[i] >= 78 && f.v_u8[i] >= 32 &&
                f.a_u8[i] <= 122 && !(f.v_u8[i] >= 210 && f.s_u8[i] < 185)) {
                bank_cand[i] = 1;
                any_bank = true;
            }
        }
        if (any_seed && any_bank) {
            geodesic_dilate_u8(water_raw, bank_cand, w, h, 15, MorphGate::NonZero);
        }
    }
    const std::vector<std::uint8_t> brown_raw = morph_close_u8(brown_init, w, h, 3);

    out_bridge.assign(n, 0);
    const bool any_water = std::any_of(water_raw.begin(), water_raw.end(), [](std::uint8_t v) { return v != 0; });
    const bool any_brown = std::any_of(brown_raw.begin(), brown_raw.end(), [](std::uint8_t v) { return v != 0; });
    if (any_water && any_brown) {
        const std::vector<std::uint8_t> water_near = dilate_rect_u8(water_raw, w, h, 15);
        const LabeledCC bcc = connected_components_8(brown_raw, w, h);
        auto has_water_rect = [&](int x0, int y0, int x1, int y1) -> bool {
            return has_nonzero_in_rect(water_raw, w, h, x0, y0, x1, y1);
        };
        auto has_land_rect = [&](int x0, int y0, int x1, int y1) -> bool {
            x0 = std::clamp(x0, 0, w);
            x1 = std::clamp(x1, 0, w);
            y0 = std::clamp(y0, 0, h);
            y1 = std::clamp(y1, 0, h);
            int tot = 0;
            int land = 0;
            for (int y = y0; y < y1; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = x0; x < x1; ++x) {
                    const auto idx = off + static_cast<std::size_t>(x);
                    ++tot;
                    if (f.valid[idx] != 0 && water_raw[idx] == 0 &&
                        (exterior_ocean_mask.empty() || exterior_ocean_mask[idx] == 0)) {
                        ++land;
                    }
                }
            }
            return tot > 0 && (static_cast<double>(land) / static_cast<double>(tot)) >= 0.20;
        };
        auto has_ext_ocean_rect = [&](int x0, int y0, int x1, int y1) -> bool {
            return has_nonzero_in_rect(exterior_ocean_mask, w, h, x0, y0, x1, y1);
        };
        for (std::size_t i = 0; i < bcc.stats.size(); ++i) {
            const auto& st = bcc.stats[i];
            if (st.area < 32 || st.area > 8000) {
                continue;
            }
            const int cid = static_cast<int>(i + 1u);
            // 杜绝外海孤立礁石/小船/单岸木栈道误标 Bridge：检查 8px 外扩框邻水中的外海占比及四向全外海。
            if (!exterior_ocean_mask.empty()) {
                const int rx0 = std::max(0, st.x - 8);
                const int ry0 = std::max(0, st.y - 8);
                const int rx1 = std::min(w, st.x + st.w + 8);
                const int ry1 = std::min(h, st.y + st.h + 8);
                int ring_water = 0;
                int ring_ext_water = 0;
                for (int y = ry0; y < ry1; ++y) {
                    const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                    for (int x = rx0; x < rx1; ++x) {
                        const auto idx = off + static_cast<std::size_t>(x);
                        if (bcc.labels[idx] == cid) continue;
                        if (water_raw[idx] != 0 || exterior_ocean_mask[idx] != 0) {
                            ++ring_water;
                            if (exterior_ocean_mask[idx] != 0) {
                                ++ring_ext_water;
                            }
                        }
                    }
                }
                const double ext_water_ratio =
                    (ring_water > 0) ? (static_cast<double>(ring_ext_water) / static_cast<double>(ring_water)) : 0.0;
                const bool all_sides_ext =
                    has_ext_ocean_rect(st.x, st.y - 8, st.x + st.w, st.y) &&
                    has_ext_ocean_rect(st.x, st.y + st.h, st.x + st.w, st.y + st.h + 8) &&
                    has_ext_ocean_rect(st.x - 8, st.y, st.x, st.y + st.h) &&
                    has_ext_ocean_rect(st.x + st.w, st.y, st.x + st.w + 8, st.y + st.h);
                if (all_sides_ext || ext_water_ratio >= 0.50) {
                    continue;
                }
            }
            int near_cnt = 0;
            std::vector<float> s_vals;
            std::vector<float> v_vals;
            s_vals.reserve(static_cast<std::size_t>(st.area));
            v_vals.reserve(static_cast<std::size_t>(st.area));
            for (int y = st.y; y < st.y + st.h; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = st.x; x < st.x + st.w; ++x) {
                    const auto idx = off + static_cast<std::size_t>(x);
                    if (bcc.labels[idx] == cid) {
                        if (water_near[idx] != 0) ++near_cnt;
                        s_vals.push_back(static_cast<float>(f.s_u8[idx]));
                        v_vals.push_back(static_cast<float>(f.v_u8[idx]));
                    }
                }
            }
            const double near_ratio = static_cast<double>(near_cnt) / static_cast<double>(std::max(1, st.area));
            const double med_s = median_inplace(s_vals);
            const double med_v = median_inplace(v_vals);
            if (med_s < 32.0) {
                continue;
            }
            const bool top_w = has_water_rect(st.x, st.y - 8, st.x + st.w, st.y);
            const bool bot_w = has_water_rect(st.x, st.y + st.h, st.x + st.w, st.y + st.h + 8);
            const bool lft_w = has_water_rect(st.x - 8, st.y, st.x, st.y + st.h);
            const bool rgt_w = has_water_rect(st.x + st.w, st.y, st.x + st.w + 8, st.y + st.h);
            const bool top_land = has_land_rect(st.x, st.y - 8, st.x + st.w, st.y);
            const bool bot_land = has_land_rect(st.x, st.y + st.h, st.x + st.w, st.y + st.h + 8);
            const bool lft_land = has_land_rect(st.x - 8, st.y, st.x, st.y + st.h);
            const bool rgt_land = has_land_rect(st.x + st.w, st.y, st.x + st.w + 8, st.y + st.h);
            // 严格要求真桥同时满足「相对两侧跨水 + 垂直两端接陆地」，杜绝孤立礁石/单岸船坞误杀。
            const bool spans_water_and_banks =
                (top_w && bot_w && lft_land && rgt_land) || (lft_w && rgt_w && top_land && bot_land);
            const bool ok_warm = (med_s >= 72.0) && spans_water_and_banks && (near_ratio >= 0.16);
            const bool ok_weathered =
                (med_s >= 32.0 && med_s < 72.0 && med_v <= 195.0 && st.area <= 4000 &&
                 spans_water_and_banks && near_ratio >= 0.25);
            if (ok_warm || ok_weathered) {
                for (int y = st.y; y < st.y + st.h; ++y) {
                    const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                    for (int x = st.x; x < st.x + st.w; ++x) {
                        const auto idx = off + static_cast<std::size_t>(x);
                        if (bcc.labels[idx] == cid) {
                            out_bridge[idx] = 1;
                        }
                    }
                }
            }
        }
    }
    const bool any_bridge = std::any_of(out_bridge.begin(), out_bridge.end(), [](std::uint8_t v) { return v != 0; });
    if (any_bridge) {
        out_bridge = dilate_rect_u8(out_bridge, w, h, 5);
    }

    // 16 步受限测地瀑布暗水面生长（严格保护 non_bldg 与 ~bridge_mask）。
    std::vector<std::uint8_t> grown(n, 0);
    std::vector<std::uint8_t> cand_w(n, 0);
    bool any_grown = false;
    bool any_cand = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (water_raw[i] != 0 && out_bridge[i] == 0) {
            grown[i] = 1;
            any_grown = true;
        }
        if (f.valid[i] != 0 && bldg_mask[i] == 0 && out_bridge[i] == 0 &&
            f.h_u8[i] >= 90 && f.h_u8[i] <= 116 && f.s_u8[i] >= 65 && f.v_u8[i] >= 20 &&
            f.l_u8[i] <= 185 && f.a_u8[i] <= 123) {
            cand_w[i] = 1;
            any_cand = true;
        }
    }
    if (any_grown && any_cand) {
        geodesic_dilate_u8(grown, cand_w, w, h, 16, MorphGate::NonZero);
    }
    out_water.assign(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const bool ext_ocean = (!exterior_ocean_mask.empty() && exterior_ocean_mask[i] != 0);
        if ((grown[i] != 0 || ext_ocean) && out_bridge[i] == 0) {
            out_water[i] = 1;
        }
    }
}

void detect_cliffs_relative(const ColorField& f,
                            const std::vector<std::uint8_t>& exclude_mask,
                            double single_tier_px,
                            double cliff_dl_thresh,
                            std::vector<std::uint8_t>& out_cliff1,
                            std::vector<std::uint8_t>& out_cliff_high) {
    const int w = f.w;
    const int h = f.h;
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out_cliff1.assign(n, 0);
    out_cliff_high.assign(n, 0);
    if (w <= 2 || h <= 2) {
        return;
    }

    std::vector<float> ll_f(n, 0.0f);
    std::vector<std::uint8_t> warm_flat(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        ll_f[i] = static_cast<float>(f.l_u8[i]);
        // 排除暖米灰亮广场平地面，避免浅色地砖接缝误标陡崖。
        if (f.h_u8[i] <= 26 && f.b_u8[i] >= 130 && f.l_u8[i] >= 115) {
            warm_flat[i] = 1;
        }
    }

    const std::vector<float> l_f = box_blur_h(ll_f, w, h, 5);
    auto vertical_refs = [&](int shift_px, int band, std::vector<float>& abv, std::vector<float>& bel) {
        const int sh = std::clamp(shift_px, 1, std::max(1, h - 1));
        const std::vector<float> vavg = box_blur_v(l_f, w, h, std::max(1, band));
        abv = l_f;
        bel = l_f;
        for (int y = sh; y < h; ++y) {
            const auto dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            const auto src_off = static_cast<std::size_t>(y - sh) * static_cast<std::size_t>(w);
            std::copy_n(vavg.data() + src_off, w, abv.data() + dst_off);
        }
        for (int y = 0; y < h - sh; ++y) {
            const auto dst_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            const auto src_off = static_cast<std::size_t>(y + sh) * static_cast<std::size_t>(w);
            std::copy_n(vavg.data() + src_off, w, bel.data() + dst_off);
        }
    };

    const int d1 = std::max(2, static_cast<int>(std::lround(single_tier_px * 0.45)));
    const int d2 = std::max(d1 + 2, static_cast<int>(std::lround(single_tier_px * 1.35)));
    std::vector<float> abv_s, bel_s, abv_l, bel_l;
    vertical_refs((d1 + d2) / 2, d2 - d1 + 1, abv_s, bel_s);
    vertical_refs(static_cast<int>(std::lround(single_tier_px * 2.1)),
                  std::max(3, static_cast<int>(std::lround(single_tier_px * 0.8))),
                  abv_l, bel_l);

    const float thr = static_cast<float>(cliff_dl_thresh);
    std::vector<std::uint8_t> dark_band(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (exclude_mask[i] != 0 || warm_flat[i] != 0 || f.s_u8[i] > 68) {
            continue;
        }
        const float dl_up = std::max(abv_s[i], abv_l[i]) - l_f[i];
        const float dl_dn = std::max(bel_s[i], bel_l[i]) - l_f[i];
        if ((dl_up >= thr && dl_dn >= thr * 0.38f) ||
            (dl_dn >= thr && dl_up >= thr * 0.38f) ||
            (dl_up >= thr * 1.55f)) {
            dark_band[i] = 1;
        }
    }

    const int min_cc = std::max(10, static_cast<int>(std::lround(single_tier_px * 1.5)));
    const LabeledCC vcc = connected_components_8(dark_band, w, h);
    std::vector<std::uint8_t> cleaned(n, 0);
    bool any_clean = false;
    for (std::size_t i = 0; i < vcc.stats.size(); ++i) {
        if (vcc.stats[i].area < min_cc) continue;
        const int cid = static_cast<int>(i + 1u);
        const auto& st = vcc.stats[i];
        for (int y = st.y; y < st.y + st.h; ++y) {
            const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            for (int x = st.x; x < st.x + st.w; ++x) {
                if (vcc.labels[off + static_cast<std::size_t>(x)] == cid) {
                    cleaned[off + static_cast<std::size_t>(x)] = 1;
                    any_clean = true;
                }
            }
        }
    }

    // 水平相对降亮侧崖分支：捕获朝东/朝西高饱和冷蓝竖直侧崖（免疫右侧暗角）。
    const std::vector<float> l_v5 = box_blur_v(ll_f, w, h, 5);
    const int sh_h = std::max(4, std::min(std::max(1, w - 1),
                                          static_cast<int>(std::lround(single_tier_px * 1.33))));
    const std::vector<float> havg = box_blur_h(l_v5, w, h, 9);
    std::vector<std::uint8_t> side_raw(n, 0);
    bool any_side_raw = false;
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            if (exclude_mask[idx] != 0 || warm_flat[idx] != 0) continue;
            if (f.l_u8[idx] >= 200 || f.h_u8[idx] < 102 || f.h_u8[idx] > 136 ||
                f.s_u8[idx] < 68 || f.a_u8[idx] < 124 || f.b_u8[idx] > 116) {
                continue;
            }
            const float l_ref = (x >= sh_h) ? havg[off + static_cast<std::size_t>(x - sh_h)] : l_v5[idx];
            const float r_ref = (x + sh_h < w) ? havg[off + static_cast<std::size_t>(x + sh_h)] : l_v5[idx];
            const float dl_horz = std::max(l_ref - l_v5[idx], r_ref - l_v5[idx]);
            if (dl_horz >= 20.0f) {
                side_raw[idx] = 1;
                any_side_raw = true;
            }
        }
    }
    if (any_side_raw) {
        const LabeledCC scc = connected_components_8(side_raw, w, h);
        for (std::size_t i = 0; i < scc.stats.size(); ++i) {
            const auto& st = scc.stats[i];
            if (st.area < 80 || st.w < 7 || st.h < 14) continue;
            const int cid = static_cast<int>(i + 1u);
            for (int y = st.y; y < st.y + st.h; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = st.x; x < st.x + st.w; ++x) {
                    if (scc.labels[off + static_cast<std::size_t>(x)] == cid) {
                        out_cliff_high[off + static_cast<std::size_t>(x)] = 1;
                    }
                }
            }
        }
    }

    if (!any_clean) {
        return;
    }
    // 垂直连续暗带高度 > 1.225 * single_tier_px（9px 时 ≈ 11.025px）归为多层陡崖 CliffHigh，否则 1 层 Cliff1。
    const double v_thr = std::max(3.0, single_tier_px * 1.225);
    for (int x = 0; x < w; ++x) {
        int y = 0;
        while (y < h) {
            while (y < h && cleaned[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x)] == 0) {
                ++y;
            }
            if (y >= h) break;
            const int y0 = y;
            while (y < h && cleaned[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x)] != 0) {
                ++y;
            }
            const int run_len = y - y0;
            const bool is_high = static_cast<double>(run_len) > v_thr;
            for (int ry = y0; ry < y; ++ry) {
                const auto idx = static_cast<std::size_t>(ry) * static_cast<std::size_t>(w) +
                                 static_cast<std::size_t>(x);
                if (is_high || out_cliff_high[idx] != 0) {
                    out_cliff_high[idx] = 1;
                } else {
                    out_cliff1[idx] = 1;
                }
            }
        }
    }
}

void split_narrow_and_wide_water(const std::vector<std::uint8_t>& water_mask,
                                 const std::vector<std::uint8_t>& cliff_mask,
                                 const std::vector<std::uint8_t>& valid_mask,
                                 bool has_invalid,
                                 int w,
                                 int h,
                                 double max_jump_river_px,
                                 double single_tier_px,
                                 std::vector<std::uint8_t>& out_narrow,
                                 std::vector<std::uint8_t>& out_wide) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out_narrow.assign(n, 0);
    out_wide.assign(n, 0);
    const bool any_water = std::any_of(water_mask.begin(), water_mask.end(), [](std::uint8_t v) { return v != 0; });
    if (!any_water) {
        return;
    }

    const double half_w = std::max(1.0, max_jump_river_px * 0.5);
    const int pad = std::max(2, static_cast<int>(std::ceil(half_w * 1.25)));

    // 将贴边水域外延进黑色无效边框（~valid_mask），防止斜边裁切导致宽河端头误判可跳窄河。
    std::vector<std::uint8_t> dt_src = water_mask;
    if (has_invalid) {
        geodesic_dilate_u8(dt_src, valid_mask, w, h, pad, MorphGate::Zero);
    }

    // BORDER_REPLICATE 外延后执行精确 2D L2 Felzenszwalb 距离变换。
    const int pw = w + 2 * pad;
    const int ph = h + 2 * pad;
    std::vector<std::uint8_t> padded(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 0);
    for (int py = 0; py < ph; ++py) {
        const int sy = std::clamp(py - pad, 0, h - 1);
        const auto soff = static_cast<std::size_t>(sy) * static_cast<std::size_t>(w);
        const auto poff = static_cast<std::size_t>(py) * static_cast<std::size_t>(pw);
        for (int px = 0; px < pw; ++px) {
            const int sx = std::clamp(px - pad, 0, w - 1);
            padded[poff + static_cast<std::size_t>(px)] = dt_src[soff + static_cast<std::size_t>(sx)];
        }
    }
    const std::vector<float> dist_full = distance_transform_l2(padded, pw, ph);

    std::vector<std::uint8_t> wide(n, 0);
    bool any_wide = false;
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const auto poff = static_cast<std::size_t>(y + pad) * static_cast<std::size_t>(pw) +
                          static_cast<std::size_t>(pad);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            if (water_mask[idx] != 0 && static_cast<double>(dist_full[poff + static_cast<std::size_t>(x)]) > half_w) {
                wide[idx] = 1;
                any_wide = true;
            }
        }
    }

    if (any_wide) {
        const int flood_steps = std::max(2, static_cast<int>(std::ceil(half_w * 1.35)));
        geodesic_dilate_u8(wide, water_mask, w, h, flood_steps, MorphGate::NonZero);
    }

    // 紧邻悬崖（约 15px 核）的水域为瀑布落差区，强制标为 WaterDeep。
    const bool any_cliff = std::any_of(cliff_mask.begin(), cliff_mask.end(), [](std::uint8_t v) { return v != 0; });
    if (any_cliff) {
        const int k_wf = std::max(7, static_cast<int>(std::lround(single_tier_px * 1.6)) | 1);
        const std::vector<std::uint8_t> cliff_near = dilate_rect_u8(cliff_mask, w, h, k_wf);
        for (std::size_t i = 0; i < n; ++i) {
            if (water_mask[i] != 0 && cliff_near[i] != 0) {
                wide[i] = 1;
                any_wide = true;
            }
        }
    }

    std::vector<std::uint8_t> narrow(n, 0);
    bool any_narrow = false;
    for (std::size_t i = 0; i < n; ++i) {
        if (water_mask[i] != 0 && wide[i] == 0) {
            narrow[i] = 1;
            any_narrow = true;
        }
    }

    // 夹在两块宽水/瀑布间的短缩颈（<= 2.2 * max_jump_river_px）及贴宽水极小残片强制归入 WaterDeep。
    if (any_narrow && any_wide) {
        const LabeledCC wcc = connected_components_8(wide, w, h);
        const LabeledCC ncc = connected_components_8(narrow, w, h);
        const double max_neck_span = max_jump_river_px * 2.2;
        const int max_stub_area = static_cast<int>(max_jump_river_px * 6.0);
        static constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
        static constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};

        for (std::size_t i = 0; i < ncc.stats.size(); ++i) {
            const auto& st = ncc.stats[i];
            const int nid = static_cast<int>(i + 1u);
            std::set<int> touch_ids;
            for (int y = st.y; y < st.y + st.h; ++y) {
                const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                for (int x = st.x; x < st.x + st.w; ++x) {
                    if (ncc.labels[off + static_cast<std::size_t>(x)] != nid) continue;
                    for (int d = 0; d < 8; ++d) {
                        const int nx = x + kDx8[d];
                        const int ny = y + kDy8[d];
                        if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                        const int wid = wcc.labels[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                                   static_cast<std::size_t>(nx)];
                        if (wid > 0) {
                            touch_ids.insert(wid);
                        }
                    }
                }
            }
            const bool is_pinched_neck =
                (touch_ids.size() >= 2u && static_cast<double>(std::min(st.w, st.h)) <= max_neck_span);
            const bool is_tiny_stub = (touch_ids.size() == 1u && st.area <= max_stub_area);
            if (is_pinched_neck || is_tiny_stub) {
                for (int y = st.y; y < st.y + st.h; ++y) {
                    const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
                    for (int x = st.x; x < st.x + st.w; ++x) {
                        const auto idx = off + static_cast<std::size_t>(x);
                        if (ncc.labels[idx] == nid) {
                            wide[idx] = 1;
                            narrow[idx] = 0;
                        }
                    }
                }
            }
        }
    }

    out_narrow = std::move(narrow);
    out_wide = std::move(wide);
}

} // namespace petit::nav::voxel_detail
