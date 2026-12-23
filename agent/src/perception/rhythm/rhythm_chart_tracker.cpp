#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>
#include <vector>

namespace petit {

using namespace rhythm_detail;

std::optional<RoundPlan> RhythmChartTracker::evaluate(
    double listen_s,
    double bar_hint_s,
    const IRhythmEvidence& evidence,
    const std::vector<RhythmAudioNote>& detections,
    const std::vector<double>& whooshes) {
    rejection_.reset();
    if (library_.charts.empty()) return std::nullopt;
    if (!anchor_s_.has_value()) {
        begin(listen_s, false, false);
    }
    place_timed(whooshes, detections);

    // 1. 计算每个速度组的网格并提取 24 列（半十六分）支持度
    struct GroupCols {
        bool placed = false;
        int tr_round = 0;
        double start_s = 0.0;
        double bar_s = 0.0;
        std::array<double, kRhythmColumns> support{};
        std::array<bool, kRhythmColumns> final_col{};
        std::array<std::array<double, 3>, kRhythmColumns> key_scores{};
    };
    std::vector<GroupCols> gcols(group_bar_.size());

    for (std::size_t g = 0; g < group_bar_.size(); ++g) {
        TempoGrid grid;
        if (fit_.has_value() && locked_.has_value() && group_of_[static_cast<std::size_t>(locked_->first)] == static_cast<int>(g)) {
            grid = {fit_->first, fit_->second, true, true};
        } else {
            grid = compute_grid(static_cast<int>(g), whooshes, detections);
        }
        gcols[g].placed = grid.placed;
        gcols[g].bar_s = grid.bar_s;
        if (!grid.placed || grid.bar_s <= 0.0) continue;
        regrid_group(static_cast<int>(g), grid.anchor_s, grid.bar_s, grid.whole);

        const int tr = std::max(0, static_cast<int>(std::lround((listen_s - grid.anchor_s) / (2.0 * grid.bar_s))));
        gcols[g].tr_round = tr;
        gcols[g].start_s = grid.anchor_s + 2.0 * static_cast<double>(tr) * grid.bar_s;

        const double step16 = grid.bar_s / 16.0;
        const double tol = kRhythmKeyScoreSlots * step16;
        for (int col = 0; col < kRhythmColumns; ++col) {
            const double slot = static_cast<double>(col) * 0.5;
            const double t_grid = gcols[g].start_s + (slot + static_cast<double>(kRhythmSlotOffset)) * step16;
            double best_k = 0.0;
            bool all_fin = true;
            for (int k = 0; k < 3; ++k) {
                const double t_det = t_grid + config_.delta[static_cast<std::size_t>(k)];
                const double sc = evidence.score(k, t_det, tol);
                gcols[g].key_scores[static_cast<std::size_t>(col)][static_cast<std::size_t>(k)] = sc;
                if (sc > best_k) best_k = sc;
                if (evidence.final_until(k) < t_det + tol) all_fin = false;
            }
            gcols[g].support[static_cast<std::size_t>(col)] = best_k;
            gcols[g].final_col[static_cast<std::size_t>(col)] = all_fin;
        }
    }

    // 2. 为所有存活假设累积本轮得分
    double best_total = -1e18;
    int alive_count = 0;
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        const auto& gc = gcols[static_cast<std::size_t>(group_of_[ci])];
        if (!gc.placed) continue;
        const auto& chart = library_.charts[ci];
        const int n_rounds = static_cast<int>(chart.rounds.size());
        std::vector<double> rscore(static_cast<std::size_t>(n_rounds), -1e18);

        for (int first = 0; first < n_rounds; ++first) {
            if (!alive_[ci][static_cast<std::size_t>(first)]) continue;
            const int cr = first + gc.tr_round;
            if (cr < 0 || cr >= n_rounds) {
                alive_[ci][static_cast<std::size_t>(first)] = false;
                continue;
            }
            const auto& pres = presence_[ci][static_cast<std::size_t>(cr)];
            double s = 0.0;
            for (int col = 0; col < kRhythmColumns; ++col) {
                const double sup = gc.support[static_cast<std::size_t>(col)];
                if (pres[static_cast<std::size_t>(col)]) {
                    if (sup >= kRhythmWeakScore) s += 1.0 + sup;
                    else if (sup < kRhythmNoEvidence) s -= kMissPenalty;
                } else if (col % 2 == 0) {
                    if (sup >= kExtraScore) s -= kExtraPenalty;
                }
            }
            const auto& rnd = chart.rounds[static_cast<std::size_t>(cr)];
            std::vector<std::array<double, 3>> nscores;
            nscores.reserve(rnd.notes.size());
            for (const auto& nt : rnd.notes) {
                const int col = static_cast<int>(std::lround(nt.slot * 2.0));
                nscores.push_back(gc.key_scores[static_cast<std::size_t>(std::clamp(col, 0, kRhythmColumns - 1))]);
            }
            const auto asg = assign_chart_keys(nscores, rnd.pattern);
            s += kPatternWeight * std::min(1.0, asg.lead);

            rscore[static_cast<std::size_t>(first)] = s;
        }
        round_scores_[ci][gc.tr_round] = std::move(rscore);

        for (int first = 0; first < n_rounds; ++first) {
            if (!alive_[ci][static_cast<std::size_t>(first)]) continue;
            double tot = prior_[ci][static_cast<std::size_t>(first)];
            for (const auto& [rn, vec] : round_scores_[ci]) {
                if (static_cast<std::size_t>(first) < vec.size() && vec[static_cast<std::size_t>(first)] > -1e17) {
                    tot += vec[static_cast<std::size_t>(first)];
                }
            }
            if (tot > best_total) best_total = tot;
            ++alive_count;
        }
    }

