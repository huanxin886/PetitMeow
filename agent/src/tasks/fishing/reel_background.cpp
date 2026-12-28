#include "petit/reel_background.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

#include "petit/nav/homography_stitch.hpp"

namespace petit {

namespace {

// 水平 1D 滑动窗口最大值（BORDER_CONSTANT=0，非负 uint8 灰度图等价于零填充外扩）。
void dilate_1d_horizontal_u8(const ImageView& src, int half_w, Image& dst) {
    const int w = src.width();
    const int h = src.height();
    dst = Image(w, h, PixelFormat::Gray8, 0);
    if (half_w <= 0) {
        for (int y = 0; y < h; ++y) {
            std::memcpy(dst.row(y), src.row(y), static_cast<std::size_t>(w));
        }
        return;
    }

    std::vector<int> dq(static_cast<std::size_t>(w + 2));
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* srow = src.row(y);
        std::uint8_t* drow = dst.row(y);
        int head = 0;
        int tail = 0;
        int next_push = 0;
        for (int x = 0; x < w; ++x) {
            const int hi = std::min(w - 1, x + half_w);
            while (next_push <= hi) {
                const std::uint8_t val = srow[next_push];
                while (tail > head && srow[dq[static_cast<std::size_t>(tail - 1)]] <= val) {
                    --tail;
                }
                dq[static_cast<std::size_t>(tail++)] = next_push;
                ++next_push;
            }
            const int lo = x - half_w;
            while (head < tail && dq[static_cast<std::size_t>(head)] < lo) {
                ++head;
            }
            drow[x] = (head < tail) ? srow[dq[static_cast<std::size_t>(head)]] : 0;
        }
    }
}

Image pixelwise_min_gray8(const ImageView& a, const ImageView& b) {
    const int w = std::min(a.width(), b.width());
    const int h = std::min(a.height(), b.height());
    Image out(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* ar = a.row(y);
        const std::uint8_t* br = b.row(y);
        std::uint8_t* dr = out.row(y);
        for (int x = 0; x < w; ++x) {
            dr[x] = std::min(ar[x], br[x]);
        }
    }
    return out;
}

} // namespace

ReelBackgroundModel::ReelBackgroundModel(Rect bounds, double scale) {
    set_bounds(bounds, scale);
}

void ReelBackgroundModel::set_bounds(Rect bounds, double scale) {
    const double clamped_scale = std::max(0.25, std::isfinite(scale) ? scale : 1.0);
    if (bounds_ == bounds && std::abs(scale_ - clamped_scale) < 1e-6) {
        return;
    }
    bounds_ = bounds;
    scale_ = clamped_scale;
    sw_ = std::max(16, bounds_.w / kSubsample);
    sh_ = std::max(16, bounds_.h / kSubsample);
    reset();
}

void ReelBackgroundModel::reset() {
    history_.clear();
    locked_bg_.reset();
    last_observe_ts_ = -1e9;
    last_shift_ = {0, 0};
    last_response_ = 0.0;
}

bool ReelBackgroundModel::valid_frame(const ImageView& frame) const noexcept {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    return bounds_.x >= 0 && bounds_.y >= 0 && bounds_.w >= 32 && bounds_.h >= 32 &&
           bounds_.right() <= frame.width() && bounds_.bottom() <= frame.height();
}

Image ReelBackgroundModel::extract_small_gray(const ImageView& frame) const {
    const int sub_w = (bounds_.w + kSubsample - 1) / kSubsample;
    const int sub_h = (bounds_.h + kSubsample - 1) / kSubsample;
    const int sc = frame.channels();
    Image sub(sub_w, sub_h, PixelFormat::Gray8, 0);
    for (int sy = 0; sy < sub_h; ++sy) {
        const int fy = bounds_.y + sy * kSubsample;
        const std::uint8_t* srow = frame.row(fy);
        std::uint8_t* drow = sub.row(sy);
        for (int sx = 0; sx < sub_w; ++sx) {
            const int fx = bounds_.x + sx * kSubsample;
            const std::uint8_t* p = srow + static_cast<std::size_t>(fx) * static_cast<std::size_t>(sc);
            // 与 OpenCV BGR2GRAY 一致的整数定点亮度加权
            const int gray = (29 * static_cast<int>(p[0]) +
                              150 * static_cast<int>(p[1]) +
                              77 * static_cast<int>(p[2]) + 128) >> 8;
            drow[sx] = static_cast<std::uint8_t>(std::clamp(gray, 0, 255));
        }
    }
    if (sub_w != sw_ || sub_h != sh_) {
        return resize(sub.view(), sw_, sh_, InterpMode::Area);
    }
    return sub;
}

