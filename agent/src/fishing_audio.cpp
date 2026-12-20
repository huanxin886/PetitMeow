#include "petit/fishing_audio.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>

namespace petit {

namespace {

using Complex = std::complex<double>;

// 轻量原地基-2 Cooley-Tukey FFT（n 必须为 2 的幂）。
void fft_inplace(std::vector<Complex>& a, bool inverse) {
    const std::size_t n = a.size();
    if (n <= 1) return;

    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(a[i], a[j]);
        }
    }

    const double sign = inverse ? 1.0 : -1.0;
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = sign * 2.0 * std::numbers::pi / static_cast<double>(len);
        const Complex wlen(std::cos(ang), std::sin(ang));
        const std::size_t half = len >> 1;
        for (std::size_t i = 0; i < n; i += len) {
            Complex w(1.0, 0.0);
            for (std::size_t j = 0; j < half; ++j) {
                const Complex u = a[i + j];
                const Complex v = a[i + j + half] * w;
                a[i + j] = u + v;
                a[i + j + half] = u - v;
                w *= wlen;
            }
        }
    }

    if (inverse) {
        const double inv_n = 1.0 / static_cast<double>(n);
        for (auto& x : a) {
            x *= inv_n;
        }
    }
}

std::size_t next_pow2(std::size_t v) noexcept {
    std::size_t p = 1;
    while (p < v) p <<= 1;
    return p;
}

double compute_median(std::vector<double>& vals) {
    const std::size_t n = vals.size();
    if (n == 0) return 0.0;
    std::sort(vals.begin(), vals.end());
    if ((n & 1u) != 0u) {
        return vals[n / 2];
    }
    return 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

}  // namespace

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
    reset();
}

