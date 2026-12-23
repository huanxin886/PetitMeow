#include "petit/pitch_control.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <utility>

#include "petit/common/math/angle.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

using common::kPi;
constexpr int kFlowWorkWidth = 320;

double focal_length_720(double fov_y_deg) noexcept {
    const double clamped = std::clamp(fov_y_deg, 10.0, 120.0);
    const double half_rad = (clamped * 0.5) * (kPi / 180.0);
    return 720.0 / (2.0 * std::tan(half_rad));
}

double median_of(std::vector<double> vals) {
    if (vals.empty()) return 0.0;
    const std::size_t n = vals.size();
    const std::size_t mid = n / 2;
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
    const double hi = vals[mid];
    if ((n & 1u) != 0u) return hi;
    const double lo = *std::max_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid));
    return 0.5 * (lo + hi);
}

// 转为工作分辨率（宽 <= 320，保持纵横比）灰度图，返回 (gray, scale_to_720)。
std::pair<Image, double> prepare_flow_gray(const ImageView& src) {
    if (src.empty()) return {{}, 1.0};
    Image gray = (src.channels() == 1) ? Image::from_view(src) : to_gray8(src);
    const int sw = gray.width();
    const int sh = gray.height();
    if (sw <= 0 || sh <= 0) return {{}, 1.0};
    if (sw > kFlowWorkWidth) {
        const int dw = kFlowWorkWidth;
        const int dh = std::max(90, static_cast<int>(std::lround(
                                        static_cast<double>(dw) * static_cast<double>(sh) /
                                        static_cast<double>(sw))));
        gray = resize(gray.view(), dw, dh, InterpMode::Area);
    }
    const double scale_to_720 = 720.0 / static_cast<double>(std::max(1, gray.height()));
    return {std::move(gray), scale_to_720};
}

// 计算单块 (patch_size x patch_size) 在目标图偏移 (dx, dy) 处的零均值归一化互相关 (ZNCC)。
double compute_patch_zncc(const Image& img_a,
                          const Image& img_b,
                          int ax,
                          int ay,
                          int bx,
                          int by,
                          int patch_size,
                          double mean_a,
                          double denom_a) noexcept {
    if (bx < 0 || by < 0 || bx + patch_size > img_b.width() || by + patch_size > img_b.height()) {
        return -2.0;
    }
    const int n = patch_size * patch_size;
    double sum_b = 0.0;
    for (int r = 0; r < patch_size; ++r) {
        const std::uint8_t* rb = img_b.row(by + r) + bx;
        for (int c = 0; c < patch_size; ++c) {
            sum_b += static_cast<double>(rb[c]);
        }
    }
    const double mean_b = sum_b / static_cast<double>(n);
    double num = 0.0;
    double ss_b = 0.0;
    for (int r = 0; r < patch_size; ++r) {
        const std::uint8_t* ra = img_a.row(ay + r) + ax;
        const std::uint8_t* rb = img_b.row(by + r) + bx;
        for (int c = 0; c < patch_size; ++c) {
            const double da = static_cast<double>(ra[c]) - mean_a;
            const double db = static_cast<double>(rb[c]) - mean_b;
            num += da * db;
            ss_b += db * db;
        }
    }
    const double denom = denom_a * std::sqrt(ss_b);
    if (denom <= 1e-6) return -2.0;
    return num / denom;
}

double parabolic_subpixel(double vm, double v0, double vp) noexcept {
    const double denom = vm - 2.0 * v0 + vp;
    if (!std::isfinite(denom) || std::abs(denom) <= 1e-6) return 0.0;
    return std::clamp(0.5 * (vm - vp) / denom, -0.5, 0.5);
}

struct PatchMotion {
    double dx = 0.0;
    double dy = 0.0;
    double ncc = 0.0;
};

} // namespace

double pitch_flow_px_to_angle_deg(double dy_720, double fov_y_deg) noexcept {
    return std::atan2(dy_720, focal_length_720(fov_y_deg)) * (180.0 / kPi);
}

Image build_pitch_background_mask(int width, int height, PitchZone zone) {
    if (width <= 0 || height <= 0) return {};
    Image mask(width, height, PixelFormat::Gray8, 255);
    const int top_cut = static_cast<int>(std::lround(height * (zone == PitchZone::Lower ? 0.52 : 0.14)));
    const int bot_cut = static_cast<int>(std::lround(height * 0.86));
    const int left_cut = static_cast<int>(std::lround(width * 0.04));
    const int right_cut = static_cast<int>(std::lround(width * 0.96));

    const int tl_y = static_cast<int>(std::lround(height * 0.42));
    const int tl_x = static_cast<int>(std::lround(width * 0.24));
    const int bl_y = static_cast<int>(std::lround(height * 0.66));
    const int bl_x = static_cast<int>(std::lround(width * 0.24));
    const int br_y = static_cast<int>(std::lround(height * 0.66));
    const int br_x = static_cast<int>(std::lround(width * 0.78));

    const int char_y0 = static_cast<int>(std::lround(height * 0.26));
    const int char_y1 = bot_cut;
    const int char_x0 = static_cast<int>(std::lround(width * 0.36));
    const int char_x1 = static_cast<int>(std::lround(width * 0.64));

    for (int y = 0; y < height; ++y) {
        std::uint8_t* row = mask.row(y);
        if (y < top_cut || y >= bot_cut) {
            std::fill_n(row, width, std::uint8_t{0});
            continue;
        }
        for (int x = 0; x < width; ++x) {
            if (x < left_cut || x >= right_cut) {
                row[x] = 0;
                continue;
            }
            if (zone == PitchZone::Full && y < tl_y && x < tl_x) {
                row[x] = 0;
                continue;
            }
            if (y >= bl_y && x < bl_x) {
                row[x] = 0;
                continue;
            }
            if (y >= br_y && x >= br_x) {
                row[x] = 0;
                continue;
            }
            if (y >= char_y0 && y < char_y1 && x >= char_x0 && x < char_x1) {
                row[x] = 0;
                continue;
            }
        }
    }
    return mask;
}

