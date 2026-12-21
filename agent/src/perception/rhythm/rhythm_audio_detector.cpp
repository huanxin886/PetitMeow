#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace petit {

using rhythm_detail::kPi;
using rhythm_detail::newest_root_energy;
using rhythm_detail::normalize_unit_zero_mean;
using rhythm_detail::rfft_vec;

// KeyEvidence

KeyEvidence::KeyEvidence(double seconds, double bin_s, int rate_hz)
    : bin_s_(bin_s > 1e-6 ? bin_s : kRhythmEvidenceBinS),
      rate_hz_(rate_hz > 0 ? rate_hz : kRhythmSampleRate),
      size_(static_cast<std::size_t>(std::ceil(std::max(0.5, seconds) / bin_s_))) {
    for (auto& b : bins_) b.assign(size_, 0.0f);
    reset();
}

void KeyEvidence::reset() {
    for (int k = 0; k < 3; ++k) {
        final_until_[k] = -1e18;
        newest_[k].reset();
        std::fill(bins_[k].begin(), bins_[k].end(), 0.0f);
    }
}

void KeyEvidence::add(int key_idx, double t0_s, const double* values, std::size_t count) {
    if (key_idx < 0 || key_idx >= 3 || !values || count == 0) return;
    auto& bins = bins_[key_idx];
    const auto first = static_cast<std::int64_t>(std::floor(t0_s / bin_s_));
    const auto last = static_cast<std::int64_t>(
        std::floor((t0_s + static_cast<double>(count - 1) / static_cast<double>(rate_hz_)) / bin_s_));

    auto& newest = newest_[key_idx];
    for (std::int64_t b = first; b <= last; ++b) {
        const double b_lo = static_cast<double>(b) * bin_s_;
        const double b_hi = static_cast<double>(b + 1) * bin_s_;
        const std::size_t j0 = (b == first)
                                   ? 0
                                   : static_cast<std::size_t>(std::clamp<std::int64_t>(
                                         static_cast<std::int64_t>(std::ceil((b_lo - t0_s) * rate_hz_)),
                                         0, static_cast<std::int64_t>(count - 1)));
        const std::size_t j1 = (b == last)
                                   ? count
                                   : static_cast<std::size_t>(std::clamp<std::int64_t>(
                                         static_cast<std::int64_t>(std::ceil((b_hi - t0_s) * rate_hz_)),
                                         static_cast<std::int64_t>(j0 + 1), static_cast<std::int64_t>(count)));
        float mx = 0.0f;
        for (std::size_t j = j0; j < j1; ++j) {
            if (values[j] > mx) mx = static_cast<float>(values[j]);
        }
        const std::size_t slot = static_cast<std::size_t>(
            ((b % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
            static_cast<std::int64_t>(size_));
        if (!newest.has_value() || b > *newest) {
            if (newest.has_value()) {
                const std::int64_t clear_lo = std::max(*newest + 1, b - static_cast<std::int64_t>(size_) + 1);
                for (std::int64_t sk = clear_lo; sk < b; ++sk) {
                    const std::size_t s = static_cast<std::size_t>(
                        ((sk % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
                        static_cast<std::int64_t>(size_));
                    bins[s] = 0.0f;
                }
            }
            bins[slot] = mx;
            newest = b;
        } else if (b > *newest - static_cast<std::int64_t>(size_) && mx > bins[slot]) {
            bins[slot] = mx;
        }
    }
    final_until_[key_idx] = t0_s + static_cast<double>(count - 1) / static_cast<double>(rate_hz_);
}

double KeyEvidence::final_until(int key_idx) const {
    if (key_idx < 0 || key_idx >= 3) return -1e18;
    return final_until_[key_idx];
}

double KeyEvidence::score(int key_idx, double t_s, double tol_s) const {
    if (key_idx < 0 || key_idx >= 3 || !newest_[key_idx].has_value()) return 0.0;
    const std::int64_t newest = *newest_[key_idx];
    const std::int64_t lo = std::max(static_cast<std::int64_t>(std::floor((t_s - tol_s) / bin_s_)),
                                     newest - static_cast<std::int64_t>(size_) + 1);
    const std::int64_t hi = std::min(static_cast<std::int64_t>(std::floor((t_s + tol_s) / bin_s_)), newest);
    if (hi < lo) return 0.0;
    const auto& bins = bins_[key_idx];
    float best = 0.0f;
    for (std::int64_t b = lo; b <= hi; ++b) {
        const std::size_t slot = static_cast<std::size_t>(
            ((b % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
            static_cast<std::int64_t>(size_));
        if (bins[slot] > best) best = bins[slot];
    }
    return static_cast<double>(best);
}

int KeyEvidence::pose_to_key_idx(RhythmPose pose) noexcept {
    if (pose == RhythmPose::A) return 0;
    if (pose == RhythmPose::W) return 1;
    if (pose == RhythmPose::D) return 2;
    return -1;
}

RhythmPose KeyEvidence::key_idx_to_pose(int idx) noexcept {
    if (idx == 0) return RhythmPose::A;
    if (idx == 1) return RhythmPose::W;
    if (idx == 2) return RhythmPose::D;
    return RhythmPose::Idle;
}

double KeyEvidence::key_time_offset(int idx) noexcept {
    if (idx == 0) return kRhythmKeyOffsetA;
    if (idx == 1) return kRhythmKeyOffsetW;
    if (idx == 2) return kRhythmKeyOffsetD;
    return 0.0;
}

double KeyEvidence::key_delta(int idx) noexcept {
    if (idx == 0) return kRhythmDeltaA;
    if (idx == 1) return kRhythmDeltaW;
    if (idx == 2) return kRhythmDeltaD;
    return 0.0;
}

// RhythmAudioDetector

Result<bool> RhythmAudioDetector::load_from_resolver(const ResourceResolver& resolver) {
    const auto pa = resolver.resolve_audio("rhythm/a.npy");
    if (!pa.has_value()) {
        return Result<bool>::failure("缺少音频模板 audio/rhythm/a.npy");
    }
    return load_from_dir(pa->parent_path());
}

Result<bool> RhythmAudioDetector::load_from_dir(const std::filesystem::path& dir) {
    ready_ = false;
    static constexpr std::array<const char*, 3> kKeyFiles = {"a.npy", "w.npy", "d.npy"};
    for (int i = 0; i < 3; ++i) {
        auto r = load_npy_1d(dir / kKeyFiles[i]);
        if (!r.ok()) return Result<bool>::failure(r.error);
        t48_[i] = normalize_unit_zero_mean(std::move(r.value), kRhythmTemplateLen);
        if (t48_[i].size() != kRhythmTemplateLen) {
            return Result<bool>::failure("节拍键位模板长度不等于 19200");
        }
        auto r22 = resample_48k_to_22k(t48_[i]);
        t22_[i] = normalize_unit_zero_mean(std::move(r22), kRhythmHpssTemplateLen);
    }

    auto rw = load_npy_1d(dir / "whoosh.npy");
    if (!rw.ok()) return Result<bool>::failure(rw.error);
    whoosh_tpl_ = normalize_unit_zero_mean(std::move(rw.value));
    if (whoosh_tpl_.empty() || whoosh_tpl_.size() > kRhythmTemplateLen) {
        return Result<bool>::failure("whoosh 模板尺寸无效");
    }

    if (auto rc = load_npy_1d(dir / "countdown_beep.npy"); rc.ok()) {
        countdown_tpl_ = normalize_unit_zero_mean(std::move(rc.value));
    } else {
        countdown_tpl_.clear();
    }

    ir48_ = butter_bandpass_ir(4, kRhythmBandLowHz, kRhythmBandHighHz, kRhythmSampleRate);
    ir22_ = butter_bandpass_ir(4, kRhythmBandLowHz, kRhythmBandHighHz, kRhythmHpssSampleRate);

    std::vector<double> rev_ir48(ir48_.rbegin(), ir48_.rend());
    band_filter_ = BlockCorrelator({std::move(rev_ir48)}, kRhythmHop);
    correlator_ = BlockCorrelator({t48_[0], t48_[1], t48_[2], whoosh_tpl_}, kRhythmHop);
    whoosh_lags_ = kRhythmWindowLen - whoosh_tpl_.size() + 1;
    ready_ = true;
    reset(kRhythmDefaultBarS);
    return Result<bool>::success(true);
}

void RhythmAudioDetector::reset(double default_bar_s) {
    default_bar_s_ = default_bar_s > 0.2 ? default_bar_s : kRhythmDefaultBarS;
    bar_s_ = default_bar_s_;
    if (ready_) {
        band_filter_.reset();
        correlator_.reset();
    }
    signal_hist_.clear();
    raw_hist_.clear();
    for (auto& q : key_ncc_hist_) q.clear();
    whoosh_ncc_hist_.clear();
    total_signal_samples_ = 0;
    total_raw_samples_ = 0;
    prev_key_.fill({0.0, 0.0});
    prev_whoosh_ = {0.0, 0.0};
    whoosh_peak_s_ = -1e9;
    last_whoosh_s_ = -1e9;
    listen_start_.reset();
    whooshes_.clear();
    notes_.clear();
    for (auto& r : recent_note_t_) r.clear();
    pending_.clear();
    evidence_.reset();
}

std::vector<RhythmAudioNote> RhythmAudioDetector::feed_block(const double* chunk,
                                                             std::size_t count,
                                                             double t_s,
                                                             bool run_review) {
    std::vector<RhythmAudioNote> emitted;
    if (!ready_ || !chunk || count != kRhythmHop) return emitted;

    constexpr std::size_t kRawCap = static_cast<std::size_t>((kRhythmHpssWinS + 1.0) * kRhythmSampleRate);
    for (std::size_t i = 0; i < count; ++i) raw_hist_.push_back(chunk[i]);
    total_raw_samples_ += count;
    while (raw_hist_.size() > kRawCap) raw_hist_.pop_front();

    const auto band_out = band_filter_.process(chunk, count);
    if (band_out.empty() || band_out[0].size() != kRhythmHop) return emitted;
    const auto& y = band_out[0];
    for (double v : y) signal_hist_.push_back(v);
    total_signal_samples_ += count;
    while (signal_hist_.size() > kRhythmWindowLen) signal_hist_.pop_front();

    const auto corr = correlator_.process(y.data(), y.size());
    if (corr.size() < 4) return emitted;

    const auto key_norm = newest_root_energy(signal_hist_, kRhythmWindowLen, kRhythmTemplateLen);
    const auto whoosh_norm = newest_root_energy(signal_hist_, kRhythmWindowLen, whoosh_tpl_.size());

    constexpr std::size_t kKeyLags = kRhythmWindowLen - kRhythmTemplateLen + 1;
    for (int k = 0; k < 3; ++k) {
        for (std::size_t i = 0; i < kRhythmHop; ++i) {
            key_ncc_hist_[k].push_back(corr[k][i] / key_norm[i]);
        }
        while (key_ncc_hist_[k].size() > kKeyLags) key_ncc_hist_[k].pop_front();
    }
    for (std::size_t i = 0; i < kRhythmHop; ++i) {
        whoosh_ncc_hist_.push_back(corr[3][i] / whoosh_norm[i]);
    }
    while (whoosh_ncc_hist_.size() > whoosh_lags_) whoosh_ncc_hist_.pop_front();

    if (total_signal_samples_ >= kRhythmWindowLen && whoosh_ncc_hist_.size() >= whoosh_lags_) {
        const double base_s =
            t_s + (static_cast<double>(kRhythmHop) - static_cast<double>(kRhythmWindowLen)) /
                      static_cast<double>(kRhythmSampleRate);

        // 1. Whoosh 检测
        std::size_t jw = 0;
        double vw = whoosh_ncc_hist_[0];
        for (std::size_t i = 1; i < whoosh_ncc_hist_.size(); ++i) {
            if (whoosh_ncc_hist_[i] > vw) {
                vw = whoosh_ncc_hist_[i];
                jw = i;
            }
        }
        const double t_whoosh = base_s + static_cast<double>(jw) / static_cast<double>(kRhythmSampleRate) + kRhythmWhooshPreS;
        const auto [pw, pt_whoosh] = prev_whoosh_;
        const double whoosh_dur_s = static_cast<double>(whoosh_tpl_.size()) / static_cast<double>(kRhythmSampleRate);
        if (pw >= kRhythmWhooshThr && vw <= pw) {
            if ((pt_whoosh - last_whoosh_s_) > kRhythmWhooshMinGapS &&
                (pt_whoosh - whoosh_peak_s_) > whoosh_dur_s) {
                if (last_whoosh_s_ > 0.0) {
                    const double period = pt_whoosh - last_whoosh_s_;
                    if (period >= 2.5 && period <= 6.5) {
                        bar_s_ = period * 0.5;
                    }
                }
                listen_start_ = pt_whoosh;
                last_whoosh_s_ = pt_whoosh;
                whooshes_.push_back(pt_whoosh);
            }
            whoosh_peak_s_ = pt_whoosh;
        }
        prev_whoosh_ = {vw, t_whoosh};

        // 2. A / W / D 三键检测 + KeyEvidence 池化
        static constexpr std::array<double, 3> kRawAccept = {kRhythmRawAcceptA, kRhythmRawAcceptW, kRhythmRawAcceptD};
        std::vector<double> lag_buf(kKeyLags);
        for (int k = 0; k < 3; ++k) {
            if (key_ncc_hist_[k].size() < kKeyLags) continue;
            for (std::size_t i = 0; i < kKeyLags; ++i) lag_buf[i] = key_ncc_hist_[k][i];
            evidence_.add(k, base_s + kRhythmPreS + KeyEvidence::key_time_offset(k), lag_buf.data(), lag_buf.size());

            std::size_t j = 0;
            double v = lag_buf[0];
            for (std::size_t i = 1; i < kKeyLags; ++i) {
                if (lag_buf[i] > v) {
                    v = lag_buf[i];
                    j = i;
                }
            }
            const double t_ref = base_s + static_cast<double>(j) / static_cast<double>(kRhythmSampleRate) + kRhythmPreS;
            const auto [pv, pt] = prev_key_[k];
            if (pv >= kRhythmRawFloor && v <= pv) {
                if (pv >= kRawAccept[k]) {
                    emit_note(pt, k, pv, false, emitted);
                } else if (hpss_enabled_) {
                    pending_.push_back({pt, k, pv, pt + kRhythmVerifyDelayS});
                }
            }
            prev_key_[k] = {v, t_ref};
        }
    }

    if (run_review) {
        auto rev = service_pending(t_s + static_cast<double>(kRhythmHop) / static_cast<double>(kRhythmSampleRate));
        emitted.insert(emitted.end(), rev.begin(), rev.end());
    }
    return emitted;
}

std::vector<RhythmAudioNote> RhythmAudioDetector::service_pending(double now_s) {
    std::vector<RhythmAudioNote> out;
    if (pending_.empty()) return out;
    std::vector<PendingWeak> ready_items;
    std::vector<PendingWeak> remaining;
    for (const auto& p : pending_) {
        if (now_s >= p.ready_s) ready_items.push_back(p);
        else remaining.push_back(p);
    }
    pending_ = std::move(remaining);

    static constexpr std::array<double, 3> kHpssThr = {kRhythmHpssThrA, kRhythmHpssThrW, kRhythmHpssThrD};
    for (const auto& item : ready_items) {
        const double sc = hpss_score_candidate(item.t_ref_s, item.key_idx, now_s);
        if (sc >= kHpssThr[item.key_idx]) {
            emit_note(item.t_ref_s, item.key_idx, sc, true, out);
        }
    }
    return out;
}

void RhythmAudioDetector::emit_note(double t_ref_s,
                                    int key_idx,
                                    double score,
                                    bool from_hpss,
                                    std::vector<RhythmAudioNote>& out) {
    const double t = t_ref_s + KeyEvidence::key_time_offset(key_idx);
    auto& recent = recent_note_t_[key_idx];
    for (double u : recent) {
        if (std::abs(t - u) < kRhythmNoteMinGapS) return;
    }
    recent.push_back(t);
    while (recent.size() > 8) recent.pop_front();
    RhythmAudioNote note{t, KeyEvidence::key_idx_to_pose(key_idx), score, from_hpss};
    notes_.push_back(note);
    out.push_back(note);
}

double RhythmAudioDetector::hpss_score_candidate(double t_ref_s, int key_idx, double now_s) const {
    const std::size_t need = static_cast<std::size_t>(kRhythmHpssWinS * kRhythmSampleRate);
    if (total_raw_samples_ < need || raw_hist_.size() < need || key_idx < 0 || key_idx >= 3) {
        return -9.0;
    }
    std::vector<double> seg48(need);
    const std::size_t start_off = raw_hist_.size() - need;
    for (std::size_t i = 0; i < need; ++i) seg48[i] = raw_hist_[start_off + i];

    const std::vector<double> seg22 = resample_48k_to_22k(seg48);
    const std::vector<double> perc = fir_filter_offline(hpss_percussive(seg22), ir22_);
    const auto& tpl = t22_[key_idx];
    if (perc.size() < tpl.size()) return -9.0;

    const double start_s = now_s - static_cast<double>(need) / static_cast<double>(kRhythmSampleRate);
    const int exp_idx = static_cast<int>(std::lround(((t_ref_s - kRhythmPreS) - start_s) * kRhythmHpssSampleRate));
    const int margin = static_cast<int>(0.012 * kRhythmHpssSampleRate);
    const int lo = std::max(0, exp_idx - margin);
    const int hi = std::min(static_cast<int>(perc.size() - tpl.size() + 1), exp_idx + margin + 1);
    if (hi <= lo) return -9.0;

    std::vector<double> sub(perc.begin() + lo, perc.begin() + (hi - 1) + static_cast<std::ptrdiff_t>(tpl.size()));
    const auto curve = ncc_valid(sub, tpl);
    if (curve.empty()) return -9.0;
    return *std::max_element(curve.begin(), curve.end());
}

std::vector<std::pair<double, double>> RhythmAudioDetector::detect_countdown_beeps(
    const std::vector<double>& audio48,
    double t0_s,
    double threshold) const {
    std::vector<std::pair<double, double>> out;
    if (!ready_ || countdown_tpl_.empty() || audio48.size() < countdown_tpl_.size()) return out;
    const auto band = fir_filter_offline(audio48, ir48_);
    const auto curve = ncc_valid(band, countdown_tpl_);
    const auto peaks = find_peaks_1d(curve, threshold, static_cast<std::size_t>(0.15 * kRhythmSampleRate));
    out.reserve(peaks.size());
    for (std::size_t p : peaks) {
        const double t = t0_s + static_cast<double>(p) / static_cast<double>(kRhythmSampleRate) + kRhythmWhooshPreS;
        out.emplace_back(t, curve[p]);
    }
    return out;
}

// SongCardCue（32 频带对数能量相关）

Result<bool> SongCardCue::load_from_resolver(const ResourceResolver& resolver) {
    const auto p = resolver.resolve_audio("rhythm/song_card.npy");
    if (!p.has_value()) {
        return Result<bool>::failure("缺少曲目卡声纹模板 audio/rhythm/song_card.npy");
    }
    return load_from_file(*p);
}

Result<bool> SongCardCue::load_from_file(const std::filesystem::path& path) {
    ready_ = false;
    auto r = load_npy_2d(path);
    if (!r.ok()) return Result<bool>::failure(r.error);
    if (r.value.cols != static_cast<std::size_t>(kSongCardCueBands) || r.value.rows < 2) {
        return Result<bool>::failure("song_card.npy 维度需为 (frames, 32)");
    }
    n_frames_ = r.value.rows;
    tpl_norm_ = std::move(r.value.data);
    for (std::size_t b = 0; b < static_cast<std::size_t>(kSongCardCueBands); ++b) {
        double mean = 0.0;
        for (std::size_t f = 0; f < n_frames_; ++f) mean += tpl_norm_[f * kSongCardCueBands + b];
        mean /= static_cast<double>(n_frames_);
        for (std::size_t f = 0; f < n_frames_; ++f) tpl_norm_[f * kSongCardCueBands + b] -= mean;
    }
    double norm2 = 0.0;
    for (double v : tpl_norm_) norm2 += v * v;
    const double norm = std::sqrt(norm2);
    if (norm <= 1e-9) return Result<bool>::failure("song_card.npy 模板平坦无效");
    for (double& v : tpl_norm_) v /= norm;

    window_.resize(kSongCardCueNfft);
    for (int i = 0; i < kSongCardCueNfft; ++i) {
        window_[static_cast<std::size_t>(i)] =
            0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kSongCardCueNfft - 1)));
    }

    const std::size_t n_bins = static_cast<std::size_t>(kSongCardCueNfft / 2 + 1);
    const double log_min = std::log(kSongCardCueFmin);
    const double log_max = std::log(kSongCardCueFmax);
    for (int b = 0; b < kSongCardCueBands; ++b) {
        band_bins_[static_cast<std::size_t>(b)].clear();
        const double f0 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b) / kSongCardCueBands);
        const double f1 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b + 1) / kSongCardCueBands);
        for (std::size_t k = 0; k < n_bins; ++k) {
            const double freq = static_cast<double>(k) * kRhythmSampleRate / static_cast<double>(kSongCardCueNfft);
            if (freq >= f0 && freq < f1) {
                band_bins_[static_cast<std::size_t>(b)].push_back(k);
            }
        }
        if (band_bins_[static_cast<std::size_t>(b)].empty()) {
            const double mid = std::sqrt(f0 * f1);
            const std::size_t best_k = static_cast<std::size_t>(
                std::clamp<long>(std::lround(mid * kSongCardCueNfft / kRhythmSampleRate),
                                 0, static_cast<long>(n_bins - 1)));
            band_bins_[static_cast<std::size_t>(b)].push_back(best_k);
        }
    }

    ready_ = true;
    reset();
    return Result<bool>::success(true);
}

