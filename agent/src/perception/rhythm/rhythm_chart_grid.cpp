#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <set>
#include <utility>
#include <vector>

namespace petit {

using namespace rhythm_detail;

RhythmChartTracker::RhythmChartTracker(RhythmChartLibrary library,
                                       RhythmChartTrackerConfig config)
    : library_(std::move(library)), config_(config) {
    if (config_.whoosh_bars != 1 && config_.whoosh_bars != 2) {
        config_.whoosh_bars = 2;
    }
    presence_.resize(library_.charts.size());
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        const auto& chart = library_.charts[ci];
        presence_[ci].resize(chart.rounds.size());
        for (std::size_t r = 0; r < chart.rounds.size(); ++r) {
            presence_[ci][r].fill(false);
            for (const auto& n : chart.rounds[r].notes) {
                const int col = static_cast<int>(std::lround(n.slot * 2.0));
                if (col >= 0 && col < kRhythmColumns) {
                    presence_[ci][r][static_cast<std::size_t>(col)] = true;
                }
            }
        }
    }

    // 速度分组（0.1% 内视为同一速度组）
    std::vector<double> bars;
    for (const auto& c : library_.charts) bars.push_back(c.bar_s);
    std::sort(bars.begin(), bars.end());
    std::vector<std::vector<double>> groups;
    for (double b : bars) {
        if (!groups.empty() && (b / groups.back().front() - 1.0) <= kTempoGroupTol) {
            groups.back().push_back(b);
        } else {
            groups.push_back({b});
        }
    }
    group_bar_.clear();
    for (const auto& g : groups) {
        double sum = 0.0;
        for (double b : g) sum += b;
        group_bar_.push_back(sum / static_cast<double>(g.size()));
    }
    group_of_.resize(library_.charts.size(), 0);
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        int best_g = 0;
        double best_d = 1e18;
        for (std::size_t g = 0; g < group_bar_.size(); ++g) {
            const double d = std::abs(group_bar_[g] - library_.charts[ci].bar_s);
            if (d < best_d) {
                best_d = d;
                best_g = static_cast<int>(g);
            }
        }
        group_of_[ci] = best_g;
    }
    reset();
}

void RhythmChartTracker::reset() {
    anchor_s_.reset();
    anchor_bars_ = 0.0;
    approx_ = false;
    scored_on_.clear();
    prior_.resize(library_.charts.size());
    alive_.resize(library_.charts.size());
    round_scores_.assign(library_.charts.size(), {});
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        prior_[ci].assign(library_.charts[ci].rounds.size(), 0.0);
        alive_[ci].assign(library_.charts[ci].rounds.size(), true);
    }
    fit_points_.clear();
    fit_.reset();
    locked_.reset();
    countdown_group_.reset();
    known_indices_.clear();
    known_misfits_ = 0;
    misfit_round_.reset();
    heard_rounds_.clear();
    rejection_.reset();
}

void RhythmChartTracker::begin(double listen_s,
                               bool started_in_play,
                               bool approximate,
                               bool listened) {
    if (anchor_s_.has_value()) return;
    anchor_s_ = listen_s;
    anchor_bars_ = started_in_play ? (listened ? -1.0 : 1.0) : 0.0;
    approx_ = approximate;
    if (started_in_play && !listened) {
        for (auto& pr : prior_) {
            if (pr.size() > 1) {
                std::rotate(pr.rbegin(), pr.rbegin() + 1, pr.rend());
            }
        }
    }
}

void RhythmChartTracker::note_countdown(std::optional<double> period_s) {
    if (anchor_s_.has_value()) return;
    std::set<int> fitting;
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        std::fill(prior_[ci].begin(), prior_[ci].end(), 0.0);
        if (!prior_[ci].empty()) prior_[ci][0] += kSongStartPrior;
        if (period_s.has_value() && *period_s > 0.0) {
            const double b = library_.charts[ci].bar_s;
            const bool fit4 = std::abs(4.0 * (*period_s) / b - 1.0) <= kCountdownTempoTol;
            const bool fit8 = std::abs(8.0 * (*period_s) / b - 1.0) <= kCountdownTempoTol;
            if (fit4 || fit8) {
                fitting.insert(group_of_[ci]);
            } else {
                for (double& v : prior_[ci]) v += kTempoMismatchPrior;
            }
        }
    }
    countdown_group_ = (fitting.size() == 1) ? std::optional<int>(*fitting.begin()) : std::nullopt;
}

