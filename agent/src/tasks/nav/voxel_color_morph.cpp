// 体素地图检测底层图像原语：色彩场构建、局部 LAB 中值背景、二值形态学、8-连通域、实心度、L2 距离变换与盒式滤波。
#include "voxel_detector_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::nav::voxel_detail {

namespace {

constexpr float kDtInf = 1e20f;

} // namespace

static inline std::uint8_t clamp_u8_double(double v) {
    if (!std::isfinite(v) || v <= 0.0) {
        return 0;
    }
    if (v >= 255.0) {
        return 255;
    }
    return static_cast<std::uint8_t>(std::lround(v));
}

// 线性插值百分位数（与 numpy.percentile 一致），O(N) 原地计算。
double percentile_inplace(std::vector<float>& vals, double q) {
    if (vals.empty()) {
        return 0.0;
    }
    if (vals.size() == 1u) {
        return static_cast<double>(vals[0]);
    }
    const double clamped_q = std::clamp(q, 0.0, 100.0);
    const double pos = (clamped_q / 100.0) * static_cast<double>(vals.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(lo), vals.end());
    const double v_lo = static_cast<double>(vals[lo]);
    if (hi == lo) {
        return v_lo;
    }
    const auto it_hi = std::min_element(vals.begin() + static_cast<std::ptrdiff_t>(lo + 1u), vals.end());
    const double v_hi = static_cast<double>(*it_hi);
    return v_lo + (pos - static_cast<double>(lo)) * (v_hi - v_lo);
}

double median_inplace(std::vector<float>& vals) {
    return percentile_inplace(vals, 50.0);
}

std::string format_id(const char* prefix, int index) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%s_%04d", prefix, index);
    return std::string(buf);
}

ColorField compute_color_field(const ImageView& bgr) {
    ColorField f{};
    f.w = bgr.width();
    f.h = bgr.height();
    const std::size_t n = static_cast<std::size_t>(f.w) * static_cast<std::size_t>(f.h);
    f.l_cie.resize(n);
    f.a_cie.resize(n);
    f.b_cie.resize(n);
    f.l_u8.resize(n);
    f.a_u8.resize(n);
    f.b_u8.resize(n);
    f.h_u8.resize(n);
    f.s_u8.resize(n);
    f.v_u8.resize(n);
    f.valid.resize(n);

    for (int y = 0; y < f.h; ++y) {
        const std::uint8_t* row = bgr.row(y);
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(f.w);
        for (int x = 0; x < f.w; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * 3u;
            const auto idx = off + static_cast<std::size_t>(x);
            const std::uint8_t max_rgb = std::max({p[0], p[1], p[2]});
            const bool is_valid = (max_rgb > 4u);
            f.valid[idx] = is_valid ? 1u : 0u;
            if (!is_valid) {
                f.has_invalid = true;
            }

            double dl = 0.0, da = 0.0, db = 0.0;
            bgr_to_lab_pixel(p[0], p[1], p[2], dl, da, db);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);

            f.l_cie[idx] = static_cast<float>(dl);
            f.a_cie[idx] = static_cast<float>(da);
            f.b_cie[idx] = static_cast<float>(db);
            // OpenCV 8-bit LAB 映射：L_u8 = L*255/100, A_u8 = a+128, B_u8 = b+128。
            f.l_u8[idx] = clamp_u8_double(dl * 2.55);
            f.a_u8[idx] = clamp_u8_double(da + 128.0);
            f.b_u8[idx] = clamp_u8_double(db + 128.0);
            f.h_u8[idx] = hh;
            f.s_u8[idx] = ss;
            f.v_u8[idx] = vv;
        }
    }
    return f;
}

