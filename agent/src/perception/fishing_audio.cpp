#include "petit/fishing_audio.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>

#include "petit/common/math/stats.hpp"
#include "petit/perception/audio_dsp.hpp"

namespace petit {

namespace {

using ComplexD = std::complex<double>;
using ComplexF = std::complex<float>;
using perception::fft_inplace;
using perception::next_pow2;

// 复用外部 scratch 缓冲做一维线性重采样，消除非 48kHz 设备每 20ms 的堆分配。
void linear_resample_float_into(const float* samples,
                                std::size_t count,
                                int src_rate_hz,
                                int dst_rate_hz,
                                std::vector<float>& out) {
    out.clear();
    if (samples == nullptr || count == 0u || src_rate_hz <= 0 || dst_rate_hz <= 0) {
        return;
    }
    const double ratio = static_cast<double>(dst_rate_hz) / static_cast<double>(src_rate_hz);
    const double scaled = static_cast<double>(count) * ratio;
    if (!std::isfinite(scaled) || scaled < 0.0 ||
        scaled > static_cast<double>(std::numeric_limits<long long>::max() - 1)) {
        return;
    }
    const long long rounded = std::llround(scaled);
    const std::size_t out_n = (rounded > 1LL) ? static_cast<std::size_t>(rounded) : 1u;
    out.resize(out_n);
    const double step = static_cast<double>(count) / static_cast<double>(out_n);
    for (std::size_t i = 0; i < out_n; ++i) {
        const double pos = static_cast<double>(i) * step;
        const std::size_t i0 = std::min(count - 1u, static_cast<std::size_t>(pos));
        const std::size_t i1 = std::min(count - 1u, i0 + 1u);
        const double frac = pos - static_cast<double>(i0);
        const double v0 = static_cast<double>(samples[i0]);
        const double v1 = static_cast<double>(samples[i1]);
        out[i] = static_cast<float>(v0 * (1.0 - frac) + v1 * frac);
    }
}

void merge_detector_diag(AudioCastDiagStats& dst, const AudioCastDiagStats& src) noexcept {
    dst.knock_peak_max = src.knock_peak_max;
    dst.high_frac_max = src.high_frac_max;
    dst.z_max = src.z_max;
    dst.cand_cnt = src.cand_cnt;
    dst.shape_rej_abs = src.shape_rej_abs;
    dst.shape_rej_dur = src.shape_rej_dur;
    dst.shape_rej_bounce = src.shape_rej_bounce;
    dst.shape_rej_valley = src.shape_rej_valley;
    dst.shape_rej_crest = src.shape_rej_crest;
    dst.shape_rej_hi2 = src.shape_rej_hi2;
    dst.bite_s_max = src.bite_s_max;
    dst.bite_ratio_m1_max = src.bite_ratio_m1_max;
    dst.bite_ratio_hi1_max = src.bite_ratio_hi1_max;
    dst.bite_ratio_hi2_max = src.bite_ratio_hi2_max;
}

} // namespace

KnockDetector::KnockDetector(int sample_rate_hz)
    : sample_rate_(std::max(8000, sample_rate_hz)) {
    hop_samples_ = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(kKnockHopS * sample_rate_)));
    win_samples_ = std::max<std::size_t>(2, static_cast<std::size_t>(std::lround(kKnockWindowS * sample_rate_)));
    fft_hop_n_ = next_pow2(win_samples_);
    lookahead_samples_ = static_cast<std::size_t>(std::lround(kKnockLookaheadS * sample_rate_));
    pre_samples_ = static_cast<std::size_t>(std::lround(kKnockPreContextS * sample_rate_));
    ring_cap_ = std::max<std::size_t>(
        pre_samples_ + lookahead_samples_ + win_samples_ + 1024,
        static_cast<std::size_t>(std::lround(kKnockRingSeconds * sample_rate_)));

    hann_.resize(win_samples_);
    for (std::size_t i = 0; i < win_samples_; ++i) {
        const double phase = 2.0 * std::numbers::pi * static_cast<double>(i) /
                             static_cast<double>(win_samples_ - 1);
        hann_[i] = static_cast<float>(0.5 - 0.5 * std::cos(phase));
    }
    ring_.assign(ring_cap_, 0.0f);

    init_hop_fft_plan();

    hop_spec_.assign(fft_hop_n_, ComplexF(0.0f, 0.0f));
    median_scratch_.reserve(std::max(kBiteBaselineFrames, kKnockBaselineFrames));
    shape_pspec_.assign(fft_hop_n_, ComplexF(0.0f, 0.0f));

    baseline_.init(kKnockBaselineFrames);
    bite_smooth_m1_.init(kBiteSmoothHops);
    bite_smooth_band_.init(kBiteSmoothHops);
    bite_smooth_hi1_.init(kBiteSmoothHops);
    bite_smooth_hi2_.init(kBiteSmoothHops);
    bite_base_m1_.init(kBiteBaselineFrames);
    bite_base_band_.init(kBiteBaselineFrames);
    bite_base_hi1_.init(kBiteBaselineFrames);
    bite_base_hi2_.init(kBiteBaselineFrames);

    reset();
}

