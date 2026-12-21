#include "petit/rhythm_audio.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>

#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

constexpr double kExtraScore = 0.50;
constexpr double kConfidentScore = 0.55;
constexpr double kConfidentMargin = 0.15;
constexpr double kKeyWindowSlots = 0.5;
constexpr double kMissPenalty = 2.0;
constexpr double kExtraPenalty = 2.0;
constexpr double kPatternWeight = 1.0;
constexpr double kSongStartPrior = 3.0;
constexpr double kTempoMismatchPrior = -4.0;
constexpr double kCountdownTempoTol = 0.03;
constexpr double kLibraryTempoTol = 0.025;
constexpr double kPruneMargin = 8.0;
constexpr double kDecideLead = 2.0;
constexpr double kLockLead = 6.0;
constexpr int kLockMinRounds = 2;
constexpr int kMaxMisses = 1;
constexpr int kMaxExtras = 1;
constexpr std::size_t kFitMinPoints = 4;
constexpr double kFitOutlierS = 0.025;
constexpr double kFitPriorWeight = 400.0;
constexpr double kWhooshFitTolS = 0.06;
constexpr double kTempoGroupTol = 0.001;
constexpr int kPhaseFitMinNotes = 6;
constexpr double kPhaseFitMinR = 0.75;
constexpr int kKnownMisfitRounds = 3;

constexpr double kSongCardHeaderThr = 0.75;
constexpr double kSongCardReadIntervalS = 0.30;
constexpr double kSongCardHoldS = 5.0;
constexpr double kSongCardCueWinS = 3.0;
constexpr double kSongCardStartS = 75.0;
constexpr double kSongCardKeepMarginS = 15.0;
constexpr double kSongCardTitleMinRatio = 0.60;
constexpr double kSongCardTitleMinMargin = 0.15;

constexpr Rect kSongCardHeaderRoi720{540, 118, 200, 52};
constexpr Rect kSongCardTextRoi720{400, 445, 480, 75};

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

// 简化 UTF-8 码点拆解，用于中文曲名编辑距离相似度计算。
std::vector<std::uint32_t> utf8_codepoints(std::string_view s) {
    std::vector<std::uint32_t> cps;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cps.push_back(((c & 0x1F) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3F));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cps.push_back(((c & 0x0F) << 12) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3F));
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cps.push_back(((c & 0x07) << 18) |
                          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3F));
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

std::string strip_punct_and_ws(std::string_view s) {
    const std::string norm = normalize_zh_ocr(s);
    std::string out;
    out.reserve(norm.size());
    for (std::size_t i = 0; i < norm.size();) {
        const unsigned char c = static_cast<unsigned char>(norm[i]);
        if (c < 0x80) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? (c - 'A' + 'a') : c));
            }
            ++i;
        } else {
            // 保留中文与多字节字母，跳过常见中文标点
            std::size_t len = 1;
            if ((c & 0xE0) == 0xC0) len = 2;
            else if ((c & 0xF0) == 0xE0) len = 3;
            else if ((c & 0xF8) == 0xF0) len = 4;
            if (i + len <= norm.size()) {
                const std::string_view ch(norm.data() + i, len);
                if (ch != "·" && ch != "—" && ch != "。" && ch != "，" && ch != "、" &&
                    ch != "：" && ch != "「" && ch != "」" && ch != "《" && ch != "》" &&
                    ch != "（" && ch != "）" && ch != "！" && ch != "？") {
                    out.append(ch);
                }
            }
            i += len;
        }
    }
    return out;
}

double seq_similarity(std::string_view a_str, std::string_view b_str) {
    if (a_str.empty() || b_str.empty()) return 0.0;
    if (b_str.find(a_str) != std::string_view::npos) return 1.0;
    const auto a = utf8_codepoints(a_str);
    const auto b = utf8_codepoints(b_str);
    if (a.empty() || b.empty()) return 0.0;
    // LCS 相似度 2 * lcs / (|a| + |b|)（与 difflib.SequenceMatcher.ratio 高度一致）
    std::vector<int> prev(b.size() + 1, 0), cur(b.size() + 1, 0);
    for (std::size_t i = 1; i <= a.size(); ++i) {
        for (std::size_t j = 1; j <= b.size(); ++j) {
            if (a[i - 1] == b[j - 1]) cur[j] = prev[j - 1] + 1;
            else cur[j] = std::max(prev[j], cur[j - 1]);
        }
        std::swap(prev, cur);
    }
    return (2.0 * static_cast<double>(prev[b.size()])) / static_cast<double>(a.size() + b.size());
}