void inspect_pitch_background_texture(const ImageView& frame,
                                      double& out_bg_std,
                                      double& out_vert_grad,
                                      PitchZone zone) {
    out_bg_std = 0.0;
    out_vert_grad = 0.0;
    if (frame.empty()) return;
    auto [gray, unused_scale] = prepare_flow_gray(frame);
    (void)unused_scale;
    const int w = gray.width();
    const int h = gray.height();
    if (w < 8 || h < 8) return;

    const Image mask = build_pitch_background_mask(w, h, zone);
    double sum = 0.0;
    double sum_sq = 0.0;
    std::size_t count = 0;
    double vgrad_sum = 0.0;
    std::size_t vgrad_count = 0;

    for (int y = 0; y < h; ++y) {
        const std::uint8_t* mr = mask.row(y);
        const std::uint8_t* gr = gray.row(y);
        const std::uint8_t* gr_up = (y > 0) ? gray.row(y - 1) : nullptr;
        const std::uint8_t* gr_dn = (y + 1 < h) ? gray.row(y + 1) : nullptr;
        for (int x = 0; x < w; ++x) {
            if (mr[x] == 0) continue;
            const double v = static_cast<double>(gr[x]);
            sum += v;
            sum_sq += v * v;
            ++count;
            if (gr_up != nullptr && gr_dn != nullptr &&
                mask.row(y - 1)[x] != 0 && mask.row(y + 1)[x] != 0) {
                vgrad_sum += std::abs(static_cast<double>(gr_dn[x]) - static_cast<double>(gr_up[x])) * 0.5;
                ++vgrad_count;
            }
        }
    }
    if (count > 0) {
        const double mean = sum / static_cast<double>(count);
        const double var = std::max(0.0, (sum_sq / static_cast<double>(count)) - mean * mean);
        out_bg_std = std::sqrt(var);
    }
    if (vgrad_count > 0) {
        out_vert_grad = vgrad_sum / static_cast<double>(vgrad_count);
    }
}

