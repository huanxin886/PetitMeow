#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/fishing_audio.hpp"
#include "petit/flower_vision.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/rhythm_sign.hpp"

namespace {

int g_fail = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " : " #cond << "\n";   \
            ++g_fail;                                                                       \
        }                                                                                   \
    } while (0)

std::filesystem::path find_repo_resource_root() {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && *env_dir != '\0') {
        candidates.emplace_back(env_dir);
    }
    candidates.push_back(fs::current_path() / "resource" / "resource");
    candidates.push_back(fs::current_path() / ".." / "resource" / "resource");
    candidates.push_back(fs::current_path() / ".." / ".." / "resource" / "resource");
    for (const auto& p : candidates) {
        std::error_code ec;
        if (fs::exists(p / "audio" / "rhythm" / "charts.json", ec)) {
            return fs::weakly_canonical(p, ec);
        }
    }
    return {};
}

void test_real_assets_and_charts(const std::filesystem::path& res_root) {
    const auto audio_dir = res_root / "audio" / "rhythm";
    auto a = petit::load_npy_1d(audio_dir / "a.npy");
    CHECK(a.ok());
    CHECK(a.value.size() == 19200);

    auto w = petit::load_npy_1d(audio_dir / "w.npy");
    CHECK(w.ok());
    CHECK(w.value.size() == 19200);

    auto d = petit::load_npy_1d(audio_dir / "d.npy");
    CHECK(d.ok());
    CHECK(d.value.size() == 19200);

    auto whoosh = petit::load_npy_1d(audio_dir / "whoosh.npy");
    CHECK(whoosh.ok());
    CHECK(!whoosh.value.empty());

    auto beep = petit::load_npy_1d(audio_dir / "countdown_beep.npy");
    CHECK(beep.ok());
    CHECK(!beep.value.empty());

    auto card_tpl = petit::load_npy_2d(audio_dir / "song_card.npy");
    CHECK(card_tpl.ok());
    CHECK(card_tpl.value.rows == 60);
    CHECK(card_tpl.value.cols == 32);

    auto lib = petit::RhythmChartLibrary::load_file(audio_dir / "charts.json");
    CHECK(lib.ok());
    CHECK(lib.value.charts.size() == 24);
    for (const auto& c : lib.value.charts) {
        CHECK(c.number >= 1 && c.number <= 24);
        CHECK(!c.song.empty());
        CHECK(!c.level.empty());
        CHECK(c.bar_s > 1.0 && c.bar_s < 5.0);
        CHECK(!c.rounds.empty());
    }

    petit::ResourceResolver resolver(res_root, {});
    CHECK(resolver.resolve_audio("rhythm/charts.json").has_value());
    CHECK(resolver.resolve_audio("rhythm/a.npy").has_value());
    CHECK(resolver.resolve_image("rhythm/song_card_header.png").has_value());

    petit::SongCardCue cue;
    auto cr = cue.load_from_resolver(resolver);
    CHECK(cr.ok());
    CHECK(cue.ready());
}

void test_block_correlator_matches_direct() {
    std::vector<double> k0 = {0.5, -0.25, 0.75, 0.1, -0.4};
    std::vector<double> k1 = {-0.2, 0.8, 0.3};
    petit::BlockCorrelator bc({k0, k1}, 16);

    std::vector<double> x(64, 0.0);
    for (std::size_t i = 0; i < x.size(); ++i) {
        x[i] = std::sin(0.23 * static_cast<double>(i)) + 0.3 * std::cos(0.71 * static_cast<double>(i));
    }

    std::vector<double> out0, out1;
    for (std::size_t off = 0; off < x.size(); off += 16) {
        auto blk_out = bc.process(x.data() + off, 16);
        out0.insert(out0.end(), blk_out[0].begin(), blk_out[0].end());
        out1.insert(out1.end(), blk_out[1].begin(), blk_out[1].end());
    }

    for (std::size_t n = 0; n < x.size(); ++n) {
        double ref0 = 0.0;
        for (std::size_t j = 0; j < k0.size(); ++j) {
            if (n >= j) ref0 += k0[k0.size() - 1 - j] * x[n - j];
        }
        double ref1 = 0.0;
        for (std::size_t j = 0; j < k1.size(); ++j) {
            if (n >= j) ref1 += k1[k1.size() - 1 - j] * x[n - j];
        }
        CHECK(std::abs(out0[n] - ref0) < 1e-6);
        CHECK(std::abs(out1[n] - ref1) < 1e-6);
    }
}