void KnockDetector::init_hop_fft_plan() {
    const std::size_t n = fft_hop_n_;
    hop_bitrev_.assign(n, 0u);
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; (j & bit) != 0u; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        hop_bitrev_[i] = j;
    }

    // 预计算全部蝴蝶级旋转因子（布局：half + j 对应长度为 2*half 的第 j 个因子），消除运行时 cos/sin
    hop_twiddles_.assign(n, ComplexF(1.0f, 0.0f));
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len >> 1;
        const double step = -2.0 * std::numbers::pi / static_cast<double>(len);
        for (std::size_t j = 0; j < half; ++j) {
            const double ang = step * static_cast<double>(j);
            hop_twiddles_[half + j] = ComplexF(
                static_cast<float>(std::cos(ang)),
                static_cast<float>(std::sin(ang)));
        }
    }

    // 预计算各子带闭/半开 bin 边界，与逐 bin 的 freq 比较完全等价且零热路径浮点比较
    const std::size_t half_bins = n / 2;
    const double df = static_cast<double>(sample_rate_) / static_cast<double>(n);
    knock_bin_lo_ = half_bins + 1;
    knock_bin_hi_ = 0;
    bite_bin_lo_ = half_bins + 1;
    bite_bin_hi_ = 0;
    bite_m1_bin_hi_ = 0;
    bite_hi2_bin_lo_ = half_bins + 1;
    bite_hi2_bin_hi_ = 0;
    for (std::size_t k = 0; k <= half_bins; ++k) {
        const double freq = static_cast<double>(k) * df;
        if (freq >= kKnockBandLowHz && freq < kKnockBandHighHz) {
            knock_bin_lo_ = std::min(knock_bin_lo_, k);
            knock_bin_hi_ = std::max(knock_bin_hi_, k);
        }
        if (freq >= kBiteBandLowHz && freq <= kBiteBandHighHz) {
            bite_bin_lo_ = std::min(bite_bin_lo_, k);
            bite_bin_hi_ = std::max(bite_bin_hi_, k);
            if (freq <= kBiteMid1HighHz) {
                bite_m1_bin_hi_ = std::max(bite_m1_bin_hi_, k);
            }
        }
        if (freq >= kBiteHi2LowHz && freq <= kBiteHi2HighHz) {
            bite_hi2_bin_lo_ = std::min(bite_hi2_bin_lo_, k);
            bite_hi2_bin_hi_ = std::max(bite_hi2_bin_hi_, k);
        }
    }
}

void KnockDetector::run_hop_fft_f32(std::vector<ComplexF>& a) const noexcept {
    const std::size_t n = fft_hop_n_;
    if (n <= 1u || a.size() < n) return;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = hop_bitrev_[i];
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const std::size_t half = len >> 1;
        const ComplexF* tw = hop_twiddles_.data() + half;
        for (std::size_t i = 0; i < n; i += len) {
            for (std::size_t j = 0; j < half; ++j) {
                const ComplexF u = a[i + j];
                const ComplexF v = a[i + j + half] * tw[j];
                a[i + j] = u + v;
                a[i + j + half] = u - v;
            }
        }
    }
}

void KnockDetector::reset() {
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    ring_write_ = 0;
    total_samples_ = 0;
    next_hop_end_ = static_cast<std::int64_t>(win_samples_);
    baseline_.clear();
    pending_.clear();
    last_knock_stream_s_ = -1e9;
    reset_bite_state();
    reset_diag_stats();
}

