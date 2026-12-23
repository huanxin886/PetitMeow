#include "petit/fishing_audio.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <numbers>

#include "petit/common/math/stats.hpp"
#include "petit/perception/audio_dsp.hpp"
#include "petit/perception/audio_resample.hpp"

namespace petit {

namespace {

using Complex = std::complex<double>;
using perception::fft_inplace;
using perception::next_pow2;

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
    reset_bite_state();
}

void KnockDetector::reset_bite_state() {
    bite_detected_ = false;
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
    double bite_m1_power = 0.0;
    double bite_band_power = 0.0;
    double bite_hi2_power = 0.0;
    for (std::size_t k = 0; k <= half_bins; ++k) {
        const double p = std::norm(spec[k]);
        total_power += p;
        const double freq = static_cast<double>(k) * df;
        if (freq >= kKnockBandLowHz && freq < kKnockBandHighHz) {
            band_power += p;
        }
        if (freq >= kBiteBandLowHz && freq <= kBiteBandHighHz) {
            bite_band_power += p;
            if (freq <= kBiteMid1HighHz) {
                bite_m1_power += p;
            }
        }
        if (freq >= kBiteHi2LowHz && freq <= kBiteHi2HighHz) {
            bite_hi2_power += p;
        }
    }

    const double high_fraction = (total_power > 1e-18) ? (band_power / total_power) : 0.0;
    const double energy = std::sqrt(band_power);
    const double e_m1 = std::sqrt(bite_m1_power);
    const double e_bite = std::sqrt(bite_band_power);
    const double e_hi2 = std::sqrt(bite_hi2_power);

    // 咬钩大水花声流式检测（复用当前 512 点 FFT，30ms 持续滑动平均 + 1.2s 稳健本底）
    auto push_smooth = [](std::deque<double>& q, double v) -> double {
        if (q.size() >= kBiteSmoothHops) {
            q.pop_front();
        }
        q.push_back(v);
        double sum = 0.0;
        for (double x : q) sum += x;
        return sum / static_cast<double>(q.size());
    };
    const double s_m1 = push_smooth(bite_smooth_m1_, e_m1);
    const double s_bite = push_smooth(bite_smooth_band_, e_bite);
    const double s_hi1 = push_smooth(bite_smooth_hi1_, energy);
    const double s_hi2 = push_smooth(bite_smooth_hi2_, e_hi2);

    if (bite_smooth_band_.size() >= kBiteSmoothHops && bite_allow_baseline_) {
        double med_b = 0.0;
        bool has_med_b = false;
        if (bite_base_band_.size() >= kBiteBaselineMinFrames) {
            std::vector<double> tmp_b(bite_base_band_.begin(), bite_base_band_.end());
            med_b = common::median_small(tmp_b);
            has_med_b = true;
            if (bite_allow_trigger_ && !bite_detected_ && s_bite >= kBiteAbsEnergyMin) {
                for (double& v : tmp_b) {
                    v = std::abs(v - med_b);
                }
                const double mad_b = common::median_small(tmp_b);
                const double sigma_b = std::max({mad_b * 1.4826, med_b * 0.12, 1e-4});
                const double z_bite = (s_bite - med_b) / sigma_b;
                const double ratio_bite = s_bite / std::max(med_b, 1e-4);

                if (z_bite >= kBiteZMin && ratio_bite >= kBiteRatioMin &&
                    s_bite >= s_hi1 * kBiteMidOverHiMin &&
                    s_bite <= s_hi1 * kBiteMidOverHiMax) {
                    std::vector<double> tmp_m1(bite_base_m1_.begin(), bite_base_m1_.end());
                    std::vector<double> tmp_hi1(bite_base_hi1_.begin(), bite_base_hi1_.end());
                    std::vector<double> tmp_hi2(bite_base_hi2_.begin(), bite_base_hi2_.end());
                    const double med_m1 = common::median_small(tmp_m1);
                    const double med_hi1 = common::median_small(tmp_hi1);
                    const double med_hi2 = common::median_small(tmp_hi2);
                    const double ratio_m1 = s_m1 / std::max(med_m1, 1e-4);
                    const double ratio_hi1 = s_hi1 / std::max(med_hi1, 1e-4);
                    const double ratio_hi2 = s_hi2 / std::max(med_hi2, 1e-4);
                    if (ratio_m1 >= kBiteMid1RatioMin &&
                        ratio_hi1 >= kBiteHiRatioMin &&
                        ratio_hi2 >= kBiteHi2RatioMin) {
                        bite_detected_ = true;
                    }
                }
            }
        }
        // 仅把非剧烈突峰帧纳入平静本底，防止咬钩前摇/大水花拉高本底。
        if (!has_med_b || s_bite < med_b * 3.0) {
            auto push_base = [](std::deque<double>& q, double v) {
                if (q.size() >= kBiteBaselineFrames) {
                    q.pop_front();
                }
                q.push_back(v);
            };
            push_base(bite_base_m1_, s_m1);
            push_base(bite_base_band_, s_bite);
            push_base(bite_base_hi1_, s_hi1);
            push_base(bite_base_hi2_, s_hi2);
        }
    }

    bool triggered = false;
    if (baseline_.size() >= kKnockBaselineMinFrames && high_fraction >= kKnockHighFractionMin) {
        std::vector<double> tmp(baseline_.begin(), baseline_.end());
        const double med = common::median_small(tmp);
        for (double& v : tmp) {
            v = std::abs(v - med);
        }
        const double mad = common::median_small(tmp);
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
    if (total_len < std::max<std::size_t>(64, win_samples_)) return false;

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

    if (peak < kKnockAbsPeakMin) return false;

    // 1. 峰值后高于 0.2 * peak 的持续时间在 [8, 26] ms（排除单脉冲爆音与 40-70ms 宽带大水花/长环境音）
    const double dur_thresh = 0.2 * peak;
    std::size_t dur_ms = 0;
    for (std::size_t m = peak_idx; m < num_ms; ++m) {
        if (env[m] > dur_thresh) {
            ++dur_ms;
        }
    }
    if (static_cast<double>(dur_ms) < kKnockMinDurationMs ||
        static_cast<double>(dur_ms) > kKnockMaxDurationMs) {
        return false;
    }

    // 2. 峰值后 3..25 ms 存在二次弹跳（浮漂回弹特征），比值 >= 0.40 且主峰与二次峰之间存在明显波谷 (<= 0.55)
    const std::size_t b_start = peak_idx + 3;
    const std::size_t b_end = std::min(num_ms, peak_idx + 26);
    if (b_start >= b_end) {
        return false;
    }
    double bounce_max = 0.0;
    std::size_t bounce_idx = b_start;
    for (std::size_t m = b_start; m < b_end; ++m) {
        if (env[m] > bounce_max) {
            bounce_max = env[m];
            bounce_idx = m;
        }
    }
    if ((bounce_max / peak) < kKnockBounceMin) {
        return false;
    }
    double valley_min = peak;
    for (std::size_t m = peak_idx + 1; m < bounce_idx; ++m) {
        valley_min = std::min(valley_min, env[m]);
    }
    if ((valley_min / peak) > kKnockValleyMax) {
        return false;
    }

    // 3. 峰值 10ms 窗窄带音色校验：高谱峰因子 (crest >= 6.5) 且 6-12kHz 高频嘶嘶声占比低 (hi2/knock <= 0.50)
    const std::int64_t peak_center = static_cast<std::int64_t>(peak_idx * ms_samples);
    const std::int64_t win_start = std::clamp<std::int64_t>(
        peak_center - static_cast<std::int64_t>(win_samples_ / 2),
        0,
        static_cast<std::int64_t>(total_len - win_samples_));
    std::vector<Complex> pspec(fft_hop_n_, Complex(0.0, 0.0));
    for (std::size_t i = 0; i < win_samples_; ++i) {
        const double v = static_cast<double>(clip[static_cast<std::size_t>(win_start) + i]);
        pspec[i] = Complex(v * static_cast<double>(hann_[i]), 0.0);
    }
    fft_inplace(pspec, /*inverse=*/false);
    const double pdf = static_cast<double>(sample_rate_) / static_cast<double>(fft_hop_n_);
    const std::size_t phalf = fft_hop_n_ / 2;
    double kb_sum = 0.0;
    double kb_max = 0.0;
    std::size_t kb_cnt = 0;
    double hi2_sum = 0.0;
    for (std::size_t k = 0; k <= phalf; ++k) {
        const double p = std::norm(pspec[k]);
        const double freq = static_cast<double>(k) * pdf;
        if (freq >= kKnockBandLowHz && freq < kKnockBandHighHz) {
            kb_sum += p;
            kb_max = std::max(kb_max, p);
            ++kb_cnt;
        } else if (freq >= kBiteHi2LowHz && freq <= kBiteHi2HighHz) {
            hi2_sum += p;
        }
    }
    if (kb_cnt == 0 || kb_sum <= 1e-18) {
        return false;
    }
    const double kb_mean = kb_sum / static_cast<double>(kb_cnt);
    const double crest = kb_max / kb_mean;
    const double hi2_over_knock = std::sqrt(hi2_sum / kb_sum);
    return (crest >= kKnockSpectralCrestMin) && (hi2_over_knock <= kKnockHi2OverKnockMax);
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
    const std::vector<float> resampled =
        perception::linear_resample<float>(samples, count, sample_rate_hz, kKnockSampleRateHz);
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

    const bool allow_bite_base = (now_s >= armed_at_s_ + kBiteBaselineStartAfterReleaseS);
    const bool allow_bite_trig = (now_s >= ignore_until_s_);
    detector_.set_bite_gate(allow_bite_base, allow_bite_trig);

    const auto hits = detector_.feed(samples, count);
    if (!hits.empty() && now_s >= ignore_until_s_) {
        knock_count_ += static_cast<int>(hits.size());
        last_knock_s_ = now_s;
    }
    if (allow_bite_trig && detector_.bite_detected()) {
        bite_detected_ = true;
    }
}

void AudioKnockGate::arm(double released_at_s) {
    std::lock_guard<std::mutex> lk(mu_);
    armed_at_s_ = released_at_s;
    ignore_until_s_ = released_at_s + kKnockIgnoreAfterReleaseS;
    last_knock_s_ = -1e9;
    knock_count_ = 0;
    bite_detected_ = false;
    detector_.reset_bite_state();
}

bool AudioKnockGate::bite_detected() const {
    std::lock_guard<std::mutex> lk(mu_);
    return bite_detected_;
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

} // namespace petit
