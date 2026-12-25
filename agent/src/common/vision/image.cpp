#include "petit/image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "petit/common/vision/color.hpp"
#include "petit/common/vision/connected_components.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/common/vision/resize_area.hpp"

namespace petit {

namespace {

inline std::uint8_t clamp_u8(double v) {
    if (!std::isfinite(v) || v <= 0.0) {
        return 0;
    }
    if (v >= 255.0) {
        return 255;
    }
    return static_cast<std::uint8_t>(std::lround(v));
}

// OpenCV INTER_CUBIC 使用 Keys 三次卷积核 (a = -0.75)。
inline double cubic_weight(double x) {
    constexpr double a = -0.75;
    const double ax = std::abs(x);
    if (ax <= 1.0) {
        return ((a + 2.0) * ax - (a + 3.0)) * ax * ax + 1.0;
    }
    if (ax < 2.0) {
        return ((a * ax - 5.0 * a) * ax + 8.0 * a) * ax - 4.0 * a;
    }
    return 0.0;
}

Image resize_nearest(const ImageView& src, int dst_w, int dst_h) {
    Image dst(dst_w, dst_h, src.channels());
    const double sx = static_cast<double>(src.width()) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(src.height()) / static_cast<double>(dst_h);
    const int c = src.channels();
    for (int y = 0; y < dst_h; ++y) {
        const int src_y = std::clamp(static_cast<int>(std::floor(y * sy)), 0, src.height() - 1);
        const std::uint8_t* srow = src.row(src_y);
        std::uint8_t* drow = dst.row(y);
        for (int x = 0; x < dst_w; ++x) {
            const int src_x = std::clamp(static_cast<int>(std::floor(x * sx)), 0, src.width() - 1);
            std::memcpy(drow + x * c, srow + src_x * c, static_cast<std::size_t>(c));
        }
    }
    return dst;
}

Image resize_bilinear(const ImageView& src, int dst_w, int dst_h) {
    Image dst(dst_w, dst_h, src.channels());
    const int sw = src.width();
    const int sh = src.height();
    const int c = src.channels();
    const double sx = static_cast<double>(sw) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(sh) / static_cast<double>(dst_h);

    for (int y = 0; y < dst_h; ++y) {
        const double fy = (y + 0.5) * sy - 0.5;
        const int y0 = static_cast<int>(std::floor(fy));
        const double wy = fy - y0;
        const int cy0 = std::clamp(y0, 0, sh - 1);
        const int cy1 = std::clamp(y0 + 1, 0, sh - 1);
        const std::uint8_t* r0 = src.row(cy0);
        const std::uint8_t* r1 = src.row(cy1);
        std::uint8_t* drow = dst.row(y);

        for (int x = 0; x < dst_w; ++x) {
            const double fx = (x + 0.5) * sx - 0.5;
            const int x0 = static_cast<int>(std::floor(fx));
            const double wx = fx - x0;
            const int cx0 = std::clamp(x0, 0, sw - 1);
            const int cx1 = std::clamp(x0 + 1, 0, sw - 1);
            const std::uint8_t* p00 = r0 + cx0 * c;
            const std::uint8_t* p10 = r0 + cx1 * c;
            const std::uint8_t* p01 = r1 + cx0 * c;
            const std::uint8_t* p11 = r1 + cx1 * c;
            for (int k = 0; k < c; ++k) {
                const double top = p00[k] * (1.0 - wx) + p10[k] * wx;
                const double bot = p01[k] * (1.0 - wx) + p11[k] * wx;
                drow[x * c + k] = clamp_u8(top * (1.0 - wy) + bot * wy);
            }
        }
    }
    return dst;
}

// 可分离 Q15/Q7 流式 1 行 L1 缓存 + ARM64 NEON 精确面积加权下采样（实现下沉至 petit_common）。
Image resize_area(const ImageView& src, int dst_w, int dst_h) {
    if (src.empty() || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    if (dst_w >= src.width() && dst_h >= src.height()) {
        return resize_bilinear(src, dst_w, dst_h);
    }
    Image dst(dst_w, dst_h, src.channels());
    (void)common::resize_area_u8(
        src.data(),
        src.width(),
        src.height(),
        src.stride(),
        src.channels(),
        dst.data(),
        dst.width(),
        dst.height(),
        dst.stride());
    return dst;
}

Image resize_bicubic(const ImageView& src, int dst_w, int dst_h) {
    const int sw = src.width();
    const int sh = src.height();
    const int c = src.channels();
    Image dst(dst_w, dst_h, c);
    const double sx = static_cast<double>(sw) / static_cast<double>(dst_w);
    const double sy = static_cast<double>(sh) / static_cast<double>(dst_h);

    for (int y = 0; y < dst_h; ++y) {
        const double fy = (y + 0.5) * sy - 0.5;
        const int iy = static_cast<int>(std::floor(fy));
        double wy[4];
        int cy[4];
        for (int j = 0; j < 4; ++j) {
            wy[j] = cubic_weight(fy - (iy + j - 1));
            cy[j] = std::clamp(iy + j - 1, 0, sh - 1);
        }
        std::uint8_t* drow = dst.row(y);

        for (int x = 0; x < dst_w; ++x) {
            const double fx = (x + 0.5) * sx - 0.5;
            const int ix = static_cast<int>(std::floor(fx));
            double wx[4];
            int cx[4];
            for (int i = 0; i < 4; ++i) {
                wx[i] = cubic_weight(fx - (ix + i - 1));
                cx[i] = std::clamp(ix + i - 1, 0, sw - 1);
            }
            double acc[4] = {0.0, 0.0, 0.0, 0.0};
            for (int j = 0; j < 4; ++j) {
                const std::uint8_t* srow = src.row(cy[j]);
                for (int i = 0; i < 4; ++i) {
                    const double w = wy[j] * wx[i];
                    const std::uint8_t* p = srow + cx[i] * c;
                    for (int k = 0; k < c; ++k) {
                        acc[k] += p[k] * w;
                    }
                }
            }
            for (int k = 0; k < c; ++k) {
                drow[x * c + k] = clamp_u8(acc[k]);
            }
        }
    }
    return dst;
}

// 8-bit BGR -> OpenCV HSV 定点倒数 LUT：
// S = round(255 * diff / max_v) 使用 Q22 倒数表，最大中间积 255 * (255<<22)/255 = 255<<22 < 2^30；
// H = round((base + 30 * delta / diff)) 使用 Q20 倒数表，最大中间积 |30<<20| < 2^25，全程零溢出、零浮点除法。
constexpr int kHsvSShift = 22;
constexpr int kHsvHShift = 20;

constexpr std::array<std::uint32_t, 256> make_hsv_s_div_lut() noexcept {
    std::array<std::uint32_t, 256> lut{};
    lut[0] = 0u;
    for (std::size_t d = 1u; d < 256u; ++d) {
        // 向上取整保证精确半整数 (k + 0.5) 落入 >= 0.5，与 std::lround 远离零舍入完全一致；
        // 邻近非半整数距 0.5 至少 2^22/(2*255) ≈ 8224 >> 255，因此全 256^3 色域 S 精确零误差。
        lut[d] = static_cast<std::uint32_t>(((255ULL << kHsvSShift) + (d - 1u)) / d);
    }
    return lut;
}

constexpr std::array<std::int32_t, 256> make_hsv_h_div_lut() noexcept {
    std::array<std::int32_t, 256> lut{};
    lut[0] = 0;
    for (std::size_t d = 1u; d < 256u; ++d) {
        // 向上取整使 delta*lut[d] 相对精确值的误差落入 (-255, +255)；配合舍入偏移 +255，
        // 总误差恒在 (0, +510)，远小于最近非半整数距 0.5 的最小间距 2^20/(2*255) ≈ 2056，
        // 从而对全部 256^3 BGR 像素精确匹配 std::lround 远离零舍入。
        lut[d] = static_cast<std::int32_t>(((30ULL << kHsvHShift) + (d - 1u)) / d);
    }
    return lut;
}

constexpr std::array<std::uint32_t, 256> kHsvSDivLut = make_hsv_s_div_lut();
constexpr std::array<std::int32_t, 256> kHsvHDivLut = make_hsv_h_div_lut();

inline void bgr_to_hsv_pixel_fast(std::uint8_t b,
                                  std::uint8_t g,
                                  std::uint8_t r,
                                  std::uint8_t& out_h,
                                  std::uint8_t& out_s,
                                  std::uint8_t& out_v) noexcept {
    const int bi = static_cast<int>(b);
    const int gi = static_cast<int>(g);
    const int ri = static_cast<int>(r);
    const int max_v = std::max(bi, std::max(gi, ri));
    const int min_v = std::min(bi, std::min(gi, ri));
    const int diff = max_v - min_v;
    out_v = static_cast<std::uint8_t>(max_v);
    if (diff == 0) {
        out_s = 0u;
        out_h = 0u;
        return;
    }

    const std::uint32_t s_raw =
        (static_cast<std::uint32_t>(diff) * kHsvSDivLut[static_cast<std::size_t>(max_v)] +
         (1u << (kHsvSShift - 1))) >>
        kHsvSShift;
    out_s = static_cast<std::uint8_t>(s_raw > 255u ? 255u : s_raw);

    const std::int32_t h_scale = kHsvHDivLut[static_cast<std::size_t>(diff)];
    std::int32_t h_fixed = 0;
    if (max_v == ri) {
        h_fixed = static_cast<std::int32_t>(gi - bi) * h_scale;
        if (h_fixed < 0) {
            h_fixed += (180 << kHsvHShift);
        }
    } else if (max_v == gi) {
        h_fixed = (60 << kHsvHShift) + static_cast<std::int32_t>(bi - ri) * h_scale;
    } else {
        h_fixed = (120 << kHsvHShift) + static_cast<std::int32_t>(ri - gi) * h_scale;
    }
    int h8 = static_cast<int>((h_fixed + (1 << (kHsvHShift - 1)) + 255) >> kHsvHShift);
    if (h8 >= 180) {
        h8 -= 180;
    }
    out_h = static_cast<std::uint8_t>(h8);
}

inline bool compute_image_byte_size(int width,
                                    int height,
                                    int channels,
                                    std::size_t& out_row_bytes,
                                    std::size_t& out_total_bytes) noexcept {
    if (width <= 0 || height <= 0 || channels <= 0) {
        return false;
    }
    const std::size_t w = static_cast<std::size_t>(width);
    const std::size_t h = static_cast<std::size_t>(height);
    const std::size_t c = static_cast<std::size_t>(channels);
    constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
    if (w > kMax / c) {
        return false;
    }
    const std::size_t row_bytes = w * c;
    if (h > kMax / row_bytes) {
        return false;
    }
    out_row_bytes = row_bytes;
    out_total_bytes = row_bytes * h;
    return true;
}

} // namespace

struct FrameBufferPool::State {
    std::size_t max_slots = kDefaultMaxSlots;
    std::size_t max_buffer_bytes = kDefaultMaxBufferBytes;
    mutable std::mutex mu;
    std::vector<std::vector<std::uint8_t>> free_list;