void test_detector_embedded_templates(const std::filesystem::path& res_root) {
    const auto audio_dir = res_root / "audio" / "rhythm";
    petit::RhythmAudioDetector det;
    auto lr = det.load_from_dir(audio_dir);
    CHECK(lr.ok());
    CHECK(det.ready());
    det.set_hpss_enabled(false);

    auto a_tpl = petit::load_npy_1d(audio_dir / "a.npy").value;
    auto w_tpl = petit::load_npy_1d(audio_dir / "w.npy").value;
    auto d_tpl = petit::load_npy_1d(audio_dir / "d.npy").value;
    auto wh_tpl = petit::load_npy_1d(audio_dir / "whoosh.npy").value;

    const std::size_t total_samples = static_cast<std::size_t>(6.0 * petit::kRhythmSampleRate);
    std::vector<double> sig(total_samples, 0.0);
    auto place = [&](const std::vector<double>& tpl, double t_s) {
        const std::size_t idx = static_cast<std::size_t>(std::llround(t_s * petit::kRhythmSampleRate));
        for (std::size_t i = 0; i < tpl.size() && idx + i < sig.size(); ++i) {
            sig[idx + i] += tpl[i];
        }
    };
    place(wh_tpl, 1.00);
    place(w_tpl, 1.60);
    place(a_tpl, 2.20);
    place(d_tpl, 2.80);

    for (std::size_t off = 0; off + petit::kRhythmHop <= sig.size(); off += petit::kRhythmHop) {
        const double t_s = static_cast<double>(off) / static_cast<double>(petit::kRhythmSampleRate);
        (void)det.feed_block(sig.data() + off, petit::kRhythmHop, t_s, /*run_review=*/false);
    }

    CHECK(!det.whooshes().empty());
    const double exp_w = 1.60 + petit::kRhythmPreS;
    const double exp_a = 2.20 + petit::kRhythmPreS + petit::kRhythmKeyOffsetA;
    const double exp_d = 2.80 + petit::kRhythmPreS;
    bool found_w = false;
    bool found_a = false;
    bool found_d = false;
    for (const auto& n : det.notes()) {
        if (n.key == petit::RhythmPose::W && std::abs(n.t_s - exp_w) < 0.03) found_w = true;
        if (n.key == petit::RhythmPose::A && std::abs(n.t_s - exp_a) < 0.03) found_a = true;
        if (n.key == petit::RhythmPose::D && std::abs(n.t_s - exp_d) < 0.03) found_d = true;
    }
    CHECK(found_w);
    CHECK(found_a);
    CHECK(found_d);

    CHECK(det.evidence().score(1, exp_w, 0.03) >= petit::kRhythmRawAcceptW);
    CHECK(det.evidence().score(0, exp_a, 0.03) >= petit::kRhythmRawAcceptA);
    CHECK(det.evidence().score(2, exp_d, 0.03) >= petit::kRhythmRawAcceptD);
}