void KnockDetector::reset_bite_state() {
    bite_detected_ = false;
    bite_diag_s_peak_ = 0.0;
    bite_smooth_m1_.clear();
    bite_smooth_band_.clear();
    bite_smooth_hi1_.clear();
    bite_smooth_hi2_.clear();
    bite_base_m1_.clear();
    bite_base_band_.clear();
    bite_base_hi1_.clear();
    bite_base_hi2_.clear();
}

void KnockDetector::extract_ring_slice(std::int64_t start_sample,
                                       std::size_t length,
                                       std::vector<float>& out) const {
    out.assign(length, 0.0f);
    if (length == 0 || ring_cap_ == 0) return;
    const std::int64_t oldest_valid = total_samples_ - static_cast<std::int64_t>(ring_cap_);
    for (std::size_t i = 0; i < length; ++i) {
        const std::int64_t s_idx = start_sample + static_cast<std::int64_t>(i);
        if (s_idx < 0 || s_idx < oldest_valid || s_idx >= total_samples_) {
            continue;
        }
        const std::size_t pos = static_cast<std::size_t>(s_idx % static_cast<std::int64_t>(ring_cap_));
        out[i] = ring_[pos];
    }
}

void KnockDetector::process_hop(std::int64_t hop_end_sample) {
    const std::int64_t start_sample = hop_end_sample - static_cast<std::int64_t>(win_samples_);
    const std::int64_t oldest_valid = total_samples_ - static_cast<std::int64_t>(ring_cap_);

    // 直接从环形缓冲加汉宁窗写入预分配的单精度复数数组，零临时 seg 堆分配
    for (std::size_t i = 0; i < win_samples_; ++i) {
        const std::int64_t s_idx = start_sample + static_cast<std::int64_t>(i);
        float sample = 0.0f;
        if (s_idx >= 0 && s_idx >= oldest_valid && s_idx < total_samples_) {
            const std::size_t pos = static_cast<std::size_t>(s_idx % static_cast<std::int64_t>(ring_cap_));
            sample = ring_[pos];
        }
        hop_spec_[i] = ComplexF(sample * hann_[i], 0.0f);
    }
    for (std::size_t i = win_samples_; i < fft_hop_n_; ++i) {
        hop_spec_[i] = ComplexF(0.0f, 0.0f);
    }

    run_hop_fft_f32(hop_spec_);
    ++hop_fft_count_;

    const std::size_t half_bins = fft_hop_n_ / 2;
    double total_power = 0.0;
    double band_power = 0.0;
    double bite_m1_power = 0.0;
    double bite_band_power = 0.0;
    double bite_hi2_power = 0.0;
    for (std::size_t k = 0; k <= half_bins; ++k) {
        const float re = hop_spec_[k].real();
        const float im = hop_spec_[k].imag();
        const double p = static_cast<double>(re * re + im * im);
        total_power += p;
        if (k >= knock_bin_lo_ && k <= knock_bin_hi_) {
            band_power += p;
        }
        if (k >= bite_bin_lo_ && k <= bite_bin_hi_) {
            bite_band_power += p;
            if (k <= bite_m1_bin_hi_) {
                bite_m1_power += p;
            }
        }
        if (k >= bite_hi2_bin_lo_ && k <= bite_hi2_bin_hi_) {
            bite_hi2_power += p;
        }
    }

    const double high_fraction = (total_power > 1e-18) ? (band_power / total_power) : 0.0;
    if (high_fraction > diag_.high_frac_max) {
        diag_.high_frac_max = high_fraction;
    }
    const double energy = std::sqrt(band_power);
    const double e_m1 = std::sqrt(bite_m1_power);
    const double e_bite = std::sqrt(bite_band_power);
    const double e_hi2 = std::sqrt(bite_hi2_power);

    // 咬钩大水花声流式检测（复用当前 512 点单精度 FFT，30ms 持续滑动平均 + 1.2s 稳健本底）
    const double s_m1 = bite_smooth_m1_.push(e_m1);
    const double s_bite = bite_smooth_band_.push(e_bite);
    const double s_hi1 = bite_smooth_hi1_.push(energy);
    const double s_hi2 = bite_smooth_hi2_.push(e_hi2);

    if (bite_smooth_band_.size() >= kBiteSmoothHops && bite_allow_baseline_) {
        if (s_bite > diag_.bite_s_max) {
            diag_.bite_s_max = s_bite;
        }
        double med_b = 0.0;
        bool has_med_b = false;
        if (bite_base_band_.size() >= kBiteBaselineMinFrames) {
            bite_base_band_.copy_to(median_scratch_);
            med_b = common::median_small(median_scratch_);
            has_med_b = true;
            // 热路径降噪：已咬钩后或持续响亮背景不再 200Hz 重复算 3 路子带中位数，仅在主频段通过咬钩门限
            // 或尚未咬钩且触发期突峰刷新当前竿 s_bite 峰值时计算精确子带倍率，兼顾零漏检与完整峰值诊断。
            if (bite_allow_trigger_ && !bite_detected_ && (s_bite >= kBiteAbsEnergyMin || s_bite >= med_b * 2.0)) {
                bool band_passed = false;
                if (s_bite >= kBiteAbsEnergyMin) {
                    for (double& v : median_scratch_) {
                        v = std::abs(v - med_b);
                    }
                    const double mad_b = common::median_small(median_scratch_);
                    const double sigma_b = std::max({mad_b * 1.4826, med_b * 0.12, 1e-4});
                    const double z_bite = (s_bite - med_b) / sigma_b;
                    const double ratio_bite = s_bite / std::max(med_b, 1e-4);
                    band_passed = (z_bite >= kBiteZMin && ratio_bite >= kBiteRatioMin &&
                                   s_bite >= s_hi1 * kBiteMidOverHiMin &&
                                   s_bite <= s_hi1 * kBiteMidOverHiMax);
                }

                if (band_passed || s_bite > bite_diag_s_peak_) {
                    if (s_bite > bite_diag_s_peak_) {
                        bite_diag_s_peak_ = s_bite;
                    }
                    bite_base_m1_.copy_to(median_scratch_);
                    const double med_m1 = common::median_small(median_scratch_);
                    bite_base_hi1_.copy_to(median_scratch_);
                    const double med_hi1 = common::median_small(median_scratch_);
                    bite_base_hi2_.copy_to(median_scratch_);
                    const double med_hi2 = common::median_small(median_scratch_);
                    const double ratio_m1 = s_m1 / std::max(med_m1, 1e-4);
                    const double ratio_hi1 = s_hi1 / std::max(med_hi1, 1e-4);
                    const double ratio_hi2 = s_hi2 / std::max(med_hi2, 1e-4);
                    if (ratio_m1 > diag_.bite_ratio_m1_max) diag_.bite_ratio_m1_max = ratio_m1;
                    if (ratio_hi1 > diag_.bite_ratio_hi1_max) diag_.bite_ratio_hi1_max = ratio_hi1;
                    if (ratio_hi2 > diag_.bite_ratio_hi2_max) diag_.bite_ratio_hi2_max = ratio_hi2;

                    if (band_passed &&
                        ratio_m1 >= kBiteMid1RatioMin &&
                        ratio_hi1 >= kBiteHiRatioMin &&
                        ratio_hi2 >= kBiteHi2RatioMin) {
                        bite_detected_ = true;
                    }
                }
            }
        }
        // 仅把非剧烈突峰帧纳入平静本底，防止咬钩前摇/大水花拉高本底。
        if (!has_med_b || s_bite < med_b * 3.0) {
            (void)bite_base_m1_.push(s_m1);
            (void)bite_base_band_.push(s_bite);
            (void)bite_base_hi1_.push(s_hi1);
            (void)bite_base_hi2_.push(s_hi2);
        }
    }

    bool triggered = false;
    if (baseline_.size() >= kKnockBaselineMinFrames && high_fraction >= kKnockHighFractionMin) {
        baseline_.copy_to(median_scratch_);
        const double med = common::median_small(median_scratch_);
        for (double& v : median_scratch_) {
            v = std::abs(v - med);
        }
        const double mad = common::median_small(median_scratch_);
        const double sigma = 1.4826 * mad;
        if (sigma > 1e-12) {
            const double z = (energy - med) / sigma;
            if (std::isfinite(z) && z > diag_.z_max) {
                diag_.z_max = z;
            }
            if (z >= kKnockZMin) {
                triggered = true;
            }
        } else if (energy > med + 1e-5) {
            triggered = true;
        }
    }

    if (triggered) {
        const std::int64_t centre = start_sample + static_cast<std::int64_t>(win_samples_ / 2);
        const std::int64_t ready = centre + static_cast<std::int64_t>(lookahead_samples_);
        // 若已有极近的待检候选（< 15 ms）则避免重复入队。
        const std::int64_t min_sep = static_cast<std::int64_t>(std::lround(0.015 * sample_rate_));
        if (pending_.empty() || (centre - pending_.back().centre_sample) >= min_sep) {
            pending_.push_back(PendingCandidate{centre, ready});
        }
    }

    // 仅把非触发帧纳入本底，防止连续碰钩拉高本底阈值。
    if (!triggered) {
        (void)baseline_.push(energy);
    }
}