void ReelBackgroundModel::extract_red_maps(const ImageView& frame,
                                           Image& out_red_pos,
                                           Image& out_rg_pos) const {
    const int rw = bounds_.w;
    const int rh = bounds_.h;
    const int sc = frame.channels();
    out_red_pos = Image(rw, rh, PixelFormat::Gray8, 0);
    out_rg_pos = Image(rw, rh, PixelFormat::Gray8, 0);
    for (int y = 0; y < rh; ++y) {
        const std::uint8_t* srow = frame.row(bounds_.y + y) +
                                   static_cast<std::size_t>(bounds_.x) * static_cast<std::size_t>(sc);
        std::uint8_t* rrow = out_red_pos.row(y);
        std::uint8_t* rgrow = out_rg_pos.row(y);
        for (int x = 0; x < rw; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mgb = std::max(g, b);
            rrow[x] = (r > mgb) ? static_cast<std::uint8_t>(r - mgb) : 0;
            rgrow[x] = (r > g) ? static_cast<std::uint8_t>(r - g) : 0;
        }
    }
}

Image ReelBackgroundModel::shift_gray8(const ImageView& img, int dx, int dy) {
    if (img.empty() || img.channels() != 1) {
        return {};
    }
    if (dx == 0 && dy == 0) {
        return Image::from_view(img);
    }
    const int w = img.width();
    const int h = img.height();
    Image out(w, h, PixelFormat::Gray8, 0);
    const int sx0 = std::max(0, -dx);
    const int sx1 = std::min(w, w - dx);
    const int sy0 = std::max(0, -dy);
    const int sy1 = std::min(h, h - dy);
    const int dx0 = std::max(0, dx);
    const int dy0 = std::max(0, dy);
    if (sx1 > sx0 && sy1 > sy0) {
        const std::size_t copy_bytes = static_cast<std::size_t>(sx1 - sx0);
        for (int row = 0; row < (sy1 - sy0); ++row) {
            std::memcpy(out.row(dy0 + row) + dx0, img.row(sy0 + row) + sx0, copy_bytes);
        }
    }
    return out;
}

Image ReelBackgroundModel::dilate_gray8_ellipse(const ImageView& src, int ksize) {
    if (src.empty() || src.channels() != 1) {
        return {};
    }
    const int k = std::max(3, ksize | 1);
    const int rad = k / 2;
    const Image kernel = make_ellipse_kernel(k, k);

    // 椭圆核每一行都是关于中心对称的连续线段 [-half_w, +half_w]，
    // 对少量唯一半宽各执行一次 O(W*H) 水平单调队列最大值，再纵向聚合即可实现精确椭圆灰度膨胀。
    std::vector<int> row_half_w(static_cast<std::size_t>(k), -1);
    std::map<int, Image> horiz_cache;
    for (int ky = 0; ky < k; ++ky) {
        const std::uint8_t* krow = kernel.row(ky);
        int first = -1;
        int last = -1;
        for (int kx = 0; kx < k; ++kx) {
            if (krow[kx] != 0) {
                if (first < 0) first = kx;
                last = kx;
            }
        }
        if (first >= 0 && last >= first) {
            const int hw = std::max(rad - first, last - rad);
            row_half_w[static_cast<std::size_t>(ky)] = hw;
            if (horiz_cache.find(hw) == horiz_cache.end()) {
                Image hbuf;
                dilate_1d_horizontal_u8(src, hw, hbuf);
                horiz_cache.emplace(hw, std::move(hbuf));
            }
        }
    }

    const int w = src.width();
    const int h = src.height();
    Image out(w, h, PixelFormat::Gray8, 0);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* drow = out.row(y);
        for (int ky = 0; ky < k; ++ky) {
            const int hw = row_half_w[static_cast<std::size_t>(ky)];
            if (hw < 0) continue;
            const int sy = y + (ky - rad);
            if (sy < 0 || sy >= h) continue;
            const std::uint8_t* hrow = horiz_cache.at(hw).row(sy);
            for (int x = 0; x < w; ++x) {
                if (hrow[x] > drow[x]) {
                    drow[x] = hrow[x];
                }
            }
        }
    }
    return out;
}

