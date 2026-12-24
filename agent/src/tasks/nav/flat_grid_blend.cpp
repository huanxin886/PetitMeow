// 平面网格多频段融合子模块：负责 4 层拉普拉斯金字塔重叠带融合、条带逐接缝拼合与整图两趟行带合成。
#include "flat_grid_stitch_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/types.hpp"

namespace petit::nav::flat_grid_detail {

namespace {

inline int reflect101_index(int idx, int len) noexcept {
    if (len <= 1) return 0;
    while (idx < 0 || idx >= len) {
        if (idx < 0) idx = -idx;
        if (idx >= len) idx = 2 * len - 2 - idx;
    }
    return idx;
}

PyrLevelF32 pyr_down_f32(const PyrLevelF32& src) {
    const int sw = src.w, sh = src.h, ch = src.ch;
    const int dw = (sw + 1) / 2;
    const int dh = (sh + 1) / 2;
    PyrLevelF32 dst{dw, dh, ch, std::vector<float>(static_cast<std::size_t>(dw * dh * ch), 0.0f)};
    if (sw <= 0 || sh <= 0) return dst;

    static constexpr float kW[5] = {1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f};
    std::vector<float> tmp(static_cast<std::size_t>(dw * sh * ch), 0.0f);

    for (int y = 0; y < sh; ++y) {
        const float* srow = src.data.data() + static_cast<std::size_t>(y * sw * ch);
        float* trow = tmp.data() + static_cast<std::size_t>(y * dw * ch);
        for (int dx = 0; dx < dw; ++dx) {
            const int sx = dx * 2;
            const int i0 = reflect101_index(sx - 2, sw) * ch;
            const int i1 = reflect101_index(sx - 1, sw) * ch;
            const int i2 = reflect101_index(sx + 0, sw) * ch;
            const int i3 = reflect101_index(sx + 1, sw) * ch;
            const int i4 = reflect101_index(sx + 2, sw) * ch;
            for (int c = 0; c < ch; ++c) {
                trow[dx * ch + c] = kW[0] * srow[i0 + c] + kW[1] * srow[i1 + c] + kW[2] * srow[i2 + c] +
                                    kW[3] * srow[i3 + c] + kW[4] * srow[i4 + c];
            }
        }
    }
    for (int dy = 0; dy < dh; ++dy) {
        const int sy = dy * 2;
        const float* r0 = tmp.data() + static_cast<std::size_t>(reflect101_index(sy - 2, sh) * dw * ch);
        const float* r1 = tmp.data() + static_cast<std::size_t>(reflect101_index(sy - 1, sh) * dw * ch);
        const float* r2 = tmp.data() + static_cast<std::size_t>(reflect101_index(sy + 0, sh) * dw * ch);
        const float* r3 = tmp.data() + static_cast<std::size_t>(reflect101_index(sy + 1, sh) * dw * ch);
        const float* r4 = tmp.data() + static_cast<std::size_t>(reflect101_index(sy + 2, sh) * dw * ch);
        float* drow = dst.data.data() + static_cast<std::size_t>(dy * dw * ch);
        const int row_elems = dw * ch;
        for (int i = 0; i < row_elems; ++i) {
            drow[i] = kW[0] * r0[i] + kW[1] * r1[i] + kW[2] * r2[i] + kW[3] * r3[i] + kW[4] * r4[i];
        }
    }
    return dst;
}

PyrLevelF32 pyr_up_f32(const PyrLevelF32& src, int dst_w, int dst_h) {
    const int sw = src.w, sh = src.h, ch = src.ch;
    PyrLevelF32 dst{dst_w, dst_h, ch, std::vector<float>(static_cast<std::size_t>(dst_w * dst_h * ch), 0.0f)};
    if (sw <= 0 || sh <= 0 || dst_w <= 0 || dst_h <= 0) return dst;

    std::vector<float> tmp(static_cast<std::size_t>(dst_w * sh * ch), 0.0f);
    for (int y = 0; y < sh; ++y) {
        const float* srow = src.data.data() + static_cast<std::size_t>(y * sw * ch);
        float* trow = tmp.data() + static_cast<std::size_t>(y * dst_w * ch);
        for (int dx = 0; dx < dst_w; ++dx) {
            const int k = dx / 2;
            if ((dx & 1) == 0) {
                const int i0 = reflect101_index(k - 1, sw) * ch;
                const int i1 = reflect101_index(k, sw) * ch;
                const int i2 = reflect101_index(k + 1, sw) * ch;
                for (int c = 0; c < ch; ++c) {
                    trow[dx * ch + c] = 0.125f * (srow[i0 + c] + 6.0f * srow[i1 + c] + srow[i2 + c]);
                }
            } else {
                const int i1 = reflect101_index(k, sw) * ch;
                const int i2 = reflect101_index(k + 1, sw) * ch;
                for (int c = 0; c < ch; ++c) {
                    trow[dx * ch + c] = 0.5f * (srow[i1 + c] + srow[i2 + c]);
                }
            }
        }
    }
    for (int dy = 0; dy < dst_h; ++dy) {
        const int k = dy / 2;
        float* drow = dst.data.data() + static_cast<std::size_t>(dy * dst_w * ch);
        const int row_elems = dst_w * ch;
        if ((dy & 1) == 0) {
            const float* r0 = tmp.data() + static_cast<std::size_t>(reflect101_index(k - 1, sh) * row_elems);
            const float* r1 = tmp.data() + static_cast<std::size_t>(reflect101_index(k, sh) * row_elems);
            const float* r2 = tmp.data() + static_cast<std::size_t>(reflect101_index(k + 1, sh) * row_elems);
            for (int i = 0; i < row_elems; ++i) {
                drow[i] = 0.125f * (r0[i] + 6.0f * r1[i] + r2[i]);
            }
        } else {
            const float* r1 = tmp.data() + static_cast<std::size_t>(reflect101_index(k, sh) * row_elems);
            const float* r2 = tmp.data() + static_cast<std::size_t>(reflect101_index(k + 1, sh) * row_elems);
            for (int i = 0; i < row_elems; ++i) {
                drow[i] = 0.5f * (r1[i] + r2[i]);
            }
        }
    }
    return dst;
}

// 4 层拉普拉斯金字塔多频段重叠带融合：
// 高频第 0 层在避树冠 DP 接缝处保持锐利切换（绿网格线/树冠/海岸线零重影），
// 低频第 1..4 层跨整个重叠带大半径平滑过渡（沙滩/浅滩/白色广场亮度与色温过渡 100% 隐形），且单侧 HUD/角色空洞预填防渗黑。
Image multiband_blend_roi(const ImageView& aa_bgr,
                          const ImageView& bb_bgr,
                          const std::vector<float>& hard_mask_b,
                          const std::vector<std::uint8_t>& valid_a,
                          const std::vector<std::uint8_t>& valid_b,
                          int levels = 4) {
    const int fw = aa_bgr.width();
    const int fh = aa_bgr.height();
    const std::size_t n = static_cast<std::size_t>(fw) * static_cast<std::size_t>(fh);
    if (fw <= 0 || fh <= 0 || bb_bgr.width() != fw || bb_bgr.height() != fh) return {};

    PyrLevelF32 a0{fw, fh, 3, std::vector<float>(n * 3u, 0.0f)};
    PyrLevelF32 b0{fw, fh, 3, std::vector<float>(n * 3u, 0.0f)};
    std::vector<float> m0_raw(n, 0.0f);
    std::vector<std::uint8_t> only_a(n, 0), only_b(n, 0), canopy(n, 0);

    for (int y = 0; y < fh; ++y) {
        const std::uint8_t* ra = aa_bgr.row(y);
        const std::uint8_t* rb = bb_bgr.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(fw);
        for (int x = 0; x < fw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            const bool va = valid_a[idx] != 0;
            const bool vb = valid_b[idx] != 0;
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * 3u;
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * 3u;

            if (!va && vb) {
                only_b[idx] = 1;
                for (int c = 0; c < 3; ++c) {
                    a0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pb[c]);
                    b0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pb[c]);
                }
                m0_raw[idx] = 1.0f;
            } else if (va && !vb) {
                only_a[idx] = 1;
                for (int c = 0; c < 3; ++c) {
                    a0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pa[c]);
                    b0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pa[c]);
                }
                m0_raw[idx] = 0.0f;
            } else {
                for (int c = 0; c < 3; ++c) {
                    a0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pa[c]);
                    b0.data[idx * 3u + static_cast<std::size_t>(c)] = static_cast<float>(pb[c]);
                }
                m0_raw[idx] = hard_mask_b[idx];
            }

            const std::uint8_t ca0 = static_cast<std::uint8_t>(a0.data[idx * 3u + 0u]);
            const std::uint8_t ca1 = static_cast<std::uint8_t>(a0.data[idx * 3u + 1u]);
            const std::uint8_t ca2 = static_cast<std::uint8_t>(a0.data[idx * 3u + 2u]);
            const std::uint8_t cb0 = static_cast<std::uint8_t>(b0.data[idx * 3u + 0u]);
            const std::uint8_t cb1 = static_cast<std::uint8_t>(b0.data[idx * 3u + 1u]);
            const std::uint8_t cb2 = static_cast<std::uint8_t>(b0.data[idx * 3u + 2u]);
            if (is_tree_canopy_bgr(ca0, ca1, ca2) || is_tree_canopy_bgr(cb0, cb1, cb2)) {
                canopy[idx] = 1;
            }
        }
    }

    std::vector<PyrLevelF32> gp_a, gp_b, gp_m;
    gp_a.reserve(static_cast<std::size_t>(levels + 1));
    gp_b.reserve(static_cast<std::size_t>(levels + 1));
    gp_m.reserve(static_cast<std::size_t>(levels + 1));

    gp_a.push_back(std::move(a0));
    gp_b.push_back(std::move(b0));

    std::vector<float> m0_blur = detail::gaussian_blur_f32_reflect(m0_raw, fw, fh, 1.2);
    for (std::size_t idx = 0; idx < n; ++idx) {
        if (canopy[idx] != 0) m0_blur[idx] = hard_mask_b[idx];
        if (only_b[idx] != 0) m0_blur[idx] = 1.0f;
        else if (only_a[idx] != 0) m0_blur[idx] = 0.0f;
    }
    gp_m.push_back(PyrLevelF32{fw, fh, 1, std::move(m0_blur)});

    for (int lvl = 0; lvl < levels; ++lvl) {
        if (std::min(gp_a.back().w, gp_a.back().h) < 8) break;
        gp_a.push_back(pyr_down_f32(gp_a.back()));
        gp_b.push_back(pyr_down_f32(gp_b.back()));
        PyrLevelF32 md = pyr_down_f32(gp_m.back());
        md.data = detail::gaussian_blur_f32_reflect(md.data, md.w, md.h, 1.6);
        gp_m.push_back(std::move(md));
    }

    const int n_lvl = static_cast<int>(gp_a.size()) - 1;
    PyrLevelF32 cur{gp_a[static_cast<std::size_t>(n_lvl)].w,
                    gp_a[static_cast<std::size_t>(n_lvl)].h,
                    3,
                    std::vector<float>(gp_a[static_cast<std::size_t>(n_lvl)].data.size(), 0.0f)};
    {
        const auto& top_a = gp_a[static_cast<std::size_t>(n_lvl)];
        const auto& top_b = gp_b[static_cast<std::size_t>(n_lvl)];
        const auto& top_m = gp_m[static_cast<std::size_t>(n_lvl)];
        const std::size_t tn = static_cast<std::size_t>(cur.w * cur.h);
        for (std::size_t i = 0; i < tn; ++i) {
            const float wb = std::clamp(top_m.data[i], 0.0f, 1.0f);
            const float wa = 1.0f - wb;
            cur.data[i * 3u + 0u] = top_a.data[i * 3u + 0u] * wa + top_b.data[i * 3u + 0u] * wb;
            cur.data[i * 3u + 1u] = top_a.data[i * 3u + 1u] * wa + top_b.data[i * 3u + 1u] * wb;
            cur.data[i * 3u + 2u] = top_a.data[i * 3u + 2u] * wa + top_b.data[i * 3u + 2u] * wb;
        }
    }

    for (int lvl = n_lvl - 1; lvl >= 0; --lvl) {
        const auto& la = gp_a[static_cast<std::size_t>(lvl)];
        const auto& lb = gp_b[static_cast<std::size_t>(lvl)];
        const auto& lm = gp_m[static_cast<std::size_t>(lvl)];
        const PyrLevelF32 up_a = pyr_up_f32(gp_a[static_cast<std::size_t>(lvl + 1)], la.w, la.h);
        const PyrLevelF32 up_b = pyr_up_f32(gp_b[static_cast<std::size_t>(lvl + 1)], lb.w, lb.h);
        PyrLevelF32 up_cur = pyr_up_f32(cur, la.w, la.h);
        const std::size_t ln = static_cast<std::size_t>(la.w * la.h);
        for (std::size_t i = 0; i < ln; ++i) {
            const float wb = std::clamp(lm.data[i], 0.0f, 1.0f);
            const float wa = 1.0f - wb;
            for (int c = 0; c < 3; ++c) {
                const float lap_a = la.data[i * 3u + static_cast<std::size_t>(c)] -
                                    up_a.data[i * 3u + static_cast<std::size_t>(c)];
                const float lap_b = lb.data[i * 3u + static_cast<std::size_t>(c)] -
                                    up_b.data[i * 3u + static_cast<std::size_t>(c)];
                up_cur.data[i * 3u + static_cast<std::size_t>(c)] += lap_a * wa + lap_b * wb;
            }
        }
        cur = std::move(up_cur);
    }

    Image out(fw, fh, PixelFormat::BGR24, 0);
    for (int y = 0; y < fh; ++y) {
        const std::uint8_t* ra = aa_bgr.row(y);
        const std::uint8_t* rb = bb_bgr.row(y);
        std::uint8_t* drow = out.row(y);
        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(fw);
        for (int x = 0; x < fw; ++x) {
            const std::size_t idx = roff + static_cast<std::size_t>(x);
            std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 3u;
            if (only_b[idx] != 0) {
                const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * 3u;
                dp[0] = pb[0];
                dp[1] = pb[1];
                dp[2] = pb[2];
            } else if (only_a[idx] != 0) {
                const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * 3u;
                dp[0] = pa[0];
                dp[1] = pa[1];
                dp[2] = pa[2];
            } else {
                for (int c = 0; c < 3; ++c) {
                    dp[c] = static_cast<std::uint8_t>(
                        std::clamp(static_cast<int>(std::lround(cur.data[idx * 3u + static_cast<std::size_t>(c)])),
                                   0, 255));
                }
            }
        }
    }
    return out;
}

