#include "petit/flower_vision.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"

namespace petit {

namespace {

struct NpyArray {
    std::string descr;
    std::vector<std::size_t> shape;
    std::vector<std::uint8_t> raw;

    std::size_t total_elements() const {
        if (shape.empty()) return 0;
        std::size_t n = 1;
        for (std::size_t d : shape) {
            if (d == 0) return 0;
            if (n > std::numeric_limits<std::size_t>::max() / d) return 0;
            n *= d;
        }
        return n;
    }
};

std::optional<NpyArray> load_npy_file(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return std::nullopt;
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
    if (bytes.size() < 10) return std::nullopt;
    if (bytes[0] != 0x93 || bytes[1] != 'N' || bytes[2] != 'U' ||
        bytes[3] != 'M' || bytes[4] != 'P' || bytes[5] != 'Y') {
        return std::nullopt;
    }
    const std::uint8_t major = bytes[6];
    std::size_t header_len = 0;
    std::size_t header_offset = 0;
    if (major == 1) {
        header_len = static_cast<std::size_t>(bytes[8]) |
                     (static_cast<std::size_t>(bytes[9]) << 8);
        header_offset = 10;
    } else if (major == 2 || major == 3) {
        if (bytes.size() < 12) return std::nullopt;
        header_len = static_cast<std::size_t>(bytes[8]) |
                     (static_cast<std::size_t>(bytes[9]) << 8) |
                     (static_cast<std::size_t>(bytes[10]) << 16) |
                     (static_cast<std::size_t>(bytes[11]) << 24);
        header_offset = 12;
    } else {
        return std::nullopt;
    }
    if (header_offset + header_len > bytes.size()) return std::nullopt;
    const std::string header(reinterpret_cast<const char*>(bytes.data() + header_offset), header_len);

    // Reject Fortran order (tolerate arbitrary whitespace around ':').
    if (const std::size_t fpos = header.find("fortran_order"); fpos != std::string::npos) {
        if (const std::size_t fcolon = header.find(':', fpos); fcolon != std::string::npos) {
            std::size_t vpos = fcolon + 1;
            while (vpos < header.size() && (header[vpos] == ' ' || header[vpos] == '\t')) ++vpos;
            if (header.compare(vpos, 4, "True") == 0) {
                return std::nullopt;
            }
        }
    }

    // Parse 'descr'.
    const std::size_t dpos = header.find("descr");
    if (dpos == std::string::npos) return std::nullopt;
    const std::size_t colon = header.find(':', dpos);
    if (colon == std::string::npos) return std::nullopt;
    const std::size_t q1 = header.find_first_of("'\"", colon + 1);
    if (q1 == std::string::npos) return std::nullopt;
    const char quote = header[q1];
    const std::size_t q2 = header.find(quote, q1 + 1);
    if (q2 == std::string::npos) return std::nullopt;

    NpyArray out;
    out.descr = header.substr(q1 + 1, q2 - q1 - 1);

    std::size_t elem_size = 0;
    if (out.descr == "|u1" || out.descr == "<u1" || out.descr == "u1") {
        elem_size = 1;
    } else if (out.descr == "<i4" || out.descr == "i4") {
        elem_size = 4;
    } else {
        return std::nullopt;
    }

    // Parse 'shape': (d0, d1, ...)
    const std::size_t spos = header.find("shape");
    if (spos == std::string::npos) return std::nullopt;
    const std::size_t lp = header.find('(', spos);
    const std::size_t rp = header.find(')', lp == std::string::npos ? spos : lp);
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) return std::nullopt;

    const std::string shape_str = header.substr(lp + 1, rp - lp - 1);
    std::size_t i = 0;
    while (i < shape_str.size()) {
        while (i < shape_str.size() && (shape_str[i] == ' ' || shape_str[i] == ',' || shape_str[i] == '\t')) {
            ++i;
        }
        if (i >= shape_str.size()) break;
        if (shape_str[i] < '0' || shape_str[i] > '9') return std::nullopt;
        std::size_t val = 0;
        while (i < shape_str.size() && shape_str[i] >= '0' && shape_str[i] <= '9') {
            val = val * 10 + static_cast<std::size_t>(shape_str[i] - '0');
            ++i;
        }
        out.shape.push_back(val);
    }

    const std::size_t count = out.total_elements();
    if (count == 0 || count > std::numeric_limits<std::size_t>::max() / elem_size) {
        return std::nullopt;
    }
    const std::size_t payload_bytes = count * elem_size;
    const std::size_t data_offset = header_offset + header_len;
    if (bytes.size() - data_offset != payload_bytes) return std::nullopt;

    out.raw.assign(bytes.begin() + static_cast<std::ptrdiff_t>(data_offset), bytes.end());
    return out;
}

std::optional<Image> load_npy_gray8(const std::filesystem::path& path) {
    auto arr = load_npy_file(path);
    if (!arr || (arr->descr != "|u1" && arr->descr != "<u1") || arr->shape.size() != 2) {
        return std::nullopt;
    }
    const int h = static_cast<int>(arr->shape[0]);
    const int w = static_cast<int>(arr->shape[1]);
    if (w <= 0 || h <= 0) return std::nullopt;
    Image img(w, h, PixelFormat::Gray8);
    std::memcpy(img.data(), arr->raw.data(), arr->raw.size());
    return img;
}

std::optional<Image> load_npy_bgr24(const std::filesystem::path& path) {
    auto arr = load_npy_file(path);
    if (!arr || (arr->descr != "|u1" && arr->descr != "<u1") ||
        arr->shape.size() != 3 || arr->shape[2] != 3) {
        return std::nullopt;
    }
    const int h = static_cast<int>(arr->shape[0]);
    const int w = static_cast<int>(arr->shape[1]);
    if (w <= 0 || h <= 0) return std::nullopt;
    Image img(w, h, PixelFormat::BGR24);
    std::memcpy(img.data(), arr->raw.data(), arr->raw.size());
    return img;
}

Image in_range_bgr(const ImageView& src,
                   std::array<std::uint8_t, 3> low,
                   std::array<std::uint8_t, 3> high) {
    if (src.empty() || src.channels() < 3) return {};
    Image mask(src.width(), src.height(), PixelFormat::Gray8, 0);
    for (int y = 0; y < src.height(); ++y) {
        const std::uint8_t* row = src.row(y);
        std::uint8_t* dst = mask.row(y);
        const int ch = src.channels();
        for (int x = 0; x < src.width(); ++x) {
            const std::uint8_t b = row[x * ch + 0];
            const std::uint8_t g = row[x * ch + 1];
            const std::uint8_t r = row[x * ch + 2];
            if (b >= low[0] && b <= high[0] &&
                g >= low[1] && g <= high[1] &&
                r >= low[2] && r <= high[2]) {
                dst[x] = 255;
            }
        }
    }
    return mask;
}

double mask_mean_u8(const ImageView& mask) {
    if (mask.empty()) return 0.0;
    std::uint64_t sum = 0;
    for (int y = 0; y < mask.height(); ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = 0; x < mask.width(); ++x) {
            sum += row[x];
        }
    }
    return static_cast<double>(sum) /
           static_cast<double>(static_cast<std::size_t>(mask.width()) * static_cast<std::size_t>(mask.height()));
}

std::vector<Rect> sorted_component_rects(const ImageView& mask) {
    auto comps = connected_components(mask);
    std::vector<Rect> rects;
    rects.reserve(comps.size());
    for (const auto& c : comps) {
        rects.push_back(Rect{c.x, c.y, c.w, c.h});
    }
    std::sort(rects.begin(), rects.end(), [](const Rect& a, const Rect& b) {
        if (a.x != b.x) return a.x < b.x;
        if (a.y != b.y) return a.y < b.y;
        if (a.w != b.w) return a.w < b.w;
        return a.h < b.h;
    });
    return rects;
}