bool ReelBackgroundModel::align_shift(const ImageView& src_small,
                                      const ImageView& dst_small,
                                      int& out_dx,
                                      int& out_dy,
                                      double& out_resp) const {
    out_dx = 0;
    out_dy = 0;
    out_resp = 0.0;
    if (src_small.empty() || dst_small.empty()) {
        return false;
    }
    // 极低纹理平坦画面（黑屏、纯色水面）直接保守 fail-open，避免随机相位峰误对齐。
    if (patch_gray_std(src_small) < 1.5 || patch_gray_std(dst_small) < 1.5) {
        return false;
    }
    // 拉线背景膨胀半径已达 ±4.5px（kDilateKsize720=9），128×64 相位相关亚像素精度 <1px 且将 FFT 蝶形数压低 5×。
    const auto pc = nav::phase_correlate(src_small, dst_small, /*max_fft_side=*/128);
    if (!pc.valid || !std::isfinite(pc.dx) || !std::isfinite(pc.dy) || !std::isfinite(pc.response)) {
        return false;
    }
    const double sx_ratio = static_cast<double>(bounds_.w) / static_cast<double>(std::max(1, sw_));
    const double sy_ratio = static_cast<double>(bounds_.h) / static_cast<double>(std::max(1, sh_));
    const int dx = static_cast<int>(std::lround(pc.dx * sx_ratio));
    const int dy = static_cast<int>(std::lround(pc.dy * sy_ratio));
    const int max_dx = std::max(32, static_cast<int>(std::lround(static_cast<double>(kMaxShiftX720) * scale_)));
    const int max_dy = std::max(24, static_cast<int>(std::lround(static_cast<double>(kMaxShiftY720) * scale_)));

    out_dx = dx;
    out_dy = dy;
    out_resp = pc.response;
    if (pc.response < kMinPhaseResponse || std::abs(dx) > max_dx || std::abs(dy) > max_dy) {
        return false;
    }
    // 128×64 轻量 FFT 噪底略高于 256 网格，补一次步长 6 的重叠区灰度 ZNCC 核验（~300 像素，<0.01ms），
    // 对完全不相关画面/镜头剧烈跳变严格 fail-open，同时保持 5× FFT 提速与真平移零拒识。
    const int sdx = static_cast<int>(std::lround(pc.dx));
    const int sdy = static_cast<int>(std::lround(pc.dy));
    const int cw = std::min(src_small.width(), dst_small.width());
    const int ch = std::min(src_small.height(), dst_small.height());
    const int dx0 = std::max(0, sdx);
    const int dy0 = std::max(0, sdy);
    const int dx1 = std::min(cw, cw + sdx);
    const int dy1 = std::min(ch, ch + sdy);
    double sum_a = 0.0, sum_b = 0.0, sum_aa = 0.0, sum_bb = 0.0, sum_ab = 0.0;
    int cnt = 0;
    for (int y = dy0; y < dy1; y += 6) {
        const std::uint8_t* arow = src_small.row(y - sdy);
        const std::uint8_t* brow = dst_small.row(y);
        for (int x = dx0; x < dx1; x += 6) {
            const double av = static_cast<double>(arow[x - sdx]);
            const double bv = static_cast<double>(brow[x]);
            sum_a += av;
            sum_b += bv;
            sum_aa += av * av;
            sum_bb += bv * bv;
            sum_ab += av * bv;
            ++cnt;
        }
    }
    if (cnt < 24) {
        return false;
    }
    const double n = static_cast<double>(cnt);
    const double va = sum_aa - (sum_a * sum_a) / n;
    const double vb = sum_bb - (sum_b * sum_b) / n;
    if (va <= 1e-6 || vb <= 1e-6) {
        return false;
    }
    const double zncc = (sum_ab - (sum_a * sum_b) / n) / std::sqrt(va * vb);
    return zncc >= 0.30;
}