    State(std::size_t slots, std::size_t max_bytes)
        : max_slots(std::max<std::size_t>(1u, slots)),
          max_buffer_bytes(max_bytes) {
        // 预先预留槽位容量，保证 recycle() 在锁内 push_back 永不分配内存、永不抛异常。
        free_list.reserve(max_slots);
    }

    bool try_acquire(std::size_t required_bytes, std::vector<std::uint8_t>& out_buf) {
        if (required_bytes == 0u || required_bytes > max_buffer_bytes) {
            return false;
        }
        std::size_t best_idx = std::numeric_limits<std::size_t>::max();
        std::size_t best_cap = std::numeric_limits<std::size_t>::max();
        {
            std::lock_guard<std::mutex> lk(mu);
            for (std::size_t i = 0u; i < free_list.size(); ++i) {
                const std::size_t cap = free_list[i].capacity();
                if (cap < required_bytes) {
                    continue;
                }
                // 避免超大分辨率残留缓冲被小图长期占据，超过 2 倍需求视为不适配。
                if (cap > required_bytes * 2u) {
                    continue;
                }
                if (cap < best_cap) {
                    best_cap = cap;
                    best_idx = i;
                    if (cap == required_bytes) {
                        break;
                    }
                }
            }
            if (best_idx == std::numeric_limits<std::size_t>::max()) {
                return false;
            }
            out_buf = std::move(free_list[best_idx]);
            if (best_idx + 1u < free_list.size()) {
                free_list[best_idx] = std::move(free_list.back());
            }
            free_list.pop_back();
        }
        // 同分辨率复用时 size() 已等于 required_bytes，零清零开销；仅尺寸微调时调整逻辑长度。
        if (out_buf.size() != required_bytes) {
            out_buf.resize(required_bytes);
        }
        return true;
    }