double median_value(std::vector<double> vals) {
    if (vals.empty()) return 0.0;
    const std::size_t n = vals.size();
    const std::size_t mid = n / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
    const double hi = vals[mid];
    if (n % 2 == 1) return hi;
    const double lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

// 求解小规模线性方程组 A x = b（高斯消元+列主元），失败返回 false。
bool solve_linear_system(std::vector<std::vector<double>> a,
                         std::vector<double> b,
                         std::vector<double>& out_x) {
    const std::size_t n = b.size();
    if (n == 0 || a.size() != n) return false;
    for (std::size_t col = 0; col < n; ++col) {
        std::size_t pivot = col;
        double max_abs = std::abs(a[col][col]);
        for (std::size_t row = col + 1; row < n; ++row) {
            const double v = std::abs(a[row][col]);
            if (v > max_abs) {
                max_abs = v;
                pivot = row;
            }
        }
        if (max_abs < 1e-10) return false;
        if (pivot != col) {
            std::swap(a[col], a[pivot]);
            std::swap(b[col], b[pivot]);
        }
        const double diag = a[col][col];
        for (std::size_t row = col + 1; row < n; ++row) {
            const double factor = a[row][col] / diag;
            a[row][col] = 0.0;
            for (std::size_t k = col + 1; k < n; ++k) {
                a[row][k] -= factor * a[col][k];
            }
            b[row] -= factor * b[col];
        }
    }
    out_x.assign(n, 0.0);
    for (std::size_t i = n; i-- > 0;) {
        double sum = b[i];
        for (std::size_t k = i + 1; k < n; ++k) {
            sum -= a[i][k] * out_x[k];
        }
        out_x[i] = sum / a[i][i];
    }
    return true;
}

std::vector<Point> detect_intersections(const ImageView& area) {
    const int w = area.width();
    const int h = area.height();
    if (w < 15 || h < 15 || area.channels() < 3) return {};

    // white = min(b, g, r)
    std::vector<std::uint8_t> white(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = area.row(y);
        const int ch = area.channels();
        std::uint8_t* wrow = white.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t b = row[x * ch + 0];
            const std::uint8_t g = row[x * ch + 1];
            const std::uint8_t r = row[x * ch + 2];
            wrow[x] = std::min({b, g, r});
        }
    }

    // 15x15 diamond+cross binary template: (|x-7|+|y-7| <= 5) || (|x-7| <= 1) || (|y-7| <= 1)
    std::vector<std::pair<int, int>> cross_ones;
    cross_ones.reserve(100);
    for (int dy = 0; dy < 15; ++dy) {
        for (int dx = 0; dx < 15; ++dx) {
            const int ax = std::abs(dx - 7);
            const int ay = std::abs(dy - 7);
            if (ax + ay <= 5 || ax <= 1 || ay <= 1) {
                cross_ones.emplace_back(dx, dy);
            }
        }
    }
    const double n_pix = 225.0;
    const double n_ones = static_cast<double>(cross_ones.size());
    const double t_mean = n_ones / n_pix;
    // sum((t - t_mean)^2) = n_ones * (1 - t_mean)^2 + (n_pix - n_ones) * t_mean^2 = n_ones * (1 - t_mean)
    const double t_norm = std::sqrt(n_ones * (1.0 - t_mean));

    // Integral images of white and white^2 for O(1) patch mean & energy.
    const int iw = w + 1;
    std::vector<double> int_sum(static_cast<std::size_t>(h + 1) * static_cast<std::size_t>(iw), 0.0);
    std::vector<double> int_sq(static_cast<std::size_t>(h + 1) * static_cast<std::size_t>(iw), 0.0);
    for (int y = 0; y < h; ++y) {
        double rs = 0.0;
        double rsq = 0.0;
        const std::uint8_t* wrow = white.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::size_t prev_off = static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
        const std::size_t cur_off = static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(iw);
        for (int x = 0; x < w; ++x) {
            const double v = static_cast<double>(wrow[x]);
            rs += v;
            rsq += v * v;
            int_sum[cur_off + static_cast<std::size_t>(x + 1)] =
                int_sum[prev_off + static_cast<std::size_t>(x + 1)] + rs;
            int_sq[cur_off + static_cast<std::size_t>(x + 1)] =
                int_sq[prev_off + static_cast<std::size_t>(x + 1)] + rsq;
        }
    }

    const int sw = w - 14;
    const int sh = h - 14;
    std::vector<float> score(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), -1.0f);
    for (int y = 0; y < sh; ++y) {
        const std::size_t r0 = static_cast<std::size_t>(y) * static_cast<std::size_t>(iw);
        const std::size_t r1 = static_cast<std::size_t>(y + 15) * static_cast<std::size_t>(iw);
        float* srow = score.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
        for (int x = 0; x < sw; ++x) {
            const std::size_t c0 = static_cast<std::size_t>(x);
            const std::size_t c1 = static_cast<std::size_t>(x + 15);
            const double p_sum = int_sum[r1 + c1] - int_sum[r0 + c1] - int_sum[r1 + c0] + int_sum[r0 + c0];
            const double p_sq = int_sq[r1 + c1] - int_sq[r0 + c1] - int_sq[r1 + c0] + int_sq[r0 + c0];
            const double p_var = p_sq - (p_sum * p_sum) / n_pix;
            if (p_var <= 1e-6) {
                srow[x] = 0.0f;
                continue;
            }
            double dot_ones = 0.0;
            for (const auto& [dx, dy] : cross_ones) {
                dot_ones += static_cast<double>(
                    white[static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(x + dx)]);
            }
            const double num = dot_ones - t_mean * p_sum;
            const double den = std::sqrt(p_var) * t_norm;
            srow[x] = (den > 1e-9) ? static_cast<float>(num / den) : 0.0f;
        }
    }

    // 13x13 dilation peak detection + white[y+7, x+7] > 68 + diamond/arm validation.
    std::vector<Point> points;
    for (int y = 0; y < sh; ++y) {
        for (int x = 0; x < sw; ++x) {
            const float s = score[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) +
                                  static_cast<std::size_t>(x)];
            if (s <= 0.62f) continue;
            if (white[static_cast<std::size_t>(y + 7) * static_cast<std::size_t>(w) +
                      static_cast<std::size_t>(x + 7)] <= 68) {
                continue;
            }
            const int y0 = std::max(0, y - 6);
            const int y1 = std::min(sh - 1, y + 6);
            const int x0 = std::max(0, x - 6);
            const int x1 = std::min(sw - 1, x + 6);
            bool is_max = true;
            for (int ny = y0; ny <= y1 && is_max; ++ny) {
                const float* nrow = score.data() + static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw);
                for (int nx = x0; nx <= x1; ++nx) {
                    if (nrow[nx] > s) {
                        is_max = false;
                        break;
                    }
                }
            }
            if (!is_max) continue;

            int background = 255;
            for (int dy = 3; dy < 12; ++dy) {
                const std::uint8_t* wrow = white.data() +
                                           static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                for (int dx = 3; dx < 12; ++dx) {
                    background = std::min(background, static_cast<int>(wrow[x + dx]));
                }
            }
            const bool pale = (background >= 120);
            const int thresh = background + (pale ? 20 : 38);
            int filled = 0;
            int core = 0;
            for (int dy = 3; dy < 12; ++dy) {
                const std::uint8_t* wrow = white.data() +
                                           static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                for (int dx = 3; dx < 12; ++dx) {
                    if (static_cast<int>(wrow[x + dx]) > thresh) {
                        ++filled;
                        if (dy >= 5 && dy <= 9 && dx >= 5 && dx <= 9) {
                            ++core;
                        }
                    }
                }
            }
            bool keep = (filled >= 49) || (filled >= 32 && core >= 22);
            if (keep && pale) {
                int arms = 0;
                for (int dy : {1, 13}) {
                    const std::uint8_t* wrow = white.data() +
                                               static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                    for (int dx = 3; dx < 12; ++dx) {
                        if (static_cast<int>(wrow[x + dx]) > thresh) ++arms;
                    }
                }
                for (int dy = 3; dy < 12; ++dy) {
                    const std::uint8_t* wrow = white.data() +
                                               static_cast<std::size_t>(y + dy) * static_cast<std::size_t>(w);
                    for (int dx : {1, 13}) {
                        if (static_cast<int>(wrow[x + dx]) > thresh) ++arms;
                    }
                }
                if (arms > 12) keep = false;
            }
            if (keep) {
                points.push_back(Point{x + 7, y + 7});
            }
        }
    }
    return points;
}