bool ReelBackgroundModel::observe_safe(double ts_s, const ImageView& frame) {
    if (!std::isfinite(ts_s) || (ts_s - last_observe_ts_) < kObserveIntervalS) {
        return false;
    }
    if (!valid_frame(frame)) {
        return false;
    }
    last_observe_ts_ = ts_s;

    HistoryEntry entry{};
    entry.ts_s = ts_s;
    entry.small_gray = extract_small_gray(frame);
    extract_red_maps(frame, entry.red_pos, entry.rg_pos);
    history_.push_back(std::move(entry));
    while (history_.size() > kMaxHistory) {
        history_.pop_front();
    }

    const HistoryEntry& latest = history_.back();
    const HistoryEntry* old_ptr = &history_.front();
    for (const auto& item : history_) {
        if ((ts_s - item.ts_s) >= kMinSpanS) {
            old_ptr = &item;
        }
    }

    Image min_red;
    Image min_rg;
    if (old_ptr == &latest) {
        min_red = latest.red_pos.clone();
        min_rg = latest.rg_pos.clone();
    } else {
        int dx = 0;
        int dy = 0;
        double resp = 0.0;
        if (align_shift(old_ptr->small_gray.view(), latest.small_gray.view(), dx, dy, resp)) {
            const Image shifted_red = shift_gray8(old_ptr->red_pos.view(), dx, dy);
            const Image shifted_rg = shift_gray8(old_ptr->rg_pos.view(), dx, dy);
            min_red = pixelwise_min_gray8(shifted_red.view(), latest.red_pos.view());
            min_rg = pixelwise_min_gray8(shifted_rg.view(), latest.rg_pos.view());
        } else {
            min_red = latest.red_pos.clone();
            min_rg = latest.rg_pos.clone();
        }
    }

    const int dil_k = std::max(kDilateKsize720, static_cast<int>(std::lround(kDilateKsize720 * scale_)) | 1);
    LockedBaseline next{};
    next.ref_small = latest.small_gray.clone();
    next.dil_red = dilate_gray8_ellipse(min_red.view(), dil_k);
    next.dil_rg = dilate_gray8_ellipse(min_rg.view(), dil_k);
    locked_bg_ = std::move(next);
    return true;
}

std::optional<AlignedReelBackground> ReelBackgroundModel::aligned_bg(const ImageView& frame) {
    const auto view = aligned_bg_view(frame);
    if (!view.has_value()) {
        return std::nullopt;
    }
    AlignedReelBackground out{};
    out.bg_red = shift_gray8(view->bg_red, view->shift_dx, view->shift_dy);
    out.bg_rg = shift_gray8(view->bg_rg, view->shift_dx, view->shift_dy);
    out.bounds = view->bounds;
    out.min_delta_red = view->min_delta_red;
    return out;
}

std::optional<AlignedReelBackgroundView> ReelBackgroundModel::aligned_bg_view(const ImageView& frame) {
    if (!locked_bg_.has_value() || !valid_frame(frame)) {
        return std::nullopt;
    }
    const Image cur_small = extract_small_gray(frame);
    int dx = 0;
    int dy = 0;
    double resp = 0.0;
    const bool ok = align_shift(locked_bg_->ref_small.view(), cur_small.view(), dx, dy, resp);
    last_shift_ = {dx, dy};
    last_response_ = resp;
    if (!ok) {
        return std::nullopt;
    }
    AlignedReelBackgroundView out{};
    out.bg_red = locked_bg_->dil_red.view();
    out.bg_rg = locked_bg_->dil_rg.view();
    out.bounds = bounds_;
    out.shift_dx = dx;
    out.shift_dy = dy;
    out.min_delta_red = kMinDeltaRed;
    return out;
}

} // namespace petit