PitchFlowSample measure_vertical_pitch_shift(const ImageView& prev_frame,
                                             const ImageView& curr_frame,
                                             int expected_dir,
                                             PitchZone zone) {
    PitchFlowSample out{};
    if (prev_frame.empty() || curr_frame.empty() ||
        prev_frame.width() != curr_frame.width() ||
        prev_frame.height() != curr_frame.height()) {
        return out;
    }

    auto [prev_gray, scale_to_720] = prepare_flow_gray(prev_frame);
    auto [curr_gray, unused_scale] = prepare_flow_gray(curr_frame);
    (void)unused_scale;
    const int w = prev_gray.width();
    const int h = prev_gray.height();
    if (w < 32 || h < 32 || curr_gray.width() != w || curr_gray.height() != h) {
        return out;
    }

    const Image mask = build_pitch_background_mask(w, h, zone);
    double sum_p = 0.0;
    double sum_sq_p = 0.0;
    double abs_diff_sum = 0.0;
    double vgrad_sum = 0.0;
    std::size_t mask_cnt = 0;
    std::size_t vgrad_cnt = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* mr = mask.row(y);
        const std::uint8_t* pr = prev_gray.row(y);
        const std::uint8_t* cr = curr_gray.row(y);
        const std::uint8_t* pr_up = (y > 0) ? prev_gray.row(y - 1) : nullptr;
        const std::uint8_t* pr_dn = (y + 1 < h) ? prev_gray.row(y + 1) : nullptr;
        for (int x = 0; x < w; ++x) {
            if (mr[x] == 0) continue;
            const double pv = static_cast<double>(pr[x]);
            const double cv = static_cast<double>(cr[x]);
            sum_p += pv;
            sum_sq_p += pv * pv;
            abs_diff_sum += std::abs(cv - pv);
            ++mask_cnt;
            if (pr_up != nullptr && pr_dn != nullptr &&
                mask.row(y - 1)[x] != 0 && mask.row(y + 1)[x] != 0) {
                vgrad_sum += std::abs(static_cast<double>(pr_dn[x]) - static_cast<double>(pr_up[x])) * 0.5;
                ++vgrad_cnt;
            }
        }
    }
    if (mask_cnt < 64u) {
        return out;
    }
    const double mean_p = sum_p / static_cast<double>(mask_cnt);
    out.bg_std = std::sqrt(std::max(0.0, (sum_sq_p / static_cast<double>(mask_cnt)) - mean_p * mean_p));
    out.pixel_mad = abs_diff_sum / static_cast<double>(mask_cnt);
    out.bg_vert_grad = (vgrad_cnt > 0) ? (vgrad_sum / static_cast<double>(vgrad_cnt)) : 0.0;

    if (out.bg_std < 5.0 || out.bg_vert_grad < 1.2) {
        out.method = "low_texture";
        out.confidence = 0.0;
        return out;
    }

    const int patch_size = std::clamp(std::min(w, h) / 11, 10, 16);
    const int stride_x = std::max(10, patch_size + 2);
    const int stride_y = std::max(8, (zone == PitchZone::Lower) ? (patch_size - 2) : (patch_size + 2));
    const int max_dy = std::clamp(h / 3, 14, 48);
    constexpr int kMaxDx = 4;

    std::vector<PatchMotion> matches;
    int total_valid_patches = 0;

    for (int py = 2; py + patch_size <= h - 2; py += stride_y) {
        for (int px = 2; px + patch_size <= w - 2; px += stride_x) {
            int covered = 0;
            double p_sum = 0.0;
            double p_sq = 0.0;
            double p_vgrad = 0.0;
            for (int r = 0; r < patch_size; ++r) {
                const std::uint8_t* mr = mask.row(py + r) + px;
                const std::uint8_t* pr = prev_gray.row(py + r) + px;
                const std::uint8_t* pr_dn = (r + 1 < patch_size) ? (prev_gray.row(py + r + 1) + px) : nullptr;
                for (int c = 0; c < patch_size; ++c) {
                    if (mr[c] != 0) ++covered;
                    const double v = static_cast<double>(pr[c]);
                    p_sum += v;
                    p_sq += v * v;
                    if (pr_dn != nullptr) {
                        p_vgrad += std::abs(static_cast<double>(pr_dn[c]) - v);
                    }
                }
            }
            const int area = patch_size * patch_size;
            if (covered * 100 < area * 85) continue;
            const double p_mean = p_sum / static_cast<double>(area);
            const double p_ss = std::max(0.0, p_sq - static_cast<double>(area) * p_mean * p_mean);
            const double p_std = std::sqrt(p_ss / static_cast<double>(area));
            const double avg_vgrad = p_vgrad / static_cast<double>(patch_size * std::max(1, patch_size - 1));
            if (p_std < 5.0 || avg_vgrad < 1.8) continue;

            ++total_valid_patches;
            const double denom_a = std::sqrt(p_ss);

            // 1D 逐像素垂直主搜 (dx=0，绝不因步长 2 漏掉奇数像素高频峰值) + 粗搜小横向偏移，
            // 再做局部 ±2 精搜与抛物线亚像素拟合。
            double best_ncc = -2.0;
            int best_dx = 0;
            int best_dy = 0;
            const int dy_lo = std::max(-max_dy, -py);
            const int dy_hi = std::min(max_dy, h - patch_size - py);
            const int dx_lo = std::max(-kMaxDx, -px);
            const int dx_hi = std::min(kMaxDx, w - patch_size - px);

            for (int dy = dy_lo; dy <= dy_hi; ++dy) {
                const double ncc = compute_patch_zncc(
                    prev_gray, curr_gray, px, py, px, py + dy, patch_size, p_mean, denom_a);
                if (ncc > best_ncc) {
                    best_ncc = ncc;
                    best_dx = 0;
                    best_dy = dy;
                }
            }
            for (int dy = dy_lo; dy <= dy_hi; dy += 2) {
                for (int dx : {-2, 2}) {
                    if (dx < dx_lo || dx > dx_hi) continue;
                    const double ncc = compute_patch_zncc(
                        prev_gray, curr_gray, px, py, px + dx, py + dy, patch_size, p_mean, denom_a);
                    if (ncc > best_ncc) {
                        best_ncc = ncc;
                        best_dx = dx;
                        best_dy = dy;
                    }
                }
            }
            if (best_ncc < 0.35) continue;

            const int r_dy0 = std::max(dy_lo, best_dy - 2);
            const int r_dy1 = std::min(dy_hi, best_dy + 2);
            const int r_dx0 = std::max(dx_lo, best_dx - 2);
            const int r_dx1 = std::min(dx_hi, best_dx + 2);
            best_ncc = -2.0;
            for (int dy = r_dy0; dy <= r_dy1; ++dy) {
                for (int dx = r_dx0; dx <= r_dx1; ++dx) {
                    const double ncc = compute_patch_zncc(
                        prev_gray, curr_gray, px, py, px + dx, py + dy, patch_size, p_mean, denom_a);
                    if (ncc > best_ncc) {
                        best_ncc = ncc;
                        best_dx = dx;
                        best_dy = dy;
                    }
                }
            }
            if (best_ncc < 0.55) continue;

            // 前后向一致性校验：从 curr(px+best_dx, py+best_dy) 反搜 prev 邻域，排除纹理重复或遮挡误配。
            const int bx = px + best_dx;
            const int by = py + best_dy;
            double b_sum = 0.0;
            double b_sq = 0.0;
            for (int r = 0; r < patch_size; ++r) {
                const std::uint8_t* rb = curr_gray.row(by + r) + bx;
                for (int c = 0; c < patch_size; ++c) {
                    const double v = static_cast<double>(rb[c]);
                    b_sum += v;
                    b_sq += v * v;
                }
            }
            const double b_mean = b_sum / static_cast<double>(area);
            const double b_denom = std::sqrt(std::max(0.0, b_sq - static_cast<double>(area) * b_mean * b_mean));
            if (b_denom <= 1e-6) continue;

            double back_best = -2.0;
            int back_dx = 0;
            int back_dy = 0;
            for (int oy = -2; oy <= 2; ++oy) {
                for (int ox = -2; ox <= 2; ++ox) {
                    const int tx = px + ox;
                    const int ty = py + oy;
                    const double ncc_b = compute_patch_zncc(
                        curr_gray, prev_gray, bx, by, tx, ty, patch_size, b_mean, b_denom);
                    if (ncc_b > back_best) {
                        back_best = ncc_b;
                        back_dx = ox;
                        back_dy = oy;
                    }
                }
            }
            if (back_best < 0.50 || std::hypot(static_cast<double>(back_dx), static_cast<double>(back_dy)) > 1.6) {
                continue;
            }

            double sub_y = 0.0;
            if (best_dy > dy_lo && best_dy < dy_hi) {
                const double vm = compute_patch_zncc(
                    prev_gray, curr_gray, px, py, px + best_dx, py + best_dy - 1, patch_size, p_mean, denom_a);
                const double vp = compute_patch_zncc(
                    prev_gray, curr_gray, px, py, px + best_dx, py + best_dy + 1, patch_size, p_mean, denom_a);
                sub_y = parabolic_subpixel(vm, best_ncc, vp);
            }
            double sub_x = 0.0;
            if (best_dx > dx_lo && best_dx < dx_hi) {
                const double vm = compute_patch_zncc(
                    prev_gray, curr_gray, px, py, px + best_dx - 1, py + best_dy, patch_size, p_mean, denom_a);
                const double vp = compute_patch_zncc(
                    prev_gray, curr_gray, px, py, px + best_dx + 1, py + best_dy, patch_size, p_mean, denom_a);
                sub_x = parabolic_subpixel(vm, best_ncc, vp);
            }

            const double fdx = static_cast<double>(best_dx) + sub_x;
            const double fdy = static_cast<double>(best_dy) + sub_y;
            if (std::abs(fdx) > std::max(3.5, 0.75 * std::abs(fdy) + 2.5)) {
                continue;
            }
            matches.push_back({fdx, fdy, best_ncc});
        }
    }

    out.total_patches = total_valid_patches;
    const std::size_t min_pts = (zone == PitchZone::Lower) ? 3u : 4u;
    if (matches.size() < min_pts) {
        return out;
    }

    if (expected_dir != 0) {
        const double dir_f = (expected_dir > 0) ? 1.0 : -1.0;
        std::vector<PatchMotion> aligned;
        aligned.reserve(matches.size());
        for (const auto& m : matches) {
            if (m.dy * dir_f >= -1.0) aligned.push_back(m);
        }
        if (aligned.size() >= min_pts) {
            matches = std::move(aligned);
        } else {
            out.inliers = static_cast<int>(aligned.size());
            return out;
        }
    }

    std::vector<double> dys;
    dys.reserve(matches.size());
    for (const auto& m : matches) dys.push_back(m.dy);
    const double med_y = median_of(dys);

    std::vector<double> abs_dev;
    abs_dev.reserve(matches.size());
    for (double y : dys) abs_dev.push_back(std::abs(y - med_y));
    const double mad_y = median_of(abs_dev);
    const double inlier_tol = std::max(1.25, 2.5 * mad_y);

    std::vector<double> in_dy;
    std::vector<double> in_dx;
    double ncc_sum = 0.0;
    for (const auto& m : matches) {
        if (std::abs(m.dy - med_y) <= inlier_tol) {
            in_dy.push_back(m.dy);
            in_dx.push_back(m.dx);
            ncc_sum += m.ncc;
        }
    }
    if (in_dy.size() < min_pts) {
        return out;
    }

    const double est_dy = median_of(in_dy);
    const double est_dx = median_of(in_dx);
    std::vector<double> in_dev;
    in_dev.reserve(in_dy.size());
    for (double y : in_dy) in_dev.push_back(std::abs(y - est_dy));
    const double in_mad = median_of(in_dev);

    const double mean_ncc = ncc_sum / static_cast<double>(in_dy.size());
    const double denom_cnt = (zone == PitchZone::Lower) ? 10.0 : 18.0;
    const double count_score = std::min(1.0, static_cast<double>(in_dy.size()) / denom_cnt);
    const double spread_score = 1.0 / (1.0 + in_mad / std::max(1.2, std::abs(est_dy) * 0.30 + 1.2));
    const double quality_score = std::clamp((mean_ncc - 0.40) / 0.50, 0.2, 1.0);

    out.dy_720 = est_dy * scale_to_720;
    out.dx_720 = est_dx * scale_to_720;
    out.mad_720 = in_mad * scale_to_720;
    out.inliers = static_cast<int>(in_dy.size());
    out.confidence = std::clamp(count_score * spread_score * quality_score, 0.0, 1.0);
    out.method = "patch_ncc";
    return out;
}