std::optional<std::pair<double, double>> lattice_step(const std::vector<Point>& points,
                                                      int axis,
                                                      double scale) {
    const std::size_t n = points.size();
    std::vector<double> vx;
    std::vector<double> vy;
    vx.reserve(n);
    vy.reserve(n);
    const double min_len = 36.0 * scale;
    for (std::size_t i = 0; i < n; ++i) {
        double best_len = std::numeric_limits<double>::infinity();
        double best_dx = 0.0;
        double best_dy = 0.0;
        for (std::size_t j = 0; j < n; ++j) {
            if (i == j) continue;
            const double dx = static_cast<double>(points[j].x - points[i].x);
            const double dy = static_cast<double>(points[j].y - points[i].y);
            const double along = (axis == 0) ? dx : dy;
            const double across = (axis == 0) ? dy : dx;
            const double len = std::hypot(dx, dy);
            if (along > 0.0 && std::abs(across) < along * 0.74 && len > min_len && len < 91.0) {
                if (len < best_len) {
                    best_len = len;
                    best_dx = dx;
                    best_dy = dy;
                }
            }
        }
        if (std::isfinite(best_len)) {
            vx.push_back(best_dx);
            vy.push_back(best_dy);
        }
    }
    if (vx.size() < 4) return std::nullopt;
    return std::make_pair(median_value(std::move(vx)), median_value(std::move(vy)));
}

// DLT 估计平面单应矩阵 H（h22 = 1），返回 -H[2,1] 透视系数。
std::optional<double> estimate_vertical_perspective(
    const std::vector<std::pair<double, double>>& src,
    const std::vector<std::pair<double, double>>& dst) {
    const std::size_t n = src.size();
    if (n < 4 || dst.size() != n) return std::nullopt;
    // 8x8 normal equations for h = [h00, h01, h02, h10, h11, h12, h20, h21]^T
    std::vector<std::vector<double>> ata(8, std::vector<double>(8, 0.0));
    std::vector<double> atb(8, 0.0);
    auto accum = [&](const std::array<double, 8>& row, double rhs) {
        for (std::size_t r = 0; r < 8; ++r) {
            atb[r] += row[r] * rhs;
            for (std::size_t c = 0; c < 8; ++c) {
                ata[r][c] += row[r] * row[c];
            }
        }
    };
    for (std::size_t i = 0; i < n; ++i) {
        const double x = src[i].first;
        const double y = src[i].second;
        const double u = dst[i].first;
        const double v = dst[i].second;
        accum({x, y, 1.0, 0.0, 0.0, 0.0, -u * x, -u * y}, u);
        accum({0.0, 0.0, 0.0, x, y, 1.0, -v * x, -v * y}, v);
    }
    std::vector<double> h;
    if (!solve_linear_system(std::move(ata), std::move(atb), h)) {
        return std::nullopt;
    }
    const double p = -h[7];
    if (p > 0.0 && p < 0.01) return p;
    return std::nullopt;
}

std::optional<Point> preview_span(const Image& mask,
                                  double width,
                                  double height,
                                  int left,
                                  int top,
                                  bool require_outline = false) {
    const int mw = mask.width();
    const int mh = mask.height();
    if (mw <= 0 || mh <= 0) return std::nullopt;

    // axis 0 (column sums >= 0.42 * height)
    int x0 = -1;
    int x1 = -1;
    const double col_thresh = 0.42 * height;
    for (int x = 0; x < mw; ++x) {
        int sum = 0;
        for (int y = 0; y < mh; ++y) {
            if (mask.row(y)[x] != 0) ++sum;
        }
        if (static_cast<double>(sum) >= col_thresh) {
            if (x0 < 0) x0 = x;
            x1 = x;
        }
    }
    if (x0 < 0 || x1 <= x0) return std::nullopt;
    const double span_x = static_cast<double>(x1 - x0);
    if (span_x < 0.82 * width || span_x > 1.12 * width) return std::nullopt;

    // axis 1 (row sums >= 0.42 * width)
    int y0 = -1;
    int y1 = -1;
    const double row_thresh = 0.42 * width;
    for (int y = 0; y < mh; ++y) {
        int sum = 0;
        const std::uint8_t* row = mask.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) ++sum;
        }
        if (static_cast<double>(sum) >= row_thresh) {
            if (y0 < 0) y0 = y;
            y1 = y;
        }
    }
    if (y0 < 0 || y1 <= y0) return std::nullopt;
    const double span_y = static_cast<double>(y1 - y0);
    if (span_y < 0.82 * height || span_y > 1.12 * height) return std::nullopt;

    if (require_outline) {
        const int th = y1 - y0 + 1;
        const int tw = x1 - x0 + 1;
        int total_on = 0;
        for (int y = y0; y <= y1; ++y) {
            const std::uint8_t* row = mask.row(y);
            for (int x = x0; x <= x1; ++x) {
                if (row[x] != 0) ++total_on;
            }
        }
        if (static_cast<double>(total_on) / static_cast<double>(tw * th) > 0.5) {
            return std::nullopt;
        }
        const int sz = static_cast<int>(std::lround(static_cast<double>(std::min(tw, th)) / 8.0));
        if (tw <= 0 || th <= 0 || sz < 1) {
            return std::nullopt;
        }
        const std::array<std::pair<int, int>, 2> x_ranges = {{{x0, x0 + sz}, {x1 + 1 - sz, x1 + 1}}};
        const std::array<std::pair<int, int>, 2> y_ranges = {{{y0, y0 + sz}, {y1 + 1 - sz, y1 + 1}}};
        for (const auto& [ry0, ry1] : y_ranges) {
            for (const auto& [rx0, rx1] : x_ranges) {
                int corner_sum = 0;
                for (int y = ry0; y < ry1; ++y) {
                    const std::uint8_t* row = mask.row(y);
                    for (int x = rx0; x < rx1; ++x) {
                        if (row[x] != 0) ++corner_sum;
                    }
                }
                if (corner_sum < sz) return std::nullopt;
            }
        }
    }

    return Point{left + (x0 + x1 + 1) / 2, top + (y0 + y1 + 1) / 2};
}

bool edge_preview(const Image& mask, const FlowerGrid& grid, int left, int top) {
    const int x = grid.center.x;
    const int y = grid.center.y;
    const int hw = static_cast<int>(std::lround(grid.right.first / 2.0));
    const int hh = static_cast<int>(std::lround(grid.down.second / 2.0));
    if (hw <= 0 || hh <= 0) return false;
    const int cx = x - left;
    const int cy = y - top;
    const int x0 = cx - hw;
    const int x1 = cx + hw;
    const int y0 = cy - hh;
    const int y1 = cy + hh;
    if (x0 < 0 || y0 < 0 || x1 >= mask.width() || y1 >= mask.height()) {
        return false;
    }
    const int tw = 2 * hw + 1;
    const int th = 2 * hh + 1;
    const int tile_size = tw * th;

    int total_mask = 0;
    for (int my = 0; my < mask.height(); ++my) {
        const std::uint8_t* row = mask.row(my);
        for (int mx = 0; mx < mask.width(); ++mx) {
            if (row[mx] != 0) ++total_mask;
        }
    }

    int filled = 0;
    std::vector<double> col_means(static_cast<std::size_t>(tw), 0.0);
    std::vector<double> row_means(static_cast<std::size_t>(th), 0.0);
    for (int ty = 0; ty < th; ++ty) {
        const std::uint8_t* row = mask.row(y0 + ty);
        int rsum = 0;
        for (int tx = 0; tx < tw; ++tx) {
            if (row[x0 + tx] != 0) {
                ++filled;
                ++rsum;
                col_means[static_cast<std::size_t>(tx)] += 1.0;
            }
        }
        row_means[static_cast<std::size_t>(ty)] = static_cast<double>(rsum) / static_cast<double>(tw);
    }
    for (double& c : col_means) {
        c /= static_cast<double>(th);
    }

    if (static_cast<double>(filled) < 0.4 * static_cast<double>(tile_size) ||
        static_cast<double>(total_mask - filled) > 0.22 * static_cast<double>(tile_size)) {
        return false;
    }

    const int band_x = std::min(5, tw);
    const int band_y = std::min(5, th);
    double west = 0.0;
    double east = 0.0;
    for (int i = 0; i < band_x; ++i) {
        west = std::max(west, col_means[static_cast<std::size_t>(i)]);
        east = std::max(east, col_means[static_cast<std::size_t>(tw - 1 - i)]);
    }
    double north = 0.0;
    double south = 0.0;
    for (int i = 0; i < band_y; ++i) {
        north = std::max(north, row_means[static_cast<std::size_t>(i)]);
        south = std::max(south, row_means[static_cast<std::size_t>(th - 1 - i)]);
    }

    if (flower_over_load_meter(grid.center)) {
        if (south >= 0.75 && std::max(west, east) >= 0.75 && std::min(west, east) >= 0.42 && north >= 0.22) {
            return true;
        }
        std::array<double, 3> trio = {west, east, north};
        std::sort(trio.begin(), trio.end());
        return south >= 0.60 && trio[1] >= 0.50 && trio[0] >= 0.25;
    }
    if (std::min({west, east, north}) >= 0.60) {
        return south >= (y >= kFlowerBottomShadeY ? 0.22 : 0.32);
    }
    return west >= ((x <= 275 && y < 100) ? 0.22 : 0.42) && std::min({east, north, south}) >= 0.42;
}