Rect map_song_card_roi(const Rect& roi720, const CoordMapper& mapper, int fw, int fh) {
    const Rect mapped = mapper.map_roi(RoiSpec{
        Anchor::TopCenter,
        static_cast<double>(roi720.x) - 640.0,
        static_cast<double>(roi720.y),
        static_cast<double>(roi720.w),
        static_cast<double>(roi720.h),
    });
    const int pad_y = std::max(4, static_cast<int>(std::lround(12.0 * std::max(0.25, mapper.scale()))));
    return Rect{mapped.x, mapped.y - pad_y, std::max(1, mapped.w), std::max(1, mapped.h) + 2 * pad_y}
        .clamped(fw, fh);
}

}  // namespace

// ============================================================================
// RhythmChart & RhythmChartLibrary
// ============================================================================

std::string RhythmChart::title() const {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d ", number);
    return std::string(buf) + song + "·" + level_cn(level);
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

// ============================================================================
// VisionEvidence (#1237)
// ============================================================================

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

// ============================================================================
// RhythmChartTracker
// ============================================================================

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
            const double phase = 2.0 * 3.14159265358979323846 * std::fmod(in_round / step, 1.0);
            sum_c += std::cos(phase);
            sum_s += std::sin(phase);
            ++n_notes;
        }
        if (n_notes >= kPhaseFitMinNotes) {
            const double R = std::hypot(sum_c, sum_s) / static_cast<double>(n_notes);
            if (R >= kPhaseFitMinR) {
                const double ang = std::atan2(sum_s, sum_c);
                anchor += (ang / (2.0 * 3.14159265358979323846)) * step;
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

    std::vector<std::pair<double, double>> pts;  // (x_bars, y_time)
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
        // 最小化 sum (a + b*x - y)^2 + prior_w * (b - prior_bar)^2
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
    // 剔除超过 25ms 残差的离群点再拟合一次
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
            // 同键模式加分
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

    // 尝试锁定谱面
    if (!locked_.has_value() && best.rounds_scored >= kLockMinRounds && lead_any >= kLockLead) {
        locked_ = {best.ci, best.first};
        if (!fit_.has_value()) {
            fit_ = {gc.start_s - 2.0 * static_cast<double>(gc.tr_round) * gc.bar_s, gc.bar_s};
        }
    }

    // 检查 miss / extra 拟合度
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
        // 单音极高置信且显著领先次键时允许覆写模式冲突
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

        // 收集已匹配检测点供锁定后最小二乘网格精修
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

// ============================================================================
// RhythmVisionChart (#1237)
// ============================================================================

RhythmVisionChart::RhythmVisionChart(RhythmChartLibrary charts,
                                     std::optional<SongCard> song,
                                     double entry_ts_s,
                                     RhythmBanner initial_phase)
    : tracker_(std::move(charts),
               RhythmChartTrackerConfig{{0.0, 0.0, 0.0}, /*whoosh_bars=*/1, /*fit_notes=*/false}),
      song_(std::move(song)),
      entry_ts_s_(entry_ts_s),
      initial_phase_(initial_phase) {}

void RhythmVisionChart::on_banner(double t_s, RhythmBanner phase, int round_index) {
    if (!started_) {
        start_at(t_s, phase, round_index);
    }
    banners_.push_back(t_s);
}

void RhythmVisionChart::start_at(double t_s, RhythmBanner phase, int round_index) {
    started_ = true;
    if (song_.has_value()) {
        const bool from_start = song_->opening && round_index == 0 &&
                                initial_phase_ == RhythmBanner::Listen &&
                                (entry_ts_s_ - song_->seen_at_s) >= 0.0 &&
                                (entry_ts_s_ - song_->seen_at_s) <= kSongStartS;
        song_charts_trusted_ = tracker_.know(song_->numbers, from_start);
    }
    if (phase == RhythmBanner::Play) {
        tracker_.begin(t_s, /*started_in_play=*/true, /*approximate=*/false, /*listened=*/true);
    } else {
        tracker_.begin(t_s, /*started_in_play=*/false, /*approximate=*/false, /*listened=*/false);
    }
}

std::optional<std::vector<RhythmNote>> RhythmVisionChart::plan_round(
    int /*round_no*/,
    double t_listen,
    double t_play,
    double bar_dur,
    const std::vector<RhythmNote>& parsed) {
    last_plan_.reset();
    last_rejection_.reset();
    if (!started_) return std::nullopt;

    std::vector<RhythmAudioNote> detections;
    detections.reserve(parsed.size());
    for (const auto& n : parsed) {
        const int kidx = KeyEvidence::pose_to_key_idx(n.key);
        if (kidx < 0 || kidx >= 3) continue;
        const double lag = n.is_retrig
                               ? kRhythmVisionOnsetLagRetrig[static_cast<std::size_t>(kidx)]
                               : kRhythmVisionOnsetLagPose[static_cast<std::size_t>(kidx)];
        RhythmAudioNote det;
        det.t_s = t_listen + n.offset_s - lag;
        det.key = n.key;
        det.score = kRhythmVisionNoteScore;
        detections.push_back(det);
    }

    const auto [win_start, win_end] = RhythmDetector::listen_parse_window(t_listen, t_play);
    double longest = 0.0;
    for (double v : kRhythmVisionOnsetLagPose) longest = std::max(longest, v);
    for (double v : kRhythmVisionOnsetLagRetrig) longest = std::max(longest, v);
    evidence_.add_round(detections, {win_start, win_end - longest}, t_play + 0.5 * bar_dur);

    auto plan = tracker_.evaluate(t_listen, bar_dur, evidence_, evidence_.detections(), banners_);
    if (song_charts_trusted_ && tracker_.known_charts().empty()) {
        song_charts_trusted_ = false;
        card_dropped_ = true;
    }

    if (plan.has_value() &&
        static_cast<int>(detections.size()) >= kRhythmVisionUnmatchedMin) {
        bool any_heard = false;
        for (const auto& pn : plan->notes) {
            if (pn.heard) {
                any_heard = true;
                break;
            }
        }
        if (!any_heard) {
            last_rejection_ = ChartRejection{
                plan->label(), "unmatched", plan->lead, 0, static_cast<int>(detections.size())};
            return std::nullopt;
        }
    }

    if (!plan.has_value()) {
        last_rejection_ = tracker_.last_rejection();
        return std::nullopt;
    }

    last_plan_ = std::move(*plan);
    std::vector<RhythmNote> out;
    out.reserve(last_plan_->notes.size());
    for (const auto& pn : last_plan_->notes) {
        if (pn.key == RhythmPose::Idle) continue;
        RhythmNote rn;
        rn.offset_s = pn.t_s + last_plan_->bar_s + kRhythmVisionGridLagS - t_play;
        rn.key = pn.key;
        rn.is_retrig = false;
        rn.confidence = kRhythmVisionNoteScore;
        out.push_back(rn);
    }
    return out;
}

// ============================================================================
// SongCard 曲目卡匹配与读取器
// ============================================================================

std::string SongCard::label() const {
    return song + "·" + (level.empty() ? std::string("难度未读出") : level_cn(level));
}

std::optional<MatchedCard> match_song_card_texts(const std::vector<std::string>& texts,
                                                 const RhythmChartLibrary& library) {
    std::vector<std::string> lines;
    std::string joined;
    for (const auto& t : texts) {
        const std::string n = strip_punct_and_ws(t);
        if (!n.empty()) {
            lines.push_back(n);
            joined += n;
        }
    }
    if (lines.empty() || library.charts.empty()) return std::nullopt;

    std::string level;
    if (joined.find("简单") != std::string::npos) level = "easy";
    else if (joined.find("中等") != std::string::npos || joined.find("普通") != std::string::npos) level = "normal";
    else if (joined.find("困难") != std::string::npos) level = "hard";

    std::set<std::string> unique_songs;
    for (const auto& c : library.charts) {
        if (!c.song.empty()) unique_songs.insert(c.song);
    }
    std::vector<std::pair<double, std::string>> scored;
    for (const auto& song : unique_songs) {
        const std::string title = strip_punct_and_ws(song);
        if (title.empty()) continue;
        double best = seq_similarity(title, joined);
        for (const auto& ln : lines) {
            best = std::max(best, seq_similarity(title, ln));
        }
        scored.emplace_back(best, song);
    }
    if (scored.empty()) return std::nullopt;
    std::sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

    const double top_ratio = scored[0].first;
    const std::string& top_song = scored[0].second;
    if (top_ratio < kSongCardTitleMinRatio) return std::nullopt;
    if (scored.size() > 1 && (top_ratio - scored[1].first) < kSongCardTitleMinMargin) return std::nullopt;

    MatchedCard out;
    out.song = top_song;
    out.level = level;
    for (const auto& c : library.charts) {
        if (c.song == top_song && (level.empty() || c.level == level)) {
            out.numbers.push_back(c.number);
        }
    }
    if (out.numbers.empty()) {
        out.level.clear();
        for (const auto& c : library.charts) {
            if (c.song == top_song) out.numbers.push_back(c.number);
        }
    }
    if (out.numbers.empty()) return std::nullopt;
    return out;
}

void RhythmSongCardReader::init(const RhythmChartLibrary& library, const ResourceResolver& resolver) {
    library_ = library;
    header_bgr_ = Image{};
    header_scale_ = 1.0;
    card_.reset();
    next_read_s_ = -1e18;
    cue_at_s_.reset();
    if (auto p = resolver.resolve_image("rhythm/song_card_header.png"); p.has_value()) {
        if (auto r = load_png_file(*p); r.ok() && !r.value.empty()) {
            header_bgr_ = to_bgr24(r.value.view());
            header_scale_ = resolver.resolve_image_scale_factor("rhythm/song_card_header.png");
        }
    }
}

double RhythmSongCardReader::header_score(const ImageView& frame_bgr, const CoordMapper& mapper) const {
    if (header_bgr_.empty() || frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const Rect roi = map_song_card_roi(kSongCardHeaderRoi720, mapper, frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return 0.0;
    const Image crop = to_bgr24(frame_bgr.subview(roi));
    const double eff = std::max(0.25, mapper.scale()) * header_scale_;
    const Image tpl = (std::abs(eff - 1.0) < 0.02)
                          ? header_bgr_
                          : resize(header_bgr_.view(),
                                   std::max(2, static_cast<int>(std::lround(header_bgr_.width() * eff))),
                                   std::max(2, static_cast<int>(std::lround(header_bgr_.height() * eff))),
                                   eff > 1.0 ? InterpMode::Bilinear : InterpMode::Area);
    if (tpl.width() > crop.width() || tpl.height() > crop.height()) return 0.0;
    const MatchResult mr = match_template_best(crop.view(), tpl.view(), MatchMethod::CCoeffNormed);
    return mr.valid && std::isfinite(mr.score) ? mr.score : 0.0;
}

std::optional<SongCard> RhythmSongCardReader::poll(const ImageView& frame_bgr,
                                                   double now_s,
                                                   const CoordMapper& mapper,
                                                   IOcrProvider* ocr) {
    if (!ready() || !ocr || frame_bgr.empty() || now_s < next_read_s_) return std::nullopt;
    std::optional<SongCard> active = card_;
    if (active.has_value() && !(now_s >= active->seen_at_s && (now_s - active->seen_at_s) < kSongCardHoldS)) {
        active.reset();
    }
    if (active.has_value() && !active->level.empty()) return std::nullopt;

    const bool in_cue_win = cue_at_s_.has_value() && now_s >= *cue_at_s_ && (now_s - *cue_at_s_) <= kSongCardCueWinS;
    if (!in_cue_win && header_score(frame_bgr, mapper) < kSongCardHeaderThr) return std::nullopt;

    next_read_s_ = now_s + kSongCardReadIntervalS;
    const Rect roi = map_song_card_roi(kSongCardTextRoi720, mapper, frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) return std::nullopt;
    auto ocr_hits = ocr->recognize(frame_bgr, roi);
    if (ocr_hits.empty()) return std::nullopt;

    std::vector<std::string> texts;
    std::string raw_joined;
    for (const auto& h : ocr_hits) {
        if (!h.text.empty()) {
            texts.push_back(h.text);
            if (!raw_joined.empty()) raw_joined.push_back(' ');
            raw_joined += h.text;
        }
    }
    auto matched = match_song_card_texts(texts, library_);
    if (!matched.has_value()) return std::nullopt;
    if (active.has_value() && matched->level.empty()) return std::nullopt;

    const double seen_at = active.has_value() ? active->seen_at_s : now_s;
    double max_song_len = 60.0;
    for (int num : matched->numbers) {
        if (num >= 1 && static_cast<std::size_t>(num) <= library_.charts.size()) {
            const auto& c = library_.charts[static_cast<std::size_t>(num - 1)];
            max_song_len = std::max(max_song_len, 2.0 * c.bar_s * static_cast<double>(c.rounds.size()));
        }
    }
    SongCard sc;
    sc.numbers = std::move(matched->numbers);
    sc.song = std::move(matched->song);
    sc.level = std::move(matched->level);
    sc.seen_at_s = seen_at;
    sc.keep_until_s = seen_at + kSongCardStartS + max_song_len + kSongCardKeepMarginS;
    sc.raw_text = std::move(raw_joined);
    sc.opening = active.has_value() ? active->opening : true;
    card_ = sc;
    if (!sc.level.empty()) cue_at_s_.reset();
    return card_;
}

std::optional<SongCard> RhythmSongCardReader::current(double now_s) const {
    if (!card_.has_value()) return std::nullopt;
    if (now_s < card_->seen_at_s || now_s > card_->keep_until_s) return std::nullopt;
    return card_;
}

std::optional<SongCard> RhythmSongCardReader::take(double now_s) {
    auto cur = current(now_s);
    if (cur.has_value() && cur->opening && card_.has_value()) {
        card_->opening = false;
    }
    return cur;
}

}  // namespace petit