// 256-bin 滑动直方图 3 通道中值滤波（与 cv2.medianBlur(small, k) 等价，抗四季草色/雪地/暗角）。
static Image median_blur_u8_3ch(const ImageView& src, int ksize) {
    const int w = src.width();
    const int h = src.height();
    int k = std::max(3, ksize);
    if ((k & 1) == 0) {
        --k;
    }
    const int r = k / 2;
    const int target = (k * k) / 2 + 1;
    Image dst(w, h, 3, 0);

    for (int ch = 0; ch < 3; ++ch) {
        for (int y = 0; y < h; ++y) {
            std::array<int, 256> hist{};
            for (int dy = -r; dy <= r; ++dy) {
                const int sy = std::clamp(y + dy, 0, h - 1);
                const std::uint8_t* srow = src.row(sy);
                for (int dx = -r; dx <= r; ++dx) {
                    const int sx = std::clamp(dx, 0, w - 1);
                    ++hist[srow[sx * 3 + ch]];
                }
            }
            auto pick_median = [&]() -> std::uint8_t {
                int acc = 0;
                for (int b = 0; b < 256; ++b) {
                    acc += hist[static_cast<std::size_t>(b)];
                    if (acc >= target) {
                        return static_cast<std::uint8_t>(b);
                    }
                }
                return 255;
            };
            dst.row(y)[ch] = pick_median();
            for (int x = 1; x < w; ++x) {
                const int rem_x = std::clamp(x - 1 - r, 0, w - 1);
                const int add_x = std::clamp(x + r, 0, w - 1);
                if (rem_x != add_x) {
                    for (int dy = -r; dy <= r; ++dy) {
                        const int sy = std::clamp(y + dy, 0, h - 1);
                        const std::uint8_t* srow = src.row(sy);
                        --hist[srow[rem_x * 3 + ch]];
                        ++hist[srow[add_x * 3 + ch]];
                    }
                }
                dst.row(y)[x * 3 + ch] = pick_median();
            }
        }
    }
    return dst;
}

void estimate_local_bg_lab_u8(const ColorField& f,
                              double canopy_px,
                              std::vector<float>& bg_l,
                              std::vector<float>& bg_a,
                              std::vector<float>& bg_b) {
    const int w = f.w;
    const int h = f.h;
    Image lab_img(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* dr = lab_img.row(y);
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            dr[x * 3 + 0] = f.l_u8[idx];
            dr[x * 3 + 1] = f.a_u8[idx];
            dr[x * 3 + 2] = f.b_u8[idx];
        }
    }

    const int min_dim = std::min(w, h);
    const int ds = (min_dim >= 160) ? 4 : ((min_dim >= 80) ? 2 : 1);
    const int sw = std::max(8, w / ds);
    const int sh = std::max(8, h / ds);
    const Image small = (ds > 1) ? resize(lab_img.view(), sw, sh, InterpMode::Area) : lab_img;
    int k = std::max(5, static_cast<int>(std::lround((canopy_px * 3.4) / static_cast<double>(ds))) | 1);
    const int k_cap = std::max(5, (std::min(sw, sh) / 2) * 2 - 1);
    k = std::min(k, k_cap);
    if ((k & 1) == 0) {
        k = std::max(3, k - 1);
    }
    const Image bg_small = median_blur_u8_3ch(small.view(), k);
    const Image bg_full = (ds > 1) ? resize(bg_small.view(), w, h, InterpMode::Bilinear) : bg_small;

    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    bg_l.resize(n);
    bg_a.resize(n);
    bg_b.resize(n);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = bg_full.row(y);
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            bg_l[idx] = static_cast<float>(sr[x * 3 + 0]);
            bg_a[idx] = static_cast<float>(sr[x * 3 + 1]);
            bg_b[idx] = static_cast<float>(sr[x * 3 + 2]);
        }
    }
}