void compute_tile_feature(const ImageView& tile32, float* out_feat, float& out_energy) {
    // [3:26, 4:28] -> 23 rows x 24 cols x 3 channels = 1656 floats
    float energy = 0.0f;
    std::size_t idx = 0;
    const int ch = tile32.channels();
    for (int y = 3; y < 26; ++y) {
        const std::uint8_t* row = tile32.row(y);
        for (int x = 4; x < 28; ++x) {
            const float b = static_cast<float>(row[x * ch + 0]) - 75.0f;
            const float g = static_cast<float>(row[x * ch + 1]) - 83.0f;
            const float r = static_cast<float>(row[x * ch + 2]) - 90.0f;
            const float mean = (b + g + r) / 3.0f;
            const float fb = b + 1.2f * (b - mean);
            const float fg = g + 1.2f * (g - mean);
            const float fr = r + 1.2f * (r - mean);
            out_feat[idx++] = fb;
            out_feat[idx++] = fg;
            out_feat[idx++] = fr;
            energy += fb * fb + fg * fg + fr * fr;
        }
    }
    out_energy = energy;
}

} // namespace

Point FlowerGrid::point(int col, int row) const {
    const double denom = 1.0 - perspective * static_cast<double>(row);
    const double scale = (denom > 1e-3) ? (1.0 / denom) : 1.0;
    const double px = static_cast<double>(center.x) +
                      (right.first * static_cast<double>(col) + down.first * static_cast<double>(row)) * scale;
    const double py = static_cast<double>(center.y) +
                      (right.second * static_cast<double>(col) + down.second * static_cast<double>(row)) * scale;
    return Point{static_cast<int>(std::lround(px)), static_cast<int>(std::lround(py))};
}

double FlowerGrid::pitch() const {
    return std::hypot(right.first, right.second);
}

std::optional<FlowerGrid> flower_grid_near(const ImageView& frame,
                                           Point cursor,
                                           double vertical_scale,
                                           double horizontal_scale) {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const int left = std::max(0, cursor.x - 210);
    const int top = std::max(0, cursor.y - 210);
    const int right_x = std::min(frame.width(), cursor.x + 211);
    const int bottom_y = std::min(frame.height(), cursor.y + 211);
    if (right_x - left < 50 || bottom_y - top < 50) return std::nullopt;

    const ImageView area = frame.subview(Rect{left, top, right_x - left, bottom_y - top});
    auto points = detect_intersections(area);
    for (auto& pt : points) {
        pt.x += left;
        pt.y += top;
    }
    if (static_cast<int>(points.size()) < kFlowerMinGridJunctions || points.size() > 150) {
        return std::nullopt;
    }

    const auto right_step = lattice_step(points, 0, horizontal_scale);
    const auto down_step = lattice_step(points, 1, vertical_scale);
    if (!right_step || !down_step) return std::nullopt;

    const double b00 = right_step->first;
    const double b01 = right_step->second;
    const double b10 = down_step->first;
    const double b11 = down_step->second;
    const double det = b00 * b11 - b01 * b10;
    if (std::abs(det) < 1e-9) return std::nullopt;
    const double inv00 = b11 / det;
    const double inv01 = -b01 / det;
    const double inv10 = -b10 / det;
    const double inv11 = b00 / det;

    const std::size_t n = points.size();
    std::size_t best_anchor = 0;
    int best_count = 0;
    std::vector<std::pair<int, int>> best_steps;
    std::vector<bool> best_keep;

    for (std::size_t anchor = 0; anchor < n; ++anchor) {
        int count = 0;
        std::vector<std::pair<int, int>> steps(n);
        std::vector<bool> keep(n, false);
        for (std::size_t j = 0; j < n; ++j) {
            const double dx = static_cast<double>(points[j].x - points[anchor].x);
            const double dy = static_cast<double>(points[j].y - points[anchor].y);
            const int sc = static_cast<int>(std::lround(dx * inv00 + dy * inv10));
            const int sr = static_cast<int>(std::lround(dx * inv01 + dy * inv11));
            const double pred_x = static_cast<double>(sc) * b00 + static_cast<double>(sr) * b10;
            const double pred_y = static_cast<double>(sc) * b01 + static_cast<double>(sr) * b11;
            if (std::hypot(pred_x - dx, pred_y - dy) < 5.0) {
                keep[j] = true;
                steps[j] = {sc, sr};
                ++count;
            }
        }
        if (count > best_count) {
            best_count = count;
            best_anchor = anchor;
            best_steps = std::move(steps);
            best_keep = std::move(keep);
        }
    }
    (void)best_anchor;
    if (best_count < kFlowerMinGridJunctions) return std::nullopt;

    // 3x3 normal equations for affine fit [c, r, 1] -> x and [c, r, 1] -> y.
    std::vector<std::vector<double>> ata(3, std::vector<double>(3, 0.0));
    std::vector<double> atx(3, 0.0);
    std::vector<double> aty(3, 0.0);
    int min_r = std::numeric_limits<int>::max();
    int max_r = std::numeric_limits<int>::min();
    for (std::size_t j = 0; j < n; ++j) {
        if (!best_keep[j]) continue;
        const double c = static_cast<double>(best_steps[j].first);
        const double r = static_cast<double>(best_steps[j].second);
        min_r = std::min(min_r, best_steps[j].second);
        max_r = std::max(max_r, best_steps[j].second);
        const std::array<double, 3> row = {c, r, 1.0};
        const double px = static_cast<double>(points[j].x);
        const double py = static_cast<double>(points[j].y);
        for (std::size_t a = 0; a < 3; ++a) {
            atx[a] += row[a] * px;
            aty[a] += row[a] * py;
            for (std::size_t b = 0; b < 3; ++b) {
                ata[a][b] += row[a] * row[b];
            }
        }
    }
    std::vector<double> fx, fy;
    if (!solve_linear_system(ata, atx, fx) || !solve_linear_system(ata, aty, fy)) {
        return std::nullopt;
    }

    const double f00 = fx[0], f01 = fy[0];
    const double f10 = fx[1], f11 = fy[1];
    const double orig_x = fx[2], orig_y = fy[2];
    const double ux = f00 / horizontal_scale;
    const double uy = f01 / vertical_scale;
    const double vx = f10 / horizontal_scale;
    const double vy = f11 / vertical_scale;
    const double norm_u = std::hypot(ux, uy);
    const double norm_v = std::hypot(vx, vy);
    if (norm_u <= 1e-6 || norm_v <= 1e-6) return std::nullopt;
    const double ratio = norm_u / norm_v;
    const double dot_uv = ux * vx + uy * vy;
    if (!(ratio > 0.90 && ratio < 1.11) || std::abs(dot_uv) >= 0.08 * norm_u * norm_v) {
        return std::nullopt;
    }

    const double fdet = f00 * f11 - f01 * f10;
    if (std::abs(fdet) < 1e-9) return std::nullopt;
    const double cx_rel = static_cast<double>(cursor.x) - orig_x;
    const double cy_rel = static_cast<double>(cursor.y) - orig_y;
    const double off_c = (cx_rel * f11 - cy_rel * f10) / fdet;
    const double off_r = (-cx_rel * f01 + cy_rel * f00) / fdet;
    const double tile_c = std::floor(off_c) + 0.5;
    const double tile_r = std::floor(off_r) + 0.5;
    const double center_x = tile_c * f00 + tile_r * f10 + orig_x;
    const double center_y = tile_c * f01 + tile_r * f11 + orig_y;

    double perspective = 0.0;
    if (max_r - min_r >= 4) {
        std::vector<std::pair<double, double>> src_pts;
        std::vector<std::pair<double, double>> dst_pts;
        for (std::size_t j = 0; j < n; ++j) {
            if (!best_keep[j]) continue;
            src_pts.emplace_back(static_cast<double>(best_steps[j].first) - tile_c,
                                 static_cast<double>(best_steps[j].second) - tile_r);
            dst_pts.emplace_back(static_cast<double>(points[j].x),
                                 static_cast<double>(points[j].y));
        }
        if (auto p = estimate_vertical_perspective(src_pts, dst_pts)) {
            perspective = *p;
        }
    }

    return FlowerGrid{
        Point{static_cast<int>(std::lround(center_x)), static_cast<int>(std::lround(center_y))},
        {f00, f01},
        {f10, f11},
        perspective,
    };
}