void SongCardCue::reset() {
    samples_.assign(kSongCardCueNfft, 0.0);
    frames_.assign(n_frames_ * kSongCardCueBands, 0.0);
    head_ = 0;
    count_ = 0;
    next_pos_.reset();
    last_cue_s_ = -1e18;
}

std::optional<double> SongCardCue::feed(const double* samples,
                                        std::size_t count,
                                        double block_t_s,
                                        std::int64_t sample_pos,
                                        bool gap) {
    if (!ready_ || !samples || count == 0) return std::nullopt;
    if (gap || !next_pos_.has_value() || sample_pos != *next_pos_) {
        std::fill(samples_.begin(), samples_.end(), 0.0);
        head_ = 0;
        count_ = 0;
    }
    next_pos_ = sample_pos + static_cast<std::int64_t>(count);

    if (count >= static_cast<std::size_t>(kSongCardCueNfft)) {
        std::copy(samples + (count - kSongCardCueNfft), samples + count, samples_.begin());
    } else {
        std::move(samples_.begin() + static_cast<std::ptrdiff_t>(count), samples_.end(), samples_.begin());
        std::copy(samples, samples + count, samples_.end() - static_cast<std::ptrdiff_t>(count));
    }

    std::vector<double> windowed(kSongCardCueNfft);
    for (int i = 0; i < kSongCardCueNfft; ++i) {
        windowed[static_cast<std::size_t>(i)] = samples_[static_cast<std::size_t>(i)] * window_[static_cast<std::size_t>(i)];
    }
    const auto spec = rfft_vec(windowed.data(), kSongCardCueNfft, kSongCardCueNfft);
    for (int b = 0; b < kSongCardCueBands; ++b) {
        double pwr = 0.0;
        for (std::size_t k : band_bins_[static_cast<std::size_t>(b)]) {
            pwr += std::norm(spec[k]);
        }
        frames_[head_ * kSongCardCueBands + static_cast<std::size_t>(b)] =
            10.0 * std::log10(pwr + kSongCardCueFloor);
    }
    head_ = (head_ + 1) % n_frames_;
    count_ = std::min(count_ + 1, n_frames_);

    const double end_s = block_t_s + static_cast<double>(count) / static_cast<double>(kRhythmSampleRate);
    if (count_ < n_frames_ || (end_s - last_cue_s_) < kSongCardCueRefractoryS) {
        return std::nullopt;
    }

    std::vector<double> win(n_frames_ * kSongCardCueBands, 0.0);
    for (std::size_t f = 0; f < n_frames_; ++f) {
        const std::size_t src_f = (head_ + f) % n_frames_;
        std::copy_n(&frames_[src_f * kSongCardCueBands], kSongCardCueBands, &win[f * kSongCardCueBands]);
    }
    for (int b = 0; b < kSongCardCueBands; ++b) {
        double mean = 0.0;
        for (std::size_t f = 0; f < n_frames_; ++f) mean += win[f * kSongCardCueBands + static_cast<std::size_t>(b)];
        mean /= static_cast<double>(n_frames_);
        for (std::size_t f = 0; f < n_frames_; ++f) win[f * kSongCardCueBands + static_cast<std::size_t>(b)] -= mean;
    }
    double var = 0.0;
    double dot = 0.0;
    for (std::size_t i = 0; i < win.size(); ++i) {
        var += win[i] * win[i];
        dot += win[i] * tpl_norm_[i];
    }
    if (var < static_cast<double>(win.size()) * kSongCardCueMinStdDb * kSongCardCueMinStdDb) {
        return std::nullopt;
    }
    const double score = dot / std::sqrt(var);
    if (score < kSongCardCueThr) return std::nullopt;

    last_cue_s_ = end_s;
    return end_s - static_cast<double>(n_frames_ * count) / static_cast<double>(kRhythmSampleRate) + kSongCardCueLeadS;
}