    void recycle(std::vector<std::uint8_t>&& buf) noexcept {
        if (buf.capacity() == 0u || buf.capacity() > max_buffer_bytes) {
            return;
        }
        std::vector<std::uint8_t> discarded;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (free_list.size() < max_slots) {
                free_list.push_back(std::move(buf));
                return;
            }
            discarded = std::move(buf);
        }
        // 超出上限的缓冲在锁外释放，缩短临界区。
        discarded.clear();
    }

    std::size_t cached_count() const noexcept {
        std::lock_guard<std::mutex> lk(mu);
        return free_list.size();
    }

    void clear() noexcept {
        std::vector<std::vector<std::uint8_t>> to_free;
        {
            std::lock_guard<std::mutex> lk(mu);
            to_free.swap(free_list);
            free_list.reserve(max_slots);
        }
    }
};

FrameBufferPool::FrameBufferPool(std::size_t max_slots, std::size_t max_buffer_bytes)
    : state_(std::make_shared<State>(max_slots, max_buffer_bytes)) {}

std::size_t FrameBufferPool::cached_count() const noexcept {
    return state_ ? state_->cached_count() : 0u;
}

void FrameBufferPool::clear() noexcept {
    if (state_) {
        state_->clear();
    }
}

Image::Image(int width, int height, int channels, std::uint8_t fill_value) {
    std::size_t row_bytes = 0u;
    std::size_t total_bytes = 0u;
    if (!compute_image_byte_size(width, height, channels, row_bytes, total_bytes)) {
        return;
    }
    width_ = width;
    height_ = height;
    channels_ = channels;
    data_.assign(total_bytes, fill_value);
}

Image::Image(int width,
             int height,
             int channels,
             std::vector<std::uint8_t>&& data,
             std::shared_ptr<FrameBufferPool::State> pool_state) noexcept
    : width_(width),
      height_(height),
      channels_(channels),
      data_(std::move(data)),
      pool_state_(std::move(pool_state)) {}

Image::~Image() {
    release_to_pool();
}

Image::Image(const Image& other)
    : width_(other.width_),
      height_(other.height_),
      channels_(other.channels_),
      data_(other.data_) {
    // 拷贝构造始终持有独立内存（不继承 pool_state_），严守值语义与跨帧隔离。
}

Image& Image::operator=(const Image& other) {
    if (this == &other) {
        return *this;
    }
    // 先拷贝至局部缓冲再归还旧池槽，保证极端 OOM 抛 std::bad_alloc 时维持强异常安全。
    std::vector<std::uint8_t> copied = other.data_;
    release_to_pool();
    width_ = other.width_;
    height_ = other.height_;
    channels_ = other.channels_;
    data_ = std::move(copied);
    return *this;
}

Image::Image(Image&& other) noexcept
    : width_(other.width_),
      height_(other.height_),
      channels_(other.channels_),
      data_(std::move(other.data_)),
      pool_state_(std::move(other.pool_state_)) {
    other.width_ = 0;
    other.height_ = 0;
    other.channels_ = 0;
    other.data_.clear();
}

Image& Image::operator=(Image&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    release_to_pool();
    width_ = other.width_;
    height_ = other.height_;
    channels_ = other.channels_;
    data_ = std::move(other.data_);
    pool_state_ = std::move(other.pool_state_);
    other.width_ = 0;
    other.height_ = 0;
    other.channels_ = 0;
    other.data_.clear();
    return *this;
}

void Image::release_to_pool() noexcept {
    if (pool_state_) {
        if (!data_.empty()) {
            pool_state_->recycle(std::move(data_));
        }
        pool_state_.reset();
    }
}

Image Image::from_view(const ImageView& view) {
    if (view.empty()) {
        return {};
    }
    std::size_t row_bytes = 0u;
    std::size_t total_bytes = 0u;
    if (!compute_image_byte_size(view.width(), view.height(), view.channels(), row_bytes, total_bytes)) {
        return {};
    }
    if (static_cast<std::size_t>(view.stride()) == row_bytes) {
        // 紧凑行布局直接通过指针区间构造，跳过 Image(w,h,c) 先清零再 memcpy 的双重写入。
        std::vector<std::uint8_t> buf(view.data(), view.data() + total_bytes);
        return Image(view.width(), view.height(), view.channels(), std::move(buf));
    }
    Image out(view.width(), view.height(), view.channels());
    for (int y = 0; y < view.height(); ++y) {
        std::memcpy(out.row(y), view.row(y), row_bytes);
    }
    return out;
}

Image Image::from_raw(const std::uint8_t* data, int width, int height, int channels, int stride_bytes) {
    return from_view(ImageView(data, width, height, channels, stride_bytes));
}

Image Image::from_view_pooled(FrameBufferPool& pool, const ImageView& view) {
    if (view.empty()) {
        return {};
    }
    if (!pool.state_) {
        return from_view(view);
    }
    std::size_t row_bytes = 0u;
    std::size_t total_bytes = 0u;
    if (!compute_image_byte_size(view.width(), view.height(), view.channels(), row_bytes, total_bytes)) {
        return {};
    }
    const bool contiguous = (static_cast<std::size_t>(view.stride()) == row_bytes);
    std::vector<std::uint8_t> buf;
    if (pool.state_->try_acquire(total_bytes, buf)) {
        if (contiguous) {
            std::memcpy(buf.data(), view.data(), total_bytes);
        } else {
            for (int y = 0; y < view.height(); ++y) {
                std::memcpy(buf.data() + static_cast<std::size_t>(y) * row_bytes, view.row(y), row_bytes);
            }
        }
    } else if (contiguous) {
        buf.assign(view.data(), view.data() + total_bytes);
    } else {
        buf.resize(total_bytes);
        for (int y = 0; y < view.height(); ++y) {
            std::memcpy(buf.data() + static_cast<std::size_t>(y) * row_bytes, view.row(y), row_bytes);
        }
    }
    return Image(view.width(), view.height(), view.channels(), std::move(buf), pool.state_);
}

Image Image::from_raw_pooled(FrameBufferPool& pool,
                             const std::uint8_t* data,
                             int width,
                             int height,
                             int channels,
                             int stride_bytes) {
    return from_view_pooled(pool, ImageView(data, width, height, channels, stride_bytes));
}

Bgr24View::Bgr24View(const ImageView& src, bool require_contiguous) {
    if (src.empty()) {
        return;
    }
    const bool contiguous_ok = !require_contiguous || (src.stride() == src.width() * 3);
    if (src.channels() == 3 && contiguous_ok) {
        borrowed_ = src;
        return;
    }
    owned_ = to_bgr24(src);
}

void Image::set_bgr(int x, int y, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_ || channels_ < 3) {
        return;
    }
    std::uint8_t* p = ptr(x, y);
    p[0] = b;
    p[1] = g;
    p[2] = r;
    if (channels_ == 4) {
        p[3] = 255;
    }
}