bool flower_camera_moved(const ImageView& before, const ImageView& current) {
    if (before.empty() || current.empty() || before.channels() < 3 || current.channels() < 3) {
        return false;
    }
    if (before.width() < 1200 || before.height() < 520 ||
        current.width() < 1200 || current.height() < 520) {
        return false;
    }

    std::vector<double> dxs;
    std::vector<double> dys;
    const int ys[2] = {208, 380};
    const int xs[5] = {220, 430, 640, 850, 1060};
    for (int y : ys) {
        for (int x : xs) {
            Image patch(60, 60, PixelFormat::Gray8);
            double sum = 0.0;
            double sq = 0.0;
            for (int py = 0; py < 60; ++py) {
                const std::uint8_t* brow = before.row(y - 60 + py * 2);
                std::uint8_t* prow = patch.row(py);
                for (int px = 0; px < 60; ++px) {
                    const std::uint8_t v = brow[(x - 60 + px * 2) * before.channels() + 1];
                    prow[px] = v;
                    sum += static_cast<double>(v);
                    sq += static_cast<double>(v) * static_cast<double>(v);
                }
            }
            const double n = 3600.0;
            const double mean = sum / n;
            const double var = std::max(0.0, sq / n - mean * mean);
            if (std::sqrt(var) < 3.0) continue;

            Image area(136, 136, PixelFormat::Gray8);
            for (int ay = 0; ay < 136; ++ay) {
                const std::uint8_t* crow = current.row(y - 136 + ay * 2);
                std::uint8_t* arow = area.row(ay);
                for (int ax = 0; ax < 136; ++ax) {
                    arow[ax] = crow[(x - 136 + ax * 2) * current.channels() + 1];
                }
            }
            const MatchResult m = match_template_best(area.view(), patch.view(), MatchMethod::CCoeffNormed);
            if (m.valid && m.score > 0.66) {
                dxs.push_back(static_cast<double>((m.location.x - 38) * 2));
                dys.push_back(static_cast<double>((m.location.y - 38) * 2));
            }
        }
    }
    if (dxs.size() < 3) return false;
    const double mx = std::abs(median_value(std::move(dxs)));
    const double my = std::abs(median_value(std::move(dys)));
    return std::max(mx, my) >= 4.0;
}

std::optional<Point> flower_preview_center(const ImageView& frame,
                                           Point expected,
                                           const FlowerGrid& grid,
                                           bool blocked) {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const double width = grid.right.first;
    const double height = grid.down.second;
    if (width <= 1.0 || height <= 1.0) return std::nullopt;

    const int radius = static_cast<int>(std::lround(std::max(width, height) * 0.9));
    const int left = std::max(0, expected.x - radius);
    const int top = std::max(0, expected.y - radius);
    const int right_x = std::min(frame.width(), expected.x + radius + 1);
    const int bottom_y = std::min(frame.height(), expected.y + radius + 1);
    if (right_x <= left || bottom_y <= top) return std::nullopt;

    const ImageView crop = frame.subview(Rect{left, top, right_x - left, bottom_y - top});
    const int cw = crop.width();
    const int ch = crop.height();
    const bool at_bottom = expected.y >= kFlowerBottomShadeY;

    Image mask(cw, ch, PixelFormat::Gray8, 0);
    Image green_relaxed(cw, ch, PixelFormat::Gray8, 0);
    int mask_count = 0;
    int blue_ground_count = 0;
    const int chn = crop.channels();
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* row = crop.row(y);
        std::uint8_t* mrow = mask.row(y);
        std::uint8_t* grow = green_relaxed.row(y);
        for (int x = 0; x < cw; ++x) {
            const int b = row[x * chn + 0];
            const int g = row[x * chn + 1];
            const int r = row[x * chn + 2];
            if (b >= (at_bottom ? 36 : 48) && 5 * b >= 2 * g) {
                ++blue_ground_count;
            }
            if (blocked) {
                if (r >= 128 && (r - g) >= 52 && (r - b) >= 60) {
                    mrow[x] = 255;
                    ++mask_count;
                }
            } else {
                const bool green = (10 * b <= 3 * g) && (r <= g) && (5 * r >= 2 * g);
                if (green && g >= 128) {
                    mrow[x] = 255;
                    ++mask_count;
                }
                if (green && g >= 104) {
                    grow[x] = 255;
                }
            }
        }
    }

    std::optional<Point> center;
    if (!(blocked && static_cast<double>(mask_count) < 0.4 * width * height)) {
        center = preview_span(mask, width, height, left, top, false);
    }
    if (!center && at_bottom && !blocked) {
        center = preview_span(green_relaxed, width, height, left, top, false);
    }
    if (!center && !blocked) {
        const double blue_frac = static_cast<double>(blue_ground_count) /
                                 static_cast<double>(cw * ch);
        if (blue_frac >= 0.35) {
            struct Level { int min_g; int min_gb; int min_gr; };
            std::vector<Level> levels = {{185, 55, 35}, {128, 55, 35}};
            if (at_bottom) levels.push_back({104, 38, 26});
            for (const auto& lv : levels) {
                Image outline(cw, ch, PixelFormat::Gray8, 0);
                for (int y = 0; y < ch; ++y) {
                    const std::uint8_t* row = crop.row(y);
                    std::uint8_t* orow = outline.row(y);
                    for (int x = 0; x < cw; ++x) {
                        const int b = row[x * chn + 0];
                        const int g = row[x * chn + 1];
                        const int r = row[x * chn + 2];
                        if (10 * b <= 7 * g && 5 * r >= 2 * g &&
                            g >= lv.min_g && (g - b) >= lv.min_gb && (g - r) >= lv.min_gr) {
                            orow[x] = 255;
                        }
                    }
                }
                center = preview_span(outline, width, height, left, top, true);
                if (center) break;
            }
        }
    }

    if (center && !(expected.y < 100 && std::abs(center->y - expected.y) > 0.20 * height)) {
        if (std::abs(center->x - expected.x) <= 0.32 * width &&
            std::abs(center->y - expected.y) <= 0.32 * height) {
            return center;
        }
        return std::nullopt;
    }

    if (std::abs(grid.center.x - expected.x) > 0.32 * width ||
        std::abs(grid.center.y - expected.y) > 0.32 * height) {
        return std::nullopt;
    }

    if (at_bottom) {
        Image relaxed(cw, ch, PixelFormat::Gray8, 0);
        for (int y = 0; y < ch; ++y) {
            const std::uint8_t* row = crop.row(y);
            std::uint8_t* rrow = relaxed.row(y);
            for (int x = 0; x < cw; ++x) {
                const int b = row[x * chn + 0];
                const int g = row[x * chn + 1];
                const int r = row[x * chn + 2];
                if (blocked) {
                    if (r >= 96 && (r - g) >= 39 && (r - b) >= 45) rrow[x] = 255;
                } else {
                    if (10 * b <= 3 * g && r <= g && 5 * r >= 2 * g && g >= 80) rrow[x] = 255;
                }
            }
        }
        return edge_preview(relaxed, grid, left, top) ? std::optional<Point>(grid.center) : std::nullopt;
    }
    return edge_preview(mask, grid, left, top) ? std::optional<Point>(grid.center) : std::nullopt;
}