void test_key_assignment_and_chart_tracker(const std::filesystem::path& res_root) {
    std::vector<std::array<double, 3>> scores = {
        {0.92, 0.10, 0.12},
        {0.15, 0.88, 0.10},
        {0.85, 0.12, 0.14},
    };
    auto ka = petit::assign_chart_keys(scores, "XYX");
    CHECK(ka.cls_to_key['X'] == 0);
    CHECK(ka.cls_to_key['Y'] == 1);
    CHECK(ka.lead > 0.5);

    auto lib_res = petit::RhythmChartLibrary::load_file(res_root / "audio" / "rhythm" / "charts.json");
    CHECK(lib_res.ok());
    const auto& lib = lib_res.value;
    const auto& target = lib.charts.front();

    petit::RhythmChartTracker tracker(lib);
    const double t0 = 10.0;
    CHECK(tracker.know({target.number}, /*from_start=*/true));
    tracker.begin(t0, /*started_in_play=*/false, /*approximate=*/false);

    petit::KeyEvidence ev;
    std::vector<double> whooshes;
    std::vector<petit::RhythmAudioNote> notes;
    const std::size_t sim_rounds = std::min<std::size_t>(5, target.rounds.size());
    for (std::size_t r = 0; r < sim_rounds; ++r) {
        const double listen_t = t0 + static_cast<double>(r) * 2.0 * target.bar_s;
        whooshes.push_back(listen_t);
        for (const auto& cn : target.rounds[r].notes) {
            const double nt = listen_t + (static_cast<double>(petit::kRhythmSlotOffset) + cn.slot) * (target.bar_s / 16.0);
            const int kidx = (cn.cls == 'X') ? 0 : ((cn.cls == 'Y') ? 1 : 2);
            const double val = 0.90;
            ev.add(kidx, nt, &val, 1);
            notes.push_back(petit::RhythmAudioNote{
                nt, petit::KeyEvidence::key_idx_to_pose(kidx), 0.90, false});
        }
        const double zero = 0.0;
        for (int k = 0; k < 3; ++k) {
            ev.add(k, listen_t + target.bar_s + 0.5, &zero, 1);
        }
        auto plan = tracker.evaluate(listen_t, target.bar_s, ev, notes, whooshes);
        CHECK(plan.has_value());
        if (plan.has_value()) {
            CHECK(plan->chart != nullptr && plan->chart->number == target.number);
            CHECK(plan->chart_round == static_cast<int>(r));
            CHECK(plan->notes.size() == target.rounds[r].notes.size());
        }
    }
    CHECK(tracker.song_end().has_value());
}

void test_song_card_matching_and_ocr_concept(const std::filesystem::path& res_root) {
    auto lib_res = petit::RhythmChartLibrary::load_file(res_root / "audio" / "rhythm" / "charts.json");
    CHECK(lib_res.ok());
    const auto& lib = lib_res.value;
    const auto& c0 = lib.charts.front();

    auto m1 = petit::match_song_card_texts({c0.song, "普通"}, lib);
    CHECK(m1.has_value());
    if (m1.has_value()) {
        CHECK(m1->song == c0.song);
        CHECK(m1->level == "normal");
        CHECK(m1->numbers.size() == 1);
    }

    auto m2 = petit::match_song_card_texts({c0.song}, lib);
    CHECK(m2.has_value());
    if (m2.has_value()) {
        CHECK(m2->song == c0.song);
        CHECK(m2->level.empty());
        CHECK(m2->numbers.size() == 3);
    }

    // 验证 RhythmSongCardReader::poll 支持纯 L1 OcrProviderLike 概念约束（零依赖 L3 IOcrProvider）。
    struct MockOcr {
        std::string song_name;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) const {
            return {petit::OcrHit{song_name, petit::Rect{0, 0, 100, 20}, 0.95},
                    petit::OcrHit{"困难", petit::Rect{0, 22, 40, 20}, 0.95}};
        }
    };
    petit::ResourceResolver resolver(res_root, {});
    petit::RhythmSongCardReader reader;
    reader.init(lib, resolver);
    CHECK(reader.ready());
    reader.note_cue(50.0);
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 30);
    petit::CoordMapper mapper(1280, 720);
    MockOcr mock_ocr{c0.song};
    auto card = reader.poll(frame.view(), 50.5, mapper, &mock_ocr);
    CHECK(card.has_value());
    if (card.has_value()) {
        CHECK(card->song == c0.song);
        CHECK(card->level == "hard");
    }
    CHECK(!reader.poll(frame.view(), 51.0, mapper, nullptr).has_value());
}