KnockDetector::KnockShapeVerdict KnockDetector::check_shape(std::int64_t centre_sample,
                                                            double* out_peak) const {
    if (out_peak != nullptr) *out_peak = 0.0;
    const std::size_t total_len = pre_samples_ + lookahead_samples_;
    if (total_len < std::max<std::size_t>(64, win_samples_)) return KnockShapeVerdict::TooShortClip;

    const std::int64_t start_sample = centre_sample - static_cast<std::int64_t>(pre_samples_);
    extract_ring_slice(start_sample, total_len, shape_clip_);

    const std::size_t fft_n = next_pow2(total_len);
    shape_buf_.assign(fft_n, ComplexD(0.0, 0.0));
    for (std::size_t i = 0; i < total_len; ++i) {
        shape_buf_[i] = ComplexD(static_cast<double>(shape_clip_[i]), 0.0);
    }
    fft_inplace(shape_buf_, /*inverse=*/false);

    const double df = static_cast<double>(sample_rate_) / static_cast<double>(fft_n);
    const std::size_t half = fft_n / 2;
    for (std::size_t k = 0; k <= half; ++k) {
        const double freq = static_cast<double>(k) * df;
        const bool keep = (freq >= kKnockBandLowHz && freq < kKnockBandHighHz);
        if (!keep) {
            shape_buf_[k] = ComplexD(0.0, 0.0);
            if (k > 0 && k < half) {
                shape_buf_[fft_n - k] = ComplexD(0.0, 0.0);
            }
        }
    }
    fft_inplace(shape_buf_, /*inverse=*/true);

    // 计算 1 ms RMS 包络
    const std::size_t ms_samples = std::max<std::size_t>(1, static_cast<std::size_t>(sample_rate_ / 1000));
    const std::size_t num_ms = total_len / ms_samples;
    if (num_ms < 30) return KnockShapeVerdict::TooShortClip;

    shape_env_.assign(num_ms, 0.0);
    double peak = 0.0;
    std::size_t peak_idx = 0;
    for (std::size_t m = 0; m < num_ms; ++m) {
        double sq = 0.0;
        const std::size_t base = m * ms_samples;
        for (std::size_t j = 0; j < ms_samples; ++j) {
            const double v = shape_buf_[base + j].real();
            sq += v * v;
        }
        const double rms = std::sqrt(sq / static_cast<double>(ms_samples));
        shape_env_[m] = rms;
        if (rms > peak) {
            peak = rms;
            peak_idx = m;
        }
    }
    if (out_peak != nullptr) *out_peak = peak;

    if (peak < kKnockAbsPeakMin) return KnockShapeVerdict::RejectedAbs;

    // 1. 峰值后高于 0.2 * peak 的持续时间在 [8, 26] ms（排除单脉冲爆音与 40-70ms 宽带大水花/长环境音）
    const double dur_thresh = 0.2 * peak;
    std::size_t dur_ms = 0;
    for (std::size_t m = peak_idx; m < num_ms; ++m) {
        if (shape_env_[m] > dur_thresh) {
            ++dur_ms;
        }
    }
    if (static_cast<double>(dur_ms) < kKnockMinDurationMs ||
        static_cast<double>(dur_ms) > kKnockMaxDurationMs) {
        return KnockShapeVerdict::RejectedDuration;
    }

    // 2. 峰值后 3..25 ms 存在二次弹跳（浮漂回弹特征），比值 >= 0.40 且主峰与二次峰之间存在明显波谷 (<= 0.55)
    const std::size_t b_start = peak_idx + 3;
    const std::size_t b_end = std::min(num_ms, peak_idx + 26);
    if (b_start >= b_end) {
        return KnockShapeVerdict::RejectedBounce;
    }
    double bounce_max = 0.0;
    std::size_t bounce_idx = b_start;
    for (std::size_t m = b_start; m < b_end; ++m) {
        if (shape_env_[m] > bounce_max) {
            bounce_max = shape_env_[m];
            bounce_idx = m;
        }
    }
    if ((bounce_max / peak) < kKnockBounceMin) {
        return KnockShapeVerdict::RejectedBounce;
    }
    double valley_min = peak;
    for (std::size_t m = peak_idx + 1; m < bounce_idx; ++m) {
        valley_min = std::min(valley_min, shape_env_[m]);
    }
    if ((valley_min / peak) > kKnockValleyMax) {
        return KnockShapeVerdict::RejectedValley;
    }

    // 3. 峰值 10ms 窗窄带音色校验：复用预分配单精度 512 点 FFT（高谱峰因子 >= 6.5 且 hi2/knock <= 0.50）
    const std::int64_t peak_center = static_cast<std::int64_t>(peak_idx * ms_samples);
    const std::int64_t win_start = std::clamp<std::int64_t>(
        peak_center - static_cast<std::int64_t>(win_samples_ / 2),
        0,
        static_cast<std::int64_t>(total_len - win_samples_));
    for (std::size_t i = 0; i < win_samples_; ++i) {
        shape_pspec_[i] = ComplexF(shape_clip_[static_cast<std::size_t>(win_start) + i] * hann_[i], 0.0f);
    }
    for (std::size_t i = win_samples_; i < fft_hop_n_; ++i) {
        shape_pspec_[i] = ComplexF(0.0f, 0.0f);
    }
    run_hop_fft_f32(shape_pspec_);

    const std::size_t phalf = fft_hop_n_ / 2;
    double kb_sum = 0.0;
    double kb_max = 0.0;
    std::size_t kb_cnt = 0;
    double hi2_sum = 0.0;
    for (std::size_t k = 0; k <= phalf; ++k) {
        const float re = shape_pspec_[k].real();
        const float im = shape_pspec_[k].imag();
        const double p = static_cast<double>(re * re + im * im);
        if (k >= knock_bin_lo_ && k <= knock_bin_hi_) {
            kb_sum += p;
            kb_max = std::max(kb_max, p);
            ++kb_cnt;
        } else if (k >= bite_hi2_bin_lo_ && k <= bite_hi2_bin_hi_) {
            hi2_sum += p;
        }
    }
    if (kb_cnt == 0 || kb_sum <= 1e-18) {
        return KnockShapeVerdict::RejectedCrest;
    }
    const double kb_mean = kb_sum / static_cast<double>(kb_cnt);
    const double crest = kb_max / kb_mean;
    const double hi2_over_knock = std::sqrt(hi2_sum / kb_sum);
    if (crest < kKnockSpectralCrestMin) {
        return KnockShapeVerdict::RejectedCrest;
    }
    if (hi2_over_knock > kKnockHi2OverKnockMax) {
        return KnockShapeVerdict::RejectedHi2;
    }
    return KnockShapeVerdict::Accepted;
}