bool flower_drop_visible(const ImageView& before, const ImageView& after, Point center) {
    if (before.empty() || after.empty() || before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    const int x0 = center.x - 16;
    const int y0 = center.y - 16;
    if (x0 < 0 || y0 < 0 || x0 + 32 > before.width() || y0 + 32 > before.height() ||
        x0 + 32 > after.width() || y0 + 32 > after.height()) {
        return false;
    }
    std::array<std::uint8_t, 32 * 32> diff{};
    const int bch = before.channels();
    const int ach = after.channels();
    for (int y = 0; y < 32; ++y) {
        const std::uint8_t* brow = before.row(y0 + y);
        const std::uint8_t* arow = after.row(y0 + y);
        for (int x = 0; x < 32; ++x) {
            const int db = std::abs(static_cast<int>(brow[(x0 + x) * bch + 0]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 0]));
            const int dg = std::abs(static_cast<int>(brow[(x0 + x) * bch + 1]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 1]));
            const int dr = std::abs(static_cast<int>(brow[(x0 + x) * bch + 2]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 2]));
            diff[static_cast<std::size_t>(y * 32 + x)] = static_cast<std::uint8_t>(std::max({db, dg, dr}));
        }
    }
    // 3x3 grayscale erosion (min filter, BORDER_CONSTANT=255 or replicate -> OpenCV erode uses BORDER_CONSTANT=max)
    int count = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            std::uint8_t m = 255;
            for (int dy = -1; dy <= 1; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= 32) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx;
                    if (nx < 0 || nx >= 32) continue;
                    m = std::min(m, diff[static_cast<std::size_t>(ny * 32 + nx)]);
                }
            }
            if (m > 25) ++count;
        }
    }
    return (static_cast<double>(count) / 1024.0) >= 0.05;
}

FlowerVision::FlowerVision(double vertical_scale, double horizontal_scale)
    : sy_(vertical_scale), sx_(horizontal_scale) {}

bool FlowerVision::load_from_resolver(const ResourceResolver& resolver) {
    const auto names_path = resolver.resolve_data("flower_inventory/names.json");
    const auto plant_path = resolver.resolve_data("flower_ui/plant.npy");
    if (!names_path || !plant_path) return false;
    return load_from_dirs(names_path->parent_path(), plant_path->parent_path());
}

bool FlowerVision::load_from_dirs(const std::filesystem::path& inventory_dir,
                                  const std::filesystem::path& ui_dir) {
    loaded_ = false;
    names_.clear();
    icon_features_.clear();
    icon_energy_.clear();
    icon_count_ = 0;

    // 1. Load names.json
    {
        std::ifstream ifs(inventory_dir / "names.json", std::ios::binary);
        if (!ifs) return false;
        std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const auto parsed = parse_json(text);
        if (!parsed.ok() || !parsed.value.is_array() || parsed.value.as_array().empty()) {
            return false;
        }
        names_.reserve(parsed.value.as_array().size());
        for (const auto& item : parsed.value.as_array()) {
            if (!item.is_string()) return false;
            names_.push_back(item.as_string());
        }
    }

    // 2. Load icons.npy: (2*num_names, 32, 32, 3) uint8
    {
        const auto arr = load_npy_file(inventory_dir / "icons.npy");
        if (!arr || (arr->descr != "|u1" && arr->descr != "<u1") ||
            arr->shape.size() != 4 || arr->shape[1] != 32 || arr->shape[2] != 32 || arr->shape[3] != 3) {
            return false;
        }
        if (arr->shape[0] != names_.size() * 2) return false;
        icon_count_ = static_cast<int>(arr->shape[0]);
        icon_features_.assign(static_cast<std::size_t>(icon_count_) * kFeatureDim, 0.0f);
        icon_energy_.assign(static_cast<std::size_t>(icon_count_), 0.0f);
        const std::size_t tile_bytes = 32 * 32 * 3;
        for (int i = 0; i < icon_count_; ++i) {
            ImageView tile(arr->raw.data() + static_cast<std::size_t>(i) * tile_bytes, 32, 32, 3, 32 * 3);
            compute_tile_feature(tile,
                                 icon_features_.data() + static_cast<std::size_t>(i) * kFeatureDim,
                                 icon_energy_[static_cast<std::size_t>(i)]);
        }
    }

    // 3. Load flower_ui templates & digit atlas
    auto load_g = [&](const char* fname, Image& dst) -> bool {
        auto img = load_npy_gray8(ui_dir / fname);
        if (!img) return false;
        dst = std::move(*img);
        return true;
    };
    auto load_c = [&](const char* fname, Image& dst) -> bool {
        auto img = load_npy_bgr24(ui_dir / fname);
        if (!img) return false;
        dst = std::move(*img);
        return true;
    };
    if (!load_g("plant.npy", ui_.plant) ||
        !load_g("flower.npy", ui_.flower) ||
        !load_g("ten.npy", ui_.ten) ||
        !load_g("selector.npy", ui_.selector) ||
        !load_c("brush.npy", ui_.brush) ||
        !load_c("moon.npy", ui_.moon) ||
        !load_c("items.npy", ui_.items)) {
        return false;
    }

    const auto digits_arr = load_npy_file(ui_dir / "digits.npy");
    const auto labels_arr = load_npy_file(ui_dir / "labels.npy");
    if (!digits_arr || !labels_arr) return false;
    if ((digits_arr->descr != "|u1" && digits_arr->descr != "<u1") ||
        digits_arr->shape.size() != 3 || digits_arr->shape[1] != 12 || digits_arr->shape[2] != 8) {
        return false;
    }
    if ((labels_arr->descr != "<i4" && labels_arr->descr != "i4") ||
        labels_arr->shape.size() != 1 || labels_arr->shape[0] != digits_arr->shape[0]) {
        return false;
    }
    ui_.digit_count = static_cast<int>(digits_arr->shape[0]);
    ui_.digits = digits_arr->raw;
    ui_.labels.resize(static_cast<std::size_t>(ui_.digit_count));
    std::memcpy(ui_.labels.data(), labels_arr->raw.data(), labels_arr->raw.size());

    loaded_ = true;
    return true;
}

std::optional<Point> FlowerVision::match_ui(const ImageView& image, std::string_view name) const {
    if (!loaded_ || image.empty()) return std::nullopt;
    const Image* src_tpl = nullptr;
    if (name == "plant") src_tpl = &ui_.plant;
    else if (name == "flower") src_tpl = &ui_.flower;
    else if (name == "ten") src_tpl = &ui_.ten;
    else if (name == "selector") src_tpl = &ui_.selector;
    else if (name == "brush") src_tpl = &ui_.brush;
    else if (name == "moon") src_tpl = &ui_.moon;
    else if (name == "items") src_tpl = &ui_.items;
    else return std::nullopt;

    const int tw = std::max(1, static_cast<int>(std::lround(static_cast<double>(src_tpl->width()) * sx_)));
    const int th = std::max(1, static_cast<int>(std::lround(static_cast<double>(src_tpl->height()) * sy_)));
    if (image.width() < tw || image.height() < th) return std::nullopt;

    Image target = (tw == src_tpl->width() && th == src_tpl->height())
                       ? src_tpl->clone()
                       : resize(src_tpl->view(), tw, th, InterpMode::Area);
    Image search_img;
    ImageView search_view = image;
    if (target.channels() == 3 && image.channels() == 4) {
        search_img = to_bgr24(image);
        search_view = search_img.view();
    } else if (target.channels() != image.channels()) {
        return std::nullopt;
    }

    const MatchResult m = match_template_best(search_view, target.view(), MatchMethod::CCoeffNormed);
    if (m.valid && m.score >= 0.74) {
        return Point{m.location.x + tw / 2, m.location.y + th / 2};
    }
    return std::nullopt;
}

std::optional<Point> FlowerVision::button(const ImageView& frame, std::string_view name) const {
    if (!loaded_ || frame.empty() || frame.channels() < 3) return std::nullopt;
    if (name == "brush" || name == "moon" || name == "items") {
        const ImageView roi = frame.subview(Rect{0, 0, 275, 110});
        return match_ui(roi, name);
    }

    Rect r{};
    if (name == "plant") r = Rect{410, 472, 1100 - 410, 590 - 472};
    else if (name == "flower") r = Rect{25, 536, 495 - 25, 610 - 536};
    else if (name == "ten") r = Rect{1070, 75, 1210 - 1070, 200 - 75};
    else if (name == "selector") r = Rect{1160, 75, 1275 - 1160, 200 - 75};
    else return std::nullopt;

    const ImageView roi = frame.subview(r);
    if (roi.empty()) return std::nullopt;

    if (name == "flower") {
        const Image dark = in_range_bgr(roi, {30, 50, 67}, {75, 92, 112});
        const Image yellow = in_range_bgr(roi, {50, 190, 215}, {150, 255, 255});
        for (const auto& box : sorted_component_rects(yellow.view())) {
            if (static_cast<double>(box.w) >= 39.0 * sx_ && static_cast<double>(box.w) <= 56.0 * sx_ &&
                static_cast<double>(box.h) >= 39.0 * sy_ && static_cast<double>(box.h) <= 56.0 * sy_) {
                const ImageView dark_roi = dark.subview(box);
                if (auto p = match_ui(dark_roi, name)) {
                    return Point{r.x + box.x + p->x, r.y + box.y + p->y};
                }
            }
        }
    }

    const Image mask = in_range_bgr(roi, {160, 200, 210}, {255, 255, 255});
    if (auto p = match_ui(mask.view(), name)) {
        return Point{r.x + p->x, r.y + p->y};
    }
    return std::nullopt;
}