void test_hub_runtime_and_silent_fallback(const std::filesystem::path& res_root) {
    petit::RhythmAudioHub hub;
    hub.set_consumer_enabled(false);
    hub.set_stream_active(true, 1.0);
    std::vector<std::int16_t> zeros(petit::kRhythmHop, 0);
    hub.feed_pcm16(zeros.data(), zeros.size(), petit::kRhythmSampleRate, 1.02);
    CHECK(hub.latest_position() == 0);

    hub.set_consumer_enabled(true);
    for (int i = 0; i < 125; ++i) {
        const double t = 1.0 + static_cast<double>(i + 1) * 0.02;
        hub.feed_pcm16(zeros.data(), zeros.size(), petit::kRhythmSampleRate, t);
    }
    CHECK(!hub.has_audible_recent_audio(3.5));

    petit::RhythmAudioRuntime rt;
    auto ir = rt.init_from_dir(res_root / "audio" / "rhythm", &hub);
    CHECK(ir.ok());
    CHECK(rt.available());
    CHECK(!rt.begin_session(3.5, 3.5, petit::RhythmBanner::Listen));
    CHECK(!rt.error().empty());

    std::vector<std::int16_t> tone(petit::kRhythmHop, 4000);
    for (int i = 0; i < 10; ++i) {
        const double t = 3.5 + static_cast<double>(i + 1) * 0.02;
        hub.feed_pcm16(tone.data(), tone.size(), petit::kRhythmSampleRate, t);
    }
    CHECK(hub.has_audible_recent_audio(3.7));
    CHECK(rt.begin_session(3.7, 3.7, petit::RhythmBanner::Listen));
    rt.end_session();
}