// O(W*H) 可分离矩形二值膨胀/腐蚀（输入输出均为 0/1 扁平字节数组）。
static std::vector<std::uint8_t> rect_morph_u8(const std::vector<std::uint8_t>& src,
                                        int w,
                                        int h,
                                        int ksize,
                                        bool is_dilate) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || src.size() < n) {
        return {};
    }
    const int k = std::max(1, ksize);
    if (k == 1) {
        return src;
    }
    const int r_lo = k / 2;
    const int r_hi = k - 1 - r_lo;

    std::vector<std::uint8_t> tmp(n, 0);
    std::vector<int> prefix(static_cast<std::size_t>(w + 1), 0);
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        prefix[0] = 0;
        for (int x = 0; x < w; ++x) {
            prefix[static_cast<std::size_t>(x + 1)] =
                prefix[static_cast<std::size_t>(x)] + (src[off + static_cast<std::size_t>(x)] != 0 ? 1 : 0);
        }
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - r_lo);
            const int x1 = std::min(w - 1, x + r_hi);
            const int cnt = prefix[static_cast<std::size_t>(x1 + 1)] - prefix[static_cast<std::size_t>(x0)];
            tmp[off + static_cast<std::size_t>(x)] =
                is_dilate ? (cnt > 0 ? 1u : 0u) : (cnt == (x1 - x0 + 1) ? 1u : 0u);
        }
    }

    std::vector<std::uint8_t> out(n, 0);
    std::vector<int> vprefix(static_cast<std::size_t>(h + 1), 0);
    for (int x = 0; x < w; ++x) {
        vprefix[0] = 0;
        for (int y = 0; y < h; ++y) {
            vprefix[static_cast<std::size_t>(y + 1)] =
                vprefix[static_cast<std::size_t>(y)] +
                (tmp[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] != 0 ? 1 : 0);
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - r_lo);
            const int y1 = std::min(h - 1, y + r_hi);
            const int cnt = vprefix[static_cast<std::size_t>(y1 + 1)] - vprefix[static_cast<std::size_t>(y0)];
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                is_dilate ? (cnt > 0 ? 1u : 0u) : (cnt == (y1 - y0 + 1) ? 1u : 0u);
        }
    }
    return out;
}

std::vector<std::uint8_t> dilate_rect_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize) {
    return rect_morph_u8(src, w, h, ksize, true);
}

// 受限 3x3 矩形膨胀测地生长（按门控掩膜的非零/零像素约束逐轮扩展，无新增时提前停止）。
void geodesic_dilate_u8(std::vector<std::uint8_t>& mask,
                        const std::vector<std::uint8_t>& gate,
                        int w,
                        int h,
                        int max_steps,
                        MorphGate match) {
    const std::size_t n = mask.size();
    for (int step = 0; step < max_steps; ++step) {
        const std::vector<std::uint8_t> dil = dilate_rect_u8(mask, w, h, 3);
        bool changed = false;
        for (std::size_t i = 0; i < n; ++i) {
            const bool allowed = (match == MorphGate::NonZero) ? (gate[i] != 0) : (gate[i] == 0);
            if (mask[i] == 0 && dil[i] != 0 && allowed) {
                mask[i] = 1;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }
}

static std::vector<std::uint8_t> erode_rect_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize) {
    return rect_morph_u8(src, w, h, ksize, false);
}

std::vector<std::uint8_t> morph_open_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize) {
    return dilate_rect_u8(erode_rect_u8(src, w, h, ksize), w, h, ksize);
}

std::vector<std::uint8_t> morph_close_u8(const std::vector<std::uint8_t>& src, int w, int h, int ksize) {
    return erode_rect_u8(dilate_rect_u8(src, w, h, ksize), w, h, ksize);
}

// 严格越界置 0 的椭圆/矩形腐蚀（用于小尺寸单树冠 ROI 内缩）。
std::vector<std::uint8_t> erode_shape_strict_u8(const std::vector<std::uint8_t>& src,
                                                int w,
                                                int h,
                                                int ksize,
                                                bool ellipse) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> out(n, 0);
    const int r = std::max(1, ksize / 2);
    const double r2 = static_cast<double>(r * r);
    std::vector<std::pair<int, int>> offsets;
    for (int dy = -r; dy <= r; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            if (!ellipse || (static_cast<double>(dx * dx + dy * dy) / r2 <= 1.0 + 1e-9)) {
                offsets.emplace_back(dx, dy);
            }
        }
    }
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (src[off + static_cast<std::size_t>(x)] == 0) {
                continue;
            }
            bool ok = true;
            for (const auto& [ox, oy] : offsets) {
                const int nx = x + ox;
                const int ny = y + oy;
                if (nx < 0 || ny < 0 || nx >= w || ny >= h ||
                    src[static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) + static_cast<std::size_t>(nx)] == 0) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                out[off + static_cast<std::size_t>(x)] = 1;
            }
        }
    }
    return out;
}