void Image::set_bgra(int x, int y, std::uint8_t b, std::uint8_t g, std::uint8_t r, std::uint8_t a) {
    if (x < 0 || y < 0 || x >= width_ || y >= height_ || channels_ < 4) {
        return;
    }
    std::uint8_t* p = ptr(x, y);
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = a;
}

void Image::fill_bgr(std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    fill_rect_bgr({0, 0, width_, height_}, b, g, r);
}

void Image::fill_rect_bgr(const Rect& rect, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    if (empty() || channels_ < 3) {
        return;
    }
    const Rect rc = rect.clamped(width_, height_);
    for (int y = rc.y; y < rc.bottom(); ++y) {
        std::uint8_t* rptr = row(y);
        for (int x = rc.x; x < rc.right(); ++x) {
            std::uint8_t* p = rptr + x * channels_;
            p[0] = b;
            p[1] = g;
            p[2] = r;
            if (channels_ == 4) {
                p[3] = 255;
            }
        }
    }
}

void bgr_to_hsv_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                      std::uint8_t& out_h, std::uint8_t& out_s, std::uint8_t& out_v) {
    bgr_to_hsv_pixel_fast(b, g, r, out_h, out_s, out_v);
}

Image bgr_to_hsv(const ImageView& src) {
    if (src.empty() || src.channels() < 3) {
        return {};
    }
    const int w = src.width();
    const int h = src.height();
    const int sc = src.channels();
    Image out(w, h, 3);
    if (sc == 3) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* sp = src.row(y);
            std::uint8_t* dp = out.row(y);
            for (int x = 0; x < w; ++x, sp += 3, dp += 3) {
                bgr_to_hsv_pixel_fast(sp[0], sp[1], sp[2], dp[0], dp[1], dp[2]);
            }
        }
        return out;
    }
    if (sc == 4) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* sp = src.row(y);
            std::uint8_t* dp = out.row(y);
            for (int x = 0; x < w; ++x, sp += 4, dp += 3) {
                bgr_to_hsv_pixel_fast(sp[0], sp[1], sp[2], dp[0], dp[1], dp[2]);
            }
        }
        return out;
    }
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            std::uint8_t* dp = drow + static_cast<std::size_t>(x) * 3u;
            bgr_to_hsv_pixel_fast(sp[0], sp[1], sp[2], dp[0], dp[1], dp[2]);
        }
    }
    return out;
}