void test_runtime_cursor_drain_cue_and_scope(const std::filesystem::path& res_root) {
    const auto audio_dir = res_root / "audio" / "rhythm";

    // 1. 多轮增量 drain() 游标回归：每次推入少量块并重复调用 drain()，确保边界块不被重复喂入、音符无重影与漂移。
    {
        petit::RhythmAudioHub hub;
        hub.set_consumer_enabled(true);
        hub.set_stream_active(true, 10.0);

        // 先喂入 0.4s 有声音频满足开局非静音校验。
        std::vector<std::int16_t> warmup(petit::kRhythmHop, 3000);
        for (int i = 0; i < 20; ++i) {
            const double t_end = 10.0 + static_cast<double>(i + 1) * 0.02;
            hub.feed_pcm16(warmup.data(), warmup.size(), petit::kRhythmSampleRate, t_end);
        }

        petit::RhythmAudioRuntime rt;
        CHECK(rt.init_from_dir(audio_dir, &hub).ok());
        CHECK(rt.begin_session(10.4, 10.4, petit::RhythmBanner::Listen));

        const auto a_tpl = petit::load_npy_1d(audio_dir / "a.npy").value;
        const auto w_tpl = petit::load_npy_1d(audio_dir / "w.npy").value;
        const auto d_tpl = petit::load_npy_1d(audio_dir / "d.npy").value;
        const auto wh_tpl = petit::load_npy_1d(audio_dir / "whoosh.npy").value;

        const double t_base = 10.4;
        const std::size_t total_samples = static_cast<std::size_t>(4.0 * petit::kRhythmSampleRate);
        std::vector<double> sig(total_samples, 0.0);
        auto place = [&](const std::vector<double>& tpl, double rel_s) {
            const std::size_t idx = static_cast<std::size_t>(std::llround(rel_s * petit::kRhythmSampleRate));
            for (std::size_t i = 0; i < tpl.size() && idx + i < sig.size(); ++i) {
                sig[idx + i] += tpl[i];
            }
        };
        const double win_start = t_base + 0.60; // 11.00s，bar=2.40s -> 十六分音符格点步长 0.15s
        const double exp_w = win_start + 0.60;  // 11.60s（严格对齐格点，避免 snap_note_to_grid 量化误差）
        const double exp_a = win_start + 1.20;  // 12.20s
        const double exp_d = win_start + 1.80;  // 12.80s
        place(wh_tpl, 0.40);
        place(w_tpl, (exp_w - petit::kRhythmPreS) - t_base);
        place(a_tpl, (exp_a - petit::kRhythmPreS - petit::kRhythmKeyOffsetA) - t_base);
        place(d_tpl, (exp_d - petit::kRhythmPreS) - t_base);

        double max_abs = 1e-9;
        for (double v : sig) max_abs = std::max(max_abs, std::abs(v));
        const double scale = 20000.0 / max_abs;

        // 每批仅推入 3 块（60ms），随后连续 drain() 两次以放大游标少加 kRhythmHop 时的边界块重放缺陷。
        const std::size_t batch_samples = static_cast<std::size_t>(3 * petit::kRhythmHop);
        std::vector<std::int16_t> pcm(batch_samples, 0);
        for (std::size_t off = 0; off + batch_samples <= sig.size(); off += batch_samples) {
            for (std::size_t j = 0; j < batch_samples; ++j) {
                const double s = std::clamp(sig[off + j] * scale, -32767.0, 32767.0);
                pcm[j] = static_cast<std::int16_t>(std::llround(s));
            }
            const double t_end =
                t_base + static_cast<double>(off + batch_samples) / static_cast<double>(petit::kRhythmSampleRate);
            hub.feed_pcm16(pcm.data(), pcm.size(), petit::kRhythmSampleRate, t_end);
            rt.drain();
            rt.drain(); // 无新块时的幂等调用，绝不能重复喂入上一批末块。
        }

        const auto notes = rt.notes_for_window(win_start, 2.40);
        int cnt_w = 0;
        int cnt_a = 0;
        int cnt_d = 0;
        for (const auto& n : notes) {
            if (n.key == petit::RhythmPose::W && std::abs(n.t_s - exp_w) < 0.015) ++cnt_w;
            if (n.key == petit::RhythmPose::A && std::abs(n.t_s - exp_a) < 0.015) ++cnt_a;
            if (n.key == petit::RhythmPose::D && std::abs(n.t_s - exp_d) < 0.015) ++cnt_d;
        }
        CHECK(cnt_w == 1);
        CHECK(cnt_a == 1);
        CHECK(cnt_d == 1);
        CHECK(notes.size() == 3u);
        const auto last_t = rt.last_note_at();
        CHECK(last_t.has_value() && std::abs(*last_t - exp_d) < 0.03);
        rt.end_session();
    }

    // 2. 多轮轮询 song_card_cue() 游标回归：按 4 块/批跨十余次轮询输入合成曲目卡声纹，验证跨轮连续累积并命中。
    {
        auto tpl_res = petit::load_npy_2d(audio_dir / "song_card.npy");
        CHECK(tpl_res.ok());
        if (tpl_res.ok() && tpl_res.value.cols == static_cast<std::size_t>(petit::kSongCardCueBands) &&
            tpl_res.value.rows >= 10) {
            const std::size_t n_frames = tpl_res.value.rows;
            const auto& tpl = tpl_res.value.data;
            double max_db = -1e9;
            for (double v : tpl) max_db = std::max(max_db, v);

            // 计算每个对数频带中心对应的精确 FFT 频点，避免跨频带能量泄漏。
            std::array<double, petit::kSongCardCueBands> band_hz{};
            const double log_min = std::log(petit::kSongCardCueFmin);
            const double log_max = std::log(petit::kSongCardCueFmax);
            const double bin_hz =
                static_cast<double>(petit::kRhythmSampleRate) / static_cast<double>(petit::kSongCardCueNfft);
            for (int b = 0; b < petit::kSongCardCueBands; ++b) {
                const double f0 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b) /
                                                         petit::kSongCardCueBands);
                const double f1 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b + 1) /
                                                         petit::kSongCardCueBands);
                const double mid = std::sqrt(f0 * f1);
                const long k_bin = std::max<long>(1, std::lround(mid / bin_hz));
                band_hz[static_cast<std::size_t>(b)] = static_cast<double>(k_bin) * bin_hz;
            }

            const std::size_t lead_frames = 4;
            const std::size_t trail_frames = 4;
            const std::size_t total_frames = lead_frames + n_frames + trail_frames;
            std::vector<double> wave(total_frames * petit::kRhythmHop, 0.0);
            for (std::size_t f = 0; f < n_frames; ++f) {
                const std::size_t base = (lead_frames + f) * petit::kRhythmHop;
                for (int b = 0; b < petit::kSongCardCueBands; ++b) {
                    const double db = tpl[f * petit::kSongCardCueBands + static_cast<std::size_t>(b)];
                    const double amp = std::pow(10.0, std::clamp(db - max_db, -60.0, 0.0) / 20.0);
                    const double w = 2.0 * std::numbers::pi * band_hz[static_cast<std::size_t>(b)] /
                                     static_cast<double>(petit::kRhythmSampleRate);
                    for (std::size_t j = 0; j < petit::kRhythmHop; ++j) {
                        wave[base + j] += amp * std::sin(w * static_cast<double>(base + j));
                    }
                }
            }
            double peak = 1e-9;
            for (double v : wave) peak = std::max(peak, std::abs(v));
            const double gain = 24000.0 / peak;

            petit::RhythmAudioHub hub;
            hub.set_consumer_enabled(true);
            hub.set_stream_active(true, 20.0);
            petit::RhythmAudioRuntime rt;
            CHECK(rt.init_from_dir(audio_dir, &hub).ok());

            std::optional<double> triggered;
            constexpr std::size_t kChunkFrames = 4;
            std::vector<std::int16_t> pcm;
            for (std::size_t f0 = 0; f0 < total_frames; f0 += kChunkFrames) {
                const std::size_t n = std::min(kChunkFrames, total_frames - f0);
                const std::size_t s0 = f0 * petit::kRhythmHop;
                const std::size_t sc = n * petit::kRhythmHop;
                pcm.resize(sc);
                for (std::size_t j = 0; j < sc; ++j) {
                    pcm[j] = static_cast<std::int16_t>(std::llround(std::clamp(wave[s0 + j] * gain, -32767.0, 32767.0)));
                }
                const double t_end =
                    20.0 + static_cast<double>(s0 + sc) / static_cast<double>(petit::kRhythmSampleRate);
                hub.feed_pcm16(pcm.data(), pcm.size(), petit::kRhythmSampleRate, t_end);
                if (auto cue = rt.song_card_cue()) {
                    triggered = cue;
                }
                // 紧接一次无新块轮询，验证不会误触发也不重置内部状态。
                CHECK(!rt.song_card_cue().has_value());
            }
            CHECK(triggered.has_value());
        }
    }

    // 3. 嵌套 RhythmAudioScope 原子引用计数回归：内层退出不得提前关闭全局分流，外层退出才关闭。
    {
        auto& gh = petit::global_rhythm_audio_hub();
        gh.set_consumer_enabled(false);
        CHECK(!gh.consumer_enabled());
        {
            petit::RhythmAudioScope outer(true);
            CHECK(gh.consumer_enabled());
            {
                petit::RhythmAudioScope inner(true);
                petit::RhythmAudioScope disabled(false);
                CHECK(gh.consumer_enabled());
            }
            CHECK(gh.consumer_enabled());
        }
        CHECK(!gh.consumer_enabled());
    }
}