bool FlowerVision::flowers_open(const ImageView& frame) const {
    const auto pos = button(frame, "flower");
    if (!pos) return false;
    const ImageView area = frame.subview(Rect{pos->x - 18, pos->y - 18, 36, 36});
    if (area.empty()) return false;
    const Image yellow = in_range_bgr(area, {50, 190, 215}, {150, 255, 255});
    return mask_mean_u8(yellow.view()) > 95.0;
}

std::optional<std::string> FlowerVision::menu_stage(const ImageView& frame) const {
    const auto plant = button(frame, "plant");
    if (!plant || !button(frame, "selector")) return std::nullopt;
    const int y1 = plant->y + static_cast<int>(std::lround(14.0 * sy_));
    const int y2 = plant->y + static_cast<int>(std::lround(23.0 * sy_));
    if (y2 <= y1) return std::nullopt;
    const ImageView underline = frame.subview(Rect{plant->x - 13, y1, 26, y2 - y1});
    if (underline.empty()) return std::nullopt;
    const Image yellow = in_range_bgr(underline, {50, 190, 215}, {150, 255, 255});
    if (mask_mean_u8(yellow.view()) < 65.0) {
        return std::string("items");
    }
    if (!button(frame, "flower")) return std::nullopt;
    return flowers_open(frame) ? std::string("flowers") : std::string("plants");
}

bool FlowerVision::selector_open(const ImageView& frame, Point pt) const {
    const ImageView area = frame.subview(Rect{pt.x - 90, pt.y - 10, 80, 20});
    if (area.empty()) return false;
    const Image yellow = in_range_bgr(area, {50, 185, 212}, {158, 255, 255});
    return mask_mean_u8(yellow.view()) > 95.0;
}

std::optional<std::pair<int, int>> FlowerVision::page_progress(const ImageView& frame) const {
    if (frame.empty() || frame.height() < 715 || frame.channels() < 3) return std::nullopt;
    const ImageView area = frame.subview(Rect{0, 692, frame.width(), 715 - 692});
    Image mask = in_range_bgr(area, {110, 122, 125}, {135, 148, 153});
    const Image horiz = make_rect_kernel(35, 1);
    mask = dilate_binary(erode_binary(mask.view(), horiz.view(), 1).view(), horiz.view(), 1);
    std::optional<std::pair<int, int>> best;
    int best_w = -1;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (box.w > 60 && box.h >= 5 && box.h <= 15 && box.w > best_w) {
            best_w = box.w;
            best = std::make_pair(box.x, box.x + box.w);
        }
    }
    return best;
}

std::optional<int> FlowerVision::card_shift(const ImageView& before,
                                            const ImageView& after,
                                            int direction,
                                            int advance,
                                            int thumb_width) const {
    if (thumb_width <= 0 || (direction != 1 && direction != -1)) return std::nullopt;
    const double expected = static_cast<double>(advance) * (1280.0 - 70.0 * sx_) /
                            static_cast<double>(thumb_width);
    auto edge = card_boxes(before, false);
    if (direction > 0) {
        std::reverse(edge.begin(), edge.end());
    }
    const auto current = card_boxes(after, false);
    const std::size_t limit = std::min<std::size_t>(3, edge.size());
    for (std::size_t i = 0; i < limit; ++i) {
        const Rect& source = edge[i];
        const int src_center = source.x + source.w / 2;
        std::optional<int> src_icon;
        for (const auto& target : current) {
            const int shift = (src_center - (target.x + target.w / 2)) * direction;
            if (std::abs(static_cast<double>(shift) - expected) >= static_cast<double>(source.w) / 2.0) {
                continue;
            }
            if (!src_icon) {
                src_icon = identify_tile(card_tile(before, source));
            }
            if (!src_icon) break;
            const auto dst_icon = identify_tile(card_tile(after, target));
            if (dst_icon && *dst_icon == *src_icon) {
                return shift;
            }
        }
    }
    return std::nullopt;
}

std::vector<Rect> FlowerVision::split_card_blob(const Image& mask,
                                                int x,
                                                int y,
                                                int w,
                                                int h) const {
    const double min_w = 75.0 * sx_;
    const double max_w = 83.0 * sx_;
    const double min_h = 76.0 * sy_;
    const double max_h = 84.0 * sy_;
    const int expected_h = static_cast<int>(std::lround(80.0 * sy_));
    const int strip = static_cast<int>(std::lround(28.0 * sy_));
    const int dock_card_bot = static_cast<int>(std::lround(720.0 - 30.0 * sy_)) - 594;
    const int top_band = std::max(1, static_cast<int>(std::lround(6.0 * sy_)));
    const int lower_top = std::max(y, y + h - strip);
    const int lower_h = (y + h) - lower_top;
    if (lower_h <= 0 || w <= 0) return {};

    const ImageView lower_roi = mask.subview(Rect{x, lower_top, w, lower_h});
    std::vector<Rect> recovered;
    for (const auto& sub : sorted_component_rects(lower_roi)) {
        if (static_cast<double>(sub.w) < min_w || static_cast<double>(sub.w) > max_w ||
            sub.h < static_cast<int>(std::lround(20.0 * sy_))) {
            continue;
        }
        const int card_x = x + sub.x;
        const int card_bot = lower_top + sub.y + sub.h;
        int first_any = -1;
        int first_dense = -1;
        for (int ry = y; ry < card_bot; ++ry) {
            const std::uint8_t* row = mask.row(ry);
            int cnt = 0;
            for (int rx = card_x; rx < card_x + sub.w; ++rx) {
                if (row[rx] != 0) ++cnt;
            }
            if (cnt > 0 && first_any < 0) first_any = ry;
            if (static_cast<double>(cnt) >= 0.45 * static_cast<double>(sub.w) && first_dense < 0) {
                first_dense = ry;
            }
        }
        if (first_any < 0) continue;
        int card_top = first_any;
        int card_h = card_bot - card_top;
        if (static_cast<double>(card_h) > max_h && first_dense >= 0) {
            card_top = first_dense;
            card_h = card_bot - card_top;
        }
        if (static_cast<double>(card_h) > max_h && static_cast<double>(w) > max_w &&
            std::abs(card_bot - dock_card_bot) <= static_cast<int>(std::lround(10.0 * sy_))) {
            card_top = card_bot - expected_h;
            card_h = expected_h;
        }
        if (static_cast<double>(card_h) < min_h || static_cast<double>(card_h) > max_h || card_top < 0) {
            continue;
        }

        int total_on = 0;
        int max_top_row = 0;
        for (int ry = card_top; ry < card_bot; ++ry) {
            const std::uint8_t* row = mask.row(ry);
            int rsum = 0;
            for (int rx = card_x; rx < card_x + sub.w; ++rx) {
                if (row[rx] != 0) ++rsum;
            }
            total_on += rsum;
            if (ry - card_top < top_band) {
                max_top_row = std::max(max_top_row, rsum);
            }
        }
        const double mean_on = static_cast<double>(total_on) / static_cast<double>(card_h * sub.w);
        if (mean_on >= 0.35 && static_cast<double>(max_top_row) >= 0.45 * static_cast<double>(sub.w)) {
            recovered.push_back(Rect{card_x, card_top + 594, sub.w, card_h});
        }
    }
    return recovered;
}