LabeledCC connected_components_8(const std::vector<std::uint8_t>& mask, int w, int h) {
    LabeledCC out{};
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out.labels.assign(n, 0);
    if (w <= 0 || h <= 0 || mask.size() < n) {
        return out;
    }

    std::vector<Point> q;
    q.reserve(256);
    static constexpr int kDx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    static constexpr int kDy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
    int next_id = 0;

    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const auto idx = off + static_cast<std::size_t>(x);
            if (mask[idx] == 0 || out.labels[idx] != 0) {
                continue;
            }
            const int cid = ++next_id;
            out.labels[idx] = cid;
            q.clear();
            q.push_back({x, y});
            int min_x = x, max_x = x, min_y = y, max_y = y;
            double sum_x = 0.0, sum_y = 0.0;

            for (std::size_t head = 0; head < q.size(); ++head) {
                const Point p = q[head];
                min_x = std::min(min_x, p.x);
                max_x = std::max(max_x, p.x);
                min_y = std::min(min_y, p.y);
                max_y = std::max(max_y, p.y);
                sum_x += static_cast<double>(p.x);
                sum_y += static_cast<double>(p.y);
                for (int d = 0; d < 8; ++d) {
                    const int nx = p.x + kDx[d];
                    const int ny = p.y + kDy[d];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue;
                    const auto nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                      static_cast<std::size_t>(nx);
                    if (mask[nidx] != 0 && out.labels[nidx] == 0) {
                        out.labels[nidx] = cid;
                        q.push_back({nx, ny});
                    }
                }
            }
            const int area = static_cast<int>(q.size());
            out.stats.push_back({min_x, min_y, max_x - min_x + 1, max_y - min_y + 1, area,
                                 sum_x / static_cast<double>(area), sum_y / static_cast<double>(area)});
        }
    }
    return out;
}

// 填充外轮廓内部空洞（从四边背景 4 邻域泛洪，防止蓝/紫/红果在叶色掩膜内被抠洞丢失）。
std::vector<std::uint8_t> fill_external_holes(const std::vector<std::uint8_t>& mask, int w, int h) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || mask.size() < n) {
        return {};
    }
    std::vector<std::uint8_t> ext_bg(n, 0);
    std::vector<Point> q;
    q.reserve(static_cast<std::size_t>(2 * (w + h)));

    auto try_push = [&](int x, int y) {
        const auto idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
        if (mask[idx] == 0 && ext_bg[idx] == 0) {
            ext_bg[idx] = 1;
            q.push_back({x, y});
        }
    };
    for (int x = 0; x < w; ++x) {
        try_push(x, 0);
        try_push(x, h - 1);
    }
    for (int y = 1; y < h - 1; ++y) {
        try_push(0, y);
        try_push(w - 1, y);
    }
    static constexpr int kDx4[4] = {1, -1, 0, 0};
    static constexpr int kDy4[4] = {0, 0, 1, -1};
    for (std::size_t head = 0; head < q.size(); ++head) {
        const Point p = q[head];
        for (int d = 0; d < 4; ++d) {
            const int nx = p.x + kDx4[d];
            const int ny = p.y + kDy4[d];
            if (nx >= 0 && ny >= 0 && nx < w && ny < h) {
                try_push(nx, ny);
            }
        }
    }
    std::vector<std::uint8_t> filled(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        filled[i] = (ext_bg[i] == 0) ? 1u : 0u;
    }
    return filled;
}