Image to_bgr24(const ImageView& src) {
    if (src.empty()) {
        return {};
    }
    if (src.channels() == 3) {
        return Image::from_view(src);
    }
    const int w = src.width();
    const int h = src.height();
    const int sc = src.channels();
    Image out(w, h, 3);
    if (sc == 1) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* srow = src.row(y);
            std::uint8_t* dp = out.row(y);
            for (int x = 0; x < w; ++x, dp += 3) {
                const std::uint8_t g = srow[x];
                dp[0] = g;
                dp[1] = g;
                dp[2] = g;
            }
        }
        return out;
    }
    if (sc == 4) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* sp = src.row(y);
            std::uint8_t* dp = out.row(y);
            for (int x = 0; x < w; ++x, sp += 4, dp += 3) {
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
            }
        }
        return out;
    }
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* dp = out.row(y);
        for (int x = 0; x < w; ++x, dp += 3) {
            const std::uint8_t* sp = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return out;
}

Image to_bgr24(Image&& src) {
    if (src.empty()) {
        return {};
    }
    if (src.channels() == 3) {
        // 具名右值引用形参需显式 std::move 触发零拷贝移动构造，保持值语义所有权。
        return std::move(src);
    }
    return to_bgr24(src.view());
}

Image to_gray8(const ImageView& src) {
    if (src.empty()) {
        return {};
    }
    if (src.channels() == 1) {
        return Image::from_view(src);
    }
    Image out(src.width(), src.height(), 1);
    const int sc = src.channels();
    for (int y = 0; y < src.height(); ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < src.width(); ++x) {
            const std::uint8_t* sp = srow + x * sc;
            drow[x] = clamp_u8(common::luma_rec601(sp[0], sp[1], sp[2]));
        }
    }
    return out;
}