// RhythmAudioHub（全局非独占旁路音频分流）

void RhythmAudioHub::set_consumer_enabled(bool enabled) {
    consumer_enabled_.store(enabled, std::memory_order_release);
    if (!enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        pending_.clear();
        ring_.clear();
    }
}

void RhythmAudioHub::set_stream_active(bool active, double now_s) {
    std::lock_guard<std::mutex> lk(mu_);
    stream_active_ = active;
    if (!active) {
        pending_.clear();
    } else {
        last_feed_s_ = now_s;
    }
}

void RhythmAudioHub::feed_pcm16(const std::int16_t* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!consumer_enabled_.load(std::memory_order_acquire) || !samples || count == 0 || sample_rate_hz <= 0) {
        return;
    }
    std::vector<double> buf(count);
    constexpr double kInv = 1.0 / 32768.0;
    for (std::size_t i = 0; i < count; ++i) {
        buf[i] = static_cast<double>(samples[i]) * kInv;
    }
    if (sample_rate_hz != kRhythmSampleRate) {
        const std::size_t out_n = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::lround(static_cast<double>(count) * kRhythmSampleRate / sample_rate_hz)));
        std::vector<double> resampled(out_n);
        const double step = static_cast<double>(count) / static_cast<double>(out_n);
        for (std::size_t i = 0; i < out_n; ++i) {
            const double pos = i * step;
            const std::size_t i0 = std::min(static_cast<std::size_t>(pos), count - 1);
            const std::size_t i1 = std::min(i0 + 1, count - 1);
            const double frac = pos - static_cast<double>(i0);
            resampled[i] = buf[i0] * (1.0 - frac) + buf[i1] * frac;
        }
        buf = std::move(resampled);
    }
    std::lock_guard<std::mutex> lk(mu_);
    push_48k_locked(buf.data(), buf.size(), now_s);
}