bool RhythmChartTracker::know(const std::vector<int>& chart_numbers, bool from_start) {
    std::set<int> wanted(chart_numbers.begin(), chart_numbers.end());
    std::vector<int> indices;
    std::set<int> groups;
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        if (wanted.count(library_.charts[ci].number) > 0) {
            indices.push_back(static_cast<int>(ci));
            groups.insert(group_of_[ci]);
        }
    }
    if (indices.empty() || groups.size() != 1) return false;
    known_indices_ = std::move(indices);
    known_misfits_ = 0;
    misfit_round_.reset();
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        const bool is_known = std::find(known_indices_.begin(), known_indices_.end(), static_cast<int>(ci)) != known_indices_.end();
        if (!is_known) {
            std::fill(alive_[ci].begin(), alive_[ci].end(), false);
        } else if (from_start && !prior_[ci].empty()) {
            prior_[ci][0] = std::max(prior_[ci][0], kSongStartPrior);
        }
    }
    return true;
}

std::optional<std::pair<const RhythmChart*, int>> RhythmChartTracker::locked() const {
    if (!locked_.has_value()) return std::nullopt;
    return std::make_pair(&library_.charts[static_cast<std::size_t>(locked_->first)], locked_->second);
}

std::optional<std::pair<double, double>> RhythmChartTracker::clock(
    const std::vector<double>& whooshes,
    const std::vector<RhythmAudioNote>& detections) const {
    if (fit_.has_value()) return fit_;
    std::set<int> alive_groups;
    for (std::size_t ci = 0; ci < alive_.size(); ++ci) {
        bool any = false;
        for (bool a : alive_[ci]) {
            if (a) { any = true; break; }
        }
        if (any) alive_groups.insert(group_of_[ci]);
    }
    if (alive_groups.size() != 1) return std::nullopt;
    const int g = *alive_groups.begin();
    const auto tg = compute_grid(g, whooshes, detections);
    if (!tg.placed) return std::nullopt;
    return std::make_pair(tg.anchor_s, tg.bar_s);
}

RoundPlan RhythmChartTracker::keys(const RoundPlan& plan, const IRhythmEvidence& evidence) const {
    if (plan.notes.empty() || plan.bar_s <= 0.0) return plan;
    RoundPlan updated = plan;
    const double tol = kKeyWindowSlots * (plan.bar_s / 16.0);
    std::vector<std::array<double, 3>> note_scores;
    note_scores.reserve(updated.notes.size());
    for (auto& pn : updated.notes) {
        std::array<double, 3> sc{
            evidence.score(0, pn.t_s + config_.delta[0], tol),
            evidence.score(1, pn.t_s + config_.delta[1], tol),
            evidence.score(2, pn.t_s + config_.delta[2], tol),
        };
        pn.scores = sc;
        note_scores.push_back(sc);
    }
    std::string pattern;
    pattern.reserve(updated.notes.size());
    for (const auto& pn : updated.notes) pattern.push_back(pn.cls);
    const auto ka = assign_chart_keys(note_scores, pattern);
    bool conflict = false;
    for (std::size_t i = 0; i < updated.notes.size(); ++i) {
        auto& pn = updated.notes[i];
        const auto& sc = pn.scores;
        int best_k = 0;
        if (sc[1] > sc[best_k]) best_k = 1;
        if (sc[2] > sc[best_k]) best_k = 2;
        double second = -1.0;
        for (int k = 0; k < 3; ++k) {
            if (k != best_k && sc[k] > second) second = sc[k];
        }
        int assigned_k = best_k;
        if (auto it = ka.cls_to_key.find(pn.cls); it != ka.cls_to_key.end()) {
            assigned_k = it->second;
        }
        if (sc[best_k] >= kConfidentScore && (sc[best_k] - second) >= kConfidentMargin &&
            best_k != assigned_k) {
            assigned_k = best_k;
            conflict = true;
        }
        pn.key = KeyEvidence::key_idx_to_pose(assigned_k);
        pn.heard = (sc[assigned_k] >= kExtraScore);
    }
    updated.conflict = conflict;
    return updated;
}

std::optional<int> RhythmChartTracker::countdown_counts(double period_s) const {
    if (period_s <= 0.0) return std::nullopt;
    for (int counts : {4, 8}) {
        const double est_bar = period_s * static_cast<double>(counts);
        if (snap_tempo(est_bar).has_value()) {
            return counts;
        }
    }
    return 4;
}