std::vector<double> KnockDetector::feed(const float* samples, std::size_t count) {
    std::vector<double> events;
    if (!samples || count == 0) return events;

    for (std::size_t i = 0; i < count; ++i) {
        ring_[ring_write_] = samples[i];
        ring_write_ = (ring_write_ + 1) % ring_cap_;
        ++total_samples_;

        while (total_samples_ >= next_hop_end_) {
            process_hop(next_hop_end_);
            next_hop_end_ += static_cast<std::int64_t>(hop_samples_);
        }

        while (!pending_.empty() && total_samples_ >= pending_.front().ready_sample) {
            const PendingCandidate cand = pending_.front();
            pending_.pop_front();
            const double t_s = static_cast<double>(cand.centre_sample) / static_cast<double>(sample_rate_);
            if ((t_s - last_knock_stream_s_) < kKnockRefractoryS) {
                continue;
            }
            ++diag_.cand_cnt;
            double cand_peak = 0.0;
            const KnockShapeVerdict verdict = check_shape(cand.centre_sample, &cand_peak);
            if (cand_peak > diag_.knock_peak_max) {
                diag_.knock_peak_max = cand_peak;
            }
            switch (verdict) {
            case KnockShapeVerdict::Accepted:
                last_knock_stream_s_ = t_s;
                events.push_back(t_s);
                break;
            case KnockShapeVerdict::TooShortClip:
                break;
            case KnockShapeVerdict::RejectedAbs:
                ++diag_.shape_rej_abs;
                break;
            case KnockShapeVerdict::RejectedDuration:
                ++diag_.shape_rej_dur;
                break;
            case KnockShapeVerdict::RejectedBounce:
                ++diag_.shape_rej_bounce;
                break;
            case KnockShapeVerdict::RejectedValley:
                ++diag_.shape_rej_valley;
                break;
            case KnockShapeVerdict::RejectedCrest:
                ++diag_.shape_rej_crest;
                break;
            case KnockShapeVerdict::RejectedHi2:
                ++diag_.shape_rej_hi2;
                break;
            }
        }
    }
    return events;
}