void RhythmAudioHub::feed_float(const float* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!consumer_enabled_.load(std::memory_order_acquire) || !samples || count == 0 || sample_rate_hz <= 0) {
        return;
    }
    std::vector<double> buf(count);
    for (std::size_t i = 0; i < count; ++i) buf[i] = static_cast<double>(samples[i]);
    if (sample_rate_hz != kRhythmSampleRate) {
        const std::size_t out_n = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::lround(static_cast<double>(count) * kRhythmSampleRate / sample_rate_hz)));
        std::vector<double> resampled(out_n);
        const double step = static_cast<double>(count) / static_cast<double>(out_n);
        for (std::size_t i = 0; i < out_n; ++i) {
            const double pos = i * step;
            const std::size_t i0 = std::min(static_cast<std::size_t>(pos), count - 1);
            const std::size_t i1 = std::min(i0 + 1, count - 1);
            const double frac = pos - static_cast<double>(i0);
            resampled[i] = buf[i0] * (1.0 - frac) + buf[i1] * frac;
        }
        buf = std::move(resampled);
    }
    std::lock_guard<std::mutex> lk(mu_);
    push_48k_locked(buf.data(), buf.size(), now_s);
}

void RhythmAudioHub::push_48k_locked(const double* samples, std::size_t count, double now_s) {
    const bool had_gap = (last_feed_s_ > -1e17 && (now_s - last_feed_s_) > 0.25);
    last_feed_s_ = now_s;
    const double batch_dur_s = static_cast<double>(count) / static_cast<double>(kRhythmSampleRate);
    const double batch_start_s = now_s - batch_dur_s;
    const std::size_t prev_pending = pending_.size();
    pending_.insert(pending_.end(), samples, samples + count);

    std::size_t consumed = 0;
    bool mark_gap = had_gap;
    while (pending_.size() - consumed >= kRhythmHop) {
        RhythmAudioBlock blk;
        const double offset_s = (static_cast<double>(consumed) - static_cast<double>(prev_pending)) /
                                static_cast<double>(kRhythmSampleRate);
        blk.t_s = batch_start_s + offset_s;
        blk.position = total_samples_;
        blk.gap = mark_gap;
        mark_gap = false;
        std::copy_n(pending_.data() + consumed, kRhythmHop, blk.samples.data());
        ring_.push_back(std::move(blk));
        while (ring_.size() > kMaxRingBlocks) ring_.pop_front();
        total_samples_ += static_cast<std::int64_t>(kRhythmHop);
        consumed += kRhythmHop;
    }
    if (consumed > 0) {
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
}

bool RhythmAudioHub::stream_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_active_;
}

