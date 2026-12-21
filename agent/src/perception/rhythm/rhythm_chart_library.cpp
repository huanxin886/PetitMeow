#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>

#include "petit/json_lite.hpp"

namespace petit {

namespace {

constexpr int kBeatSubdivisions = 4; // 每拍 4 个十六分音符
constexpr std::size_t kBarReferenceMin = 3;
constexpr std::size_t kBarReferenceLast = 5;

} // namespace

namespace rhythm_detail {

double median_vec(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t n = v.size();
    return (n % 2 == 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

std::string level_cn(std::string_view level) {
    if (level == "easy") return "简单";
    if (level == "normal") return "中等";
    if (level == "hard") return "困难";
    return std::string(level);
}

} // namespace rhythm_detail

// RhythmChart & RhythmChartLibrary

std::string RhythmChart::title() const {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d ", number);
    return std::string(buf) + song + "·" + rhythm_detail::level_cn(level);
}

std::size_t RhythmChart::note_count() const {
    std::size_t total = 0;
    for (const auto& r : rounds) total += r.notes.size();
    return total;
}

const RhythmChart* RhythmChartLibrary::find(std::string_view song, std::string_view level) const {
    for (const auto& c : charts) {
        if (c.song == song && c.level == level) return &c;
    }
    return nullptr;
}

Result<RhythmChartLibrary> RhythmChartLibrary::load_from_resolver(const ResourceResolver& resolver) {
    const auto p = resolver.resolve_audio("rhythm/charts.json");
    if (!p.has_value()) {
        return Result<RhythmChartLibrary>::failure("缺少谱面库 audio/rhythm/charts.json");
    }
    return load_file(*p);
}

Result<RhythmChartLibrary> RhythmChartLibrary::load_file(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return Result<RhythmChartLibrary>::failure("无法打开谱面文件: " + path.string());
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    auto parsed = parse_json(oss.str());
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<RhythmChartLibrary>::failure("charts.json 解析失败");
    }
    const auto& root = parsed.value;
    const auto* charts_arr = root.find("charts");
    if (!charts_arr || !charts_arr->is_array() || charts_arr->as_array().empty()) {
        return Result<RhythmChartLibrary>::failure("charts.json 没有谱面");
    }

    RhythmChartLibrary lib;
    if (const auto* v = root.find("version"); v && v->is_number()) {
        lib.version = v->as_int(1);
    }

    int number = 0;
    for (const auto& item : charts_arr->as_array()) {
        if (!item.is_object()) continue;
        ++number;
        RhythmChart chart;
        chart.number = number;
        if (const auto* v = item.find("song"); v && v->is_string()) chart.song = v->as_string();
        if (const auto* v = item.find("level"); v && v->is_string()) chart.level = v->as_string();
        if (const auto* v = item.find("bar"); v && v->is_number()) chart.bar_s = v->as_double(0.0);
        if (!std::isfinite(chart.bar_s) || chart.bar_s <= 0.0) {
            return Result<RhythmChartLibrary>::failure("charts.json 谱面 bar 无效");
        }
        if (const auto* ci = item.find("count_in"); ci && ci->is_array()) {
            for (const auto& x : ci->as_array()) {
                if (x.is_number()) chart.count_in.push_back(x.as_double(0.0));
            }
        }
        const auto* rounds_arr = item.find("rounds");
        if (!rounds_arr || !rounds_arr->is_array() || rounds_arr->as_array().empty()) {
            return Result<RhythmChartLibrary>::failure("charts.json 谱面缺少回合");
        }
        for (const auto& r_obj : rounds_arr->as_array()) {
            if (!r_obj.is_object()) continue;
            const auto* slots_arr = r_obj.find("slots");
            const auto* pat_val = r_obj.find("pattern");
            if (!slots_arr || !slots_arr->is_array() || slots_arr->as_array().empty() ||
                !pat_val || !pat_val->is_string()) {
                return Result<RhythmChartLibrary>::failure("charts.json 回合缺少 slots 或 pattern");
            }
            const std::string pat = pat_val->as_string();
            if (pat.size() != slots_arr->as_array().size()) {
                return Result<RhythmChartLibrary>::failure("charts.json pattern 与 slots 长度不匹配");
            }
            std::set<double> unsure_set;
            if (const auto* u_arr = r_obj.find("unsure"); u_arr && u_arr->is_array()) {
                for (const auto& u : u_arr->as_array()) {
                    if (u.is_number()) unsure_set.insert(u.as_double(-1.0));
                }
            }
            ChartRound rnd;
            rnd.pattern = pat;
            std::set<char> classes;
            for (std::size_t i = 0; i < slots_arr->as_array().size(); ++i) {
                const double s = slots_arr->as_array()[i].as_double(-1.0);
                if (s < 0.0 || s >= static_cast<double>(kRhythmSlots) ||
                    std::abs(2.0 * s - std::round(2.0 * s)) > 1e-6) {
                    return Result<RhythmChartLibrary>::failure("charts.json slot 越界或非半十六分格");
                }
                const char cls = pat[i];
                classes.insert(cls);
                rnd.notes.push_back({s, cls, unsure_set.count(s) > 0});
            }
            if (classes.size() > 3) {
                return Result<RhythmChartLibrary>::failure("charts.json 回合类别数超过 3");
            }
            chart.rounds.push_back(std::move(rnd));
        }
        lib.charts.push_back(std::move(chart));
    }
    return Result<RhythmChartLibrary>::success(std::move(lib));
}

KeyAssignment assign_chart_keys(const std::vector<std::array<double, 3>>& note_scores,
                                std::string_view pattern) {
    KeyAssignment out;
    if (note_scores.size() != pattern.size() || pattern.empty()) return out;
    std::vector<char> classes;
    for (char c : pattern) {
        if (std::find(classes.begin(), classes.end(), c) == classes.end()) {
            classes.push_back(c);
        }
    }
    if (classes.empty() || classes.size() > 3) return out;

    std::array<int, 3> perm = {0, 1, 2};
    double best_score = -1e18;
    double second_score = -1e18;
    std::map<char, int> best_map;
    std::set<std::vector<int>> seen;

    do {
        std::vector<int> prefix(perm.begin(), perm.begin() + static_cast<std::ptrdiff_t>(classes.size()));
        if (!seen.insert(prefix).second) continue;
        std::map<char, int> cur_map;
        for (std::size_t i = 0; i < classes.size(); ++i) cur_map[classes[i]] = prefix[i];
        double total = 0.0;
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            total += note_scores[i][static_cast<std::size_t>(cur_map[pattern[i]])];
        }
        if (total > best_score) {
            second_score = best_score;
            best_score = total;
            best_map = std::move(cur_map);
        } else if (total > second_score) {
            second_score = total;
        }
    } while (std::next_permutation(perm.begin(), perm.end()));