void AudioKnockGate::set_stream_active(bool active, double now_s) {
    std::lock_guard<std::mutex> lk(mu_);
    if (active && !stream_active_) {
        detector_.reset();
        stream_started_s_ = now_s;
        last_signal_s_ = -1e9;
        last_rms_ = 0.0;
    }
    stream_active_ = active;
}

void AudioKnockGate::feed_pcm16(const std::int16_t* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!samples || count == 0) return;
    // 未上膛时无锁 O(1) 立即返回，彻底跳过每 20ms PCM 转换、锁竞争与 200Hz FFT
    if (!armed_atomic_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (!armed_) return;
    if (!stream_active_) {
        stream_active_ = true;
        stream_started_s_ = now_s;
    }
    pcm_scratch_.resize(count);
    constexpr float kInv = 1.0f / 32768.0f;
    for (std::size_t i = 0; i < count; ++i) {
        pcm_scratch_[i] = static_cast<float>(samples[i]) * kInv;
    }
    feed_float_locked(pcm_scratch_.data(), pcm_scratch_.size(), sample_rate_hz, now_s);
}

void AudioKnockGate::feed_float(const float* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!samples || count == 0) return;
    if (!armed_atomic_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (!armed_) return;
    if (!stream_active_) {
        stream_active_ = true;
        stream_started_s_ = now_s;
    }
    feed_float_locked(samples, count, sample_rate_hz, now_s);
}