double PitchCalibration::target_steps_for_u(double u) const noexcept {
    return std::clamp(u, 0.0, 1.0) * full_steps;
}

double PitchCalibration::target_flow_for_u(double u) const noexcept {
    const double clamped = std::clamp(u, 0.0, 1.0);
    if (profile_u.size() >= 2u && profile_u.size() == profile_flow.size()) {
        auto it = std::upper_bound(profile_u.begin(), profile_u.end(), clamped);
        if (it == profile_u.begin()) return profile_flow.front();
        if (it == profile_u.end()) return profile_flow.back();
        const std::size_t hi = static_cast<std::size_t>(it - profile_u.begin());
        const std::size_t lo = hi - 1u;
        const double span = profile_u[hi] - profile_u[lo];
        const double t = (span > 1e-9) ? ((clamped - profile_u[lo]) / span) : 0.0;
        return profile_flow[lo] + (profile_flow[hi] - profile_flow[lo]) * t;
    }
    return clamped * full_flow_px;
}

PitchController::PitchController(PitchControlIO io, PitchControlConfig config)
    : io_(std::move(io)), config_(config) {
    config_.down_drag_sign = (config_.down_drag_sign < 0) ? -1 : +1;
    config_.min_step_dy = std::max(4.0, config_.min_step_dy);
    config_.max_step_dy = std::max(config_.min_step_dy, config_.max_step_dy);
    config_.step_dy = std::clamp(config_.step_dy, config_.min_step_dy, config_.max_step_dy);
    config_.stop_confirm_steps = std::clamp(config_.stop_confirm_steps, 1, 6);
    config_.max_limit_steps = std::clamp(config_.max_limit_steps, 2, 80);
}

PitchController PitchController::for_task(TaskContext& ctx,
                                          VirtualJoystick& stick,
                                          PitchControlConfig config) {
    PitchControlIO io{};
    io.send_dy = [&ctx, &stick](double dy_720) -> bool {
        if (ctx.should_stop()) return false;
        return stick.drag_camera(0.0, dy_720, 4, 0.012, /*resume_move=*/false);
    };
    io.capture = [&ctx]() -> std::optional<Image> {
        if (!ctx.frames || ctx.should_stop()) return std::nullopt;
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) return std::nullopt;
        return std::move(cap.value);
    };
    io.sleep_s = [&ctx](double s) {
        if (!ctx.clock || s <= 0.0 || ctx.should_stop()) return;
        const double dl = ctx.clock->now_s() + s;
        while (!ctx.should_stop()) {
            const double rem = dl - ctx.clock->now_s();
            if (rem <= 1e-4) break;
            ctx.clock->sleep_s(std::min(0.05, rem));
        }
    };
    io.now_s = [&ctx]() -> double {
        return ctx.clock ? ctx.clock->now_s() : 0.0;
    };
    io.is_stopped = [&ctx]() -> bool {
        return ctx.should_stop();
    };
    return PitchController(std::move(io), config);
}