// 最大连通域实心度（像素面积 / 单位像元角点凸包面积），精确对齐 cv2.contourArea / convexHull。
double contour_solidity(const std::vector<std::uint8_t>& mask, int w, int h) {
    if (w <= 0 || h <= 0) {
        return 0.0;
    }
    const LabeledCC cc = connected_components_8(mask, w, h);
    if (cc.stats.empty()) {
        return 0.0;
    }
    int best_id = 1;
    int best_area = cc.stats[0].area;
    for (std::size_t i = 1; i < cc.stats.size(); ++i) {
        if (cc.stats[i].area > best_area) {
            best_area = cc.stats[i].area;
            best_id = static_cast<int>(i + 1u);
        }
    }
    if (best_area <= 0) {
        return 0.0;
    }

    struct Pt2i {
        int x = 0;
        int y = 0;
        bool operator<(const Pt2i& o) const { return (x != o.x) ? (x < o.x) : (y < o.y); }
        bool operator==(const Pt2i& o) const { return x == o.x && y == o.y; }
    };
    std::vector<Pt2i> pts;
    pts.reserve(static_cast<std::size_t>(h) * 4u);
    for (int y = 0; y < h; ++y) {
        int lx = w, rx = -1;
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (cc.labels[off + static_cast<std::size_t>(x)] == best_id) {
                lx = std::min(lx, x);
                rx = std::max(rx, x);
            }
        }
        if (rx >= lx) {
            pts.push_back({lx, y});
            pts.push_back({lx, y + 1});
            pts.push_back({rx + 1, y});
            pts.push_back({rx + 1, y + 1});
        }
    }
    std::sort(pts.begin(), pts.end());
    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
    if (pts.size() < 3u) {
        return 0.0;
    }

    auto cross = [](const Pt2i& o, const Pt2i& a, const Pt2i& b) -> std::int64_t {
        return static_cast<std::int64_t>(a.x - o.x) * static_cast<std::int64_t>(b.y - o.y) -
               static_cast<std::int64_t>(a.y - o.y) * static_cast<std::int64_t>(b.x - o.x);
    };
    std::vector<Pt2i> hull;
    hull.reserve(pts.size() * 2u);
    for (const auto& p : pts) {
        while (hull.size() >= 2u && cross(hull[hull.size() - 2u], hull.back(), p) <= 0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    const std::size_t lower_sz = hull.size();
    for (std::size_t i = pts.size(); i-- > 0;) {
        const auto& p = pts[i];
        while (hull.size() > lower_sz && cross(hull[hull.size() - 2u], hull.back(), p) <= 0) {
            hull.pop_back();
        }
        hull.push_back(p);
    }
    if (hull.size() < 4u) {
        return 0.0;
    }
    hull.pop_back();

    std::int64_t area2 = 0;
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const auto& a = hull[i];
        const auto& b = hull[(i + 1u) % hull.size()];
        area2 += static_cast<std::int64_t>(a.x) * static_cast<std::int64_t>(b.y) -
                 static_cast<std::int64_t>(b.x) * static_cast<std::int64_t>(a.y);
    }
    const double hull_area = 0.5 * static_cast<double>(std::abs(area2));
    return (hull_area > 1.0) ? std::min(1.0, static_cast<double>(best_area) / hull_area) : 0.0;
}

// Felzenszwalb & Huttenlocher (2012) 精确 2D L2 欧氏距离变换，两遍扫描 O(W*H)。
static void dt_1d_squared(const float* f, int n, float* d, std::vector<int>& v, std::vector<float>& z) {
    int first = 0;
    while (first < n && f[first] >= kDtInf * 0.5f) {
        ++first;
    }
    if (first >= n) {
        for (int q = 0; q < n; ++q) {
            d[q] = kDtInf;
        }
        return;
    }
    int k = 0;
    v[0] = first;
    z[0] = -kDtInf;
    z[1] = kDtInf;
    for (int q = first + 1; q < n; ++q) {
        if (f[q] >= kDtInf * 0.5f) {
            continue;
        }
        while (true) {
            const int r = v[static_cast<std::size_t>(k)];
            const float s = ((f[q] + static_cast<float>(q) * static_cast<float>(q)) -
                             (f[r] + static_cast<float>(r) * static_cast<float>(r))) /
                            static_cast<float>(2 * (q - r));
            if (s <= z[static_cast<std::size_t>(k)]) {
                --k;
                if (k < 0) {
                    k = 0;
                    v[0] = q;
                    z[0] = -kDtInf;
                    z[1] = kDtInf;
                    break;
                }
            } else {
                ++k;
                v[static_cast<std::size_t>(k)] = q;
                z[static_cast<std::size_t>(k)] = s;
                z[static_cast<std::size_t>(k + 1)] = kDtInf;
                break;
            }
        }
    }
    int cur = 0;
    for (int q = 0; q < n; ++q) {
        while (z[static_cast<std::size_t>(cur + 1)] < static_cast<float>(q)) {
            ++cur;
        }
        const int r = v[static_cast<std::size_t>(cur)];
        const float diff = static_cast<float>(q - r);
        d[q] = diff * diff + f[r];
    }
}