void test_countdown_and_bar_sanitize() {
    std::vector<std::pair<double, double>> beeps = {
        {1.014, 0.72},
        {1.514, 0.75},
        {2.014, 0.78},
    };
    auto beat = petit::beat_from_countdown_beeps(beeps);
    CHECK(beat.has_value());
    if (beat.has_value()) {
        CHECK(std::abs(beat->second - 0.50) < 0.01);
    }
    auto ci = petit::count_in_start(beeps, {-3.0, -2.0, -1.0}, 0.50, 2.55);
    CHECK(ci.has_value());
    if (ci.has_value()) {
        CHECK(std::abs(ci->first - 2.50) < 0.02);
        CHECK(ci->second == 3);
    }

    auto [s1, rep1] = petit::sanitize_rhythm_bar_duration(4.8, {2.0, 2.02, 1.98});
    CHECK(rep1);
    CHECK(std::abs(s1 - 2.0) < 0.05);

    auto [s2, rep2] = petit::sanitize_rhythm_bar_duration(2.05, {2.0, 2.02, 1.98});
    CHECK(!rep2);
    CHECK(std::abs(s2 - 2.05) < 1e-6);
}

void test_pr1237_vision_chart_and_whoosh_timing(const std::filesystem::path& res_root) {
    auto lib_res = petit::RhythmChartLibrary::load_file(res_root / "audio" / "rhythm" / "charts.json");
    CHECK(lib_res.ok());
    if (!lib_res.ok() || lib_res.value.charts.empty()) return;
    const auto& lib = lib_res.value;

    CHECK(std::abs(petit::RhythmDetector::kVisionCaptureLagS - 0.07) < 1e-9);
    const auto [ws, we] = petit::RhythmDetector::listen_parse_window(10.0, 12.0);
    CHECK(std::abs(ws - 10.10) < 1e-6);
    CHECK(std::abs(we - 11.95) < 1e-6);

    const auto& chart = lib.charts[0];
    petit::SongCard card;
    card.numbers = {chart.number};
    card.song = chart.song;
    card.level = chart.level;
    card.seen_at_s = 95.0;
    card.opening = true;

    const double bar = chart.bar_s;
    const double step16 = bar / 16.0;
    const double t_listen0 = 100.0;
    const double t_play0 = t_listen0 + bar;

    petit::RhythmVisionChart vc(lib, card, t_listen0, petit::RhythmBanner::Listen);
    vc.on_banner(t_play0, petit::RhythmBanner::Play, 0);
    CHECK(vc.started());

    std::vector<petit::RhythmNote> parsed;
    for (const auto& cn : chart.rounds[0].notes) {
        const int kidx = (cn.cls == 'X') ? 0 : (cn.cls == 'Y' ? 1 : 2);
        const double lag = petit::kRhythmVisionOnsetLagPose[static_cast<std::size_t>(kidx)];
        petit::RhythmNote rn;
        rn.offset_s = (cn.slot + static_cast<double>(petit::kRhythmSlotOffset)) * step16 + lag;
        rn.key = petit::KeyEvidence::key_idx_to_pose(kidx);
        rn.is_retrig = false;
        rn.confidence = 0.80;
        parsed.push_back(rn);
    }
    auto planned = vc.plan_round(1, t_listen0, t_play0, bar, parsed);
    CHECK(planned.has_value());
    if (planned.has_value()) {
        CHECK(planned->size() == chart.rounds[0].notes.size());
        const double expected_off0 =
            (chart.rounds[0].notes[0].slot + static_cast<double>(petit::kRhythmSlotOffset)) * step16 +
            petit::kRhythmVisionGridLagS;
        CHECK(std::abs((*planned)[0].offset_s - expected_off0) < 0.015);
    }

    const auto& c6 = lib.charts[std::min<std::size_t>(5, lib.charts.size() - 1)];
    petit::RhythmChartTracker tracker(lib);
    const double true_listen0 = 200.0;
    const double late_err = 0.27;
    tracker.begin(true_listen0 + late_err, /*started_in_play=*/false, /*approximate=*/true);
    tracker.know({c6.number}, /*from_start=*/true);

    std::vector<double> whooshes = {
        true_listen0 + 2.0 * c6.bar_s,
        true_listen0 + 4.0 * c6.bar_s,
    };
    const auto clk = tracker.clock(whooshes, {});
    CHECK(clk.has_value());
    if (clk.has_value()) {
        CHECK(std::abs(clk->first - true_listen0) < 0.02);
        CHECK(std::abs(clk->second - c6.bar_s) < 0.01);
    }
}