std::vector<const RhythmChart*> RhythmChartTracker::known_charts() const {
    std::vector<const RhythmChart*> out;
    out.reserve(known_indices_.size());
    for (int ci : known_indices_) {
        if (ci >= 0 && static_cast<std::size_t>(ci) < library_.charts.size()) {
            out.push_back(&library_.charts[static_cast<std::size_t>(ci)]);
        }
    }
    return out;
}

std::optional<double> RhythmChartTracker::tempo() const {
    if (fit_.has_value()) return fit_->second;
    if (!known_indices_.empty()) {
        return group_bar_[static_cast<std::size_t>(group_of_[static_cast<std::size_t>(known_indices_.front())])];
    }
    std::set<int> alive_groups;
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        if (std::any_of(alive_[ci].begin(), alive_[ci].end(), [](bool v) { return v; })) {
            alive_groups.insert(group_of_[ci]);
        }
    }
    if (alive_groups.size() == 1) {
        return group_bar_[static_cast<std::size_t>(*alive_groups.begin())];
    }
    if (countdown_group_.has_value() && alive_groups.count(*countdown_group_) > 0) {
        return group_bar_[static_cast<std::size_t>(*countdown_group_)];
    }
    return std::nullopt;
}

std::optional<double> RhythmChartTracker::snap_tempo(double bar_s) const {
    if (bar_s <= 0.0 || group_bar_.empty()) return std::nullopt;
    double best = group_bar_.front();
    double best_rel = std::abs(bar_s / best - 1.0);
    for (double g : group_bar_) {
        const double rel = std::abs(bar_s / g - 1.0);
        if (rel < best_rel) {
            best_rel = rel;
            best = g;
        }
    }
    return (best_rel <= kLibraryTempoTol) ? std::optional<double>(best) : std::nullopt;
}

std::optional<double> RhythmChartTracker::song_end() const {
    if (!locked_.has_value() || !fit_.has_value()) return std::nullopt;
    const auto [ci, first] = *locked_;
    const auto [anchor, bar] = *fit_;
    const int last_tr = static_cast<int>(library_.charts[static_cast<std::size_t>(ci)].rounds.size()) - 1 - first;
    return anchor + 2.0 * static_cast<double>(last_tr) * bar + 2.0 * bar;
}

int RhythmChartTracker::unheard_rounds() const {
    if (!locked_.has_value()) return 0;
    int count = 0;
    for (auto it = heard_rounds_.rbegin(); it != heard_rounds_.rend(); ++it) {
        if (it->second) break;
        ++count;
    }
    return count;
}

std::map<int, double> RhythmChartTracker::compute_whoosh_timing(
    const std::vector<double>& whooshes) const {
    std::map<int, double> timing;
    if (!anchor_s_.has_value() ||
        static_cast<int>(whooshes.size()) < kRhythmWhooshTimingMin) {
        return timing;
    }
    const double early = approx_ ? kRhythmStartEarlyS : (kRhythmStartEarlyS + kRhythmStartLateS);
    const double late = approx_ ? kRhythmStartLateS : (kRhythmStartEarlyS + kRhythmStartLateS);

    struct BestGroup {
        int size = 0;
        double offset = 0.0;
    };
    std::map<int, BestGroup> found;
    int max_size = 0;

    for (std::size_t g = 0; g < group_bar_.size(); ++g) {
        const double bar = group_bar_[g];
        const double period = static_cast<double>(config_.whoosh_bars) * bar;
        const double base = *anchor_s_ + anchor_bars_ * bar;
        std::vector<double> r;
        r.reserve(whooshes.size());
        for (double w : whooshes) {
            const double diff = w - base;
            const double rem = diff - period * std::round(diff / period);
            if (rem >= -early && rem <= late) {
                r.push_back(rem);
            }
        }
        if (static_cast<int>(r.size()) < kRhythmWhooshTimingMin) continue;
        std::sort(r.begin(), r.end());

        int best_cnt = 0;
        double best_off = 0.0;
        for (std::size_t i = 0; i < r.size(); ++i) {
            auto end_it = std::upper_bound(r.begin() + static_cast<std::ptrdiff_t>(i),
                                           r.end(), r[i] + kWhooshFitTolS);
            const int cnt = static_cast<int>(end_it - (r.begin() + static_cast<std::ptrdiff_t>(i)));
            if (cnt < kRhythmWhooshTimingMin) continue;
            std::vector<double> cluster(r.begin() + static_cast<std::ptrdiff_t>(i), end_it);
            const double med = median_vec(std::move(cluster));
            if (cnt > best_cnt || (cnt == best_cnt && std::abs(med) < std::abs(best_off))) {
                best_cnt = cnt;
                best_off = med;
            }
        }
        if (best_cnt >= kRhythmWhooshTimingMin) {
            found[static_cast<int>(g)] = BestGroup{best_cnt, best_off};
            if (best_cnt > max_size) max_size = best_cnt;
        }
    }

    for (const auto& [g, bg] : found) {
        if (!approx_ || bg.size == max_size) {
            timing[g] = bg.offset;
        }
    }
    return timing;
}