bool PitchController::stopped() const noexcept {
    return io_.is_stopped && io_.is_stopped();
}

double PitchController::clock_now() const noexcept {
    return io_.now_s ? io_.now_s() : 0.0;
}

void PitchController::sleep_bounded(double seconds, double deadline_s) const {
    if (!io_.sleep_s || seconds <= 0.0 || stopped()) return;
    double dur = seconds;
    if (deadline_s > 0.0 && io_.now_s) {
        const double rem = deadline_s - clock_now();
        if (rem <= 0.0) return;
        dur = std::min(dur, rem);
    }
    if (dur > 0.0) io_.sleep_s(dur);
}

bool PitchController::is_still(const PitchFlowSample& sample) const noexcept {
    if (sample.confidence >= config_.min_flow_confidence) {
        return std::abs(sample.dy_720) <= config_.stop_flow_px;
    }
    return sample.bg_std >= config_.min_bg_texture_std &&
           sample.bg_vert_grad >= config_.min_bg_vert_grad &&
           sample.pixel_mad <= 1.5;
}

double PitchController::choose_step_dy(double probe_dy, double probe_abs_flow) const noexcept {
    if (probe_abs_flow <= 1e-3) return config_.step_dy;
    const double raw = std::abs(probe_dy) * config_.target_step_flow_px / probe_abs_flow;
    return std::clamp(std::round(raw), config_.min_step_dy, config_.max_step_dy);
}

PitchDriveResult PitchController::drive_until_still(double signed_drag_dy,
                                                    const Image& start_frame,
                                                    double deadline_s) {
    PitchDriveResult res{};
    const double t0 = clock_now();
    if (start_frame.empty() || !io_.send_dy || !io_.capture) {
        res.fell_back_untextured = true;
        res.reason = "missing_io_or_frame";
        return res;
    }

    double bg_std = 0.0;
    double vgrad = 0.0;
    inspect_pitch_background_texture(start_frame.view(), bg_std, vgrad, PitchZone::Full);
    if (bg_std < config_.min_bg_texture_std || vgrad < config_.min_bg_vert_grad) {
        res.fell_back_untextured = true;
        res.final_frame = start_frame.clone();
        res.reason = "low_texture";
        return res;
    }

    Image curr = start_frame.clone();
    int stop_streak = 0;
    int unreliable_streak = 0;

    for (int step = 0; step < config_.max_limit_steps; ++step) {
        if (stopped()) {
            res.stopped = true;
            res.reason = "stopped";
            break;
        }
        if (deadline_s > 0.0 && clock_now() >= deadline_s) {
            res.timed_out = true;
            res.reason = "timeout";
            break;
        }
        if (!io_.send_dy(signed_drag_dy)) {
            res.reason = "send_dy_failed";
            break;
        }
        res.steps += 1;
        res.total_abs_drag_px += std::abs(signed_drag_dy);
        sleep_bounded(config_.step_settle_s, deadline_s);
        if (stopped()) {
            res.stopped = true;
            res.reason = "stopped";
            break;
        }

        auto next_opt = io_.capture();
        if (!next_opt.has_value() || next_opt->empty()) {
            res.reason = "capture_failed";
            break;
        }
        const PitchFlowSample sample = measure_vertical_pitch_shift(curr.view(), next_opt->view(), 0, PitchZone::Full);
        curr = std::move(*next_opt);

        if (sample.usable(config_.min_flow_confidence)) {
            unreliable_streak = 0;
            const double abs_dy = std::abs(sample.dy_720);
            res.peak_abs_flow_px = std::max(res.peak_abs_flow_px, abs_dy);
            if (abs_dy > config_.stop_flow_px) {
                res.valid_flow_steps += 1;
                res.total_abs_flow_px += abs_dy;
                stop_streak = 0;
            } else {
                stop_streak += 1;
            }
        } else if (is_still(sample)) {
            stop_streak += 1;
        } else {
            stop_streak = 0;
            unreliable_streak += 1;
            if (unreliable_streak >= 3 && res.valid_flow_steps == 0) {
                res.fell_back_untextured = true;
                res.reason = "unreliable_flow";
                break;
            }
        }

        if (stop_streak >= config_.stop_confirm_steps) {
            res.reached_limit = true;
            res.reason = "limit_confirmed";
            break;
        }
    }

    if (res.reason.empty()) {
        res.reason = "max_steps_reached";
    }
    res.elapsed_s = std::max(0.0, clock_now() - t0);
    res.final_frame = std::move(curr);
    return res;
}

PitchDriveResult PitchController::drive_to_limit(PitchDirection direction,
                                                 const ImageView* initial_frame,
                                                 std::optional<int> down_drag_sign_override,
                                                 std::optional<double> step_dy_override) {
    PitchDriveResult res{};
    if (stopped()) {
        res.stopped = true;
        res.reason = "stopped";
        return res;
    }
    Image start;
    if (initial_frame != nullptr && !initial_frame->empty()) {
        start = Image::from_view(*initial_frame);
    } else if (io_.capture) {
        if (auto c = io_.capture(); c.has_value() && !c->empty()) {
            start = std::move(*c);
        }
    }
    if (start.empty()) {
        res.fell_back_untextured = true;
        res.reason = "empty_initial_frame";
        return res;
    }

    const int sign = down_drag_sign_override.has_value()
                         ? ((*down_drag_sign_override < 0) ? -1 : +1)
                         : (calibration_.has_value() ? calibration_->down_drag_sign : config_.down_drag_sign);
    const double dy_mag = step_dy_override.has_value()
                              ? std::clamp(std::abs(*step_dy_override), config_.min_step_dy, config_.max_step_dy)
                              : (calibration_.has_value() ? calibration_->step_dy : config_.step_dy);
    const double signed_dy = (direction == PitchDirection::Down) ? (sign * dy_mag) : (-sign * dy_mag);
    const double deadline_s = (config_.max_elapsed_s > 0.0 && io_.now_s)
                                  ? (clock_now() + config_.max_elapsed_s)
                                  : 0.0;

    res = drive_until_still(signed_dy, start, deadline_s);
    if (res.reached_limit) {
        current_u_ = (direction == PitchDirection::Down) ? 0.0 : 1.0;
        if (calibration_.has_value()) {
            current_step_pos_ = (direction == PitchDirection::Down) ? 0.0 : calibration_->full_steps;
        }
    }
    return res;
}