bool RhythmAudioHub::has_audible_recent_audio(double now_s, double window_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!stream_active_ || ring_.empty()) return false;
    const double since = now_s - std::max(0.5, window_s);
    double max_peak = 0.0;
    for (const auto& blk : ring_) {
        if (blk.t_s + static_cast<double>(kRhythmHop) / kRhythmSampleRate < since) continue;
        for (double v : blk.samples) {
            const double av = std::abs(v);
            if (av > max_peak) max_peak = av;
        }
    }
    // 近期窗口内存在高于静音阈值的采样即判定有声；静音告警的最小采集时长由 is_silent_blocks 负责兜底。
    return max_peak >= kRhythmSilentPeak;
}

std::vector<RhythmAudioBlock> RhythmAudioHub::snapshot_since(double since_t_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RhythmAudioBlock> out;
    for (const auto& blk : ring_) {
        if (blk.t_s + static_cast<double>(kRhythmHop) / kRhythmSampleRate >= since_t_s) {
            out.push_back(blk);
        }
    }
    return out;
}

std::vector<RhythmAudioBlock> RhythmAudioHub::read_after(std::int64_t after_position) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RhythmAudioBlock> out;
    for (const auto& blk : ring_) {
        if (blk.position >= after_position) {
            out.push_back(blk);
        }
    }
    return out;
}

