#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/png_loader.hpp"
#include "petit/zh_text.hpp"

namespace petit {

namespace {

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

} // namespace

// RhythmVisionChart (#1237)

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

// SongCard 曲目卡匹配与读取器

std::string SongCard::label() const {
    return song + "·" + (level.empty() ? std::string("难度未读出") : rhythm_detail::level_cn(level));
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

std::optional<SongCard> RhythmSongCardReader::poll_with_ocr_fn(const ImageView& frame_bgr,
                                                               double now_s,
                                                               const CoordMapper& mapper,
                                                               const OcrRecognizeFn& ocr_fn) {
    if (!ready() || !ocr_fn || frame_bgr.empty() || now_s < next_read_s_) return std::nullopt;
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
    auto ocr_hits = ocr_fn(frame_bgr, roi);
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

} // namespace petit