PitchController::SweepRunResult PitchController::run_sweep(double signed_drag_dy,
                                                           const Image& start_frame,
                                                           double deadline_s) {
    SweepRunResult out{};
    if (start_frame.empty() || !io_.send_dy || !io_.capture) return out;

    Image curr = start_frame.clone();
    int stop_streak = 0;

    for (int step_idx = 1; step_idx <= config_.max_limit_steps; ++step_idx) {
        if (stopped()) return out;
        if (deadline_s > 0.0 && clock_now() >= deadline_s) break;

        if (!io_.send_dy(signed_drag_dy)) break;
        sleep_bounded(config_.step_settle_s, deadline_s);
        if (stopped()) return out;

        auto next_opt = io_.capture();
        if (!next_opt.has_value() || next_opt->empty()) break;

        const PitchFlowSample full_s =
            measure_vertical_pitch_shift(curr.view(), next_opt->view(), 0, PitchZone::Full);
        const PitchFlowSample lower_s =
            measure_vertical_pitch_shift(curr.view(), next_opt->view(), 0, PitchZone::Lower);
        curr = std::move(*next_opt);

        const bool at_limit = is_still(full_s);
        if (at_limit) {
            stop_streak += 1;
        } else {
            stop_streak = 0;
            if (full_s.usable(config_.min_flow_confidence)) {
                const double mag = std::abs(full_s.dy_720);
                out.cum_flow_px += mag;
                out.cum_angle_deg += std::max(0.0, pitch_flow_px_to_angle_deg(mag, config_.nominal_fov_y_deg));
                if (mag > config_.stop_flow_px * 1.5) {
                    out.active_flows.push_back(mag);
                }
            } else if (!out.active_flows.empty()) {
                const std::size_t n = out.active_flows.size();
                std::vector<double> tail(
                    out.active_flows.begin() + static_cast<std::ptrdiff_t>(n > 3u ? (n - 3u) : 0u),
                    out.active_flows.end());
                const double est = median_of(tail);
                out.cum_flow_px += est;
                out.cum_angle_deg += std::max(0.0, pitch_flow_px_to_angle_deg(est, config_.nominal_fov_y_deg));
            }

            if (lower_s.usable(config_.min_flow_confidence) &&
                std::abs(lower_s.dy_720) > config_.stop_flow_px) {
                out.lower_net_flow_px += lower_s.dy_720;
                if (lower_s.dy_720 > 0.0) {
                    out.lower_pos_steps += 1;
                } else {
                    out.lower_neg_steps += 1;
                }
            }
        }

        PitchSweepSample rec{};
        rec.step_index = step_idx;
        rec.drag_dy = signed_drag_dy;
        rec.dy_720 = full_s.dy_720;
        rec.lower_dy_720 = lower_s.dy_720;
        rec.cum_flow_px = out.cum_flow_px;
        rec.cum_angle_deg = out.cum_angle_deg;
        rec.cum_steps = static_cast<double>(step_idx);
        rec.confidence = full_s.confidence;
        rec.lower_confidence = lower_s.confidence;
        rec.method = full_s.method;
        rec.at_limit = at_limit;
        out.samples.push_back(std::move(rec));

        if (stop_streak >= config_.stop_confirm_steps) {
            out.ok = true;
            break;
        }
    }

    out.end_frame = std::move(curr);
    if (!out.ok && !out.samples.empty() && !stopped()) {
        out.ok = true;
    }
    return out;
}