std::pair<Image, Image> join_strips_multiband(const std::vector<Image>& strips,
                                              const std::vector<int>& starts,
                                              const std::vector<std::pair<int, int>>& spans,
                                              const std::vector<Image>& strip_masks) {
    if (strips.empty()) return {};
    const int tile_w = strips[0].width();
    const int hh = strips[0].height();
    int max_start = starts[0];
    for (int st : starts) max_start = std::max(max_start, st);
    const int ww = std::max(tile_w, max_start + tile_w);

    Image canvas(ww, hh, PixelFormat::BGR24, 0);
    Image coverage(ww, hh, PixelFormat::Gray8, 0);

    {
        const int y1 = std::clamp(spans[0].first, 0, hh);
        const int y2 = std::clamp(spans[0].second, y1, hh);
        const int st0 = std::max(0, starts[0]);
        for (int y = y1; y < y2; ++y) {
            const std::uint8_t* srow = strips[0].row(y);
            const std::uint8_t* mrow = strip_masks[0].row(y);
            std::uint8_t* crow = canvas.row(y);
            std::uint8_t* vrow = coverage.row(y);
            for (int x = 0; x < tile_w && st0 + x < ww; ++x) {
                if (mrow[x] != 0) {
                    const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * 3u;
                    std::uint8_t* cp = crow + static_cast<std::size_t>(st0 + x) * 3u;
                    cp[0] = sp[0];
                    cp[1] = sp[1];
                    cp[2] = sp[2];
                    vrow[st0 + x] = mrow[x];
                }
            }
        }
    }

    int prev_max_right = starts[0] + tile_w;
    for (std::size_t i = 1; i < strips.size(); ++i) {
        const Image& b = strips[i];
        const Image& mb_img = strip_masks[i];
        const int start_a = starts[i - 1];
        const int start_b = starts[i];
        const int y1 = std::clamp(spans[i].first, 0, hh);
        const int y2 = std::clamp(spans[i].second, y1, hh);
        if (y1 >= y2) {
            prev_max_right = std::max(prev_max_right, start_b + tile_w);
            continue;
        }

        const int ov_left = std::max(start_b, start_a);
        const int ov_right = std::min(prev_max_right, start_b + tile_w);
        int common_y1 = hh, common_y2 = 0;
        if (ov_left < ov_right) {
            for (int y = y1; y < y2; ++y) {
                const std::uint8_t* vrow = coverage.row(y);
                const std::uint8_t* mrow = mb_img.row(y);
                bool has_both = false;
                for (int gx = ov_left; gx < ov_right; ++gx) {
                    if (vrow[gx] != 0 && mrow[gx - start_b] != 0) {
                        has_both = true;
                        break;
                    }
                }
                if (has_both) {
                    common_y1 = std::min(common_y1, y);
                    common_y2 = std::max(common_y2, y + 1);
                }
            }
        }
        if (common_y1 >= common_y2) {
            common_y1 = std::max(y1, std::clamp(spans[i - 1].first, 0, hh));
            common_y2 = std::min(y2, std::clamp(spans[i - 1].second, 0, hh));
        }

        const int ov_w = std::max(0, ov_right - ov_left);
        int s_left = std::max(start_b + 6, ov_left + ov_w / 5);
        int s_right = std::min(ov_right - 6, ov_right - ov_w / 5);
        if (s_left >= s_right) {
            s_left = ov_left;
            s_right = ov_right;
        }
        std::vector<float> seam(static_cast<std::size_t>(y2 - y1),
                                static_cast<float>(s_left + s_right) * 0.5f);

        if (s_left < s_right && common_y1 < common_y2) {
            const int sw = s_right - s_left;
            const int sh = common_y2 - common_y1;
            Image sa_clean(sw, sh, PixelFormat::BGR24, 0);
            Image sb_clean(sw, sh, PixelFormat::BGR24, 0);
            for (int y = 0; y < sh; ++y) {
                const std::uint8_t* carow = canvas.row(common_y1 + y);
                const std::uint8_t* varow = coverage.row(common_y1 + y);
                const std::uint8_t* brow = b.row(common_y1 + y);
                const std::uint8_t* vbrow = mb_img.row(common_y1 + y);
                std::uint8_t* darow = sa_clean.row(y);
                std::uint8_t* dbrow = sb_clean.row(y);
                for (int x = 0; x < sw; ++x) {
                    const int gx = s_left + x;
                    const int bx = gx - start_b;
                    const bool ca = (varow[gx] == 255);
                    const bool cb = (vbrow[bx] == 255);
                    const std::uint8_t* pa = carow + static_cast<std::size_t>(gx) * 3u;
                    const std::uint8_t* pb = brow + static_cast<std::size_t>(bx) * 3u;
                    std::uint8_t* da = darow + static_cast<std::size_t>(x) * 3u;
                    std::uint8_t* db = dbrow + static_cast<std::size_t>(x) * 3u;
                    if (ca && cb) {
                        da[0] = pa[0]; da[1] = pa[1]; da[2] = pa[2];
                        db[0] = pb[0]; db[1] = pb[1]; db[2] = pb[2];
                    } else if (!ca && cb) {
                        // 重罚单侧空洞，使 DP 接缝自动绕开前序 HUD/角色掩膜区！
                        da[0] = static_cast<std::uint8_t>(255 - pb[0]);
                        da[1] = static_cast<std::uint8_t>(255 - pb[1]);
                        da[2] = static_cast<std::uint8_t>(255 - pb[2]);
                        db[0] = pb[0]; db[1] = pb[1]; db[2] = pb[2];
                    } else if (ca && !cb) {
                        da[0] = pa[0]; da[1] = pa[1]; da[2] = pa[2];
                        db[0] = static_cast<std::uint8_t>(255 - pa[0]);
                        db[1] = static_cast<std::uint8_t>(255 - pa[1]);
                        db[2] = static_cast<std::uint8_t>(255 - pa[2]);
                    }
                }
            }
            const std::vector<float> local = find_dp_seam(sa_clean.view(), sb_clean.view());
            for (int y = 0; y < sh && static_cast<std::size_t>(y) < local.size(); ++y) {
                seam[static_cast<std::size_t>(common_y1 - y1 + y)] = static_cast<float>(s_left) + local[static_cast<std::size_t>(y)];
            }
        }

        // 备份重叠切片用于拉普拉斯多频段融合，同时写入硬接缝初值并填补空洞
        const int slice_h = y2 - y1;
        Image prev_canvas(tile_w, slice_h, PixelFormat::BGR24, 0);
        Image prev_cov(tile_w, slice_h, PixelFormat::Gray8, 0);
        for (int y = y1; y < y2; ++y) {
            std::uint8_t* crow = canvas.row(y);
            std::uint8_t* vrow = coverage.row(y);
            std::uint8_t* pcrow = prev_canvas.row(y - y1);
            std::uint8_t* pvrow = prev_cov.row(y - y1);
            const std::uint8_t* brow = b.row(y);
            const std::uint8_t* mbrow = mb_img.row(y);
            const float sy = seam[static_cast<std::size_t>(y - y1)];

            for (int x = 0; x < tile_w && start_b + x < ww; ++x) {
                const int gx = start_b + x;
                const std::uint8_t* cp = crow + static_cast<std::size_t>(gx) * 3u;
                pcrow[x * 3 + 0] = cp[0];
                pcrow[x * 3 + 1] = cp[1];
                pcrow[x * 3 + 2] = cp[2];
                pvrow[x] = vrow[gx];

                const std::uint8_t va_px = vrow[gx];
                const std::uint8_t vb_px = mbrow[x];
                if (vb_px == 255 && (va_px != 255 || static_cast<float>(gx) >= sy)) {
                    const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * 3u;
                    crow[gx * 3 + 0] = bp[0];
                    crow[gx * 3 + 1] = bp[1];
                    crow[gx * 3 + 2] = bp[2];
                    vrow[gx] = 255;
                } else if (vb_px == 128 && va_px == 0) {
                    // 无干净替补瓦片时保留原像素并记为 128，绝不将静止角色或误检静态地物挖成黑洞。
                    const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * 3u;
                    crow[gx * 3 + 0] = bp[0];
                    crow[gx * 3 + 1] = bp[1];
                    crow[gx * 3 + 2] = bp[2];
                    vrow[gx] = 128;
                }
            }
        }

        const int radius = std::min(130, std::max(6, ov_w / 2 - 3));
        if (radius >= 6 && ov_left < ov_right && common_y1 < common_y2) {
            float min_s = seam[static_cast<std::size_t>(common_y1 - y1)];
            float max_s = min_s;
            for (int y = common_y1; y < common_y2; ++y) {
                const float sv = seam[static_cast<std::size_t>(y - y1)];
                min_s = std::min(min_s, sv);
                max_s = std::max(max_s, sv);
            }
            const int lo_x = std::max(ov_left, static_cast<int>(std::floor(min_s)) - radius);
            const int hi_x = std::min(ov_right, static_cast<int>(std::ceil(max_s)) + radius + 1);
            const int fw = hi_x - lo_x;
            const int fh = common_y2 - common_y1;

            if (fw >= 10 && fh >= 8) {
                Image aa_roi = prev_canvas.crop({lo_x - start_b, common_y1 - y1, fw, fh});
                Image bb_roi = b.crop({lo_x - start_b, common_y1, fw, fh});
                const std::size_t rn = static_cast<std::size_t>(fw) * static_cast<std::size_t>(fh);
                std::vector<std::uint8_t> va(rn, 0), vb(rn, 0);
                std::vector<float> hard_b(rn, 0.0f);

                for (int y = 0; y < fh; ++y) {
                    const std::uint8_t* pvr = prev_cov.row(common_y1 - y1 + y);
                    const std::uint8_t* mbr = mb_img.row(common_y1 + y);
                    const float sv = seam[static_cast<std::size_t>(common_y1 - y1 + y)];
                    const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(fw);
                    for (int x = 0; x < fw; ++x) {
                        const int gx = lo_x + x;
                        const int bx = gx - start_b;
                        va[roff + static_cast<std::size_t>(x)] = (pvr[bx] == 255) ? 255 : 0;
                        vb[roff + static_cast<std::size_t>(x)] = (mbr[bx] == 255) ? 255 : 0;
                        hard_b[roff + static_cast<std::size_t>(x)] = (static_cast<float>(gx) >= sv) ? 1.0f : 0.0f;
                    }
                }

                const Image blended = multiband_blend_roi(aa_roi.view(), bb_roi.view(), hard_b, va, vb, 4);
                if (!blended.empty()) {
                    for (int y = 0; y < fh; ++y) {
                        std::uint8_t* crow = canvas.row(common_y1 + y);
                        const std::uint8_t* blr = blended.row(y);
                        const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(fw);
                        for (int x = 0; x < fw; ++x) {
                            if (va[roff + static_cast<std::size_t>(x)] != 0 ||
                                vb[roff + static_cast<std::size_t>(x)] != 0) {
                                const int gx = lo_x + x;
                                crow[gx * 3 + 0] = blr[x * 3 + 0];
                                crow[gx * 3 + 1] = blr[x * 3 + 1];
                                crow[gx * 3 + 2] = blr[x * 3 + 2];
                            }
                        }
                    }
                }
            }
        }
        prev_max_right = std::max(prev_max_right, start_b + tile_w);
    }
    return {std::move(canvas), std::move(coverage)};
}

