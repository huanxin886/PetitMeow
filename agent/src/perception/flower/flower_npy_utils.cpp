#include "flower_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>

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

    // 拒绝 Fortran 列优先布局（兼容 ':' 周围任意空白）。
    if (const std::size_t fpos = header.find("fortran_order"); fpos != std::string::npos) {
        if (const std::size_t fcolon = header.find(':', fpos); fcolon != std::string::npos) {
            std::size_t vpos = fcolon + 1;
            while (vpos < header.size() && (header[vpos] == ' ' || header[vpos] == '\t')) ++vpos;
            if (header.compare(vpos, 4, "True") == 0) {
                return std::nullopt;
            }
        }
    }

    // 解析 'descr'。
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

    // 解析 'shape': (d0, d1, ...)。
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