std::optional<PitchCalibration> PitchController::calibrate() {
    if (stopped() || !io_.send_dy || !io_.capture) return std::nullopt;
    const double deadline_s = (config_.max_elapsed_s > 0.0 && io_.now_s)
                                  ? (clock_now() + std::max(config_.max_elapsed_s * 2.5, 10.0))
                                  : 0.0;

    auto frame0_opt = io_.capture();
    if (!frame0_opt.has_value() || frame0_opt->empty()) return std::nullopt;

    double step_dy = config_.step_dy;
    int sign = config_.down_drag_sign;

    // 1. 先沿 +sign * step_dy 压向限位 A（正常极性即全俯视 u=0.0）。
    PitchDriveResult drive_a = drive_until_still(sign * step_dy, *frame0_opt, deadline_s);
    if (drive_a.fell_back_untextured || drive_a.stopped || drive_a.final_frame.empty()) {
        return std::nullopt;
    }
    int bottom_steps = drive_a.steps;
    Image limit_a_frame = std::move(drive_a.final_frame);

    if (drive_a.peak_abs_flow_px > 75.0) {
        step_dy = choose_step_dy(step_dy, drive_a.peak_abs_flow_px);
    } else if (drive_a.peak_abs_flow_px < config_.motion_detect_px && !stopped()) {
        // 起始即贴底时，反向试探 1 步以感知超高灵敏度并自动缩放步幅，随后重新压回限位 A。
        if (io_.send_dy(-sign * step_dy)) {
            sleep_bounded(config_.step_settle_s, deadline_s);
            if (auto probe_f = io_.capture(); probe_f.has_value() && !probe_f->empty()) {
                const auto ps = measure_vertical_pitch_shift(limit_a_frame.view(), probe_f->view(), 0, PitchZone::Full);
                if (ps.usable(config_.min_flow_confidence) && std::abs(ps.dy_720) > 75.0) {
                    step_dy = choose_step_dy(step_dy, std::abs(ps.dy_720));
                }
                auto re_a = drive_until_still(sign * step_dy, *probe_f, deadline_s);
                if (re_a.stopped || re_a.final_frame.empty()) return std::nullopt;
                bottom_steps += re_a.steps + 1;
                limit_a_frame = std::move(re_a.final_frame);
            }
        }
    }

    // 2. 沿 -sign * step_dy 从限位 A 全行程扫描至限位 B，同时采样全视野静止与下视野地面极性。
    SweepRunResult sweep = run_sweep(-sign * step_dy, limit_a_frame, deadline_s);
    if (!sweep.ok || stopped() || sweep.end_frame.empty()) {
        return std::nullopt;
    }

    // 仅在显式允许自动极性检测且下半区地面净光流强负向时翻转极性（免疫树冠近景反号视差）。
    const bool inverted_detected =
        config_.auto_detect_polarity &&
        sweep.lower_net_flow_px <= -config_.invert_y_min_neg_flow_px &&
        sweep.lower_neg_steps > sweep.lower_pos_steps;

    auto count_eff_steps = [](const std::vector<PitchSweepSample>& s) {
        int c = 0;
        for (const auto& item : s) {
            if (!item.at_limit) ++c;
        }
        return c;
    };

    if (inverted_detected) {
        sign = -sign;
        const int eff = count_eff_steps(sweep.samples);
        if ((eff < 6 && step_dy > config_.min_step_dy) || (eff > 24 && step_dy < config_.max_step_dy)) {
            step_dy = std::clamp(
                std::round(step_dy * std::max(1.0, static_cast<double>(eff)) / 12.0),
                config_.min_step_dy,
                config_.max_step_dy);
        }
        bottom_steps = static_cast<int>(sweep.samples.size());
        sweep = run_sweep(-sign * step_dy, sweep.end_frame, deadline_s);
        if (!sweep.ok || stopped()) return std::nullopt;
    } else {
        const int eff = count_eff_steps(sweep.samples);
        if ((eff < 5 && step_dy > config_.min_step_dy) || (eff > 24 && step_dy < config_.max_step_dy)) {
            const double new_step = std::clamp(
                std::round(step_dy * std::max(1.0, static_cast<double>(eff)) / 12.0),
                config_.min_step_dy,
                config_.max_step_dy);
            if (std::abs(new_step - step_dy) >= 2.0) {
                step_dy = new_step;
                auto re_down = drive_until_still(sign * step_dy, sweep.end_frame, deadline_s);
                if (re_down.stopped || re_down.final_frame.empty()) return std::nullopt;
                bottom_steps = re_down.steps;
                sweep = run_sweep(-sign * step_dy, re_down.final_frame, deadline_s);
                if (!sweep.ok || stopped()) return std::nullopt;
            }
        }
    }

    // 剥离尾部限位确认静止步。
    std::vector<PitchSweepSample> trimmed = sweep.samples;
    while (!trimmed.empty() && trimmed.back().at_limit) {
        trimmed.pop_back();
    }
    if (static_cast<double>(trimmed.size()) < config_.min_full_steps) {
        return std::nullopt;
    }

    // 末步小数插值：用邻近一步的局部光流比平滑消除整步量化误差。
    double partial_last = 1.0;
    if (trimmed.size() >= 2u) {
        const auto& last_s = trimmed.back();
        const auto& prev_s = trimmed[trimmed.size() - 2u];
        if (last_s.confidence >= config_.min_flow_confidence &&
            prev_s.confidence >= config_.min_flow_confidence &&
            std::abs(prev_s.dy_720) > 6.0 &&
            std::abs(last_s.dy_720) < 0.90 * std::abs(prev_s.dy_720)) {
            partial_last = std::clamp(std::abs(last_s.dy_720) / std::abs(prev_s.dy_720), 0.10, 1.0);
        }
    }
    const double full_steps = static_cast<double>(trimmed.size() - 1u) + partial_last;

    std::vector<double> mid_flows = sweep.active_flows;
    if (mid_flows.size() >= 3u) mid_flows.pop_back();
    const double flow_per_step = std::max(
        config_.stop_flow_px + 1.0,
        !mid_flows.empty() ? median_of(mid_flows) : (sweep.cum_flow_px / std::max(1.0, full_steps)));

    PitchCalibration cal{};
    cal.valid = true;
    cal.down_drag_sign = sign;
    cal.step_dy = step_dy;
    cal.full_steps = full_steps;
    cal.full_flow_px = sweep.cum_flow_px;
    cal.full_angle_deg = sweep.cum_angle_deg;
    cal.lower_net_flow_px = sweep.lower_net_flow_px;
    cal.flow_per_step_px = flow_per_step;
    cal.bottom_drive_steps = bottom_steps;
    cal.top_sweep_steps = static_cast<int>(sweep.samples.size());
    cal.boom_collision_suspected =
        (full_steps < config_.boom_collision_min_steps) ||
        (sweep.cum_angle_deg < config_.boom_collision_min_deg && std::abs(sweep.lower_net_flow_px) < 120.0);
    cal.sweep_samples = std::move(sweep.samples);

    cal.profile_u.reserve(trimmed.size() + 1u);
    cal.profile_flow.reserve(trimmed.size() + 1u);
    cal.profile_steps.reserve(trimmed.size() + 1u);
    cal.profile_u.push_back(0.0);
    cal.profile_flow.push_back(0.0);
    cal.profile_steps.push_back(0.0);
    for (std::size_t i = 0; i < trimmed.size(); ++i) {
        const bool is_last = (i + 1u == trimmed.size());
        const double step_pos = is_last ? full_steps : static_cast<double>(i + 1u);
        const double u_val = is_last ? 1.0 : std::min(0.999, step_pos / full_steps);
        cal.profile_u.push_back(u_val);
        cal.profile_flow.push_back(is_last ? cal.full_flow_px : trimmed[i].cum_flow_px);
        cal.profile_steps.push_back(step_pos);
    }

    calibration_ = cal;
    current_u_ = 1.0;
    current_step_pos_ = full_steps;
    return cal;
}

