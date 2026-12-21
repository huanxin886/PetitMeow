#include "petit/rhythm_audio.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>

namespace petit {

namespace {

constexpr int kBeatSubdivisions = 4;  // 16th-note subdivisions per beat
constexpr std::size_t kBarReferenceMin = 3;
constexpr std::size_t kBarReferenceLast = 5;

std::pair<double, std::vector<double>> join_audio_blocks(const std::vector<RhythmAudioBlock>& blocks) {
    if (blocks.empty()) {
        return {0.0, {}};
    }
    const auto& first = blocks.front();
    const auto& last = blocks.back();
    const std::int64_t span = (last.position - first.position) + static_cast<std::int64_t>(kRhythmHop);
    if (span <= 0 || span > static_cast<std::int64_t>(kRhythmSampleRate) * 30) {
        return {first.t_s, {}};
    }
    std::vector<double> out(static_cast<std::size_t>(span), 0.0);
    for (const auto& b : blocks) {
        const std::int64_t at = b.position - first.position;
        if (at < 0 || at + static_cast<std::int64_t>(kRhythmHop) > span) continue;
        std::copy(b.samples.begin(), b.samples.end(), out.begin() + static_cast<std::ptrdiff_t>(at));
    }
    return {first.t_s, std::move(out)};
}

bool is_silent_blocks(const std::vector<RhythmAudioBlock>& blocks) {
    if (static_cast<double>(blocks.size() * kRhythmHop) <
        kRhythmSilentCheckMinS * static_cast<double>(kRhythmSampleRate)) {
        return false;
    }
    for (const auto& b : blocks) {
        for (double s : b.samples) {
            if (std::abs(s) >= kRhythmSilentPeak) {
                return false;
            }
        }
    }
    return true;
}

double tempo_weight_for_bars(double bars_elapsed) {
    const double s = std::clamp(bars_elapsed / kRhythmTempoWeightDecayBars, 0.0, 1.0);
    return kRhythmTempoWeightMin +
           (kRhythmTempoWeightStart - kRhythmTempoWeightMin) * (1.0 - s * s * s);
}

}  // namespace

std::optional<std::pair<double, int>> count_in_start(
    const std::vector<std::pair<double, double>>& beeps,
    const std::vector<double>& counts,
    double beat_s,
    double near_s) {
    if (beeps.empty() || counts.empty() || beat_s <= 0.0) {
        return std::nullopt;
    }
    struct Best {
        int count = 0;
        double score_sum = 0.0;
        double neg_dist = -1e18;
        double fitted = 0.0;
        bool valid = false;
    };
    Best best{};

    for (const auto& [t, _s] : beeps) {
        for (double c0 : counts) {
            const double start = t - kRhythmCountInLagS - c0 * beat_s;
            const double diff = start - near_s;
            if (diff < -kRhythmBannerWhooshEarlyS || diff > kRhythmBannerWhooshLateS) {
                continue;
            }
            std::vector<std::pair<double, double>> fits;
            for (double c : counts) {
                const double expect = start + c * beat_s + kRhythmCountInLagS;
                double best_err = kRhythmCountInTolS + 1.0;
                double best_u = 0.0;
                double best_sc = 0.0;
                bool found = false;
                for (const auto& [u, sc] : beeps) {
                    const double err = std::abs(u - expect);
                    if (err <= kRhythmCountInTolS && (!found || err < best_err)) {
                        best_err = err;
                        best_u = u;
                        best_sc = sc;
                        found = true;
                    }
                }
                if (found) {
                    fits.emplace_back(best_u - kRhythmCountInLagS - c * beat_s, best_sc);
                }
            }
            if (static_cast<int>(fits.size()) < kRhythmCountInMinBeeps) {
                continue;
            }
            double sum_x = 0.0;
            double sum_s = 0.0;
            for (const auto& [x, sc] : fits) {
                sum_x += x;
                sum_s += sc;
            }
            const double fitted = sum_x / static_cast<double>(fits.size());
            const double rounded_s = std::round(sum_s * 1e6) / 1e6;
            const double neg_dist = -std::abs(fitted - near_s);
            const int cnt = static_cast<int>(fits.size());
            const bool better =
                !best.valid ||
                cnt > best.count ||
                (cnt == best.count && rounded_s > best.score_sum) ||
                (cnt == best.count && rounded_s == best.score_sum && neg_dist > best.neg_dist);
            if (better) {
                best = Best{cnt, rounded_s, neg_dist, fitted, true};
            }
        }
    }
    if (!best.valid) {
        return std::nullopt;
    }
    return std::make_pair(best.fitted, best.count);
}

std::optional<std::pair<double, double>> beat_from_countdown_beeps(
    const std::vector<std::pair<double, double>>& beeps) {
    if (beeps.size() < 3) {
        return std::nullopt;
    }
    // 找最近的一组连续 3 个等间距倒计时蜂鸣（步长在 [0.25s, 0.95s]，两间距差 <= 0.06s）。
    for (std::size_t i = beeps.size(); i >= 3; --i) {
        const double t0 = beeps[i - 3].first;
        const double t1 = beeps[i - 2].first;
        const double t2 = beeps[i - 1].first;
        const double d1 = t1 - t0;
        const double d2 = t2 - t1;
        if (d1 >= 0.25 && d1 <= 0.95 && d2 >= 0.25 && d2 <= 0.95 && std::abs(d1 - d2) <= 0.06) {
            const double beat = 0.5 * (d1 + d2);
            const double beat_zero = t0 - kRhythmCountInLagS;
            return std::make_pair(beat_zero, beat);
        }
    }
    return std::nullopt;
}

RhythmAudioNote snap_note_to_beat(const RhythmAudioNote& note,
                                  double beat_zero_s,
                                  double beat_period_s) {
    if (beat_period_s <= 0.0) {
        return note;
    }
    const double step = beat_period_s / static_cast<double>(kBeatSubdivisions);
    const double idx = std::round((note.t_s - beat_zero_s) / step);
    RhythmAudioNote out = note;
    out.t_s = beat_zero_s + idx * step;
    return out;
}

RhythmAudioNote snap_note_to_grid(const RhythmAudioNote& note,
                                  double bar_start_s,
                                  double bar_s) {
    if (bar_s <= 0.0) {
        return note;
    }
    const double step = bar_s / 16.0;
    const double downbeat = bar_start_s + bar_s / 4.0;
    const double idx = std::round((note.t_s - downbeat) / step);
    RhythmAudioNote out = note;
    out.t_s = downbeat + idx * step;
    return out;
}

std::pair<double, bool> sanitize_rhythm_bar_duration(double bar_dur_s,
                                                     const std::vector<double>& measured_bars_s,
                                                     std::optional<double> reference_bar_s) {
    std::optional<double> ref;
    if (reference_bar_s.has_value() && *reference_bar_s > 0.0) {
        ref = *reference_bar_s;
    } else if (measured_bars_s.size() >= kBarReferenceMin) {
        const std::size_t n = std::min(measured_bars_s.size(), kBarReferenceLast);
        std::vector<double> recent(measured_bars_s.end() - static_cast<std::ptrdiff_t>(n),
                                   measured_bars_s.end());
        std::sort(recent.begin(), recent.end());
        ref = recent[recent.size() / 2];
    }
    if (ref.has_value() && (bar_dur_s < 0.70 * *ref || bar_dur_s > 1.40 * *ref)) {
        return {*ref, true};
    }
    return {bar_dur_s, false};
}

// ============================================================================
// RhythmAudioRuntime
// ============================================================================

Result<bool> RhythmAudioRuntime::init_from_resolver(const ResourceResolver& resolver,
                                                    RhythmAudioHub* hub) {
    hub_ = hub;
    auto det = detector_.load_from_resolver(resolver);
    if (!det.ok()) {
        return det;
    }
    auto lib = RhythmChartLibrary::load_from_resolver(resolver);
    if (lib.ok() && !lib.value.charts.empty()) {
        library_ = std::move(lib.value);
        tracker_ = std::make_unique<RhythmChartTracker>(library_);
    } else {
        library_ = RhythmChartLibrary{};
        tracker_.reset();
    }
    (void)card_cue_.load_from_resolver(resolver);
    cue_cursor_pos_ = (hub_ != nullptr) ? hub_->latest_position() : -1;
    return Result<bool>{true, {}};
}

Result<bool> RhythmAudioRuntime::init_from_dir(const std::filesystem::path& audio_dir,
                                               RhythmAudioHub* hub) {
    hub_ = hub;
    auto det = detector_.load_from_dir(audio_dir);
    if (!det.ok()) {
        return det;
    }
    auto lib = RhythmChartLibrary::load_file(audio_dir / "charts.json");
    if (lib.ok() && !lib.value.charts.empty()) {
        library_ = std::move(lib.value);
        tracker_ = std::make_unique<RhythmChartTracker>(library_);
    } else {
        library_ = RhythmChartLibrary{};
        tracker_.reset();
    }
    (void)card_cue_.load_from_file(audio_dir / "song_card.npy");
    cue_cursor_pos_ = (hub_ != nullptr) ? hub_->latest_position() : -1;
    return Result<bool>{true, {}};
}

bool RhythmAudioRuntime::available() const noexcept {
    return hub_ != nullptr && hub_->stream_active() && detector_.ready();
}

std::optional<double> RhythmAudioRuntime::song_card_cue() {
    if (!card_cue_.ready() || !available()) {
        return std::nullopt;
    }
    const auto blocks = hub_->read_after(cue_cursor_pos_);
    std::optional<double> found;
    for (const auto& b : blocks) {
        cue_cursor_pos_ = b.position;
        if (auto t = card_cue_.feed(b.samples.data(), b.samples.size(), b.t_s, b.position, b.gap)) {
            found = *t;
        }
    }
    return found;
}

double RhythmAudioRuntime::preroll_since(double now_s) const {
    double since = now_s - kRhythmPrerollS;
    if (initial_phase_ == RhythmBanner::Play && initial_ts_.has_value()) {
        const double shown = *initial_ts_ - kRhythmBannerLagS;
        const double play_since =
            shown - kRhythmPlayWhooshMaxBarS -
            static_cast<double>(kRhythmWindowLen) / static_cast<double>(kRhythmSampleRate);
        since = std::min(since, play_since);
    }
    return since;
}

void RhythmAudioRuntime::feed_block_with_gap_fill(const RhythmAudioBlock& block) {
    static const std::array<double, kRhythmHop> kSilence{};
    static const std::int64_t kFillBlocks = static_cast<std::int64_t>(
        std::ceil(kRhythmHpssWinS * static_cast<double>(kRhythmSampleRate) /
                  static_cast<double>(kRhythmHop)));

    if (next_position_.has_value() && block.position > *next_position_) {
        const std::int64_t lost = std::min<std::int64_t>(
            (block.position - *next_position_) / static_cast<std::int64_t>(kRhythmHop),
            kFillBlocks);
        for (std::int64_t k = lost; k > 0; --k) {
            const double ts = block.t_s -
                              static_cast<double>(k * static_cast<std::int64_t>(kRhythmHop)) /
                                  static_cast<double>(kRhythmSampleRate);
            (void)detector_.feed_block(kSilence.data(), kSilence.size(), ts, /*run_review=*/false);
        }
    }
    (void)detector_.feed_block(block.samples.data(), block.samples.size(), block.t_s, /*run_review=*/false);
    next_position_ = block.position + static_cast<std::int64_t>(kRhythmHop);
    const double block_end_s =
        block.t_s + static_cast<double>(kRhythmHop) / static_cast<double>(kRhythmSampleRate);
    (void)detector_.service_pending(block_end_s);
}

bool RhythmAudioRuntime::begin_session(double now_s,
                                       std::optional<double> initial_ts_s,
                                       RhythmBanner initial_phase,
                                       const std::optional<SongCard>& song) {
    if (!available()) {
        session_error_ = "音频采集未激活";
        return false;
    }
    end_session();
    session_error_.clear();

    const auto count_blocks = hub_->snapshot_since(now_s - kRhythmCountdownWinS);
    if (is_silent_blocks(count_blocks)) {
        session_error_ = "开局前 6 秒没有录到游戏声音，游戏可能被静音";
        return false;
    }

    detector_.reset(kRhythmDefaultBarS);
    if (tracker_) {
        tracker_->reset();
    }
    beat_period_.reset();
    beat_zero_.reset();
    beats_per_bar_.reset();
    tempo_last_whoosh_.reset();
    tempo_intervals_ = 0;
    initial_ts_ = initial_ts_s;
    initial_phase_ = initial_phase;
    clock_offset_.reset();
    phase_origin_.reset();
    phase_source_.clear();
    banner_delay_.reset();
    count_in_.reset();
    count_in_beeps_.reset();
    opening_lag_s_ = 0.0;
    next_position_.reset();

    if (!count_blocks.empty()) {
        const auto [count_t, count_audio] = join_audio_blocks(count_blocks);
        if (!count_audio.empty()) {
            const auto beeps = detector_.detect_countdown_beeps(count_audio, count_t, kRhythmCountdownThr);
            if (auto found = beat_from_countdown_beeps(beeps)) {
                beat_zero_ = found->first;
                beat_period_ = found->second;
                if (tracker_) {
                    tracker_->note_countdown(found->second);
                    beats_per_bar_ = tracker_->countdown_counts(found->second);
                }
            }
        }
    }

    if (song.has_value() && tracker_) {
        const bool from_start = song->opening && initial_ts_s.has_value() &&
                                (*initial_ts_s - song->seen_at_s) >= 0.0 &&
                                (*initial_ts_s - song->seen_at_s) <= kSongStartS;
        const bool known = tracker_->know(song->numbers, from_start);
        const auto bar = tracker_->tempo();
        if (known && from_start && bar.has_value() && *bar > 0.0 &&
            initial_phase == RhythmBanner::Listen) {
            const auto known_list = tracker_->known_charts();
            if (!known_list.empty()) {
                const std::string& song_name = known_list.front()->song;
                std::vector<const RhythmChart*> same_song;
                for (const auto& c : library_.charts) {
                    if (c.song == song_name) {
                        same_song.push_back(&c);
                    }
                }
                const auto counts = count_in_beats(same_song);
                if (!counts.empty()) {
                    count_in_ = std::make_pair(counts, *bar / 4.0);
                    opening_lag_s_ = opening_banner_beat(counts) * (*bar / 4.0);
                }
            }
        }
    }

    active_ = true;
    const auto preroll = hub_->snapshot_since(preroll_since(now_s));
    session_cursor_pos_ = -1;
    for (const auto& b : preroll) {
        feed_block_with_gap_fill(b);
        session_cursor_pos_ = b.position;
    }
    if (session_cursor_pos_ < 0) {
        session_cursor_pos_ = hub_->latest_position();
    }
    return true;
}

void RhythmAudioRuntime::end_session() {
    active_ = false;
    next_position_.reset();
}

void RhythmAudioRuntime::drain() {
    if (!active_ || hub_ == nullptr) {
        return;
    }
    const auto blocks = hub_->read_after(session_cursor_pos_);
    for (const auto& b : blocks) {
        feed_block_with_gap_fill(b);
        session_cursor_pos_ = b.position;
    }
}

std::vector<double> RhythmAudioRuntime::valid_whooshes(double bar_s) const {
    std::vector<double> out;
    const auto& notes = detector_.notes();
    for (double w : detector_.whooshes()) {
        bool has_note = false;
        for (const auto& n : notes) {
            if (n.t_s >= w - 0.05 && n.t_s < w + bar_s - 0.02) {
                has_note = true;
                break;
            }
        }
        if (has_note) {
            out.push_back(w);
        }
    }
    return out;
}

std::optional<double> RhythmAudioRuntime::beat_bar() const {
    if (!beat_period_.has_value() || *beat_period_ <= 0.0) {
        return std::nullopt;
    }
    return *beat_period_ * static_cast<double>(beats_per_bar_.value_or(4));
}

std::optional<double> RhythmAudioRuntime::session_bar(std::optional<double> estimate) const {
    if (!tracker_) {
        return estimate;
    }
    if (auto t = tracker_->tempo(); t.has_value()) {
        return t;
    }
    if (estimate.has_value()) {
        if (auto snapped = tracker_->snap_tempo(*estimate); snapped.has_value()) {
            return snapped;
        }
    }
    return estimate;
}

double RhythmAudioRuntime::listen_start(double t_s, double bar_s) const {
    if (!phase_origin_.has_value() || bar_s <= 0.0) {
        return t_s;
    }
    const double k = std::round((t_s - *phase_origin_) / (2.0 * bar_s));
    return *phase_origin_ + 2.0 * bar_s * k;
}

std::optional<double> RhythmAudioRuntime::update_tempo(const std::vector<double>& valid) {
    if (valid.empty()) {
        return beat_bar();
    }
    if (!tempo_last_whoosh_.has_value()) {
        tempo_last_whoosh_ = valid.front();
    }
    const double last = *tempo_last_whoosh_;
    std::size_t first_new = valid.size();
    for (std::size_t i = 0; i < valid.size(); ++i) {
        if (valid[i] > last + 1e-6) {
            first_new = i;
            break;
        }
    }
    if (first_new >= valid.size()) {
        return beat_bar();
    }
    for (std::size_t i = first_new; i < valid.size(); ++i) {
        const double w = valid[i];
        const double prev_w = (i > 0) ? valid[i - 1] : last;
        const double gap = w - prev_w;
        if (gap < kRhythmWhooshTempoMinGapS) {
            tempo_last_whoosh_ = w;
            continue;
        }
        const double bar_hint = beat_bar().value_or(detector_.bar_s() > 0.0 ? detector_.bar_s() : 0.0);
        const int n = (bar_hint > 0.0) ? std::max(1, static_cast<int>(std::llround(gap / (2.0 * bar_hint)))) : 1;
        if (n > 8 || gap > kRhythmWhooshTempoMaxGapS * static_cast<double>(n)) {
            tempo_last_whoosh_ = w;
            continue;
        }
        const double two_bar = gap / static_cast<double>(n);
        if (!beats_per_bar_.has_value()) {
            if (beat_period_.has_value() && *beat_period_ > 0.0) {
                const int beats = static_cast<int>(std::llround((two_bar / 2.0) / *beat_period_));
                beats_per_bar_ = std::clamp(beats, 1, 8);
            } else {
                beats_per_bar_ = 4;
            }
        }
        tempo_intervals_ += n;
        const double bars = 2.0 * static_cast<double>(tempo_intervals_);
        const double obs_beat = two_bar / (2.0 * static_cast<double>(*beats_per_bar_));
        if (!beat_period_.has_value() || *beat_period_ <= 0.0) {
            beat_period_ = obs_beat;
        } else {
            const double weight = tempo_weight_for_bars(bars);
            beat_period_ = *beat_period_ + weight * (obs_beat - *beat_period_);
        }
        tempo_last_whoosh_ = w;
    }
    return beat_bar();
}

void RhythmAudioRuntime::refresh_beat(double bar_s, std::optional<double> start_s) {
    const auto valid = valid_whooshes(bar_s);
    (void)update_tempo(valid);
    if (!beat_period_.has_value() || valid.empty()) {
        return;
    }
    if (start_s.has_value()) {
        double best_w = valid.front();
        double best_d = std::abs(best_w - *start_s);
        for (double w : valid) {
            const double d = std::abs(w - *start_s);
            if (d < best_d) {
                best_d = d;
                best_w = w;
            }
        }
        beat_zero_ = best_w;
    } else {
        beat_zero_ = valid.back();
    }
}

std::optional<std::pair<double, int>> RhythmAudioRuntime::detect_count_in_start(double shown_s) const {
    if (!count_in_.has_value() || hub_ == nullptr) {
        return std::nullopt;
    }
    const auto& [counts, beat_s] = *count_in_;
    if (counts.empty() || beat_s <= 0.0) {
        return std::nullopt;
    }
    const double min_c = *std::min_element(counts.begin(), counts.end());
    const double since = shown_s + (min_c - 1.0) * beat_s - kRhythmBannerWhooshEarlyS;
    const auto blocks = hub_->snapshot_since(since);
    if (blocks.empty()) {
        return std::nullopt;
    }
    const auto [t0, audio] = join_audio_blocks(blocks);
    if (audio.empty()) {
        return std::nullopt;
    }
    const auto beeps = detector_.detect_countdown_beeps(audio, t0, kRhythmCountInThr);
    return count_in_start(beeps, counts, beat_s, shown_s);
}

void RhythmAudioRuntime::start_phase(double origin_s,
                                     std::string source,
                                     std::optional<double> play_start_s) {
    clock_offset_ = 0.0;
    phase_origin_ = origin_s;
    phase_source_ = std::move(source);
    if ((phase_source_ == "whoosh" || phase_source_ == "countdown") && initial_ts_.has_value()) {
        banner_delay_ = *initial_ts_ - origin_s;
    }
    if (tracker_) {
        if (phase_source_ == "whoosh" || phase_source_ == "countdown") {
            tracker_->begin(origin_s, /*play=*/false, /*approximate=*/false);
        } else if (play_start_s.has_value()) {
            tracker_->begin(*play_start_s, /*play=*/true, /*approximate=*/true);
        } else {
            tracker_->begin(origin_s, /*play=*/false, /*approximate=*/true);
        }
    }
}

bool RhythmAudioRuntime::start_clock(double now_s,
                                     const std::vector<double>& valid,
                                     double bar_s) {
    if (!initial_ts_.has_value()) {
        if (valid.empty()) {
            return false;
        }
        start_phase(valid.front(), "whoosh");
        return true;
    }
    const double shown = *initial_ts_ - kRhythmBannerLagS - opening_lag_s_;
    const bool is_play = (initial_phase_ == RhythmBanner::Play);
    const std::optional<double> tempo = (tracker_ && is_play) ? tracker_->tempo() : std::nullopt;

    std::vector<double> near;
    for (double w : detector_.whooshes()) {
        if (tempo.has_value() && *tempo > 0.0) {
            const double d = w - (shown - *tempo);
            if (d >= -kRhythmBannerWhooshEarlyS && d <= kRhythmBannerWhooshLateS) {
                near.push_back(w);
            }
        } else if (is_play) {
            const double d = shown - w;
            if (d >= kRhythmPlayWhooshMinBarS && d <= kRhythmPlayWhooshMaxBarS) {
                near.push_back(w);
            }
        } else {
            const double d = w - shown;
            if (d >= -kRhythmBannerWhooshEarlyS && d <= kRhythmBannerWhooshLateS) {
                near.push_back(w);
            }
        }
    }
    if (!near.empty()) {
        start_phase(near.back(), "whoosh");
        return true;
    }
    if (now_s < shown + kRhythmBannerStartWaitS) {
        return false;
    }
    if (is_play) {
        start_phase(shown - bar_s, "banner", shown);
        return true;
    }
    if (auto counted = detect_count_in_start(shown)) {
        count_in_beeps_ = counted->second;
        start_phase(counted->first, "countdown");
    } else {
        start_phase(shown, "banner");
    }
    return true;
}

RhythmAudioPhase RhythmAudioRuntime::banner_phase(double now_s) {
    if (!active_ || !available()) {
        return RhythmAudioPhase::None;
    }
    drain();

    const double base_hint = beat_bar().value_or(detector_.bar_s() > 0.0 ? detector_.bar_s() : kRhythmDefaultBarS);
    const double hint = session_bar(base_hint).value_or(base_hint);
    const auto valid = valid_whooshes(hint);
    auto bar_opt = update_tempo(valid);
    double bar = bar_opt.value_or(detector_.bar_s() > 0.0 ? detector_.bar_s() : kRhythmDefaultBarS);
    bar = session_bar(bar).value_or(bar);

    if (!clock_offset_.has_value() && !start_clock(now_s, valid, bar)) {
        return RhythmAudioPhase::None;
    }
    const double offset = clock_offset_.value_or(0.0);

    std::optional<std::pair<double, double>> locked;
    std::optional<std::pair<double, double>> grid;
    if (tracker_) {
        bar = session_bar(bar).value_or(bar);
        locked = tracker_->fitted_grid();
        grid = locked.has_value() ? locked : tracker_->clock(detector_.whooshes(), detector_.notes());
    }

    double base = now_s;
    if (grid.has_value()) {
        phase_origin_ = grid->first;
        bar = grid->second;
        base = *phase_origin_ + offset;
        if (tracker_ && locked.has_value()) {
            if (auto end_s = tracker_->song_end(); end_s.has_value() && now_s - offset > *end_s + kRhythmSongEndGraceS) {
                return RhythmAudioPhase::End;
            }
        }
    } else {
        base = phase_origin_.value_or(now_s);
        if (!valid.empty()) {
            const double anchor = valid.back() + offset;
            const double k = std::round((anchor - base) / (2.0 * bar));
            const double predicted = base + 2.0 * k * bar;
            if (std::abs(anchor - predicted) <= kRhythmPhaseAnchorTolS) {
                phase_origin_ = anchor;
                base = anchor;
            }
        }
        if (now_s < base - 0.05) {
            return RhythmAudioPhase::None;
        }
    }

    if (bar <= 0.0) {
        return RhythmAudioPhase::None;
    }
    int index = static_cast<int>(std::floor((now_s - base) / bar));
    if (initial_phase_ == RhythmBanner::Play) {
        if (index < -1) {
            index = -1;
        }
    } else if (index < 0) {
        index = 0;
    }
    const RhythmAudioPhase phase =
        (index % 2 == 0) ? RhythmAudioPhase::Listen : RhythmAudioPhase::Play;

    if (locked.has_value()) {
        if (tracker_ && tracker_->unheard_rounds() >= kRhythmLockedUnheardRounds) {
            return RhythmAudioPhase::None;
        }
        return phase;
    }
    if (tracker_ && initial_ts_.has_value() && (now_s - *initial_ts_) < kRhythmStartSilenceGraceS) {
        return phase;
    }

    std::optional<double> last_t = phase_origin_;
    for (const auto& n : detector_.notes()) {
        if (!last_t.has_value() || n.t_s > *last_t) {
            last_t = n.t_s;
        }
    }
    if (last_t.has_value() && now_s - offset > *last_t + kRhythmPhaseEndSilenceBars * bar + 0.1) {
        return RhythmAudioPhase::None;
    }
    return phase;
}

std::optional<RoundPlan> RhythmAudioRuntime::chart_round(double start_s, double bar_s) {
    if (!tracker_ || !clock_offset_.has_value()) {
        return std::nullopt;
    }
    drain();
    const double hint = beat_bar().value_or(detector_.bar_s() > 0.0 ? detector_.bar_s() : bar_s);
    const double eff_bar = session_bar(hint).value_or(hint);
    const double listen = listen_start(start_s - *clock_offset_, eff_bar);
    return tracker_->evaluate(listen, eff_bar, detector_.evidence(), detector_.notes(), detector_.whooshes());
}

RoundPlan RhythmAudioRuntime::chart_keys(const RoundPlan& plan) {
    if (!tracker_) {
        return plan;
    }
    drain();
    return tracker_->keys(plan, detector_.evidence());
}

std::vector<RhythmAudioNote> RhythmAudioRuntime::notes_for_window(double start_s, double bar_s) {
    drain();
    refresh_beat(bar_s, start_s);
    std::map<int, RhythmAudioNote> best;
    for (const auto& n : detector_.notes()) {
        if (n.t_s < start_s - 0.10 || n.t_s >= start_s + bar_s - 0.02) {
            continue;
        }
        RhythmAudioNote snapped;
        int idx = 0;
        if (beat_period_.has_value() && beat_zero_.has_value()) {
            snapped = snap_note_to_beat(n, *beat_zero_, *beat_period_);
            const double step = *beat_period_ / static_cast<double>(kBeatSubdivisions);
            idx = static_cast<int>(std::llround((snapped.t_s - *beat_zero_) / step));
        } else {
            snapped = snap_note_to_grid(n, start_s, bar_s);
            const double step = bar_s / 16.0;
            const double downbeat = start_s + bar_s / 4.0;
            idx = static_cast<int>(std::llround((snapped.t_s - downbeat) / step));
        }
        if (snapped.t_s < start_s || snapped.t_s >= start_s + bar_s) {
            continue;
        }
        auto it = best.find(idx);
        if (it == best.end() || snapped.score > it->second.score) {
            best[idx] = snapped;
        }
    }
    std::vector<RhythmAudioNote> out;
    out.reserve(best.size());
    for (auto& [_, n] : best) {
        out.push_back(n);
    }
    return out;
}

std::vector<RhythmAudioNote> RhythmAudioRuntime::notes_for_session(double start_s, double bar_s) {
    if (!clock_offset_.has_value()) {
        return {};
    }
    drain();
    const auto valid = valid_whooshes(bar_s);
    auto audio_bar = update_tempo(valid);
    if (!audio_bar.has_value()) {
        audio_bar = beat_bar().value_or(detector_.bar_s() > 0.0 ? detector_.bar_s() : bar_s);
    }
    const double eff_bar = session_bar(*audio_bar).value_or(*audio_bar);
    const double start_audio = listen_start(start_s - *clock_offset_, eff_bar);
    return notes_for_window(start_audio, eff_bar);
}

std::optional<double> RhythmAudioRuntime::bar_period() const {
    return session_bar(beat_bar());
}

std::optional<double> RhythmAudioRuntime::last_note_at() const {
    const auto& notes = detector_.notes();
    if (notes.empty()) {
        return std::nullopt;
    }
    const std::size_t start = (notes.size() > 8) ? (notes.size() - 8) : 0;
    double best = notes[start].t_s;
    for (std::size_t i = start + 1; i < notes.size(); ++i) {
        best = std::max(best, notes[i].t_s);
    }
    return best + clock_offset_.value_or(0.0);
}

std::optional<ChartRejection> RhythmAudioRuntime::chart_rejection() const {
    return tracker_ ? tracker_->last_rejection() : std::nullopt;
}

bool RhythmAudioRuntime::has_known_charts() const {
    return tracker_ && !tracker_->known_charts().empty();
}

}  // namespace petit
