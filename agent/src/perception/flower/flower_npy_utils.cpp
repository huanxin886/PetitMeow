#include "flower_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "petit/common/io/npy_reader.hpp"
#include "petit/common/math/stats.hpp"

namespace petit::flower_detail {

std::size_t NpyArray::total_elements() const {
    if (shape.empty()) return 0;
    std::size_t n = 1;
    for (std::size_t d : shape) {
        if (d == 0) return 0;
        if (n > std::numeric_limits<std::size_t>::max() / d) return 0;
        n *= d;
    }
    return n;
}

std::optional<NpyArray> load_npy_file(const std::filesystem::path& path) {
    auto res = common::load_npy_buffer(path);
    if (!res.ok() || res.value.fortran_order) {
        return std::nullopt;
    }
    if (res.value.dtype != common::NpyDType::UInt8 &&
        res.value.dtype != common::NpyDType::Int32) {
        return std::nullopt;
    }
    NpyArray out;
    out.descr = std::move(res.value.descr);
    out.shape = std::move(res.value.shape);
    out.raw = std::move(res.value.raw_bytes);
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
    return common::median_small(vals);
}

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

} // namespace petit::flower_detail