PitchMoveResult PitchController::set_pitch(double target_u, bool reanchor) {
    PitchMoveResult res{};
    const double t0 = clock_now();
    const double goal_u = std::clamp(target_u, 0.0, 1.0);
    res.target_u = goal_u;

    if (stopped()) {
        res.reason = "stopped";
        return res;
    }

    // 端点快路径：直接压底或抬顶，无需前置全行程标定。
    if (goal_u <= 0.01) {
        const auto d = drive_to_limit(PitchDirection::Down);
        res.succeeded = d.reached_limit;
        res.achieved_u = 0.0;
        res.reanchored = true;
        res.steps_used = d.steps;
        res.total_abs_drag_px = d.total_abs_drag_px;
        res.elapsed_s = std::max(0.0, clock_now() - t0);
        res.reason = d.reached_limit ? "limit_down" : d.reason;
        return res;
    }
    if (goal_u >= 0.99) {
        const auto d = drive_to_limit(PitchDirection::Up);
        res.succeeded = d.reached_limit;
        res.achieved_u = 1.0;
        res.reanchored = true;
        res.steps_used = d.steps;
        res.total_abs_drag_px = d.total_abs_drag_px;
        if (calibration_.has_value()) {
            res.target_flow_px = calibration_->full_flow_px;
            res.achieved_flow_px = calibration_->full_flow_px;
        }
        res.elapsed_s = std::max(0.0, clock_now() - t0);
        res.reason = d.reached_limit ? "limit_up" : d.reason;
        return res;
    }

    if (!calibration_.has_value() || !calibration_->valid) {
        if (!calibrate().has_value()) {
            res.elapsed_s = std::max(0.0, clock_now() - t0);
            res.reason = "calibration_failed";
            return res;
        }
    }
    const PitchCalibration cal = *calibration_;
    res.target_flow_px = cal.target_flow_for_u(goal_u);

    const double deadline_s = (config_.max_elapsed_s > 0.0 && io_.now_s)
                                  ? (clock_now() + std::max(config_.max_elapsed_s * 1.5, 6.0))
                                  : 0.0;

    Image curr;
    if (reanchor || !current_step_pos_.has_value()) {
        const auto anchor = drive_to_limit(PitchDirection::Down);
        res.reanchored = true;
        res.steps_used += anchor.steps;
        res.total_abs_drag_px += anchor.total_abs_drag_px;
        if (anchor.stopped || anchor.final_frame.empty()) {
            res.elapsed_s = std::max(0.0, clock_now() - t0);
            res.reason = "reanchor_failed";
            return res;
        }
        curr = anchor.final_frame.clone();
        current_step_pos_ = 0.0;
        current_u_ = 0.0;
    } else if (io_.capture) {
        if (auto c = io_.capture(); c.has_value() && !c->empty()) {
            curr = std::move(*c);
        }
    }

    const double goal_steps = cal.target_steps_for_u(goal_u);
    double pos_steps = current_step_pos_.value_or(0.0);
    double delta_steps = goal_steps - pos_steps;
    const double dir_u = (delta_steps >= 0.0) ? +1.0 : -1.0; // +1 向仰视 u↑ (-sign*dy)，-1 向俯视 u↓ (+sign*dy)
    const double drag_sign = (dir_u > 0.0) ? static_cast<double>(-cal.down_drag_sign)
                                           : static_cast<double>(+cal.down_drag_sign);
    double rem_steps = std::abs(delta_steps);
    int still_streak = 0;

    while (rem_steps > 1e-3 && !stopped()) {
        if (deadline_s > 0.0 && clock_now() >= deadline_s) {
            res.reason = "timeout";
            break;
        }
        const double frac = std::min(1.0, rem_steps);
        const double mag_dy = frac * cal.step_dy;
        if (mag_dy < config_.min_fine_dy) {
            break;
        }
        const double cmd_dy = drag_sign * mag_dy;
        if (!io_.send_dy(cmd_dy)) {
            res.reason = "send_dy_failed";
            break;
        }
        res.steps_used += 1;
        res.total_abs_drag_px += mag_dy;
        sleep_bounded(config_.step_settle_s, deadline_s);
        if (stopped()) {
            res.reason = "stopped";
            break;
        }

        if (io_.capture) {
            auto nxt = io_.capture();
            if (nxt.has_value() && !nxt->empty() && !curr.empty()) {
                const auto sample = measure_vertical_pitch_shift(curr.view(), nxt->view(), 0, PitchZone::Full);
                curr = std::move(*nxt);
                if (!sample.usable(config_.min_flow_confidence)) {
                    res.flow_fallback_steps += 1;
                }
                if (is_still(sample) && frac >= 0.35) {
                    still_streak += 1;
                    if (still_streak >= config_.stop_confirm_steps) {
                        res.hit_limit_early = true;
                        pos_steps = (dir_u > 0.0) ? cal.full_steps : 0.0;
                        res.reason = "hit_limit_early";
                        break;
                    }
                    continue;
                }
                still_streak = 0;
            }
        }

        pos_steps = std::clamp(pos_steps + dir_u * frac, 0.0, cal.full_steps);
        rem_steps = std::max(0.0, rem_steps - frac);
    }

    current_step_pos_ = pos_steps;
    current_u_ = (cal.full_steps > 1e-6) ? std::clamp(pos_steps / cal.full_steps, 0.0, 1.0) : goal_u;
    res.achieved_u = *current_u_;
    res.achieved_flow_px = cal.target_flow_for_u(res.achieved_u);
    res.elapsed_s = std::max(0.0, clock_now() - t0);
    if (res.reason.empty()) {
        res.succeeded = !stopped();
        res.reason = res.succeeded ? "ok" : "stopped";
    } else {
        res.succeeded = res.hit_limit_early && std::abs(res.achieved_u - goal_u) <= 0.08;
    }
    return res;
}

} // namespace petit