    out.cls_to_key = std::move(best_map);
    out.lead = (second_score > -1e17) ? (best_score - second_score) : best_score;
    return out;
}

std::vector<double> count_in_beats(const std::vector<const RhythmChart*>& charts) {
    std::vector<double> gaps;
    for (const auto* c : charts) {
        if (!c) continue;
        for (std::size_t i = 1; i < c->count_in.size(); ++i) {
            gaps.push_back(c->count_in[i] - c->count_in[i - 1]);
        }
    }
    if (gaps.empty()) return {};
    std::sort(gaps.begin(), gaps.end());
    return (gaps[gaps.size() / 2] < 0.75) ? std::vector<double>{-1.0, -0.5, 0.0}
                                          : std::vector<double>{-3.0, -2.0, -1.0};
}

double opening_banner_beat(const std::vector<double>& counts) {
    if (counts.size() < 2) return 0.0;
    return std::max(0.0, 2.0 * counts.back() - counts[counts.size() - 2]);
}

std::string RoundPlan::label() const {
    if (!chart) return "";
    char buf[32];
    std::snprintf(buf, sizeof(buf), " R%02d/%zu", chart_round + 1, chart->rounds.size());
    return chart->title() + buf;
}

// VisionEvidence (#1237)

void VisionEvidence::reset() {
    detections_.clear();
    for (auto& t : times_) t.clear();
    seen_.clear();
    until_ = -1e18;
}

void VisionEvidence::add_round(const std::vector<RhythmAudioNote>& detections,
                               std::pair<double, double> seen_span,
                               double until_s) {
    for (const auto& d : detections) {
        const int kidx = KeyEvidence::pose_to_key_idx(d.key);
        if (kidx >= 0 && kidx < 3) {
            auto& vec = times_[static_cast<std::size_t>(kidx)];
            vec.insert(std::lower_bound(vec.begin(), vec.end(), d.t_s), d.t_s);
        }
        detections_.push_back(d);
    }
    std::sort(detections_.begin(), detections_.end(),
              [](const RhythmAudioNote& a, const RhythmAudioNote& b) { return a.t_s < b.t_s; });
    if (seen_span.second > seen_span.first) {
        seen_.push_back(seen_span);
    }
    until_ = std::max(until_, until_s);
}

double VisionEvidence::final_until(int /*key_idx*/) const {
    return until_;
}

double VisionEvidence::score(int key_idx, double t_s, double tol_s) const {
    if (key_idx < 0 || key_idx >= 3) return kRhythmVisionUnseenScore;
    const auto& vec = times_[static_cast<std::size_t>(key_idx)];
    const double eff_tol = std::max(tol_s, kRhythmVisionScoreTolS);
    auto it = std::lower_bound(vec.begin(), vec.end(), t_s - eff_tol);
    if (it != vec.end() && *it <= t_s + eff_tol) {
        return kRhythmVisionNoteScore;
    }
    for (const auto& [lo, hi] : seen_) {
        if (t_s >= lo && t_s <= hi) return 0.0;
    }
    return kRhythmVisionUnseenScore;
}

// 节拍网格吸附与倒计时拟合工具函数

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

} // namespace petit