Image transpose_bgr(const ImageView& src) {
    const int w = src.width(), h = src.height();
    Image dst(h, w, PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * 3u;
            std::uint8_t* dp = dst.row(x) + static_cast<std::size_t>(y) * 3u;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return dst;
}

Image transpose_gray8(const ImageView& src) {
    const int w = src.width(), h = src.height();
    Image dst(h, w, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        for (int x = 0; x < w; ++x) {
            dst.row(x)[y] = srow[x];
        }
    }
    return dst;
}

} // namespace

// 两趟多频段 DP 接缝条带合成（先按行从左到右合成水平条带，精确保留行内各瓦片 dy 微偏移，再转置从上到下合成整张全景图）。
std::pair<Image, Image> composite_rows_multiband(const std::vector<PreparedFlatTile>& prep,
                                                 const std::vector<Vec2d>& pos,
                                                 const std::vector<std::vector<int>>& active_rows,
                                                 const std::vector<float>& gain_field,
                                                 int tw,
                                                 int th,
                                                 int canvas_w,
                                                 int canvas_h) {
    struct RowBuildSpec {
        std::vector<int> ordered;
        int min_oy = 0;
        int max_oy = 0;
    };
    std::vector<RowBuildSpec> row_specs;
    row_specs.reserve(active_rows.size());
    int max_row_dy_span = 0;

    for (const auto& r_ids : active_rows) {
        if (r_ids.empty()) continue;
        RowBuildSpec spec{};
        spec.ordered = r_ids;
        std::sort(spec.ordered.begin(), spec.ordered.end(), [&](int a, int b) {
            return pos[static_cast<std::size_t>(a)].x < pos[static_cast<std::size_t>(b)].x;
        });
        int min_y = static_cast<int>(std::lround(pos[static_cast<std::size_t>(spec.ordered[0])].y));
        int max_y = min_y;
        for (int idx : spec.ordered) {
            const int oy = static_cast<int>(std::lround(pos[static_cast<std::size_t>(idx)].y));
            min_y = std::min(min_y, oy);
            max_y = std::max(max_y, oy);
        }
        spec.min_oy = min_y;
        spec.max_oy = max_y;
        max_row_dy_span = std::max(max_row_dy_span, max_y - min_y);
        row_specs.push_back(std::move(spec));
    }
    std::sort(row_specs.begin(), row_specs.end(),
              [](const RowBuildSpec& a, const RowBuildSpec& b) { return a.min_oy < b.min_oy; });

    const int row_buf_h = th + max_row_dy_span;
    std::vector<Image> v_strips;
    std::vector<Image> v_masks;
    std::vector<int> v_starts;
    std::vector<std::pair<int, int>> v_spans;
    v_strips.reserve(row_specs.size());
    v_masks.reserve(row_specs.size());
    v_starts.reserve(row_specs.size());
    v_spans.reserve(row_specs.size());

    for (const auto& rs : row_specs) {
        const int left = std::max(0, static_cast<int>(std::lround(pos[static_cast<std::size_t>(rs.ordered.front())].x)));
        std::vector<Image> r_tiles;
        std::vector<Image> r_masks;
        std::vector<int> r_starts;
        std::vector<std::pair<int, int>> r_spans;
        r_tiles.reserve(rs.ordered.size());
        r_masks.reserve(rs.ordered.size());
        r_starts.reserve(rs.ordered.size());
        r_spans.reserve(rs.ordered.size());

        for (int idx : rs.ordered) {
            const auto& tile = prep[static_cast<std::size_t>(idx)];
            const int ox = std::max(0, static_cast<int>(std::lround(pos[static_cast<std::size_t>(idx)].x)));
            const int oy = static_cast<int>(std::lround(pos[static_cast<std::size_t>(idx)].y));
            const int dy_loc = std::clamp(oy - rs.min_oy, 0, max_row_dy_span);

            const Image gained = gain_field.empty()
                                     ? tile.bgr
                                     : apply_scalar_gain_bgr(tile.bgr.view(), gain_field);
            Image padded_t(tw, row_buf_h, PixelFormat::BGR24, 0);
            Image padded_m(tw, row_buf_h, PixelFormat::Gray8, 0);
            for (int y = 0; y < th; ++y) {
                std::copy_n(gained.row(y), static_cast<std::size_t>(tw * 3), padded_t.row(dy_loc + y));
                std::copy_n(tile.compose_valid.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(tw),
                            static_cast<std::size_t>(tw), padded_m.row(dy_loc + y));
            }
            r_tiles.push_back(std::move(padded_t));
            r_masks.push_back(std::move(padded_m));
            r_starts.push_back(std::max(0, ox - left));
            r_spans.emplace_back(dy_loc, dy_loc + th);
        }

        auto [h_strip, h_cov] = join_strips_multiband(r_tiles, r_starts, r_spans, r_masks);
        const Image h_strip_t = transpose_bgr(h_strip.view());
        const Image h_cov_t = transpose_gray8(h_cov.view());
        const int copy_len = std::min(h_strip_t.height(), std::max(0, canvas_w - left));

        Image v_pad(row_buf_h, canvas_w, PixelFormat::BGR24, 0);
        Image vm_pad(row_buf_h, canvas_w, PixelFormat::Gray8, 0);
        for (int y = 0; y < copy_len; ++y) {
            std::copy_n(h_strip_t.row(y), static_cast<std::size_t>(row_buf_h * 3), v_pad.row(left + y));
            std::copy_n(h_cov_t.row(y), static_cast<std::size_t>(row_buf_h), vm_pad.row(left + y));
        }
        v_strips.push_back(std::move(v_pad));
        v_masks.push_back(std::move(vm_pad));
        v_starts.push_back(std::max(0, rs.min_oy));
        v_spans.emplace_back(left, left + copy_len);
    }

    if (v_strips.size() == 1u) {
        Image full_bgr = transpose_bgr(v_strips[0].view());
        Image full_cov = transpose_gray8(v_masks[0].view());
        const int cw = std::min(canvas_w, full_bgr.width());
        const int ch = std::min(canvas_h, full_bgr.height());
        return {full_bgr.crop({0, 0, cw, ch}), full_cov.crop({0, 0, cw, ch})};
    }

    auto [v_canvas_t, v_cov_t] = join_strips_multiband(v_strips, v_starts, v_spans, v_masks);
    Image full_bgr = transpose_bgr(v_canvas_t.view());
    Image full_cov = transpose_gray8(v_cov_t.view());
    if (full_bgr.width() == canvas_w && full_bgr.height() == canvas_h) {
        return {std::move(full_bgr), std::move(full_cov)};
    }
    Image out_bgr(canvas_w, canvas_h, PixelFormat::BGR24, 0);
    Image out_cov(canvas_w, canvas_h, PixelFormat::Gray8, 0);
    const int copy_w = std::min(canvas_w, full_bgr.width());
    const int copy_h = std::min(canvas_h, full_bgr.height());
    for (int y = 0; y < copy_h; ++y) {
        std::copy_n(full_bgr.row(y), static_cast<std::size_t>(copy_w * 3), out_bgr.row(y));
        std::copy_n(full_cov.row(y), static_cast<std::size_t>(copy_w), out_cov.row(y));
    }
    return {std::move(out_bgr), std::move(out_cov)};
}

} // namespace petit::nav::flat_grid_detail