    if (alive_count == 0 || best_total < -1e17) {
        rejection_ = ChartRejection{"", "unplaced", 0.0, 0, 0};
        return std::nullopt;
    }

    // 3. 剪枝并找出最佳假设与次佳不同格位集假设
    struct Cand {
        int ci = 0;
        int first = 0;
        double total = 0.0;
        int rounds_scored = 0;
    };
    std::vector<Cand> cands;
    for (std::size_t ci = 0; ci < library_.charts.size(); ++ci) {
        const int n_rounds = static_cast<int>(library_.charts[ci].rounds.size());
        for (int first = 0; first < n_rounds; ++first) {
            if (!alive_[ci][static_cast<std::size_t>(first)]) continue;
            double tot = prior_[ci][static_cast<std::size_t>(first)];
            int nsc = 0;
            for (const auto& [rn, vec] : round_scores_[ci]) {
                if (static_cast<std::size_t>(first) < vec.size() && vec[static_cast<std::size_t>(first)] > -1e17) {
                    tot += vec[static_cast<std::size_t>(first)];
                    ++nsc;
                }
            }
            if (tot < best_total - kPruneMargin) {
                alive_[ci][static_cast<std::size_t>(first)] = false;
                continue;
            }
            cands.push_back({static_cast<int>(ci), first, tot, nsc});
        }
    }
    if (cands.empty()) {
        rejection_ = ChartRejection{"", "none", 0.0, 0, 0};
        return std::nullopt;
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.total > b.total; });

    const Cand best = cands.front();
    const auto& best_chart = library_.charts[static_cast<std::size_t>(best.ci)];
    const auto& gc = gcols[static_cast<std::size_t>(group_of_[static_cast<std::size_t>(best.ci)])];
    const int cr = best.first + gc.tr_round;
    if (cr < 0 || cr >= static_cast<int>(best_chart.rounds.size())) {
        rejection_ = ChartRejection{"", "none", 0.0, 0, 0};
        return std::nullopt;
    }

    double lead_other_slots = std::numeric_limits<double>::infinity();
    double lead_any = std::numeric_limits<double>::infinity();
    if (cands.size() > 1) {
        lead_any = best.total - cands[1].total;
        const auto& best_pres = presence_[static_cast<std::size_t>(best.ci)][static_cast<std::size_t>(cr)];
        for (std::size_t i = 1; i < cands.size(); ++i) {
            const int oci = cands[i].ci;
            const int ocr = cands[i].first + gcols[static_cast<std::size_t>(group_of_[static_cast<std::size_t>(oci)])].tr_round;
            if (ocr < 0 || ocr >= static_cast<int>(library_.charts[static_cast<std::size_t>(oci)].rounds.size())) {
                continue;
            }
            if (presence_[static_cast<std::size_t>(oci)][static_cast<std::size_t>(ocr)] != best_pres) {
                lead_other_slots = best.total - cands[i].total;
                break;
            }
        }
    }

    if (!locked_.has_value() && best.rounds_scored >= kLockMinRounds && lead_any >= kLockLead) {
        locked_ = {best.ci, best.first};
        if (!fit_.has_value()) {
            fit_ = {gc.start_s - 2.0 * static_cast<double>(gc.tr_round) * gc.bar_s, gc.bar_s};
        }
    }

    const auto& best_pres = presence_[static_cast<std::size_t>(best.ci)][static_cast<std::size_t>(cr)];
    int misses = 0;
    int extras = 0;
    int heard_cnt = 0;
    bool provisional = false;
    for (int col = 0; col < kRhythmColumns; ++col) {
        const double sup = gc.support[static_cast<std::size_t>(col)];
        if (!gc.final_col[static_cast<std::size_t>(col)]) provisional = true;
        if (best_pres[static_cast<std::size_t>(col)]) {
            if (sup >= kRhythmWeakScore) ++heard_cnt;
            else if (sup < kRhythmNoEvidence) ++misses;
        } else if (col % 2 == 0 && sup >= kExtraScore) {
            ++extras;
        }
    }
    if (locked_.has_value()) {
        heard_rounds_[gc.tr_round] = (heard_cnt > 0);
    }

    auto make_label = [&]() {
        char buf[32];
        std::snprintf(buf, sizeof(buf), " R%02d/%zu", cr + 1, best_chart.rounds.size());
        return best_chart.title() + buf;
    };

    const bool locked_now = locked_.has_value();
    if (!locked_now && lead_other_slots < kDecideLead) {
        rejection_ = ChartRejection{make_label(), "lead", lead_other_slots, misses, extras};
        return std::nullopt;
    }
    if (!locked_now && misses > kMaxMisses) {
        if (!known_indices_.empty() && misfit_round_ != gc.tr_round) {
            misfit_round_ = gc.tr_round;
            ++known_misfits_;
            if (known_misfits_ >= kKnownMisfitRounds) {
                known_indices_.clear();
                known_misfits_ = 0;
                misfit_round_ = -1;
                for (auto& rs : round_scores_) rs.clear();
                for (auto& pr : prior_) std::fill(pr.begin(), pr.end(), 0.0);
                for (auto& av : alive_) std::fill(av.begin(), av.end(), true);
            }
        }
        rejection_ = ChartRejection{make_label(), "misses", lead_other_slots, misses, extras};
        return std::nullopt;
    }
    if (extras > kMaxExtras) {
        rejection_ = ChartRejection{make_label(), "extras", lead_other_slots, misses, extras};
        return std::nullopt;
    }
    if (locked_now && heard_cnt == 0) {
        rejection_ = ChartRejection{make_label(), "unheard", lead_other_slots, misses, extras};
        return std::nullopt;
    }

    // 4. 构建 RoundPlan：为每个谱面音符按模式最优分配 A/W/D 键位，单音强置信可覆盖模式冲突
    const auto& rnd = best_chart.rounds[static_cast<std::size_t>(cr)];
    const double step16 = gc.bar_s / 16.0;
    std::vector<std::array<double, 3>> note_scores;
    note_scores.reserve(rnd.notes.size());

    for (std::size_t i = 0; i < rnd.notes.size(); ++i) {
        const double slot = rnd.notes[i].slot;
        double half_gap = kKeyWindowSlots;
        if (i > 0) half_gap = std::min(half_gap, 0.5 * (slot - rnd.notes[i - 1].slot));
        if (i + 1 < rnd.notes.size()) half_gap = std::min(half_gap, 0.5 * (rnd.notes[i + 1].slot - slot));
        const double tol = std::max(0.15, half_gap) * step16;
        const double t_grid = gc.start_s + (slot + static_cast<double>(kRhythmSlotOffset)) * step16;
        std::array<double, 3> sc{0.0, 0.0, 0.0};
        for (int k = 0; k < 3; ++k) {
            sc[static_cast<std::size_t>(k)] = evidence.score(
                k, t_grid + config_.delta[static_cast<std::size_t>(k)], tol);
        }
        note_scores.push_back(sc);
    }

    const auto asg = assign_chart_keys(note_scores, rnd.pattern);
    RoundPlan plan;
    plan.chart = &best_chart;
    plan.chart_round = cr;
    plan.tracker_round = gc.tr_round;
    plan.listen_s = gc.start_s;
    plan.bar_s = gc.bar_s;
    plan.locked = locked_now;
    plan.provisional = provisional;
    plan.lead = lead_other_slots;
    plan.misses = misses;
    plan.extras = extras;
    plan.candidates = static_cast<int>(cands.size());
    plan.margin = asg.lead;
    plan.correction_s = gc.start_s - listen_s;
    (void)bar_hint_s;

    std::vector<std::pair<double, double>> new_fit_pts;
    for (std::size_t i = 0; i < rnd.notes.size(); ++i) {
        const auto& cn = rnd.notes[i];
        const double t_grid = gc.start_s + (cn.slot + static_cast<double>(kRhythmSlotOffset)) * step16;
        const auto& sc = note_scores[i];
        int chosen_k = 0;
        if (auto it = asg.cls_to_key.find(cn.cls); it != asg.cls_to_key.end()) {
            chosen_k = it->second;
        }
        int top_k = 0;
        int sec_k = 1;
        for (int k = 0; k < 3; ++k) {
            if (sc[static_cast<std::size_t>(k)] > sc[static_cast<std::size_t>(top_k)]) {
                sec_k = top_k;
                top_k = k;
            } else if (k != top_k && sc[static_cast<std::size_t>(k)] > sc[static_cast<std::size_t>(sec_k)]) {
                sec_k = k;
            }
        }
        if (top_k != chosen_k &&
            sc[static_cast<std::size_t>(top_k)] >= kConfidentScore &&
            (sc[static_cast<std::size_t>(top_k)] - sc[static_cast<std::size_t>(sec_k)]) >= kConfidentMargin) {
            chosen_k = top_k;
            plan.conflict = true;
        }

        PlanNote pn;
        pn.slot = cn.slot;
        pn.cls = cn.cls;
        pn.t_s = t_grid;
        pn.key = KeyEvidence::key_idx_to_pose(chosen_k);
        pn.scores = sc;
        pn.heard = (sc[static_cast<std::size_t>(chosen_k)] >= kRhythmWeakScore);

        const double x_bars = 2.0 * static_cast<double>(gc.tr_round) +
                              (cn.slot + static_cast<double>(kRhythmSlotOffset)) / 16.0;
        const double match_tol = kRhythmMatchTolSlots * step16;
        for (const auto& det : detections) {
            const int dk = KeyEvidence::pose_to_key_idx(det.key);
            const double delta = (dk >= 0 && dk < 3) ? config_.delta[static_cast<std::size_t>(dk)] : 0.0;
            const double det_grid = det.t_s - delta;
            if (std::abs(det_grid - t_grid) <= match_tol) {
                pn.heard = true;
                if (config_.fit_notes) {
                    new_fit_pts.emplace_back(x_bars, det_grid);
                }
                break;
            }
        }
        plan.notes.push_back(pn);
    }

    if (!new_fit_pts.empty()) {
        fit_points_[gc.tr_round] = std::move(new_fit_pts);
    }
    if (locked_.has_value()) {
        refit_locked_grid(whooshes);
    }

    return plan;
}

} // namespace petit