std::int64_t RhythmAudioHub::latest_position() const {
    std::lock_guard<std::mutex> lk(mu_);
    return total_samples_;
}

void RhythmAudioHub::reset_for_test() {
    std::lock_guard<std::mutex> lk(mu_);
    stream_active_ = false;
    last_feed_s_ = -1e18;
    total_samples_ = 0;
    pending_.clear();
    ring_.clear();
}

RhythmAudioHub& global_rhythm_audio_hub() noexcept {
    static RhythmAudioHub hub;
    return hub;
}

namespace {

// 嵌套 RhythmAudioScope 共享原子引用计数与互斥保护，防止内层作用域析构提前关闭分流或并发开关竞态。
std::mutex g_rhythm_scope_mu;
std::atomic<int> g_rhythm_scope_refs{0};

} // namespace

RhythmAudioScope::RhythmAudioScope(bool enable) : active_(enable) {
    if (active_) {
        std::lock_guard<std::mutex> lk(g_rhythm_scope_mu);
        if (g_rhythm_scope_refs.fetch_add(1, std::memory_order_acq_rel) == 0) {
            global_rhythm_audio_hub().set_consumer_enabled(true);
        }
    }
}

RhythmAudioScope::~RhythmAudioScope() {
    if (active_) {
        std::lock_guard<std::mutex> lk(g_rhythm_scope_mu);
        if (g_rhythm_scope_refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            global_rhythm_audio_hub().set_consumer_enabled(false);
        }
    }
}

} // namespace petit