std::vector<float> distance_transform_l2(const std::vector<std::uint8_t>& mask, int w, int h) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> out(n, 0.0f);
    if (w <= 0 || h <= 0 || mask.size() < n) {
        return out;
    }
    std::vector<float> col_dt(n, kDtInf);
    const int max_dim = std::max(w, h);
    std::vector<float> line_in(static_cast<std::size_t>(max_dim), kDtInf);
    std::vector<float> line_out(static_cast<std::size_t>(max_dim), kDtInf);
    std::vector<int> v(static_cast<std::size_t>(max_dim + 1), 0);
    std::vector<float> z(static_cast<std::size_t>(max_dim + 2), 0.0f);

    // Pass 1: 沿列计算 1D 平方距离。
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) {
            const auto idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
            line_in[static_cast<std::size_t>(y)] = (mask[idx] != 0) ? kDtInf : 0.0f;
        }
        dt_1d_squared(line_in.data(), h, line_out.data(), v, z);
        for (int y = 0; y < h; ++y) {
            col_dt[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                line_out[static_cast<std::size_t>(y)];
        }
    }

    // Pass 2: 沿行计算 2D 欧氏距离。
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        dt_1d_squared(col_dt.data() + off, w, line_out.data(), v, z);
        for (int x = 0; x < w; ++x) {
            const float d2 = line_out[static_cast<std::size_t>(x)];
            out[off + static_cast<std::size_t>(x)] = (d2 >= kDtInf * 0.5f) ? kDtInf : std::sqrt(std::max(0.0f, d2));
        }
    }
    return out;
}

std::vector<float> box_blur_h(const std::vector<float>& src, int w, int h, int ksize) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || ksize <= 1) {
        return src;
    }
    std::vector<float> out(n, 0.0f);
    const int r_lo = ksize / 2;
    const int r_hi = ksize - 1 - r_lo;
    std::vector<double> pref(static_cast<std::size_t>(w + 1), 0.0);
    for (int y = 0; y < h; ++y) {
        const auto off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        pref[0] = 0.0;
        for (int x = 0; x < w; ++x) {
            pref[static_cast<std::size_t>(x + 1)] = pref[static_cast<std::size_t>(x)] + src[off + static_cast<std::size_t>(x)];
        }
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - r_lo);
            const int x1 = std::min(w - 1, x + r_hi);
            out[off + static_cast<std::size_t>(x)] =
                static_cast<float>((pref[static_cast<std::size_t>(x1 + 1)] - pref[static_cast<std::size_t>(x0)]) /
                                   static_cast<double>(x1 - x0 + 1));
        }
    }
    return out;
}

std::vector<float> box_blur_v(const std::vector<float>& src, int w, int h, int ksize) {
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || ksize <= 1) {
        return src;
    }
    std::vector<float> out(n, 0.0f);
    const int r_lo = ksize / 2;
    const int r_hi = ksize - 1 - r_lo;
    std::vector<double> pref(static_cast<std::size_t>(h + 1), 0.0);
    for (int x = 0; x < w; ++x) {
        pref[0] = 0.0;
        for (int y = 0; y < h; ++y) {
            pref[static_cast<std::size_t>(y + 1)] =
                pref[static_cast<std::size_t>(y)] +
                src[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
        }
        for (int y = 0; y < h; ++y) {
            const int y0 = std::max(0, y - r_lo);
            const int y1 = std::min(h - 1, y + r_hi);
            out[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)] =
                static_cast<float>((pref[static_cast<std::size_t>(y1 + 1)] - pref[static_cast<std::size_t>(y0)]) /
                                   static_cast<double>(y1 - y0 + 1));
        }
    }
    return out;
}

} // namespace petit::nav::voxel_detail