Image extract_alpha_channel(const ImageView& src) {
    if (src.empty()) {
        return {};
    }
    if (src.channels() < 4) {
        return Image(src.width(), src.height(), 1, 255);
    }
    Image out(src.width(), src.height(), 1);
    for (int y = 0; y < src.height(); ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = out.row(y);
        for (int x = 0; x < src.width(); ++x) {
            drow[x] = srow[x * 4 + 3];
        }
    }
    return out;
}

Image resize(const ImageView& src, int dst_w, int dst_h, InterpMode mode) {
    if (src.empty() || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    if (src.width() == dst_w && src.height() == dst_h) {
        return Image::from_view(src);
    }
    switch (mode) {
    case InterpMode::Nearest:
        return resize_nearest(src, dst_w, dst_h);
    case InterpMode::Bilinear:
        return resize_bilinear(src, dst_w, dst_h);
    case InterpMode::Area:
        return resize_area(src, dst_w, dst_h);
    case InterpMode::Bicubic:
        return resize_bicubic(src, dst_w, dst_h);
    }
    return resize_bilinear(src, dst_w, dst_h);
}

Image make_rect_kernel(int width, int height) {
    if (width <= 0 || height <= 0) {
        return {};
    }
    return Image(width, height, 1, 1);
}

Image make_ellipse_kernel(int width, int height) {
    if (width <= 0 || height <= 0) {
        return {};
    }
    Image k(width, height, 1, 0);
    const int rx = width / 2;
    const int ry = height / 2;
    if (rx == 0 || ry == 0) {
        return Image(width, height, 1, 1);
    }
    const double rx2 = static_cast<double>(rx * rx);
    const double ry2 = static_cast<double>(ry * ry);
    for (int y = 0; y < height; ++y) {
        const double dy = static_cast<double>(y - ry);
        std::uint8_t* row = k.row(y);
        for (int x = 0; x < width; ++x) {
            const double dx = static_cast<double>(x - rx);
            // 与 OpenCV getStructuringElement(MORPH_ELLIPSE) 几何一致。
            if ((dx * dx) / rx2 + (dy * dy) / ry2 <= 1.0 + 1e-9) {
                row[x] = 1;
            }
        }
    }
    return k;
}

Image dilate_binary(const ImageView& mask, const ImageView& kernel, int iterations) {
    if (mask.empty() || mask.channels() != 1) {
        return {};
    }
    if (kernel.empty() || kernel.channels() != 1 || iterations <= 0) {
        return Image::from_view(mask);
    }
    const int w = mask.width();
    const int h = mask.height();
    const int ax = kernel.width() / 2;
    const int ay = kernel.height() / 2;

    // 将核按行压缩成水平区间 [x0, x1]，无论前景稀疏还是密集都能以极少分支批量填充。
    struct RowSpan {
        int dy = 0;
        int dx0 = 0;
        int dx1 = 0;
    };
    std::vector<RowSpan> spans;
    for (int ky = 0; ky < kernel.height(); ++ky) {
        const std::uint8_t* krow = kernel.row(ky);
        int x = 0;
        while (x < kernel.width()) {
            while (x < kernel.width() && krow[x] == 0) {
                ++x;
            }
            if (x >= kernel.width()) {
                break;
            }
            const int start = x;
            while (x < kernel.width() && krow[x] != 0) {
                ++x;
            }
            spans.push_back({ky - ay, start - ax, x - 1 - ax});
        }
    }

    Image cur = Image::from_view(mask);
    Image next(w, h, 1, 0);
    for (int iter = 0; iter < iterations; ++iter) {
        std::fill(next.data(), next.data() + next.byte_size(), std::uint8_t{0});
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* srow = cur.row(y);
            int x = 0;
            while (x < w) {
                while (x < w && srow[x] == 0) {
                    ++x;
                }
                if (x >= w) {
                    break;
                }
                const int run_start = x;
                while (x < w && srow[x] != 0) {
                    ++x;
                }
                const int run_end = x - 1;
                // 连续前景游程一次性按核行区间扩宽，避免大面积沙滩铺屏时 O(W*H*K^2) 退化。
                for (const RowSpan& sp : spans) {
                    const int ny = y + sp.dy;
                    if (ny < 0 || ny >= h) {
                        continue;
                    }
                    const int nx0 = std::max(0, run_start + sp.dx0);
                    const int nx1 = std::min(w - 1, run_end + sp.dx1);
                    if (nx0 <= nx1) {
                        std::memset(next.row(ny) + nx0, 255, static_cast<std::size_t>(nx1 - nx0 + 1));
                    }
                }
            }
        }
        std::swap(cur, next);
    }
    return cur;
}

int count_nonzero(const ImageView& mask) {
    return common::mask_count_nonzero(mask);
}

int count_nonzero(const ImageView& mask, const Rect& roi) {
    return common::mask_count_nonzero(mask, 0, roi);
}

std::vector<ComponentStat> connected_components(const ImageView& binary_mask) {
    std::vector<ComponentStat> result;
    if (binary_mask.empty() || binary_mask.channels() != 1) {
        return result;
    }
    const auto comps = common::find_connected_components(
        common::GrayView{binary_mask.data(), binary_mask.width(), binary_mask.height(), binary_mask.stride()},
        common::Connectivity::Eight);
    result.reserve(comps.size());
    for (const auto& c : comps) {
        result.push_back({c.x, c.y, c.w, c.h, c.area});
    }
    return result;
}

} // namespace petit