void AudioKnockGate::feed_float_locked(const float* samples,
                                       std::size_t count,
                                       int sample_rate_hz,
                                       double now_s) {
    if (!armed_) return;
    if (sample_rate_hz <= 0 || sample_rate_hz == kKnockSampleRateHz) {
        feed_48k_locked(samples, count, now_s);
        return;
    }
    // 线性重采样到 48 kHz（复用成员 resample_scratch_，零每帧堆分配）
    linear_resample_float_into(samples, count, sample_rate_hz, kKnockSampleRateHz, resample_scratch_);
    if (!resample_scratch_.empty()) {
        feed_48k_locked(resample_scratch_.data(), resample_scratch_.size(), now_s);
    }
}

void AudioKnockGate::feed_48k_locked(const float* samples, std::size_t count, double now_s) {
    // 显式上膛门控守卫：未 arm 时绝不调用 detector_.feed() 跑 200Hz FFT
    if (!armed_ || !samples || count == 0) return;

    double sq = 0.0;
    double peak = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]);
        sq += v * v;
        const double av = std::abs(v);
        if (av > peak) peak = av;
    }
    const double rms = std::sqrt(sq / static_cast<double>(count));
    last_rms_ = rms;
    ++cast_diag_.blocks;
    if (peak > 0.0) {
        ++cast_diag_.nonzero_blocks;
    }
    if (rms > cast_diag_.rms_max) {
        cast_diag_.rms_max = rms;
    }
    if (peak > cast_diag_.peak_max) {
        cast_diag_.peak_max = peak;
    }
    if (rms >= kKnockSignalRmsMin) {
        last_signal_s_ = now_s;
    }
    // 仅达到有效游戏音频电平的块才计入有效时长，与流存活（available）解耦以杜绝 1-LSB 假活跃误收竿；
    // 下方碰钩/咬钩 DSP 始终全量运行，绝不因新门控漏检正常声响。
    if (rms >= kKnockEffectiveRmsMin || peak >= kKnockEffectivePeakMin) {
        ++cast_diag_.effective_blocks;
        effective_samples_in_cast_ += static_cast<std::uint64_t>(count);
    }

    const bool allow_bite_base = (now_s >= armed_at_s_ + kBiteBaselineStartAfterReleaseS);
    const bool allow_bite_trig = (now_s >= ignore_until_s_);
    detector_.set_bite_gate(allow_bite_base, allow_bite_trig);

    const auto hits = detector_.feed(samples, count);
    if (!hits.empty() && now_s >= ignore_until_s_) {
        knock_count_ += static_cast<int>(hits.size());
        cast_diag_.knock_hits += static_cast<std::uint64_t>(hits.size());
        last_knock_s_ = now_s;
    }
    if (allow_bite_trig && detector_.bite_detected()) {
        if (!bite_detected_) {
            ++cast_diag_.bite_hits;
        }
        bite_detected_ = true;
    }
}