void KnockDetector::reset() {
    std::fill(ring_.begin(), ring_.end(), 0.0f);
    ring_write_ = 0;
    total_samples_ = 0;
    next_hop_end_ = static_cast<std::int64_t>(win_samples_);
    baseline_.clear();
    pending_.clear();
    last_knock_stream_s_ = -1e9;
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
    std::vector<float> seg;
    extract_ring_slice(start_sample, win_samples_, seg);

    std::vector<Complex> spec(fft_hop_n_, Complex(0.0, 0.0));
    for (std::size_t i = 0; i < win_samples_; ++i) {
        spec[i] = Complex(static_cast<double>(seg[i]) * static_cast<double>(hann_[i]), 0.0);
    }
    fft_inplace(spec, /*inverse=*/false);

    const std::size_t half_bins = fft_hop_n_ / 2;
    const double df = static_cast<double>(sample_rate_) / static_cast<double>(fft_hop_n_);
    double total_power = 0.0;
    double band_power = 0.0;
    for (std::size_t k = 0; k <= half_bins; ++k) {
        const double p = std::norm(spec[k]);
        total_power += p;
        const double freq = static_cast<double>(k) * df;
        if (freq >= kKnockBandLowHz && freq < kKnockBandHighHz) {
            band_power += p;
        }
    }

    const double high_fraction = (total_power > 1e-18) ? (band_power / total_power) : 0.0;
    const double energy = std::sqrt(band_power);

    bool triggered = false;
    if (baseline_.size() >= kKnockBaselineMinFrames && high_fraction >= kKnockHighFractionMin) {
        std::vector<double> tmp(baseline_.begin(), baseline_.end());
        const double med = compute_median(tmp);
        for (double& v : tmp) {
            v = std::abs(v - med);
        }
        const double mad = compute_median(tmp);
        const double sigma = 1.4826 * mad;
        if (sigma > 1e-12) {
            const double z = (energy - med) / sigma;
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
        if (baseline_.size() >= kKnockBaselineFrames) {
            baseline_.pop_front();
        }
        baseline_.push_back(energy);
    }
}

bool KnockDetector::check_shape(std::int64_t centre_sample) const {
    const std::size_t total_len = pre_samples_ + lookahead_samples_;
    if (total_len < 64) return false;

    const std::int64_t start_sample = centre_sample - static_cast<std::int64_t>(pre_samples_);
    std::vector<float> clip;
    extract_ring_slice(start_sample, total_len, clip);

    const std::size_t fft_n = next_pow2(total_len);
    std::vector<Complex> buf(fft_n, Complex(0.0, 0.0));
    for (std::size_t i = 0; i < total_len; ++i) {
        buf[i] = Complex(static_cast<double>(clip[i]), 0.0);
    }
    fft_inplace(buf, /*inverse=*/false);

    const double df = static_cast<double>(sample_rate_) / static_cast<double>(fft_n);
    const std::size_t half = fft_n / 2;
    for (std::size_t k = 0; k <= half; ++k) {
        const double freq = static_cast<double>(k) * df;
        const bool keep = (freq >= kKnockBandLowHz && freq < kKnockBandHighHz);
        if (!keep) {
            buf[k] = Complex(0.0, 0.0);
            if (k > 0 && k < half) {
                buf[fft_n - k] = Complex(0.0, 0.0);
            }
        }
    }
    fft_inplace(buf, /*inverse=*/true);

    // 计算 1 ms RMS 包络
    const std::size_t ms_samples = std::max<std::size_t>(1, static_cast<std::size_t>(sample_rate_ / 1000));
    const std::size_t num_ms = total_len / ms_samples;
    if (num_ms < 30) return false;

    std::vector<double> env(num_ms, 0.0);
    double peak = 0.0;
    std::size_t peak_idx = 0;
    for (std::size_t m = 0; m < num_ms; ++m) {
        double sq = 0.0;
        const std::size_t base = m * ms_samples;
        for (std::size_t j = 0; j < ms_samples; ++j) {
            const double v = buf[base + j].real();
            sq += v * v;
        }
        const double rms = std::sqrt(sq / static_cast<double>(ms_samples));
        env[m] = rms;
        if (rms > peak) {
            peak = rms;
            peak_idx = m;
        }
    }

    if (peak <= 1e-9) return false;

    // 1. 峰值后高于 0.2 * peak 的持续时间 >= 8 ms（排除单脉冲爆音）
    const double dur_thresh = 0.2 * peak;
    std::size_t dur_ms = 0;
    for (std::size_t m = peak_idx; m < num_ms; ++m) {
        if (env[m] > dur_thresh) {
            ++dur_ms;
        }
    }
    if (static_cast<double>(dur_ms) < kKnockMinDurationMs) {
        return false;
    }

    // 2. 峰值后 3..25 ms 存在二次弹跳（浮漂回弹特征），比值 >= 0.40
    const std::size_t b_start = peak_idx + 3;
    const std::size_t b_end = std::min(num_ms, peak_idx + 26);
    if (b_start >= b_end) {
        return false;
    }
    double bounce_max = 0.0;
    for (std::size_t m = b_start; m < b_end; ++m) {
        bounce_max = std::max(bounce_max, env[m]);
    }
    return (bounce_max / peak) >= kKnockBounceMin;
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
            if (check_shape(cand.centre_sample)) {
                last_knock_stream_s_ = t_s;
                events.push_back(t_s);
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
    std::vector<float> buf(count);
    constexpr float kInv = 1.0f / 32768.0f;
    for (std::size_t i = 0; i < count; ++i) {
        buf[i] = static_cast<float>(samples[i]) * kInv;
    }
    feed_float(buf.data(), buf.size(), sample_rate_hz, now_s);
}

void AudioKnockGate::feed_float(const float* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!samples || count == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (!stream_active_) {
        stream_active_ = true;
        stream_started_s_ = now_s;
    }
    if (sample_rate_hz <= 0 || sample_rate_hz == kKnockSampleRateHz) {
        feed_48k_locked(samples, count, now_s);
        return;
    }
    // 线性重采样到 48 kHz（适配 44.1 kHz / 16 kHz 等设备采样率）。
    const double ratio = static_cast<double>(kKnockSampleRateHz) / static_cast<double>(sample_rate_hz);
    const std::size_t out_n = std::max<std::size_t>(1, static_cast<std::size_t>(std::lround(count * ratio)));
    std::vector<float> resampled(out_n);
    for (std::size_t i = 0; i < out_n; ++i) {
        const double src = static_cast<double>(i) / ratio;
        const std::size_t idx0 = std::min(count - 1, static_cast<std::size_t>(src));
        const std::size_t idx1 = std::min(count - 1, idx0 + 1);
        const double frac = src - static_cast<double>(idx0);
        resampled[i] = static_cast<float>((1.0 - frac) * samples[idx0] + frac * samples[idx1]);
    }
    feed_48k_locked(resampled.data(), resampled.size(), now_s);
}

void AudioKnockGate::feed_48k_locked(const float* samples, std::size_t count, double now_s) {
    double sq = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        const double v = static_cast<double>(samples[i]);
        sq += v * v;
    }
    const double rms = std::sqrt(sq / static_cast<double>(count));
    last_rms_ = rms;
    if (rms >= kKnockSignalRmsMin) {
        last_signal_s_ = now_s;
    }

    const auto hits = detector_.feed(samples, count);
    if (!hits.empty() && now_s >= ignore_until_s_) {
        knock_count_ += static_cast<int>(hits.size());
        last_knock_s_ = now_s;
    }
}

void AudioKnockGate::arm(double released_at_s) {
    std::lock_guard<std::mutex> lk(mu_);
    armed_at_s_ = released_at_s;
    ignore_until_s_ = released_at_s + kKnockIgnoreAfterReleaseS;
    last_knock_s_ = -1e9;
    knock_count_ = 0;
}

bool AudioKnockGate::available(double now_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!stream_active_) return false;
    if (last_signal_s_ > -1e8 && (now_s - last_signal_s_) <= 3.0) {
        return true;
    }
    // 启动后 1 秒内尚未收到非静音信号视为静音/未出声，降级纯视觉。
    return (now_s - stream_started_s_) < kKnockSignalGraceS && last_rms_ >= kKnockSignalRmsMin;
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

AudioKnockGate& global_knock_audio_gate() noexcept {
    static AudioKnockGate instance;
    return instance;
}

}  // namespace petit