void RhythmChartTracker::regrid_group(int group_idx, double anchor_s, double bar_s, bool whole) {
    auto it = scored_on_.find(group_idx);
    const bool had_old = (it != scored_on_.end());
    const double old = had_old ? it->second : 0.0;
    scored_on_[group_idx] = anchor_s;
    if (!had_old || std::abs(anchor_s - old) < 0.5 * bar_s / 16.0) {
        return;
    }
    if (fit_.has_value() && locked_.has_value() &&
        group_of_[static_cast<std::size_t>(locked_->first)] == group_idx) {
        return;
    }
    if (approx_ && !whole) {
        return;
    }
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        if (group_of_[ci] != group_idx) continue;
        round_scores_[ci].clear();
        const bool is_known = known_indices_.empty() ||
                              (std::find(known_indices_.begin(), known_indices_.end(),
                                         static_cast<int>(ci)) != known_indices_.end());
        std::fill(alive_[ci].begin(), alive_[ci].end(), is_known);
    }
    if (locked_.has_value() &&
        group_of_[static_cast<std::size_t>(locked_->first)] == group_idx) {
        fit_points_.clear();
        fit_.reset();
        locked_.reset();
        heard_rounds_.clear();
    }
}

void RhythmChartTracker::place_timed(const std::vector<double>& whooshes,
                                     const std::vector<RhythmAudioNote>& detections) {
    const auto timing = compute_whoosh_timing(whooshes);
    if (timing.empty()) return;
    if (fit_.has_value() && locked_.has_value() && anchor_s_.has_value()) {
        const int g = group_of_[static_cast<std::size_t>(locked_->first)];
        if (auto it = timing.find(g); it != timing.end()) {
            const double start = *anchor_s_ + anchor_bars_ * group_bar_[static_cast<std::size_t>(g)] + it->second;
            if (std::abs(fit_->first - start) >= 0.5 * fit_->second / 16.0) {
                fit_points_.clear();
                fit_.reset();
                locked_.reset();
                heard_rounds_.clear();
            }
        }
    }
    for (const auto& [g, _off] : timing) {
        const auto tg = compute_grid(g, whooshes, detections);
        regrid_group(g, tg.anchor_s, tg.bar_s, tg.whole);
    }
}