void test_fishing_audio_sign_and_flower_vision(const std::filesystem::path& res_root) {
    // 1. fishing_audio: 碰钩声门控与波形检测器冒烟测试
    petit::AudioKnockGate gate;
    gate.set_stream_active(true, 10.0);
    gate.arm(10.0);
    std::vector<float> buf(petit::kKnockSampleRateHz / 2, 0.0f);
    // 前 0.15s 微弱本底，0.20s 注入 4kHz 碰钩双峰弹跳脉冲（主峰 + 中间波谷 + 8ms 后二次弹跳）
    for (std::size_t i = 0; i < buf.size(); ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(petit::kKnockSampleRateHz);
        double v = 0.001 * std::sin(2.0 * std::numbers::pi * 400.0 * t);
        if (t >= 0.200 && t < 0.225) {
            const double dt_ms = (t - 0.200) * 1000.0;
            const double env1 = std::exp(-0.5 * std::pow((dt_ms - 3.0) / 2.2, 2.0));
            const double env2 = 0.65 * std::exp(-0.5 * std::pow((dt_ms - 11.0) / 2.5, 2.0));
            v += 0.35 * (env1 + env2) * std::sin(2.0 * std::numbers::pi * 4000.0 * t);
        }
        buf[i] = static_cast<float>(v);
    }
    petit::KnockDetector kd;
    const auto hits = kd.feed(buf.data(), buf.size());
    CHECK(hits.size() == 1u);
    gate.feed_float(buf.data(), buf.size(), petit::kKnockSampleRateHz, 11.5);
    CHECK(gate.available(11.5));
    CHECK(gate.knocks() >= 1);

    // 2. rhythm_sign: 加载 7 张报名展牌多尺度模板
    petit::ResourceResolver resolver(res_root, {});
    petit::RhythmSignSearch sign;
    CHECK(sign.load_from_resolver(resolver));
    CHECK(sign.template_count() > 20u);
    petit::Image blank(640, 360, petit::PixelFormat::BGR24, 30);
    const auto mv = sign.next_move(blank.view());
    CHECK(mv.dx == 360);

    // 3. flower_vision: 加载真实花名/图集/数字模板 + 几何工具验证
    petit::FlowerVision fv;
    CHECK(fv.load_from_resolver(resolver));
    CHECK(fv.loaded());
    CHECK(!fv.names().empty());
    petit::FlowerGrid g{petit::Point{640, 360}, {60.0, 0.0}, {0.0, 60.0}, 0.0};
    CHECK(std::abs(g.pitch() - 60.0) < 1e-6);
    CHECK(g.point(1, -1).x == 700 && g.point(1, -1).y == 300);

    petit::Image before(1280, 720, petit::PixelFormat::BGR24, 60);
    petit::Image after(1280, 720, petit::PixelFormat::BGR24, 60);
    CHECK(!petit::flower_drop_visible(before.view(), after.view(), {640, 360}));
    after.fill_rect_bgr({630, 350, 20, 20}, 20, 200, 220);
    CHECK(petit::flower_drop_visible(before.view(), after.view(), {640, 360}));
}

} // namespace

int main() {
    const auto res_root = find_repo_resource_root();
    CHECK(!res_root.empty());
    if (!res_root.empty()) {
        test_real_assets_and_charts(res_root);
        test_detector_embedded_templates(res_root);
        test_key_assignment_and_chart_tracker(res_root);
        test_song_card_matching_and_ocr_concept(res_root);
        test_hub_runtime_and_silent_fallback(res_root);
        test_runtime_cursor_drain_cue_and_scope(res_root);
        test_pr1237_vision_chart_and_whoosh_timing(res_root);
        test_fishing_audio_sign_and_flower_vision(res_root);
    }
    test_block_correlator_matches_direct();
    test_countdown_and_bar_sanitize();

    if (g_fail == 0) {
        std::cout << "[PASS] test_rhythm_audio all checks passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] test_rhythm_audio failed with " << g_fail << " error(s).\n";
    return 1;
}