std::vector<Rect> FlowerVision::card_boxes(const ImageView& frame, bool highlighted) const {
    if (frame.empty() || frame.height() <= 594 || frame.channels() < 3) return {};
    const ImageView area = frame.subview(Rect{0, 594, frame.width(), frame.height() - 594});
    const std::array<std::uint8_t, 3> low =
        highlighted ? std::array<std::uint8_t, 3>{84, 95, 99}
                    : std::array<std::uint8_t, 3>{64, 73, 80};
    const std::array<std::uint8_t, 3> high =
        highlighted ? std::array<std::uint8_t, 3>{105, 118, 129}
                    : std::array<std::uint8_t, 3>{86, 94, 102};

    Image mask = in_range_bgr(area, low, high);
    const int ch = area.channels();
    for (int y = 0; y < area.height(); ++y) {
        const std::uint8_t* arow = area.row(y);
        std::uint8_t* mrow = mask.row(y);
        for (int x = 0; x < area.width(); ++x) {
            if (mrow[x] == 0) continue;
            const int b = arow[x * ch + 0];
            const int g = arow[x * ch + 1];
            const int r = arow[x * ch + 2];
            if ((r - g) < 3 || (g - b) < 3) {
                mrow[x] = 0;
            }
        }
    }

    const Image vert = make_rect_kernel(1, 3);
    mask = dilate_binary(erode_binary(mask.view(), vert.view(), 1).view(), vert.view(), 1);
    mask = erode_binary(dilate_binary(mask.view(), vert.view(), 1).view(), vert.view(), 1);

    const double min_w = 75.0 * sx_;
    const double max_w = 83.0 * sx_;
    const double min_h = 76.0 * sy_;
    const double max_h = 84.0 * sy_;

    std::vector<Rect> boxes;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (static_cast<double>(box.w) < min_w || static_cast<double>(box.h) < min_h) {
            continue;
        }
        if (static_cast<double>(box.w) <= max_w && static_cast<double>(box.h) <= max_h) {
            boxes.push_back(Rect{box.x, box.y + 594, box.w, box.h});
        } else {
            auto split = split_card_blob(mask, box.x, box.y, box.w, box.h);
            boxes.insert(boxes.end(), split.begin(), split.end());
        }
    }
    std::sort(boxes.begin(), boxes.end(), [](const Rect& a, const Rect& b) {
        if (a.x != b.x) return a.x < b.x;
        if (a.y != b.y) return a.y < b.y;
        if (a.w != b.w) return a.w < b.w;
        return a.h < b.h;
    });
    return boxes;
}

Image FlowerVision::card_tile(const ImageView& frame, const Rect& box) {
    const ImageView sub = frame.subview(box);
    if (sub.empty()) return {};
    Image bgr = (sub.channels() == 3) ? Image::from_view(sub) : to_bgr24(sub);
    return resize(bgr.view(), 80, 80, InterpMode::Bilinear);
}

std::vector<FlowerStack> FlowerVision::stacks(const ImageView& frame) {
    std::vector<FlowerStack> result;
    unidentified_cards_ = 0;
    if (!loaded_) return result;
    for (const auto& box : card_boxes(frame, false)) {
        const Image tile = card_tile(frame, box);
        const auto match = identify_tile(tile);
        if (!match) {
            ++unidentified_cards_;
            continue;
        }
        FlowerStack st;
        st.name = names_[static_cast<std::size_t>(*match / 2)];
        st.bud = (*match % 2 == 0);
        st.count = read_count(tile);
        st.center = Point{box.x + box.w / 2, box.y + box.h / 2};
        st.card_size = {box.w, box.h};
        result.push_back(std::move(st));
    }
    return result;
}

std::optional<int> FlowerVision::identify_tile(const Image& tile) const {
    if (!loaded_ || icon_count_ < 2 || tile.width() != 80 || tile.height() != 80 || tile.channels() < 3) {
        return std::nullopt;
    }
    std::vector<float> best_scores(static_cast<std::size_t>(icon_count_), -std::numeric_limits<float>::infinity());
    std::array<float, kFeatureDim> cand{};

    for (int y = 2; y < 10; ++y) {
        for (int x = 1; x < 11; ++x) {
            const Image crop32 = resize(tile.subview(Rect{x, y, 69, 69}), 32, 32, InterpMode::Area);
            float cand_energy = 0.0f;
            compute_tile_feature(crop32.view(), cand.data(), cand_energy);
            for (int k = 0; k < icon_count_; ++k) {
                const float* icon = icon_features_.data() + static_cast<std::size_t>(k) * kFeatureDim;
                float dot = 0.0f;
                for (int d = 0; d < kFeatureDim; ++d) {
                    dot += cand[static_cast<std::size_t>(d)] * icon[d];
                }
                const float denom = cand_energy + icon_energy_[static_cast<std::size_t>(k)];
                const float score = (denom > 1e-6f) ? (2.0f * dot / denom) : 0.0f;
                if (score > best_scores[static_cast<std::size_t>(k)]) {
                    best_scores[static_cast<std::size_t>(k)] = score;
                }
            }
        }
    }

    int best_idx = -1;
    float best_val = -std::numeric_limits<float>::infinity();
    float second_val = -std::numeric_limits<float>::infinity();
    for (int k = 0; k < icon_count_; ++k) {
        const float v = best_scores[static_cast<std::size_t>(k)];
        if (v > best_val) {
            second_val = best_val;
            best_val = v;
            best_idx = k;
        } else if (v > second_val) {
            second_val = v;
        }
    }
    if (best_idx >= 0 && best_val >= 0.90f && (best_val - second_val) >= 0.012f) {
        return best_idx;
    }
    return std::nullopt;
}

std::optional<int> FlowerVision::read_count(const Image& tile) const {
    if (!loaded_ || ui_.digit_count <= 0 || tile.width() != 80 || tile.height() != 80 || tile.channels() < 3) {
        return std::nullopt;
    }
    const ImageView roi = tile.subview(Rect{34, 55, 73 - 34, 73 - 55});
    const Image mask = in_range_bgr(roi, {126, 143, 149}, {186, 206, 215});
    std::vector<Rect> boxes;
    for (const auto& box : sorted_component_rects(mask.view())) {
        if (box.h >= 9 && box.h <= 15) {
            boxes.push_back(box);
        }
    }
    if (boxes.empty()) return std::nullopt;
    const double last_cx = static_cast<double>(boxes.back().x) + static_cast<double>(boxes.back().w) / 2.0;
    if (last_cx < 26.0 || last_cx > 32.0) return std::nullopt;

    int number = 0;
    for (const auto& box : boxes) {
        // Extract green channel of roi[box] and resize to (8, 12) with InterpMode::Area.
        Image green_patch(box.w, box.h, PixelFormat::Gray8);
        for (int y = 0; y < box.h; ++y) {
            const std::uint8_t* srow = roi.row(box.y + y);
            std::uint8_t* drow = green_patch.row(y);
            for (int x = 0; x < box.w; ++x) {
                drow[x] = srow[(box.x + x) * roi.channels() + 1];
            }
        }
        const Image digit = resize(green_patch.view(), 8, 12, InterpMode::Area);
        double best_err = std::numeric_limits<double>::infinity();
        int best_idx = -1;
        std::vector<double> errors(static_cast<std::size_t>(ui_.digit_count), 0.0);
        for (int k = 0; k < ui_.digit_count; ++k) {
            const std::uint8_t* tpl = ui_.digits.data() + static_cast<std::size_t>(k) * 96;
            int sum_abs = 0;
            for (int p = 0; p < 96; ++p) {
                sum_abs += std::abs(static_cast<int>(tpl[p]) - static_cast<int>(digit.data()[p]));
            }
            const double err = static_cast<double>(sum_abs) / 96.0;
            errors[static_cast<std::size_t>(k)] = err;
            if (err < best_err) {
                best_err = err;
                best_idx = k;
            }
        }
        if (best_idx < 0 || best_err > 22.0) return std::nullopt;
        const std::int32_t best_label = ui_.labels[static_cast<std::size_t>(best_idx)];
        double other_min = std::numeric_limits<double>::infinity();
        for (int k = 0; k < ui_.digit_count; ++k) {
            if (ui_.labels[static_cast<std::size_t>(k)] != best_label) {
                other_min = std::min(other_min, errors[static_cast<std::size_t>(k)]);
            }
        }
        if ((other_min - best_err) < 2.0) return std::nullopt;
        number = number * 10 + static_cast<int>(best_label);
    }
    return (number > 0) ? std::optional<int>(number) : std::nullopt;
}

} // namespace petit