RhythmChartTracker::TempoGrid RhythmChartTracker::compute_grid(
    int group_idx,
    const std::vector<double>& whooshes,
    const std::vector<RhythmAudioNote>& detections) const {
    TempoGrid grid{};
    if (!anchor_s_.has_value() || group_idx < 0 || static_cast<std::size_t>(group_idx) >= group_bar_.size()) {
        return grid;
    }
    const double bar = group_bar_[static_cast<std::size_t>(group_idx)];
    double anchor = *anchor_s_ + anchor_bars_ * bar;
    const auto timing = compute_whoosh_timing(whooshes);
    auto tit = timing.find(group_idx);
    if (approx_ && !timing.empty() && tit == timing.end()) {
        grid.anchor_s = anchor;
        grid.bar_s = bar;
        grid.placed = false;
        grid.whole = false;
        return grid;
    }

    bool shifted = false;
    bool whole = true;
    if (tit != timing.end()) {
        anchor += tit->second;
        shifted = true;
    }

    // 1) 利用落在网格容差内的 whoosh 中位偏移校准网格起点
    const double period = static_cast<double>(config_.whoosh_bars) * bar;
    std::vector<double> w_offsets;
    for (double w : whooshes) {
        const double k = std::round((w - anchor) / period);
        if (k < -1.0) continue;
        const double off = w - (anchor + k * period);
        if (std::abs(off) <= kWhooshFitTolS) {
            w_offsets.push_back(off);
        }
    }
    bool placed = !approx_ || shifted;
    if (!w_offsets.empty()) {
        anchor += median_vec(std::move(w_offsets));
        placed = true;
    } else if (approx_ && !shifted) {
        // 2) 近似起点（视觉横幅启动）：用检测音符的十六分圆均值相位收敛网格
        whole = false;
        const double step = bar / 16.0;
        double sum_c = 0.0;
        double sum_s = 0.0;
        int n_notes = 0;
        for (const auto& det : detections) {
            const int kidx = KeyEvidence::pose_to_key_idx(det.key);
            const double delta = (kidx >= 0 && kidx < 3) ? config_.delta[static_cast<std::size_t>(kidx)] : 0.0;
            const double t_grid = det.t_s - delta;
            const double rel = t_grid - anchor;
            const double rnd_idx = std::floor(rel / (2.0 * bar));
            const double in_round = rel - rnd_idx * 2.0 * bar;
            if (in_round < 0.0 || in_round > bar) continue;
            const double phase = 2.0 * kPi * std::fmod(in_round / step, 1.0);
            sum_c += std::cos(phase);
            sum_s += std::sin(phase);
            ++n_notes;
        }
        if (n_notes >= kPhaseFitMinNotes) {
            const double R = std::hypot(sum_c, sum_s) / static_cast<double>(n_notes);
            if (R >= kPhaseFitMinR) {
                const double ang = std::atan2(sum_s, sum_c);
                anchor += (ang / (2.0 * kPi)) * step;
                placed = true;
            }
        }
    }

    grid.anchor_s = anchor;
    grid.bar_s = bar;
    grid.placed = placed;
    grid.whole = whole;
    return grid;
}

void RhythmChartTracker::refit_locked_grid(const std::vector<double>& whooshes) {
    if (!locked_.has_value()) return;
    const auto [ci, first] = *locked_;
    (void)first;
    const double prior_bar = library_.charts[static_cast<std::size_t>(ci)].bar_s;

    std::vector<std::pair<double, double>> pts;
    for (const auto& [rnd, rpts] : fit_points_) {
        for (const auto& p : rpts) pts.push_back(p);
    }
    const double cur_anchor = fit_.has_value() ? fit_->first : (*anchor_s_ + anchor_bars_ * prior_bar);
    const double cur_bar = fit_.has_value() ? fit_->second : prior_bar;
    const double period = static_cast<double>(config_.whoosh_bars) * cur_bar;
    for (double w : whooshes) {
        const double k = std::round((w - cur_anchor) / period);
        if (k < 0.0) continue;
        const double pred = cur_anchor + k * period;
        if (std::abs(w - pred) <= kWhooshFitTolS) {
            pts.emplace_back(k * static_cast<double>(config_.whoosh_bars), w);
        }
    }
    if (pts.size() < kFitMinPoints) return;

    auto solve_wls = [&](const std::vector<std::pair<double, double>>& data) -> std::pair<double, double> {
        double s1 = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
        for (const auto& [x, y] : data) {
            s1 += 1.0;
            sx += x;
            sy += y;
            sxx += x * x;
            sxy += x * y;
        }
        const double a11 = s1;
        const double a12 = sx;
        const double a22 = sxx + kFitPriorWeight;
        const double b1 = sy;
        const double b2 = sxy + kFitPriorWeight * prior_bar;
        const double det = a11 * a22 - a12 * a12;
        if (std::abs(det) < 1e-12) return {cur_anchor, prior_bar};
        const double a = (a22 * b1 - a12 * b2) / det;
        const double b = (-a12 * b1 + a11 * b2) / det;
        return {a, b};
    };

    auto [a, b] = solve_wls(pts);
    std::vector<std::pair<double, double>> inliers;
    for (const auto& [x, y] : pts) {
        if (std::abs(a + b * x - y) <= kFitOutlierS) {
            inliers.emplace_back(x, y);
        }
    }
    if (inliers.size() >= kFitMinPoints) {
        auto [a2, b2] = solve_wls(inliers);
        fit_ = {a2, b2};
    } else {
        fit_ = {a, b};
    }
}

} // namespace petit