void AudioKnockGate::arm(double released_at_s) {
    std::lock_guard<std::mutex> lk(mu_);
    const bool was_armed = armed_;
    armed_ = true;
    armed_atomic_.store(true, std::memory_order_release);
    armed_at_s_ = released_at_s;
    ignore_until_s_ = released_at_s + kKnockIgnoreAfterReleaseS;
    last_knock_s_ = -1e9;
    knock_count_ = 0;
    bite_detected_ = false;
    effective_samples_in_cast_ = 0;
    cast_diag_ = AudioCastDiagStats{};
    // 从解除态重新上膛时重置整套环形缓冲与本底，避免拼接旧竿次陈旧声纹；
    // 已上膛状态下连续重上膛（如常驻自动收杆）保留热本底，仅重置咬钩态、待检候选队列与本竿诊断统计。
    if (!was_armed) {
        detector_.reset();
    } else {
        detector_.reset_bite_state();
        detector_.clear_pending_candidates();
        detector_.reset_diag_stats();
    }
}

void AudioKnockGate::disarm() {
    std::lock_guard<std::mutex> lk(mu_);
    if (armed_) {
        merge_detector_diag(cast_diag_, detector_.diag_stats());
    }
    armed_ = false;
    armed_atomic_.store(false, std::memory_order_release);
    knock_count_ = 0;
    bite_detected_ = false;
    last_knock_s_ = -1e9;
    detector_.reset();
}

bool AudioKnockGate::is_armed() const {
    return armed_atomic_.load(std::memory_order_acquire);
}

bool AudioKnockGate::bite_detected() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bite_detected_;
}

bool AudioKnockGate::available_locked(double now_s) const noexcept {
    if (!stream_active_) return false;
    if (last_signal_s_ > -1e8 && (now_s - last_signal_s_) <= 3.0) {
        return true;
    }
    // 启动后 1 秒内尚未收到非静音信号视为静音/未出声，降级纯视觉。
    return (now_s - stream_started_s_) < kKnockSignalGraceS && last_rms_ >= kKnockSignalRmsMin;
}

bool AudioKnockGate::available(double now_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    return available_locked(now_s);
}

bool AudioKnockGate::silence_retract_trusted(double now_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!available_locked(now_s)) return false;
    // 本竿已确认听到真实碰钩声时，说明音频通道电平完全可靠。
    if (knock_count_ > 0) return true;
    constexpr std::uint64_t kMinEffectiveSamples = static_cast<std::uint64_t>(
        kKnockEffectiveMinDurationS * static_cast<double>(kKnockSampleRateHz) + 0.5);
    return effective_samples_in_cast_ >= kMinEffectiveSamples;
}

AudioCastDiagStats AudioKnockGate::cast_diag_stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    AudioCastDiagStats out = cast_diag_;
    if (armed_) {
        merge_detector_diag(out, detector_.diag_stats());
    }
    return out;
}

int AudioKnockGate::knocks() const {
    std::lock_guard<std::mutex> lk(mu_);
    return knock_count_;
}

double AudioKnockGate::silent_seconds(double now_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (now_s <= ignore_until_s_) {
        return 0.0;
    }
    const double ref = (last_knock_s_ >= ignore_until_s_) ? last_knock_s_ : ignore_until_s_;
    return std::max(0.0, now_s - ref);
}

bool AudioKnockGate::stream_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_active_;
}

double AudioKnockGate::last_rms() const {
    std::lock_guard<std::mutex> lk(mu_);
    return last_rms_;
}

std::uint64_t AudioKnockGate::hop_fft_count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return detector_.hop_fft_count();
}

AudioKnockGate& global_knock_audio_gate() noexcept {
    static AudioKnockGate instance;
    return instance;
}

} // namespace petit
